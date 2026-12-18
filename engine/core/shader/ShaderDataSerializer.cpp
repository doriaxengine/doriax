// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#include "ShaderDataSerializer.h"
#include "ShaderParameters.h"

#include "io/Data.h"
#include "io/File.h"
#include "json.hpp"

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <limits>
#include <vector>

namespace doriax {

constexpr uint32_t SDAT_MAGIC = 0x54414453; // 'S''D''A''T' little-endian
// Serialization format version of the .sdat blob. Bump only when the on-disk
// layout changes. To invalidate caches after a shader *source* change, bump the
// cache directory version in App::getUserShaderCacheDir() instead.
// v2 adds the declared shader parameters, v3 the shader flags.
// v4 adds compute workgroups, v5 adds storage images only when present.
// v6 records each image type when at least one storage image is 3D.
constexpr uint32_t SDAT_VERSION = 6;
constexpr uint32_t kMaxStorageImages = 4;
constexpr uint32_t kMaxD3D11Uavs = 8;
static uint32_t formatVersion(const ShaderData& data) {
    if (data.stages.size() != 1 || data.stages.front().type != ShaderStageType::COMPUTE) return 3;
    const auto& images = data.stages.front().storageImages;
    if (images.empty()) return 4;
    for (const auto& image : images)
        if (image.type == TextureType::TEXTURE_3D) return SDAT_VERSION;
    return 5;
}

// Sanity limits to guard against malformed files
constexpr uint32_t kMaxString = 32u * 1024u * 1024u; // 32MB
constexpr uint32_t kMaxStages = 16;
constexpr uint32_t kMaxAttributes = 64;
constexpr uint32_t kMaxUniformBlocks = 32;
// a block of floats, as the generated parameter blocks are, fits 4 KB within GL's 16 KB minimum
constexpr uint32_t kMaxUniforms = 1024;
constexpr uint32_t kMaxStorageBuffers = 32;
constexpr uint32_t kMaxTextures = 64;
constexpr uint32_t kMaxSamplers = 64;
constexpr uint32_t kMaxTextureSamplerPairs = 64;
constexpr uint32_t kMaxParameters = 1024;

class ShaderDataSerializerHelper {
public:
    struct ByteWriter;

    static bool setErr(std::string* err, const std::string& msg);

    template <typename Writer>
    static void writeU32(Writer& out, uint32_t v);

    template <typename Writer>
    static void writeU64(Writer& out, uint64_t v);

    template <typename Writer>
    static void writeI32(Writer& out, int32_t v);

    template <typename Writer>
    static void writeFloat(Writer& out, float v);

    template <typename Writer>
    static void writeU8(Writer& out, uint8_t v);

    template <typename Writer>
    static void writeBool(Writer& out, bool v);

    template <typename Writer>
    static void writeString(Writer& out, const std::string& s);

    template <typename Writer>
    static void writeShaderData(Writer& out, uint64_t shaderKey, const ShaderData& shaderData);

    static const char* shaderLangName(ShaderLang lang);
    static const char* shaderStageName(ShaderStageType type);
    static nlohmann::json shaderDataToJson(uint64_t shaderKey, const ShaderData& shaderData);

    static bool readU32(FileData& in, uint32_t& v);
    static bool readU64(FileData& in, uint64_t& v);
    static bool readI32(FileData& in, int32_t& v);
    static bool readFloat(FileData& in, float& v);
    static bool readU8(FileData& in, uint8_t& v);
    static bool readBool(FileData& in, bool& v);
    static bool readString(FileData& in, std::string& s);
    static bool readShaderData(FileData& in, const std::string& filepath, uint64_t expectedShaderKey, ShaderData& outShaderData, std::string* err);
};

bool ShaderDataSerializerHelper::setErr(std::string* err, const std::string& msg) {
    if (err) {
        *err = msg;
    }
    return false;
}

struct ShaderDataSerializerHelper::ByteWriter {
    std::vector<unsigned char>& bytes;

    unsigned int write(unsigned char* src, unsigned int count) {
        bytes.insert(bytes.end(), src, src + count);
        return count;
    }
};

// Little-endian write helpers (portable across architectures)
template <typename Writer>
void ShaderDataSerializerHelper::writeU32(Writer& out, uint32_t v) {
    uint8_t buf[4] = {
        static_cast<uint8_t>(v),
        static_cast<uint8_t>(v >> 8),
        static_cast<uint8_t>(v >> 16),
        static_cast<uint8_t>(v >> 24)
    };
    out.write(buf, 4);
}

template <typename Writer>
void ShaderDataSerializerHelper::writeU64(Writer& out, uint64_t v) {
    uint8_t buf[8] = {
        static_cast<uint8_t>(v),
        static_cast<uint8_t>(v >> 8),
        static_cast<uint8_t>(v >> 16),
        static_cast<uint8_t>(v >> 24),
        static_cast<uint8_t>(v >> 32),
        static_cast<uint8_t>(v >> 40),
        static_cast<uint8_t>(v >> 48),
        static_cast<uint8_t>(v >> 56)
    };
    out.write(buf, 8);
}

template <typename Writer>
void ShaderDataSerializerHelper::writeI32(Writer& out, int32_t v) {
    writeU32(out, static_cast<uint32_t>(v));
}

template <typename Writer>
void ShaderDataSerializerHelper::writeFloat(Writer& out, float v) {
    uint32_t bits = 0;
    memcpy(&bits, &v, sizeof(bits));
    writeU32(out, bits);
}

template <typename Writer>
void ShaderDataSerializerHelper::writeU8(Writer& out, uint8_t v) {
    out.write(&v, sizeof(v));
}

template <typename Writer>
void ShaderDataSerializerHelper::writeBool(Writer& out, bool v) {
    uint8_t b = v ? 1 : 0;
    writeU8(out, b);
}

template <typename Writer>
void ShaderDataSerializerHelper::writeString(Writer& out, const std::string& s) {
    uint32_t len = static_cast<uint32_t>(s.size());
    writeU32(out, len);
    if (len > 0) {
        out.write((unsigned char*)s.data(), len);
    }
}

template <typename Writer>
void ShaderDataSerializerHelper::writeShaderData(Writer& out, uint64_t shaderKey, const ShaderData& shaderData) {
    writeU32(out, SDAT_MAGIC);
    const uint32_t version = formatVersion(shaderData);
    writeU32(out, version);
    writeU64(out, shaderKey);

    writeU32(out, static_cast<uint32_t>(shaderData.lang));
    writeU32(out, static_cast<uint32_t>(shaderData.version));
    writeBool(out, shaderData.es);

    writeU32(out, static_cast<uint32_t>(shaderData.stages.size()));

    for (const auto& stage : shaderData.stages) {
        writeU32(out, static_cast<uint32_t>(stage.type));
        if (stage.type == ShaderStageType::COMPUTE)
            for (uint32_t count : stage.localSize) writeU32(out, count);
        writeString(out, stage.name);
        writeString(out, stage.source);

        // Bytecode is present for SPIRV and for HLSL compiled at export; sources write 0
        if (stage.bytecode.data && stage.bytecode.size > 0) {
            writeU32(out, stage.bytecode.size);
            out.write(stage.bytecode.data, stage.bytecode.size);
        } else {
            writeU32(out, 0);
        }

        writeU32(out, static_cast<uint32_t>(stage.attributes.size()));
        for (const auto& a : stage.attributes) {
            writeString(out, a.name);
            writeString(out, a.semanticName);
            writeU32(out, static_cast<uint32_t>(a.semanticIndex));
            writeI32(out, static_cast<int32_t>(a.location));
            writeU32(out, static_cast<uint32_t>(a.type));
        }

        writeU32(out, static_cast<uint32_t>(stage.uniformblocks.size()));
        for (const auto& ub : stage.uniformblocks) {
            writeString(out, ub.name);
            writeString(out, ub.instName);
            writeI32(out, static_cast<int32_t>(ub.set));
            writeI32(out, static_cast<int32_t>(ub.binding));
            writeU32(out, static_cast<uint32_t>(ub.slot));
            writeU32(out, static_cast<uint32_t>(ub.sizeBytes));
            writeBool(out, ub.flattened);

            writeU32(out, static_cast<uint32_t>(ub.uniforms.size()));
            for (const auto& u : ub.uniforms) {
                writeString(out, u.name);
                writeU32(out, static_cast<uint32_t>(u.type));
                writeU32(out, static_cast<uint32_t>(u.arrayCount));
                writeU32(out, static_cast<uint32_t>(u.offset));
            }
        }

        writeU32(out, static_cast<uint32_t>(stage.storagebuffers.size()));
        for (const auto& sb : stage.storagebuffers) {
            writeString(out, sb.name);
            writeString(out, sb.instName);
            writeI32(out, static_cast<int32_t>(sb.set));
            writeI32(out, static_cast<int32_t>(sb.binding));
            writeU32(out, static_cast<uint32_t>(sb.slot));
            writeU32(out, static_cast<uint32_t>(sb.sizeBytes));
            writeBool(out, sb.readonly);
            writeU32(out, static_cast<uint32_t>(sb.type));
        }

        if (!stage.storageImages.empty()) {
            writeU32(out, static_cast<uint32_t>(stage.storageImages.size()));
            for (const auto& image : stage.storageImages) {
                writeString(out, image.name);
                writeU32(out, image.set);
                writeU32(out, image.binding);
                writeU32(out, image.slot);
                writeU32(out, static_cast<uint32_t>(image.format));
                writeBool(out, image.writeonly);
                if (version >= 6) writeU32(out, static_cast<uint32_t>(image.type));
            }
        }

        writeU32(out, static_cast<uint32_t>(stage.textures.size()));
        for (const auto& t : stage.textures) {
            writeString(out, t.name);
            writeI32(out, static_cast<int32_t>(t.set));
            writeI32(out, static_cast<int32_t>(t.binding));
            writeU32(out, static_cast<uint32_t>(t.slot));
            writeU32(out, static_cast<uint32_t>(t.type));
            writeU32(out, static_cast<uint32_t>(t.samplerType));
        }

        writeU32(out, static_cast<uint32_t>(stage.samplers.size()));
        for (const auto& s : stage.samplers) {
            writeString(out, s.name);
            writeI32(out, static_cast<int32_t>(s.set));
            writeI32(out, static_cast<int32_t>(s.binding));
            writeU32(out, static_cast<uint32_t>(s.slot));
            writeU32(out, static_cast<uint32_t>(s.type));
        }

        writeU32(out, static_cast<uint32_t>(stage.textureSamplerPairs.size()));
        for (const auto& p : stage.textureSamplerPairs) {
            writeString(out, p.name);
            writeString(out, p.textureName);
            writeString(out, p.samplerName);
            writeU32(out, static_cast<uint32_t>(p.slot));
        }
    }

    writeU32(out, static_cast<uint32_t>(shaderData.parameters.size()));
    for (const auto& parameter : shaderData.parameters) {
        writeU32(out, static_cast<uint32_t>(parameter.stage));
        writeString(out, parameter.member);
        writeU32(out, static_cast<uint32_t>(parameter.scope));
        writeString(out, parameter.collection);
        writeString(out, parameter.name);
        writeU32(out, static_cast<uint32_t>(parameter.type));
        writeFloat(out, parameter.defaultValue.x);
        writeFloat(out, parameter.defaultValue.y);
        writeFloat(out, parameter.defaultValue.z);
        writeFloat(out, parameter.defaultValue.w);
    }
    writeU32(out, shaderData.flags);
    writeU32(out, static_cast<uint32_t>(shaderData.textureParameters.size()));
    for (const auto& texture : shaderData.textureParameters) {
        writeU32(out, static_cast<uint32_t>(texture.stage));
        writeString(out, texture.name);
        writeU32(out, static_cast<uint32_t>(texture.type));
        writeU32(out, static_cast<uint32_t>(texture.defaultTexture));
        writeU32(out, static_cast<uint32_t>(texture.filter));
        writeU32(out, static_cast<uint32_t>(texture.wrap));
    }
}

const char* ShaderDataSerializerHelper::shaderLangName(ShaderLang lang) {
    switch (lang) {
        case ShaderLang::GLSL:  return "GLSL";
        case ShaderLang::MSL:   return "MSL";
        case ShaderLang::HLSL:  return "HLSL";
        case ShaderLang::SPIRV: return "SPIRV";
        default:                       return "Unknown";
    }
}

const char* ShaderDataSerializerHelper::shaderStageName(ShaderStageType type) {
    switch (type) {
        case ShaderStageType::VERTEX:   return "vertex";
        case ShaderStageType::FRAGMENT: return "fragment";
        case ShaderStageType::COMPUTE:  return "compute";
        default:                                return "unknown";
    }
}

nlohmann::json ShaderDataSerializerHelper::shaderDataToJson(uint64_t shaderKey, const ShaderData& shaderData) {
    nlohmann::json root;
    root["magic"] = "SDAT";
    root["version"] = formatVersion(shaderData);
    root["shaderKey"] = shaderKey;
    root["lang"] = shaderLangName(shaderData.lang);
    root["langValue"] = static_cast<uint32_t>(shaderData.lang);
    root["shaderVersion"] = shaderData.version;
    root["es"] = shaderData.es;
    root["stages"] = nlohmann::json::array();

    for (const auto& stage : shaderData.stages) {
        nlohmann::json stageJson;
        stageJson["type"] = shaderStageName(stage.type);
        if (stage.type == ShaderStageType::COMPUTE)
            stageJson["localSize"] = stage.localSize;
        stageJson["typeValue"] = static_cast<uint32_t>(stage.type);
        stageJson["name"] = stage.name;
        stageJson["source"] = stage.source;
        stageJson["bytecodeSize"] = stage.bytecode.data ? stage.bytecode.size : 0;

        stageJson["attributes"] = nlohmann::json::array();
        for (const auto& attr : stage.attributes) {
            stageJson["attributes"].push_back({
                {"name", attr.name},
                {"semanticName", attr.semanticName},
                {"semanticIndex", attr.semanticIndex},
                {"location", attr.location},
                {"type", static_cast<uint32_t>(attr.type)}
            });
        }

        stageJson["uniformBlocks"] = nlohmann::json::array();
        for (const auto& block : stage.uniformblocks) {
            nlohmann::json blockJson = {
                {"name", block.name},
                {"instanceName", block.instName},
                {"set", block.set},
                {"binding", block.binding},
                {"slot", block.slot},
                {"sizeBytes", block.sizeBytes},
                {"flattened", block.flattened},
                {"uniforms", nlohmann::json::array()}
            };
            for (const auto& uniform : block.uniforms) {
                blockJson["uniforms"].push_back({
                    {"name", uniform.name},
                    {"type", static_cast<uint32_t>(uniform.type)},
                    {"arrayCount", uniform.arrayCount},
                    {"offset", uniform.offset}
                });
            }
            stageJson["uniformBlocks"].push_back(blockJson);
        }

        stageJson["storageBuffers"] = nlohmann::json::array();
        for (const auto& buffer : stage.storagebuffers) {
            stageJson["storageBuffers"].push_back({
                {"name", buffer.name},
                {"instanceName", buffer.instName},
                {"set", buffer.set},
                {"binding", buffer.binding},
                {"slot", buffer.slot},
                {"sizeBytes", buffer.sizeBytes},
                {"readonly", buffer.readonly},
                {"type", static_cast<uint32_t>(buffer.type)}
            });
        }

        for (const auto& image : stage.storageImages) {
            stageJson["storageImages"].push_back({
                {"name", image.name}, {"set", image.set}, {"binding", image.binding}, {"slot", image.slot},
                {"format", image.format == ColorFormat::RGBA ? "rgba8" : image.format == ColorFormat::RGBA16F ? "rgba16f" : "r32f"},
                {"type", image.type == TextureType::TEXTURE_3D ? "image3D" : "image2D"},
                {"writeonly", image.writeonly}
            });
        }

        stageJson["textures"] = nlohmann::json::array();
        for (const auto& texture : stage.textures) {
            stageJson["textures"].push_back({
                {"name", texture.name},
                {"set", texture.set},
                {"binding", texture.binding},
                {"slot", texture.slot},
                {"type", static_cast<uint32_t>(texture.type)},
                {"samplerType", static_cast<uint32_t>(texture.samplerType)}
            });
        }

        stageJson["samplers"] = nlohmann::json::array();
        for (const auto& sampler : stage.samplers) {
            stageJson["samplers"].push_back({
                {"name", sampler.name},
                {"set", sampler.set},
                {"binding", sampler.binding},
                {"slot", sampler.slot},
                {"type", static_cast<uint32_t>(sampler.type)}
            });
        }

        stageJson["textureSamplerPairs"] = nlohmann::json::array();
        for (const auto& pair : stage.textureSamplerPairs) {
            stageJson["textureSamplerPairs"].push_back({
                {"name", pair.name},
                {"textureName", pair.textureName},
                {"samplerName", pair.samplerName},
                {"slot", pair.slot}
            });
        }

        root["stages"].push_back(stageJson);
    }

    root["flags"] = shaderData.flags;
    root["textureParameters"] = nlohmann::json::array();
    for (const auto& texture : shaderData.textureParameters) {
        root["textureParameters"].push_back({
            {"stage", shaderStageName(texture.stage)},
            {"name", texture.name},
            {"type", static_cast<uint32_t>(texture.type)},
            {"default", static_cast<uint32_t>(texture.defaultTexture)},
            {"filter", static_cast<uint32_t>(texture.filter)},
            {"wrap", static_cast<uint32_t>(texture.wrap)}
        });
    }
    root["parameters"] = nlohmann::json::array();
    for (const auto& parameter : shaderData.parameters) {
        root["parameters"].push_back({
            {"stage", shaderStageName(parameter.stage)},
            {"member", parameter.member},
            {"scope", ShaderParameters::getScopeName(parameter.scope)},
            {"collection", parameter.collection},
            {"name", parameter.name},
            {"type", static_cast<uint32_t>(parameter.type)},
            {"default", {parameter.defaultValue.x, parameter.defaultValue.y, parameter.defaultValue.z, parameter.defaultValue.w}}
        });
    }

    return root;
}

// Little-endian read helpers (portable across architectures)
bool ShaderDataSerializerHelper::readU32(FileData& in, uint32_t& v) {
    uint8_t buf[4];
    if (in.read(buf, 4) != 4) return false;
    v = static_cast<uint32_t>(buf[0])
      | (static_cast<uint32_t>(buf[1]) << 8)
      | (static_cast<uint32_t>(buf[2]) << 16)
      | (static_cast<uint32_t>(buf[3]) << 24);
    return true;
}

bool ShaderDataSerializerHelper::readU64(FileData& in, uint64_t& v) {
    uint8_t buf[8];
    if (in.read(buf, 8) != 8) return false;
    v = static_cast<uint64_t>(buf[0])
      | (static_cast<uint64_t>(buf[1]) << 8)
      | (static_cast<uint64_t>(buf[2]) << 16)
      | (static_cast<uint64_t>(buf[3]) << 24)
      | (static_cast<uint64_t>(buf[4]) << 32)
      | (static_cast<uint64_t>(buf[5]) << 40)
      | (static_cast<uint64_t>(buf[6]) << 48)
      | (static_cast<uint64_t>(buf[7]) << 56);
    return true;
}

bool ShaderDataSerializerHelper::readI32(FileData& in, int32_t& v) {
    uint32_t u = 0;
    if (!readU32(in, u)) return false;
    v = static_cast<int32_t>(u);
    return true;
}

bool ShaderDataSerializerHelper::readFloat(FileData& in, float& v) {
    uint32_t bits = 0;
    if (!readU32(in, bits)) return false;
    memcpy(&v, &bits, sizeof(v));
    return true;
}

bool ShaderDataSerializerHelper::readU8(FileData& in, uint8_t& v) {
    return in.read(&v, sizeof(v)) == sizeof(v);
}

bool ShaderDataSerializerHelper::readBool(FileData& in, bool& v) {
    uint8_t b = 0;
    if (!readU8(in, b)) {
        return false;
    }
    v = (b != 0);
    return true;
}

bool ShaderDataSerializerHelper::readString(FileData& in, std::string& s) {
    uint32_t len = 0;
    if (!readU32(in, len)) {
        return false;
    }

    if (len > kMaxString) {
        return false;
    }

    s.clear();
    if (len == 0) {
        return true;
    }

    s.resize(len);
    return in.read((unsigned char*)&s[0], len) == len;
}

bool ShaderDataSerializer::validate(const ShaderData& shaderData, std::string* err) {
    if (shaderData.stages.size() > kMaxStages)
        return ShaderDataSerializerHelper::setErr(err, "Too many shader stages");
    if (shaderData.parameters.size() > kMaxParameters)
        return ShaderDataSerializerHelper::setErr(err, "Too many shader parameters (limit " + std::to_string(kMaxParameters) + ")");
    for (const ShaderStage& stage : shaderData.stages) {
        const size_t sampled = stage.textures.size();
        if (stage.type == ShaderStageType::COMPUTE) {
            if (shaderData.stages.size() != 1)
                return ShaderDataSerializerHelper::setErr(err, "Compute shaders require a single stage");
            if (sampled || !stage.samplers.empty() || !stage.textureSamplerPairs.empty()) {
                if (sampled > 16 || stage.samplers.size() != sampled || stage.textureSamplerPairs.size() != sampled)
                    return ShaderDataSerializerHelper::setErr(err, "Compute supports up to 16 sampled textures with one sampler each");
                const bool vulkan = shaderData.lang == ShaderLang::SPIRV;
                for (size_t i = 0; i < sampled; ++i) {
                    const auto& tex = stage.textures[i];
                    const auto& smp = stage.samplers[i];
                    const auto& pair = stage.textureSamplerPairs[i];
                    if (tex.set != (vulkan ? 1 : 0) || smp.set != tex.set ||
                        tex.binding != (vulkan ? 16 : 0) + int(i) || smp.binding != (vulkan ? 48 : 0) + int(i) ||
                        tex.slot != i || smp.slot != i || pair.slot != i || tex.name.empty() || smp.name.empty() ||
                        pair.name.empty() || (tex.type != TextureType::TEXTURE_2D && tex.type != TextureType::TEXTURE_3D))
                        return ShaderDataSerializerHelper::setErr(err, "Invalid compute texture binding");
                    if (tex.samplerType == TextureSamplerType::UINT || tex.samplerType == TextureSamplerType::SINT)
                        return ShaderDataSerializerHelper::setErr(err, "Integer compute textures are unsupported: " + tex.name);
                    for (size_t j = 0; j < i; ++j) {
                        const auto& other = stage.textureSamplerPairs[j];
                        if (tex.name == stage.textures[j].name)
                            return ShaderDataSerializerHelper::setErr(err, "Duplicate compute texture name: " + tex.name);
                        if (smp.name == stage.samplers[j].name)
                            return ShaderDataSerializerHelper::setErr(err, "Duplicate compute sampler name: " + smp.name);
                        if (pair.name == other.name)
                            return ShaderDataSerializerHelper::setErr(err, "Duplicate compute texture-sampler pair: " + pair.name);
                        if (pair.textureName == other.textureName || pair.samplerName == other.samplerName)
                            return ShaderDataSerializerHelper::setErr(err, "Each compute texture needs a distinct sampler");
                    }
                    const auto texture = std::find_if(stage.textures.begin(), stage.textures.end(),
                        [&](const ShaderTexture& t){ return t.name == pair.textureName; });
                    const auto sampler = std::find_if(stage.samplers.begin(), stage.samplers.end(),
                        [&](const ShaderSampler& s){ return s.name == pair.samplerName; });
                    if (texture == stage.textures.end() || sampler == stage.samplers.end() ||
                        !((texture->type == TextureType::TEXTURE_2D && texture->samplerType == TextureSamplerType::DEPTH &&
                           sampler->type == SamplerType::COMPARISON) ||
                          (texture->samplerType == TextureSamplerType::FLOAT &&
                           (sampler->type == SamplerType::FILTERING || sampler->type == SamplerType::NONFILTERING)) ||
                          (texture->samplerType == TextureSamplerType::UNFILTERABLE_FLOAT && sampler->type == SamplerType::NONFILTERING)))
                        return ShaderDataSerializerHelper::setErr(err, "Invalid compute texture and sampler types for " + pair.textureName);
                }
                for (const auto& buffer : stage.storagebuffers) {
                    if ((vulkan && ((buffer.binding >= 16 && buffer.binding < 16 + int(sampled)) ||
                                    (buffer.binding >= 48 && buffer.binding < 48 + int(sampled)))) ||
                        (shaderData.lang == ShaderLang::HLSL && buffer.readonly && buffer.binding < int(sampled)))
                        return ShaderDataSerializerHelper::setErr(err, "Storage buffer and sampled texture binding collision");
                }
            }
            // Sokol's Metal validator multiplies all three dimensions as signed ints.
            uint32_t threads = 1;
            for (uint32_t count : stage.localSize) {
                if (!count || count > std::numeric_limits<int>::max() / threads)
                    return ShaderDataSerializerHelper::setErr(err, "Invalid compute workgroup size");
                threads *= count;
            }
            if (shaderData.lang == ShaderLang::MSL && threads % 32 != 0)
                return ShaderDataSerializerHelper::setErr(err, "Metal requires a multiple of 32 threads per workgroup");
        }
        if (!stage.storageImages.empty()) {
            if (stage.type != ShaderStageType::COMPUTE || stage.storageImages.size() > kMaxStorageImages)
                return ShaderDataSerializerHelper::setErr(err, "Invalid storage image count or stage");
            if (shaderData.lang == ShaderLang::HLSL) {
                const auto writableBuffers = std::count_if(stage.storagebuffers.begin(), stage.storagebuffers.end(),
                    [](const ShaderStorageBuffer& buffer) { return !buffer.readonly; });
                if (writableBuffers + stage.storageImages.size() > kMaxD3D11Uavs)
                    return ShaderDataSerializerHelper::setErr(err, "D3D11 allows at most 8 UAVs across writable storage buffers and storage images combined");
            }
            for (size_t i = 0; i < stage.storageImages.size(); i++) {
                const auto& image = stage.storageImages[i];
                if (image.name.empty() || image.slot >= kMaxStorageImages ||
                    (image.type != TextureType::TEXTURE_2D && image.type != TextureType::TEXTURE_3D) ||
                    (image.format != ColorFormat::RGBA && image.format != ColorFormat::RGBA16F && image.format != ColorFormat::R32F))
                    return ShaderDataSerializerHelper::setErr(err, "Invalid storage image");
                const bool vulkan = shaderData.lang == ShaderLang::SPIRV;
                const uint32_t limit = vulkan ? 128 : shaderData.lang == ShaderLang::HLSL ? kMaxD3D11Uavs :
                    kMaxStorageImages + (shaderData.lang == ShaderLang::MSL ? uint32_t(sampled) : 0);
                if ((shaderData.lang == ShaderLang::MSL && image.binding < sampled) ||
                    (vulkan && ((image.binding >= 16 && image.binding < 16 + sampled) ||
                                (image.binding >= 48 && image.binding < 48 + sampled))))
                    return ShaderDataSerializerHelper::setErr(err, "Compute texture binding collision");
                if (image.binding >= limit || image.set != (vulkan ? 1u : 0u))
                    return ShaderDataSerializerHelper::setErr(err, "Invalid storage image binding");
                for (size_t j = 0; j < i; ++j) {
                    const auto& other = stage.storageImages[j];
                    if (image.slot == other.slot || image.name == other.name || image.binding == other.binding)
                        return ShaderDataSerializerHelper::setErr(err, "Duplicate storage image");
                }
                for (const auto& buffer : stage.storagebuffers) {
                    if ((vulkan || (shaderData.lang == ShaderLang::HLSL && !buffer.readonly)) &&
                        image.binding == uint32_t(buffer.binding))
                        return ShaderDataSerializerHelper::setErr(err, "Storage buffer and image binding collision");
                }
            }
        }
        if (stage.attributes.size() > kMaxAttributes || stage.uniformblocks.size() > kMaxUniformBlocks ||
            stage.storagebuffers.size() > kMaxStorageBuffers || stage.textures.size() > kMaxTextures ||
            stage.samplers.size() > kMaxSamplers || stage.textureSamplerPairs.size() > kMaxTextureSamplerPairs)
            return ShaderDataSerializerHelper::setErr(err, "Too many inputs in a shader stage");
        for (const ShaderUniformBlock& block : stage.uniformblocks) {
            if (block.uniforms.size() > kMaxUniforms)
                return ShaderDataSerializerHelper::setErr(err, "Too many members in " + block.name + " (limit " + std::to_string(kMaxUniforms) + ")");
            if (shaderData.lang == ShaderLang::GLSL && !block.flattened) {
                for (const auto& uniform : block.uniforms) {
                    if (uniform.type == ShaderUniformType::MAT3)
                        return ShaderDataSerializerHelper::setErr(err, "OpenGL and GLES require mat3 '" + uniform.name +
                            "' in a float-only uniform block. Move it out of the mixed block '" + block.name + "'");
                }
            }
        }
    }
    return true;
}

bool ShaderDataSerializer::writeToFile(const std::string& filepath, uint64_t shaderKey, const ShaderData& shaderData, std::string* err) {
    std::vector<unsigned char> bytes;
    if (!writeToBytes(bytes, shaderKey, shaderData, err)) {
        return false;
    }

    File out;
    errno = 0;
    if (out.open(filepath.c_str(), true) != FileErrors::FILEDATA_OK) {
        std::string detail = errno != 0 ? std::string(" (") + std::strerror(errno) + ")" : "";
        return ShaderDataSerializerHelper::setErr(err, "Cannot open file for writing: " + filepath + detail);
    }

    if (bytes.size() > std::numeric_limits<unsigned int>::max()) {
        return ShaderDataSerializerHelper::setErr(err, "Shader data is too large to write: " + filepath);
    }

    if (!bytes.empty() && out.write(bytes.data(), static_cast<unsigned int>(bytes.size())) != bytes.size()) {
        return ShaderDataSerializerHelper::setErr(err, "Failed to write shader file: " + filepath);
    }

    out.flush();

    return true;
}

bool ShaderDataSerializer::writeToBytes(std::vector<unsigned char>& outBytes, uint64_t shaderKey, const ShaderData& shaderData, std::string* err) {
    outBytes.clear();
    if (!validate(shaderData, err)) return false;
    ShaderDataSerializerHelper::ByteWriter writer{outBytes};
    ShaderDataSerializerHelper::writeShaderData(writer, shaderKey, shaderData);
    return true;
}

bool ShaderDataSerializer::writeJsonToFile(const std::string& filepath, uint64_t shaderKey, const ShaderData& shaderData, std::string* err) {
    if (!validate(shaderData, err)) return false;
    const std::string json = ShaderDataSerializerHelper::shaderDataToJson(shaderKey, shaderData).dump(4) + "\n";

    File out;
    errno = 0;
    if (out.open(filepath.c_str(), true) != FileErrors::FILEDATA_OK) {
        std::string detail = errno != 0 ? std::string(" (") + std::strerror(errno) + ")" : "";
        return ShaderDataSerializerHelper::setErr(err, "Cannot open file for writing: " + filepath + detail);
    }

    if (json.size() > std::numeric_limits<unsigned int>::max()) {
        return ShaderDataSerializerHelper::setErr(err, "JSON shader data is too large to write: " + filepath);
    }

    if (!json.empty() && out.write((unsigned char*)json.data(), static_cast<unsigned int>(json.size())) != json.size()) {
        return ShaderDataSerializerHelper::setErr(err, "Failed to write JSON file: " + filepath);
    }

    out.flush();

    return true;
}

bool ShaderDataSerializerHelper::readShaderData(FileData& in, const std::string& filepath, uint64_t expectedShaderKey, ShaderData& outShaderData, std::string* err) {
    uint32_t magic = 0;
    uint32_t version = 0;
    if (!readU32(in, magic) || !readU32(in, version)) {
        return setErr(err, "Failed to read header: " + filepath);
    }

    if (magic != SDAT_MAGIC) {
        return setErr(err, "Invalid SDAT magic: " + filepath);
    }

    if (version < 1 || version > SDAT_VERSION) {
        return setErr(err, "Unsupported SDAT version: " + filepath);
    }

    uint64_t fileShaderKey = 0;
    if (!readU64(in, fileShaderKey)) {
        return setErr(err, "Failed to read shader key: " + filepath);
    }

    if (fileShaderKey != expectedShaderKey) {
        return setErr(err, "Shader key mismatch: " + filepath);
    }

    uint32_t lang = 0;
    uint32_t shaderVersion = 0;
    bool es = false;

    if (!readU32(in, lang) || !readU32(in, shaderVersion) || !readBool(in, es)) {
        return setErr(err, "Failed to read ShaderData header: " + filepath);
    }

    ShaderData tmp;
    tmp.lang = static_cast<ShaderLang>(lang);
    tmp.version = shaderVersion;
    tmp.es = es;

    uint32_t stageCount = 0;
    if (!readU32(in, stageCount)) {
        return setErr(err, "Failed to read stage count: " + filepath);
    }

    if (stageCount > kMaxStages) {
        return setErr(err, "Too many stages in file: " + filepath);
    }

    tmp.stages.clear();
    tmp.stages.reserve(stageCount);

    for (uint32_t i = 0; i < stageCount; i++) {
        ShaderStage stage;

        uint32_t stageType = 0;
        if (!readU32(in, stageType)) {
            return setErr(err, "Failed to read stage type: " + filepath);
        }
        if (stageType > static_cast<uint32_t>(ShaderStageType::COMPUTE))
            return setErr(err, "Unknown shader stage: " + filepath);
        stage.type = static_cast<ShaderStageType>(stageType);
        if (stage.type == ShaderStageType::COMPUTE) {
            if (version < 4 || stageCount != 1) return setErr(err, "Invalid compute stage: " + filepath);
            for (uint32_t& count : stage.localSize)
                if (!readU32(in, count) || !count) return setErr(err, "Invalid workgroup size: " + filepath);
        }

        if (!readString(in, stage.name) || !readString(in, stage.source)) {
            return setErr(err, "Failed to read stage strings: " + filepath);
        }

        // Bytecode is present for SPIRV and for HLSL compiled at export
        uint32_t bytecodeSize = 0;
        if (!readU32(in, bytecodeSize)) {
            return setErr(err, "Failed to read bytecode size: " + filepath);
        }
        if (bytecodeSize > kMaxString) {
            return setErr(err, "Bytecode too large: " + filepath);
        }
        if (bytecodeSize > 0) {
            stage.bytecode.data = new unsigned char[bytecodeSize];
            stage.bytecode.size = bytecodeSize;
            if (in.read(stage.bytecode.data, bytecodeSize) != bytecodeSize) {
                delete[] stage.bytecode.data;
                stage.bytecode.data = nullptr;
                stage.bytecode.size = 0;
                return setErr(err, "Failed to read bytecode: " + filepath);
            }
        } else {
            stage.bytecode.data = nullptr;
            stage.bytecode.size = 0;
        }

        uint32_t attrCount = 0;
        if (!readU32(in, attrCount)) {
            return setErr(err, "Failed to read attribute count: " + filepath);
        }
        if (attrCount > kMaxAttributes) {
            return setErr(err, "Too many attributes in stage: " + filepath);
        }
        stage.attributes.reserve(attrCount);
        for (uint32_t a = 0; a < attrCount; a++) {
            ShaderAttr attr;
            uint32_t semanticIndex = 0;
            int32_t location = 0;
            uint32_t attrType = 0;

            if (!readString(in, attr.name) || !readString(in, attr.semanticName) || !readU32(in, semanticIndex) || !readI32(in, location) || !readU32(in, attrType)) {
                return setErr(err, "Failed to read attribute: " + filepath);
            }

            attr.semanticIndex = semanticIndex;
            attr.location = location;
            attr.type = static_cast<ShaderVertexType>(attrType);

            stage.attributes.push_back(attr);
        }

        uint32_t ubCount = 0;
        if (!readU32(in, ubCount)) {
            return setErr(err, "Failed to read uniform block count: " + filepath);
        }
        if (ubCount > kMaxUniformBlocks) {
            return setErr(err, "Too many uniform blocks in stage: " + filepath);
        }
        stage.uniformblocks.reserve(ubCount);
        for (uint32_t ub = 0; ub < ubCount; ub++) {
            ShaderUniformBlock block;
            int32_t set = 0;
            int32_t binding = 0;
            uint32_t slot = 0;
            uint32_t sizeBytes = 0;
            bool flattened = false;

            if (!readString(in, block.name) || !readString(in, block.instName) || !readI32(in, set) || !readI32(in, binding) || !readU32(in, slot) || !readU32(in, sizeBytes) || !readBool(in, flattened)) {
                return setErr(err, "Failed to read uniform block: " + filepath);
            }

            block.set = set;
            block.binding = binding;
            block.slot = slot;
            block.sizeBytes = sizeBytes;
            block.flattened = flattened;

            uint32_t uniformCount = 0;
            if (!readU32(in, uniformCount)) {
                return setErr(err, "Failed to read uniform count: " + filepath);
            }
            if (uniformCount > kMaxUniforms) {
                return setErr(err, "Too many uniforms in block: " + filepath);
            }

            block.uniforms.reserve(uniformCount);
            for (uint32_t u = 0; u < uniformCount; u++) {
                ShaderUniform uniform;
                uint32_t uniformType = 0;
                uint32_t arrayCount = 0;
                uint32_t offset = 0;
                if (!readString(in, uniform.name) || !readU32(in, uniformType) || !readU32(in, arrayCount) || !readU32(in, offset)) {
                    return setErr(err, "Failed to read uniform: " + filepath);
                }

                uniform.type = static_cast<ShaderUniformType>(uniformType);
                uniform.arrayCount = arrayCount;
                uniform.offset = offset;

                block.uniforms.push_back(uniform);
            }

            stage.uniformblocks.push_back(block);
        }

        uint32_t sbCount = 0;
        if (!readU32(in, sbCount)) {
            return setErr(err, "Failed to read storage buffer count: " + filepath);
        }
        if (sbCount > kMaxStorageBuffers) {
            return setErr(err, "Too many storage buffers in stage: " + filepath);
        }
        stage.storagebuffers.reserve(sbCount);
        for (uint32_t sb = 0; sb < sbCount; sb++) {
            ShaderStorageBuffer storage;
            int32_t set = 0;
            int32_t binding = 0;
            uint32_t slot = 0;
            uint32_t sizeBytes = 0;
            bool readonly = false;
            uint32_t sbType = 0;

            if (!readString(in, storage.name) || !readString(in, storage.instName) || !readI32(in, set) || !readI32(in, binding) || !readU32(in, slot) || !readU32(in, sizeBytes) || !readBool(in, readonly) || !readU32(in, sbType)) {
                return setErr(err, "Failed to read storage buffer: " + filepath);
            }

            storage.set = set;
            storage.binding = binding;
            storage.slot = slot;
            storage.sizeBytes = sizeBytes;
            storage.readonly = readonly;
            storage.type = static_cast<ShaderStorageBufferType>(sbType);

            stage.storagebuffers.push_back(storage);
        }

        if (version >= 5) {
            uint32_t count = 0;
            if (stage.type != ShaderStageType::COMPUTE || !readU32(in, count) || !count || count > kMaxStorageImages)
                return setErr(err, "Invalid storage image count: " + filepath);
            for (uint32_t j = 0; j < count; ++j) {
                ShaderStorageImage image;
                uint32_t format;
                if (!readString(in, image.name) || !readU32(in, image.set) || !readU32(in, image.binding) ||
                    !readU32(in, image.slot) || !readU32(in, format) || !readBool(in, image.writeonly))
                    return setErr(err, "Failed to read storage image: " + filepath);
                image.format = static_cast<ColorFormat>(format);
                if (version >= 6) {
                    uint32_t type;
                    if (!readU32(in, type)) return setErr(err, "Failed to read storage image type: " + filepath);
                    image.type = static_cast<TextureType>(type);
                }
                stage.storageImages.push_back(image);
            }
        }

        uint32_t texCount = 0;
        if (!readU32(in, texCount)) {
            return setErr(err, "Failed to read texture count: " + filepath);
        }
        if (texCount > kMaxTextures) {
            return setErr(err, "Too many textures in stage: " + filepath);
        }
        stage.textures.reserve(texCount);
        for (uint32_t t = 0; t < texCount; t++) {
            ShaderTexture tex;
            int32_t set = 0;
            int32_t binding = 0;
            uint32_t slot = 0;
            uint32_t type = 0;
            uint32_t samplerType = 0;

            if (!readString(in, tex.name) || !readI32(in, set) || !readI32(in, binding) || !readU32(in, slot) || !readU32(in, type) || !readU32(in, samplerType)) {
                return setErr(err, "Failed to read texture: " + filepath);
            }

            tex.set = set;
            tex.binding = binding;
            tex.slot = slot;
            tex.type = static_cast<TextureType>(type);
            tex.samplerType = static_cast<TextureSamplerType>(samplerType);

            stage.textures.push_back(tex);
        }

        uint32_t samplerCount = 0;
        if (!readU32(in, samplerCount)) {
            return setErr(err, "Failed to read sampler count: " + filepath);
        }
        if (samplerCount > kMaxSamplers) {
            return setErr(err, "Too many samplers in stage: " + filepath);
        }
        stage.samplers.reserve(samplerCount);
        for (uint32_t s = 0; s < samplerCount; s++) {
            ShaderSampler sampler;
            int32_t set = 0;
            int32_t binding = 0;
            uint32_t slot = 0;
            uint32_t type = 0;

            if (!readString(in, sampler.name) || !readI32(in, set) || !readI32(in, binding) || !readU32(in, slot) || !readU32(in, type)) {
                return setErr(err, "Failed to read sampler: " + filepath);
            }

            sampler.set = set;
            sampler.binding = binding;
            sampler.slot = slot;
            sampler.type = static_cast<SamplerType>(type);

            stage.samplers.push_back(sampler);
        }

        uint32_t pairCount = 0;
        if (!readU32(in, pairCount)) {
            return setErr(err, "Failed to read texture sampler pair count: " + filepath);
        }
        if (pairCount > kMaxTextureSamplerPairs) {
            return setErr(err, "Too many texture sampler pairs in stage: " + filepath);
        }
        stage.textureSamplerPairs.reserve(pairCount);
        for (uint32_t p = 0; p < pairCount; p++) {
            ShaderTextureSamplerPair pair;
            uint32_t slot = 0;

            if (!readString(in, pair.name) || !readString(in, pair.textureName) || !readString(in, pair.samplerName) || !readU32(in, slot)) {
                return setErr(err, "Failed to read texture sampler pair: " + filepath);
            }

            pair.slot = slot;
            stage.textureSamplerPairs.push_back(pair);
        }

        tmp.stages.push_back(stage);
    }

    if (version >= 2) {
        uint32_t parameterCount = 0;
        if (!readU32(in, parameterCount)) {
            return setErr(err, "Failed to read parameter count: " + filepath);
        }
        if (parameterCount > kMaxParameters) {
            return setErr(err, "Too many parameters in file: " + filepath);
        }
        tmp.parameters.reserve(parameterCount);
        for (uint32_t p = 0; p < parameterCount; p++) {
            ShaderParameterInfo parameter;
            uint32_t stage = 0;
            uint32_t scope = 0;
            uint32_t type = 0;
            Vector4& value = parameter.defaultValue;
            if (!readU32(in, stage) || !readString(in, parameter.member) || !readU32(in, scope) ||
                !readString(in, parameter.collection) || !readString(in, parameter.name) || !readU32(in, type) ||
                !readFloat(in, value.x) || !readFloat(in, value.y) || !readFloat(in, value.z) || !readFloat(in, value.w)) {
                return setErr(err, "Failed to read parameter: " + filepath);
            }
            parameter.stage = static_cast<ShaderStageType>(stage);
            parameter.scope = static_cast<ShaderParameterScope>(scope);
            parameter.type = static_cast<ShaderUniformType>(type);
            tmp.parameters.push_back(parameter);
        }
    }
    if (version >= 3) {
        uint32_t textureCount = 0;
        if (!readU32(in, tmp.flags) || !readU32(in, textureCount)) {
            return setErr(err, "Failed to read flags: " + filepath);
        }
        if (textureCount > kMaxParameters) {
            return setErr(err, "Too many texture parameters in file: " + filepath);
        }
        tmp.textureParameters.reserve(textureCount);
        for (uint32_t t = 0; t < textureCount; t++) {
            ShaderTextureInfo texture;
            uint32_t stage = 0;
            uint32_t type = 0;
            uint32_t defaultTexture = 0;
            uint32_t filter = 0;
            uint32_t wrap = 0;
            if (!readU32(in, stage) || !readString(in, texture.name) || !readU32(in, type) || !readU32(in, defaultTexture) ||
                !readU32(in, filter) || !readU32(in, wrap)) {
                return setErr(err, "Failed to read texture parameter: " + filepath);
            }
            texture.stage = static_cast<ShaderStageType>(stage);
            texture.type = static_cast<TextureType>(type);
            texture.defaultTexture = static_cast<ShaderTextureDefault>(defaultTexture);
            texture.filter = static_cast<TextureFilter>(filter);
            texture.wrap = static_cast<TextureWrap>(wrap);
            tmp.textureParameters.push_back(texture);
        }
    }

    if (!ShaderDataSerializer::validate(tmp, err)) return false;
    outShaderData = tmp;
    return true;
}

bool ShaderDataSerializer::readFromFile(const std::string& filepath, uint64_t expectedShaderKey, ShaderData& outShaderData, std::string* err) {
    File in;
    if (in.open(filepath.c_str()) != FileErrors::FILEDATA_OK) {
        return ShaderDataSerializerHelper::setErr(err, "Cannot open file for reading: " + filepath);
    }

    return ShaderDataSerializerHelper::readShaderData(in, filepath, expectedShaderKey, outShaderData, err);
}

bool ShaderDataSerializer::readFromBytes(const std::vector<unsigned char>& bytes, uint64_t expectedShaderKey, ShaderData& outShaderData, std::string* err) {
    if (bytes.empty()) {
        return ShaderDataSerializerHelper::setErr(err, "Cannot read empty SDAT data");
    }

    Data in;
    if (in.open(const_cast<unsigned char*>(bytes.data()), static_cast<unsigned int>(bytes.size()), false, false) != FileErrors::FILEDATA_OK) {
        return ShaderDataSerializerHelper::setErr(err, "Cannot open SDAT memory buffer");
    }

    return ShaderDataSerializerHelper::readShaderData(in, "<memory>", expectedShaderKey, outShaderData, err);
}

} // namespace doriax
