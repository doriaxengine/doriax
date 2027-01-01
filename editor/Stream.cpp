// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#include "Stream.h"
#include "AppSettings.h"
#include "EditorHost.h"
#include "Out.h"
#include "Workspace.h"

#include "Base64.h"
#include "Catalog.h"
#include "Factory.h"
#include "pool/SoundPool.h"
#include "pool/ShaderPool.h"
#include "subsystem/MeshSystem.h"
#include "util/Angle.h"
#include "util/CameraTextureLink.h"
#include "util/ProjectUtils.h"
#include "util/SHA1.h"
#include "util/StringUtils.h"
#include "util/Util.h"
#include "render/SceneRender2D.h"
#include "render/SceneRender3D.h"
#include "window/TerrainEditWindow.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <set>
#include <stdexcept>

using namespace doriax;

// Whole pixels: a hand-written 100.5 rounds, the scene still loads
static double decodePixels(const YAML::Node& node, double low, double high) {
    const double value = node.as<double>();
    if (!std::isfinite(value)) {
        throw YAML::BadConversion(node.Mark());
    }
    return std::clamp(std::round(value), low, high);
}

static unsigned int decodePixelSize(const YAML::Node& node) {
    try {
        return node.as<unsigned int>();
    } catch (const YAML::Exception&) {
        return (unsigned int)decodePixels(node, 0.0, (double)std::numeric_limits<unsigned int>::max());
    }
}

static int decodePixelOffset(const YAML::Node& node) {
    try {
        return node.as<int>();
    } catch (const YAML::Exception&) {
        return (int)decodePixels(node, (double)std::numeric_limits<int>::min(), (double)std::numeric_limits<int>::max());
    }
}

// The customShaderId in a key is a session-local registry index, so a shader file is
// named by its project-relative path instead, the way scenes name theirs.
// Both directions normalize, keeping a since-retired property bit out of the file.
YAML::Node editor::Stream::encodeShaderKeys(const std::set<ShaderKey>& shaderKeys) {
    YAML::Node node(YAML::NodeType::Sequence);
    for (ShaderKey rawKey : shaderKeys) {
        const ShaderKey key = ShaderPool::normalizeKey(rawKey);
        const uint16_t customId = ShaderPool::getCustomIdFromKey(key);
        std::string shader;
        if (customId != 0) {
            // Without a name there is nothing stable to write, and dropping only
            // the id would turn the override into one for the built-in shader
            shader = ShaderPool::getCustomShaderName(customId);
            if (shader.empty()) continue;
        }

        const uint64_t properties = ShaderPool::getPropertiesFromKey(key);
        YAML::Node entry(YAML::NodeType::Map);
        entry["type"] = ShaderPool::getShaderTypeName(ShaderPool::getShaderTypeFromKey(key), true);
        if (properties) entry["properties"] = properties;
        if (!shader.empty()) entry["shader"] = shader;
        node.push_back(entry);
    }
    return node;
}

// Hashes the emitted nodes, not the file text, so a save and the next load agree
std::string editor::Stream::hashSceneContent(const YAML::Node& node) {
    YAML::Emitter out;
    out << YAML::BeginMap;
    for (const auto& entry : node) {
        const std::string key = entry.first.as<std::string>();
        if (key != "shaderKeys" && key != "shaderKeysHash") {
            out << YAML::Key << key << YAML::Value << entry.second;
        }
    }
    out << YAML::EndMap;
    return SHA1::hash(out.c_str());
}

namespace {
    std::vector<ShaderKey> decodeShaderKeys(const YAML::Node& node) {
        std::vector<ShaderKey> shaderKeys;
        if (!node || !node.IsSequence()) {
            return shaderKeys;
        }

        for (const auto& keyNode : node) {
            if (!keyNode.IsMap()) {
                // Backward compatibility: scenes saved before v0.8 stored the packed key.
                // Remove this branch with support for them.
                shaderKeys.push_back(ShaderPool::normalizeKey(ShaderPool::getStorageKey(keyNode.as<uint64_t>())));
                continue;
            }
            ShaderType shaderType;
            if (!keyNode["type"] || !ShaderPool::parseShaderTypeToken(keyNode["type"].as<std::string>(), shaderType)) {
                continue;
            }

            // a v0.8 fork, which nothing builds any more
            if (keyNode["customShader"]) {
                continue;
            }
            // Keyed by name, so this returns the id the scenes resolve for it too
            uint16_t customId = 0;
            if (keyNode["shader"]) {
                customId = ShaderPool::registerCustomShader(keyNode["shader"].as<std::string>());
            }
            const uint64_t properties = keyNode["properties"] ? keyNode["properties"].as<uint64_t>() : 0;
            shaderKeys.push_back(ShaderPool::normalizeKey(ShaderPool::getShaderKey(shaderType, properties, customId)));
        }
        return shaderKeys;
    }

    // v0.8.5 shader keys nothing reads, named until a later version
    void warnRetiredShaderKeys(const YAML::Node& node, const char* component, const std::string& entity) {
        auto path = [&node](const char* key) {
            const YAML::Node value = node[key];
            return (value && value.IsScalar()) ? value.Scalar() : std::string();
        };
        for (const char* key : {"customShader", "customDepthShader", "customUnderwaterShader"}) {
            const std::string fork = path(key);
            if (!fork.empty()) {
                editor::Out::warning("Entity '%s': %s shader fork '%s' is from v0.8.5 and no longer read; port it to a shader file",
                    entity.c_str(), component, fork.c_str());
            }
        }
        const std::string offset = path("vertexOffsetShader");
        const std::string coverage = path("coverageShader");
        if (!offset.empty() && !coverage.empty()) {
            // a material has one shader, so both hooks go in one file
            editor::Out::warning("Entity '%s': mesh effects '%s' and '%s' are from v0.8.5 and no longer read; give its materials a shader file with both hooks",
                entity.c_str(), offset.c_str(), coverage.c_str());
        } else if (!offset.empty() || !coverage.empty()) {
            const std::string effect = offset.empty() ? coverage : offset;
            // the engine's own effects moved to shaders/ by name
            static const std::set<std::string> engineEffects = {"offsets/wind.glsl", "offsets/interaction.glsl",
                "coverage/dissolve.glsl", "coverage/height_clip.glsl", "coverage/see_through.glsl"};
            const std::string shader = engineEffects.count(effect)
                ? "the shader 'shaders/" + effect.substr(effect.find('/') + 1) + "'" : "a shader file with its hook";
            editor::Out::warning("Entity '%s': mesh effect '%s' is from v0.8.5 and no longer read; give its materials %s",
                entity.c_str(), effect.c_str(), shader.c_str());
        }
    }

    YAML::Node encodeExportBackendSet(const std::set<ShaderBackend>& backends) {
        YAML::Node node(YAML::NodeType::Sequence);
        for (ShaderBackend backend : backends) {
            node.push_back(ShaderPool::getShaderBackendCliToken(backend));
        }
        return node;
    }

    std::set<ShaderBackend> decodeExportBackendSet(const YAML::Node& node) {
        std::set<ShaderBackend> backends;
        if (!node || !node.IsSequence()) {
            return backends;
        }

        for (const auto& backendNode : node) {
            ShaderBackend backend;
            if (ShaderPool::parseShaderBackend(backendNode.as<std::string>(), backend)) {
                backends.insert(backend);
            }
        }
        return backends;
    }

    std::string androidOrientationToString(editor::AndroidOrientation orientation) {
        switch (orientation) {
            case editor::AndroidOrientation::Portrait: return "portrait";
            case editor::AndroidOrientation::Landscape: return "landscape";
            case editor::AndroidOrientation::SensorPortrait: return "sensorPortrait";
            case editor::AndroidOrientation::SensorLandscape: return "sensorLandscape";
            case editor::AndroidOrientation::FullSensor: return "fullSensor";
            case editor::AndroidOrientation::Unspecified:
            default: return "unspecified";
        }
    }

    editor::AndroidOrientation stringToAndroidOrientation(const std::string& value) {
        if (value == "portrait") return editor::AndroidOrientation::Portrait;
        if (value == "landscape") return editor::AndroidOrientation::Landscape;
        if (value == "sensorPortrait") return editor::AndroidOrientation::SensorPortrait;
        if (value == "sensorLandscape") return editor::AndroidOrientation::SensorLandscape;
        if (value == "fullSensor") return editor::AndroidOrientation::FullSensor;
        return editor::AndroidOrientation::Unspecified;
    }
}

std::string editor::Stream::makeEmbeddedTextureId(){
    static uint64_t embeddedTextureCounter = 1;
    return "__stream_embedded_texture_" + std::to_string(embeddedTextureCounter++);
}

const char* editor::Stream::colorFormatToString(ColorFormat format){
    if (format == ColorFormat::RGB9E5){
        return "rgb9e5";
    }
    return format == ColorFormat::RED ? "red" : "rgba";
}

ColorFormat editor::Stream::stringToColorFormat(const std::string& value, int channels){
    if (value == "red"){
        return ColorFormat::RED;
    }
    if (value == "rgba"){
        return ColorFormat::RGBA;
    }
    if (value == "rgb9e5"){
        return ColorFormat::RGB9E5;
    }
    return channels == 1 ? ColorFormat::RED : ColorFormat::RGBA;
}

bool editor::Stream::getEmbeddedTextureData(const Texture& texture, TextureData*& data){
    if (texture.empty() || texture.isFramebuffer()){
        return false;
    }

    Texture& mutableTexture = const_cast<Texture&>(texture);
    TextureLoadResult result = mutableTexture.load();
    if (result.state != ResourceLoadState::Finished || !result.data){
        return false;
    }

    TextureData& loadedData = mutableTexture.getData();
    if (!loadedData.getData() || loadedData.getSize() == 0){
        return false;
    }

    data = &loadedData;
    return true;
}

bool editor::Stream::setEmbeddedTextureData(Texture& texture, const std::string& preferredId, int width, int height, ColorFormat format, int channels, const std::vector<unsigned char>& pixels){
    const size_t size = static_cast<size_t>(width) * static_cast<size_t>(height) * static_cast<size_t>(channels);
    if (width <= 0 || height <= 0 || channels <= 0 || pixels.size() < size){
        return false;
    }

    unsigned char* raw = static_cast<unsigned char*>(std::malloc(size));
    if (!raw){
        return false;
    }

    std::memcpy(raw, pixels.data(), size);

    TextureData data(width, height, static_cast<unsigned int>(size), format, channels, raw);
    data.setDataOwned(false);

    std::string textureId = preferredId.empty() ? makeEmbeddedTextureId() : preferredId;
    texture.setData(textureId, data);
    if (texture.getData().getData() == raw){
        texture.getData().setDataOwned(true);
    }else{
        std::free(raw); // the pool had them
    }
    return true;
}

float editor::Stream::finiteOr(float value, float fallback) {
    return std::isfinite(value) ? value : (std::isfinite(fallback) ? fallback : 0.0f);
}

double editor::Stream::finiteOr(double value, double fallback) {
    return std::isfinite(value) ? value : (std::isfinite(fallback) ? fallback : 0.0);
}

float editor::Stream::positiveFiniteOr(float value, float fallback) {
    if (std::isfinite(value) && value > 0.0f) {
        return value;
    }
    return std::isfinite(fallback) && fallback > 0.0f ? fallback : 1.0f;
}

float editor::Stream::decodeFinite(const YAML::Node& node, float fallback) {
    if (!node || !node.IsScalar()) {
        return finiteOr(fallback);
    }

    try {
        float value = node.as<float>();
        return finiteOr(value, fallback);
    } catch (const YAML::Exception&) {
        return finiteOr(fallback);
    }
}

double editor::Stream::decodeFiniteDouble(const YAML::Node& node, double fallback) {
    if (!node || !node.IsScalar()) {
        return finiteOr(fallback);
    }

    try {
        double value = node.as<double>();
        return finiteOr(value, fallback);
    } catch (const YAML::Exception&) {
        return finiteOr(fallback);
    }
}

float editor::Stream::decodePositiveFinite(const YAML::Node& node, float fallback) {
    if (!node || !node.IsScalar()) {
        return positiveFiniteOr(fallback, 1.0f);
    }

    try {
        float value = node.as<float>();
        return positiveFiniteOr(value, fallback);
    } catch (const YAML::Exception&) {
        return positiveFiniteOr(fallback, 1.0f);
    }
}

void editor::Stream::encodeFinite(YAML::Node& node, const char* key, float value) {
    if (std::isfinite(value)) {
        node[key] = value;
    }
}

void editor::Stream::encodeFinite(YAML::Node& node, const char* key, double value) {
    if (std::isfinite(value)) {
        node[key] = value;
    }
}

void editor::Stream::encodePositiveFinite(YAML::Node& node, const char* key, float value) {
    if (std::isfinite(value) && value > 0.0f) {
        node[key] = value;
    }
}

void editor::Stream::encodeFiniteVector3(YAML::Node& node, const char* key, const Vector3& value) {
    if (value.isValid()) {
        node[key] = encodeVector3(value);
    }
}

Vector3 editor::Stream::decodeFiniteVector3(const YAML::Node& node, const Vector3& fallback) {
    Vector3 safeFallback = fallback.isValid() ? fallback : Vector3::ZERO;
    if (!node || !node.IsSequence() || node.size() < 3) {
        return safeFallback;
    }

    return Vector3(
        decodeFinite(node[0], safeFallback.x),
        decodeFinite(node[1], safeFallback.y),
        decodeFinite(node[2], safeFallback.z)
    );
}

std::string editor::Stream::sceneTypeToString(editor::SceneType type){
    switch (type) {
        case SceneType::SCENE_3D: return "scene_3d";
        case SceneType::SCENE_2D: return "scene_2d";
        case SceneType::SCENE_UI: return "scene_ui";
        default: return "scene_3d";
    }
}

editor::SceneType editor::Stream::stringToSceneType(const std::string& str){
    if (str == "scene_3d") return SceneType::SCENE_3D;
    if (str == "scene_2d") return SceneType::SCENE_2D;
    if (str == "scene_ui") return SceneType::SCENE_UI;
    return SceneType::SCENE_3D; // Default
}

std::string editor::Stream::primitiveTypeToString(PrimitiveType type) {
    switch (type) {
        case PrimitiveType::TRIANGLES: return "triangles";
        case PrimitiveType::TRIANGLE_STRIP: return "triangle_strip";
        case PrimitiveType::POINTS: return "points";
        case PrimitiveType::LINES: return "lines";
        default: return "triangles";
    }
}

PrimitiveType editor::Stream::stringToPrimitiveType(const std::string& str) {
    if (str == "triangles") return PrimitiveType::TRIANGLES;
    if (str == "triangle_strip") return PrimitiveType::TRIANGLE_STRIP;
    if (str == "points") return PrimitiveType::POINTS;
    if (str == "lines") return PrimitiveType::LINES;
    return PrimitiveType::TRIANGLES; // Default
}

std::string editor::Stream::easeTypeToString(EaseType type) {
    switch (type) {
        case EaseType::LINEAR: return "LINEAR";
        case EaseType::QUAD_IN: return "QUAD_IN";
        case EaseType::QUAD_OUT: return "QUAD_OUT";
        case EaseType::QUAD_IN_OUT: return "QUAD_IN_OUT";
        case EaseType::CUBIC_IN: return "CUBIC_IN";
        case EaseType::CUBIC_OUT: return "CUBIC_OUT";
        case EaseType::CUBIC_IN_OUT: return "CUBIC_IN_OUT";
        case EaseType::QUART_IN: return "QUART_IN";
        case EaseType::QUART_OUT: return "QUART_OUT";
        case EaseType::QUART_IN_OUT: return "QUART_IN_OUT";
        case EaseType::QUINT_IN: return "QUINT_IN";
        case EaseType::QUINT_OUT: return "QUINT_OUT";
        case EaseType::QUINT_IN_OUT: return "QUINT_IN_OUT";
        case EaseType::SINE_IN: return "SINE_IN";
        case EaseType::SINE_OUT: return "SINE_OUT";
        case EaseType::SINE_IN_OUT: return "SINE_IN_OUT";
        case EaseType::EXPO_IN: return "EXPO_IN";
        case EaseType::EXPO_OUT: return "EXPO_OUT";
        case EaseType::EXPO_IN_OUT: return "EXPO_IN_OUT";
        case EaseType::CIRC_IN: return "CIRC_IN";
        case EaseType::CIRC_OUT: return "CIRC_OUT";
        case EaseType::CIRC_IN_OUT: return "CIRC_IN_OUT";
        case EaseType::ELASTIC_IN: return "ELASTIC_IN";
        case EaseType::ELASTIC_OUT: return "ELASTIC_OUT";
        case EaseType::ELASTIC_IN_OUT: return "ELASTIC_IN_OUT";
        case EaseType::BACK_IN: return "BACK_IN";
        case EaseType::BACK_OUT: return "BACK_OUT";
        case EaseType::BACK_IN_OUT: return "BACK_IN_OUT";
        case EaseType::BOUNCE_IN: return "BOUNCE_IN";
        case EaseType::BOUNCE_OUT: return "BOUNCE_OUT";
        case EaseType::BOUNCE_IN_OUT: return "BOUNCE_IN_OUT";
        case EaseType::STEP: return "STEP";
        case EaseType::CUSTOM: return "CUSTOM";
        default: return "LINEAR";
    }
}

EaseType editor::Stream::stringToEaseType(const std::string& str) {
    std::string normalized;
    normalized.reserve(str.size());
    for (char ch : str) {
        if (ch == '-') {
            normalized.push_back('_');
        } else {
            normalized.push_back(static_cast<char>(std::toupper(static_cast<unsigned char>(ch))));
        }
    }

    if (normalized == "LINEAR") return EaseType::LINEAR;
    if (normalized == "QUAD_IN") return EaseType::QUAD_IN;
    if (normalized == "QUAD_OUT") return EaseType::QUAD_OUT;
    if (normalized == "QUAD_IN_OUT") return EaseType::QUAD_IN_OUT;
    if (normalized == "CUBIC_IN") return EaseType::CUBIC_IN;
    if (normalized == "CUBIC_OUT") return EaseType::CUBIC_OUT;
    if (normalized == "CUBIC_IN_OUT") return EaseType::CUBIC_IN_OUT;
    if (normalized == "QUART_IN") return EaseType::QUART_IN;
    if (normalized == "QUART_OUT") return EaseType::QUART_OUT;
    if (normalized == "QUART_IN_OUT") return EaseType::QUART_IN_OUT;
    if (normalized == "QUINT_IN") return EaseType::QUINT_IN;
    if (normalized == "QUINT_OUT") return EaseType::QUINT_OUT;
    if (normalized == "QUINT_IN_OUT") return EaseType::QUINT_IN_OUT;
    if (normalized == "SINE_IN") return EaseType::SINE_IN;
    if (normalized == "SINE_OUT") return EaseType::SINE_OUT;
    if (normalized == "SINE_IN_OUT") return EaseType::SINE_IN_OUT;
    if (normalized == "EXPO_IN") return EaseType::EXPO_IN;
    if (normalized == "EXPO_OUT") return EaseType::EXPO_OUT;
    if (normalized == "EXPO_IN_OUT") return EaseType::EXPO_IN_OUT;
    if (normalized == "CIRC_IN") return EaseType::CIRC_IN;
    if (normalized == "CIRC_OUT") return EaseType::CIRC_OUT;
    if (normalized == "CIRC_IN_OUT") return EaseType::CIRC_IN_OUT;
    if (normalized == "ELASTIC_IN") return EaseType::ELASTIC_IN;
    if (normalized == "ELASTIC_OUT") return EaseType::ELASTIC_OUT;
    if (normalized == "ELASTIC_IN_OUT") return EaseType::ELASTIC_IN_OUT;
    if (normalized == "BACK_IN") return EaseType::BACK_IN;
    if (normalized == "BACK_OUT") return EaseType::BACK_OUT;
    if (normalized == "BACK_IN_OUT") return EaseType::BACK_IN_OUT;
    if (normalized == "BOUNCE_IN") return EaseType::BOUNCE_IN;
    if (normalized == "BOUNCE_OUT") return EaseType::BOUNCE_OUT;
    if (normalized == "BOUNCE_IN_OUT") return EaseType::BOUNCE_IN_OUT;
    if (normalized == "STEP") return EaseType::STEP;
    if (normalized == "CUSTOM") return EaseType::CUSTOM;
    return EaseType::LINEAR;
}

YAML::Node editor::Stream::encodeEase(const Ease& ease) {
    YAML::Node node;
    node = easeTypeToString(ease.getType());
    return node;
}

Ease editor::Stream::decodeEase(const YAML::Node& node, const Ease* oldEase) {
    Ease ease;
    if (oldEase) {
        ease = *oldEase;
    }

    EaseType type = node.IsScalar() ? stringToEaseType(node.as<std::string>()) : EaseType::LINEAR;

    if (type == EaseType::CUSTOM) {
        if (!oldEase || oldEase->getType() != EaseType::CUSTOM) {
            ease = Ease(EaseType::LINEAR);
        }
        ease.setType(EaseType::CUSTOM);
    } else {
        ease.setType(type);
    }

    return ease;
}

std::string editor::Stream::bufferTypeToString(BufferType type) {
    switch (type) {
        case BufferType::VERTEX_BUFFER: return "vertex_buffer";
        case BufferType::INDEX_BUFFER: return "index_buffer";
        case BufferType::STORAGE_BUFFER: return "storage_buffer";
        default: return "vertex_buffer";
    }
}

BufferType editor::Stream::stringToBufferType(const std::string& str) {
    if (str == "vertex_buffer") return BufferType::VERTEX_BUFFER;
    if (str == "index_buffer") return BufferType::INDEX_BUFFER;
    if (str == "storage_buffer") return BufferType::STORAGE_BUFFER;
    return BufferType::VERTEX_BUFFER; // Default
}

// BufferUsage enum conversion
std::string editor::Stream::bufferUsageToString(BufferUsage usage) {
    switch (usage) {
        case BufferUsage::IMMUTABLE: return "immutable";
        case BufferUsage::DYNAMIC: return "dynamic";
        case BufferUsage::STREAM: return "stream";
        default: return "immutable"; // Default
    }
}

BufferUsage editor::Stream::stringToBufferUsage(const std::string& str) {
    if (str == "immutable") return BufferUsage::IMMUTABLE;
    if (str == "dynamic") return BufferUsage::DYNAMIC;
    if (str == "stream") return BufferUsage::STREAM;
    return BufferUsage::IMMUTABLE; // Default
}

// AttributeType enum conversion
std::string editor::Stream::attributeTypeToString(AttributeType type) {
    switch (type) {
        case AttributeType::INDEX: return "index";
        case AttributeType::POSITION: return "position";
        case AttributeType::TEXCOORD1: return "texcoord1";
        case AttributeType::TEXCOORD2: return "texcoord2";
        case AttributeType::NORMAL: return "normal";
        case AttributeType::TANGENT: return "tangent";
        case AttributeType::COLOR: return "color";
        case AttributeType::POINTSIZE: return "pointsize";
        case AttributeType::POINTROTATION: return "pointrotation";
        case AttributeType::TEXTURERECT: return "texturerect";
        case AttributeType::BONEWEIGHTS: return "boneweights";
        case AttributeType::BONEIDS: return "boneids";
        case AttributeType::MORPHTARGET0: return "morphtarget0";
        case AttributeType::MORPHTARGET1: return "morphtarget1";
        case AttributeType::MORPHTARGET2: return "morphtarget2";
        case AttributeType::MORPHTARGET3: return "morphtarget3";
        case AttributeType::MORPHTARGET4: return "morphtarget4";
        case AttributeType::MORPHTARGET5: return "morphtarget5";
        case AttributeType::MORPHTARGET6: return "morphtarget6";
        case AttributeType::MORPHTARGET7: return "morphtarget7";
        case AttributeType::MORPHNORMAL0: return "morphnormal0";
        case AttributeType::MORPHNORMAL1: return "morphnormal1";
        case AttributeType::MORPHNORMAL2: return "morphnormal2";
        case AttributeType::MORPHNORMAL3: return "morphnormal3";
        case AttributeType::MORPHTANGENT0: return "morphtangent0";
        case AttributeType::MORPHTANGENT1: return "morphtangent1";
        case AttributeType::INSTANCEMATRIXCOL1: return "instancematrixcol1";
        case AttributeType::INSTANCEMATRIXCOL2: return "instancematrixcol2";
        case AttributeType::INSTANCEMATRIXCOL3: return "instancematrixcol3";
        case AttributeType::INSTANCEMATRIXCOL4: return "instancematrixcol4";
        case AttributeType::INSTANCECOLOR: return "instancecolor";
        case AttributeType::INSTANCETEXTURERECT: return "instancetexturerect";
        case AttributeType::TERRAINNODEPOSITION: return "terrainnodeposition";
        case AttributeType::TERRAINNODESIZE: return "terrainnodesize";
        case AttributeType::TERRAINNODERANGE: return "terrainnoderange";
        case AttributeType::TERRAINNODERESOLUTION: return "terrainnoderesolution";
        case AttributeType::TEXTGLYPH: return "textglyph";
        default: return "position"; // Default
    }
}

AttributeType editor::Stream::stringToAttributeType(const std::string& str) {
    if (str == "index") return AttributeType::INDEX;
    if (str == "position") return AttributeType::POSITION;
    if (str == "texcoord1") return AttributeType::TEXCOORD1;
    if (str == "texcoord2") return AttributeType::TEXCOORD2;
    if (str == "normal") return AttributeType::NORMAL;
    if (str == "tangent") return AttributeType::TANGENT;
    if (str == "color") return AttributeType::COLOR;
    if (str == "pointsize") return AttributeType::POINTSIZE;
    if (str == "pointrotation") return AttributeType::POINTROTATION;
    if (str == "texturerect") return AttributeType::TEXTURERECT;
    if (str == "boneweights") return AttributeType::BONEWEIGHTS;
    if (str == "boneids") return AttributeType::BONEIDS;
    if (str == "morphtarget0") return AttributeType::MORPHTARGET0;
    if (str == "morphtarget1") return AttributeType::MORPHTARGET1;
    if (str == "morphtarget2") return AttributeType::MORPHTARGET2;
    if (str == "morphtarget3") return AttributeType::MORPHTARGET3;
    if (str == "morphtarget4") return AttributeType::MORPHTARGET4;
    if (str == "morphtarget5") return AttributeType::MORPHTARGET5;
    if (str == "morphtarget6") return AttributeType::MORPHTARGET6;
    if (str == "morphtarget7") return AttributeType::MORPHTARGET7;
    if (str == "morphnormal0") return AttributeType::MORPHNORMAL0;
    if (str == "morphnormal1") return AttributeType::MORPHNORMAL1;
    if (str == "morphnormal2") return AttributeType::MORPHNORMAL2;
    if (str == "morphnormal3") return AttributeType::MORPHNORMAL3;
    if (str == "morphtangent0") return AttributeType::MORPHTANGENT0;
    if (str == "morphtangent1") return AttributeType::MORPHTANGENT1;
    if (str == "instancematrixcol1") return AttributeType::INSTANCEMATRIXCOL1;
    if (str == "instancematrixcol2") return AttributeType::INSTANCEMATRIXCOL2;
    if (str == "instancematrixcol3") return AttributeType::INSTANCEMATRIXCOL3;
    if (str == "instancematrixcol4") return AttributeType::INSTANCEMATRIXCOL4;
    if (str == "instancecolor") return AttributeType::INSTANCECOLOR;
    if (str == "instancetexturerect") return AttributeType::INSTANCETEXTURERECT;
    if (str == "terrainnodeposition") return AttributeType::TERRAINNODEPOSITION;
    if (str == "terrainnodesize") return AttributeType::TERRAINNODESIZE;
    if (str == "terrainnoderange") return AttributeType::TERRAINNODERANGE;
    if (str == "terrainnoderesolution") return AttributeType::TERRAINNODERESOLUTION;
    if (str == "textglyph") return AttributeType::TEXTGLYPH;
    return AttributeType::POSITION; // Default
}

// AttributeDataType enum conversion
std::string editor::Stream::attributeDataTypeToString(AttributeDataType type) {
    switch (type) {
        case AttributeDataType::BYTE: return "byte";
        case AttributeDataType::UNSIGNED_BYTE: return "unsigned_byte";
        case AttributeDataType::SHORT: return "short";
        case AttributeDataType::UNSIGNED_SHORT: return "unsigned_short";
        case AttributeDataType::INT: return "int";
        case AttributeDataType::UNSIGNED_INT: return "unsigned_int";
        case AttributeDataType::FLOAT: return "float";
        default: return "float"; // Default
    }
}

AttributeDataType editor::Stream::stringToAttributeDataType(const std::string& str) {
    if (str == "byte") return AttributeDataType::BYTE;
    if (str == "unsigned_byte") return AttributeDataType::UNSIGNED_BYTE;
    if (str == "short") return AttributeDataType::SHORT;
    if (str == "unsigned_short") return AttributeDataType::UNSIGNED_SHORT;
    if (str == "int") return AttributeDataType::INT;
    if (str == "unsigned_int") return AttributeDataType::UNSIGNED_INT;
    if (str == "float") return AttributeDataType::FLOAT;
    return AttributeDataType::FLOAT; // Default
}

// CullingMode enum conversion
std::string editor::Stream::cullingModeToString(CullingMode mode) {
    switch (mode) {
        case CullingMode::BACK: return "back";
        case CullingMode::FRONT: return "front";
        default: return "back";
    }
}

CullingMode editor::Stream::stringToCullingMode(const std::string& str) {
    if (str == "back") return CullingMode::BACK;
    if (str == "front") return CullingMode::FRONT;
    return CullingMode::BACK;
}

// WindingOrder enum conversion
std::string editor::Stream::windingOrderToString(WindingOrder order) {
    switch (order) {
        case WindingOrder::CCW: return "ccw";
        case WindingOrder::CW: return "cw";
        default: return "ccw";
    }
}

WindingOrder editor::Stream::stringToWindingOrder(const std::string& str) {
    if (str == "ccw") return WindingOrder::CCW;
    if (str == "cw") return WindingOrder::CW;
    return WindingOrder::CCW;
}

// TextureFilter enum conversion
std::string editor::Stream::textureFilterToString(TextureFilter filter) {
    switch (filter) {
        case TextureFilter::NEAREST: return "nearest";
        case TextureFilter::LINEAR: return "linear";
        case TextureFilter::NEAREST_MIPMAP_NEAREST: return "nearest_mipmap_nearest";
        case TextureFilter::NEAREST_MIPMAP_LINEAR: return "nearest_mipmap_linear";
        case TextureFilter::LINEAR_MIPMAP_NEAREST: return "linear_mipmap_nearest";
        case TextureFilter::LINEAR_MIPMAP_LINEAR: return "linear_mipmap_linear";
        case TextureFilter::LINEAR_MIPMAP_ANISOTROPIC: return "linear_mipmap_anisotropic";
        default: return "linear";
    }
}

TextureFilter editor::Stream::stringToTextureFilter(const std::string& str) {
    if (str == "nearest") return TextureFilter::NEAREST;
    if (str == "linear") return TextureFilter::LINEAR;
    if (str == "nearest_mipmap_nearest") return TextureFilter::NEAREST_MIPMAP_NEAREST;
    if (str == "nearest_mipmap_linear") return TextureFilter::NEAREST_MIPMAP_LINEAR;
    if (str == "linear_mipmap_nearest") return TextureFilter::LINEAR_MIPMAP_NEAREST;
    if (str == "linear_mipmap_linear") return TextureFilter::LINEAR_MIPMAP_LINEAR;
    if (str == "linear_mipmap_anisotropic") return TextureFilter::LINEAR_MIPMAP_ANISOTROPIC;
    return TextureFilter::LINEAR;
}

// TextureWrap enum conversion
std::string editor::Stream::textureWrapToString(TextureWrap wrap) {
    switch (wrap) {
        case TextureWrap::REPEAT: return "repeat";
        case TextureWrap::MIRRORED_REPEAT: return "mirrored_repeat";
        case TextureWrap::CLAMP_TO_EDGE: return "clamp_to_edge";
        case TextureWrap::CLAMP_TO_BORDER: return "clamp_to_border";
        default: return "repeat";
    }
}

TextureWrap editor::Stream::stringToTextureWrap(const std::string& str) {
    if (str == "repeat") return TextureWrap::REPEAT;
    if (str == "mirrored_repeat") return TextureWrap::MIRRORED_REPEAT;
    if (str == "clamp_to_edge") return TextureWrap::CLAMP_TO_EDGE;
    if (str == "clamp_to_border") return TextureWrap::CLAMP_TO_BORDER;
    return TextureWrap::REPEAT;
}

std::string editor::Stream::textureAlphaBorderToString(TextureAlphaBorder alphaBorder) {
    switch (alphaBorder) {
        case TextureAlphaBorder::FIX: return "fix";
        case TextureAlphaBorder::KEEP: return "keep";
        default: return "auto";
    }
}

TextureAlphaBorder editor::Stream::stringToTextureAlphaBorder(const std::string& str) {
    if (str == "fix") return TextureAlphaBorder::FIX;
    if (str == "keep") return TextureAlphaBorder::KEEP;
    return TextureAlphaBorder::AUTO;
}

std::string editor::Stream::anchorPresetToString(AnchorPreset preset) {
    switch (preset) {
        case AnchorPreset::NONE: return "NONE";
        case AnchorPreset::TOP_LEFT: return "TOP_LEFT";
        case AnchorPreset::TOP_RIGHT: return "TOP_RIGHT";
        case AnchorPreset::BOTTOM_LEFT: return "BOTTOM_LEFT";
        case AnchorPreset::BOTTOM_RIGHT: return "BOTTOM_RIGHT";
        case AnchorPreset::CENTER_LEFT: return "CENTER_LEFT";
        case AnchorPreset::CENTER_TOP: return "CENTER_TOP";
        case AnchorPreset::CENTER_RIGHT: return "CENTER_RIGHT";
        case AnchorPreset::CENTER_BOTTOM: return "CENTER_BOTTOM";
        case AnchorPreset::CENTER: return "CENTER";
        case AnchorPreset::LEFT_WIDE: return "LEFT_WIDE";
        case AnchorPreset::TOP_WIDE: return "TOP_WIDE";
        case AnchorPreset::RIGHT_WIDE: return "RIGHT_WIDE";
        case AnchorPreset::BOTTOM_WIDE: return "BOTTOM_WIDE";
        case AnchorPreset::VERTICAL_CENTER_WIDE: return "VERTICAL_CENTER_WIDE";
        case AnchorPreset::HORIZONTAL_CENTER_WIDE: return "HORIZONTAL_CENTER_WIDE";
        case AnchorPreset::FULL_LAYOUT: return "FULL_LAYOUT";
        case AnchorPreset::AUTO: return "AUTO";
        default: return "NONE";
    }
}

AnchorPreset editor::Stream::stringToAnchorPreset(const std::string& str) {
    if (str == "NONE") return AnchorPreset::NONE;
    if (str == "TOP_LEFT") return AnchorPreset::TOP_LEFT;
    if (str == "TOP_RIGHT") return AnchorPreset::TOP_RIGHT;
    if (str == "BOTTOM_LEFT") return AnchorPreset::BOTTOM_LEFT;
    if (str == "BOTTOM_RIGHT") return AnchorPreset::BOTTOM_RIGHT;
    if (str == "CENTER_LEFT") return AnchorPreset::CENTER_LEFT;
    if (str == "CENTER_TOP") return AnchorPreset::CENTER_TOP;
    if (str == "CENTER_RIGHT") return AnchorPreset::CENTER_RIGHT;
    if (str == "CENTER_BOTTOM") return AnchorPreset::CENTER_BOTTOM;
    if (str == "CENTER") return AnchorPreset::CENTER;
    if (str == "LEFT_WIDE") return AnchorPreset::LEFT_WIDE;
    if (str == "TOP_WIDE") return AnchorPreset::TOP_WIDE;
    if (str == "RIGHT_WIDE") return AnchorPreset::RIGHT_WIDE;
    if (str == "BOTTOM_WIDE") return AnchorPreset::BOTTOM_WIDE;
    if (str == "VERTICAL_CENTER_WIDE") return AnchorPreset::VERTICAL_CENTER_WIDE;
    if (str == "HORIZONTAL_CENTER_WIDE") return AnchorPreset::HORIZONTAL_CENTER_WIDE;
    if (str == "FULL_LAYOUT") return AnchorPreset::FULL_LAYOUT;
    if (str == "AUTO") return AnchorPreset::AUTO;
    return AnchorPreset::NONE;
}

std::string editor::Stream::materialAlphaModeToString(MaterialAlphaMode mode) {
    switch (mode) {
        case MaterialAlphaMode::AUTO: return "AUTO";
        case MaterialAlphaMode::ALPHA_OPAQUE: return "ALPHA_OPAQUE";
        case MaterialAlphaMode::MASK: return "MASK";
        case MaterialAlphaMode::BLEND: return "BLEND";
        default: return "AUTO";
    }
}

MaterialAlphaMode editor::Stream::stringToMaterialAlphaMode(const std::string& str) {
    if (str == "AUTO") return MaterialAlphaMode::AUTO;
    if (str == "ALPHA_OPAQUE") return MaterialAlphaMode::ALPHA_OPAQUE;
    if (str == "MASK") return MaterialAlphaMode::MASK;
    if (str == "BLEND") return MaterialAlphaMode::BLEND;
    return MaterialAlphaMode::AUTO;
}

std::string editor::Stream::scriptPropertyTypeToString(ScriptPropertyType type) {
    switch (type) {
        case ScriptPropertyType::Bool: return "Bool";
        case ScriptPropertyType::Int: return "Int";
        case ScriptPropertyType::Float: return "Float";
        case ScriptPropertyType::String: return "String";
        case ScriptPropertyType::Vector2: return "Vector2";
        case ScriptPropertyType::Vector3: return "Vector3";
        case ScriptPropertyType::Vector4: return "Vector4";
        case ScriptPropertyType::Color3: return "Color3";
        case ScriptPropertyType::Color4: return "Color4";
        case ScriptPropertyType::EntityReference: return "EntityReference";
        case ScriptPropertyType::Button: return "Button";
        default: return "Bool";
    }
}

ScriptPropertyType editor::Stream::stringToScriptPropertyType(const std::string& str) {
    if (str == "Bool") return ScriptPropertyType::Bool;
    if (str == "Int") return ScriptPropertyType::Int;
    if (str == "Float") return ScriptPropertyType::Float;
    if (str == "String") return ScriptPropertyType::String;
    if (str == "Vector2") return ScriptPropertyType::Vector2;
    if (str == "Vector3") return ScriptPropertyType::Vector3;
    if (str == "Vector4") return ScriptPropertyType::Vector4;
    if (str == "Color3") return ScriptPropertyType::Color3;
    if (str == "Color4") return ScriptPropertyType::Color4;
    if (str == "EntityReference") return ScriptPropertyType::EntityReference;
    if (str == "Button") return ScriptPropertyType::Button;
    return ScriptPropertyType::Bool;
}

std::string editor::Stream::particleEmitterShapeToString(ParticleEmitterShape shape) {
    switch (shape) {
        case ParticleEmitterShape::Box: return "Box";
        case ParticleEmitterShape::Sphere: return "Sphere";
        case ParticleEmitterShape::Hemisphere: return "Hemisphere";
        case ParticleEmitterShape::Circle: return "Circle";
        case ParticleEmitterShape::Cone: return "Cone";
        default: return "Box";
    }
}

ParticleEmitterShape editor::Stream::stringToParticleEmitterShape(const std::string& str) {
    if (str == "Box") return ParticleEmitterShape::Box;
    if (str == "Sphere") return ParticleEmitterShape::Sphere;
    if (str == "Hemisphere") return ParticleEmitterShape::Hemisphere;
    if (str == "Circle") return ParticleEmitterShape::Circle;
    if (str == "Cone") return ParticleEmitterShape::Cone;
    return ParticleEmitterShape::Box;
}

namespace {

std::string terrainBrushModeToString(editor::TerrainBrushMode mode) {
    switch (mode) {
        case editor::TerrainBrushMode::Raise: return "Raise";
        case editor::TerrainBrushMode::Lower: return "Lower";
        case editor::TerrainBrushMode::Smooth: return "Smooth";
        case editor::TerrainBrushMode::Flatten: return "Flatten";
        case editor::TerrainBrushMode::Sharpen: return "Sharpen";
        case editor::TerrainBrushMode::Noise: return "Noise";
        case editor::TerrainBrushMode::Terrace: return "Terrace";
        case editor::TerrainBrushMode::Stamp: return "Stamp";
        case editor::TerrainBrushMode::Erode: return "Erode";
        case editor::TerrainBrushMode::Ramp: return "Ramp";
        case editor::TerrainBrushMode::PaintBase: return "PaintBase";
        case editor::TerrainBrushMode::PaintLayer: return "PaintLayer";
        case editor::TerrainBrushMode::PaintDensity: return "PaintDensity";
        case editor::TerrainBrushMode::EraseDensity: return "EraseDensity";
        case editor::TerrainBrushMode::PlaceObject: return "PlaceObject";
        case editor::TerrainBrushMode::EraseObject: return "EraseObject";
        default: return "Raise";
    }
}

editor::TerrainBrushMode stringToTerrainBrushMode(const std::string& str) {
    if (str == "Raise") return editor::TerrainBrushMode::Raise;
    if (str == "Lower") return editor::TerrainBrushMode::Lower;
    if (str == "Smooth") return editor::TerrainBrushMode::Smooth;
    if (str == "Flatten") return editor::TerrainBrushMode::Flatten;
    if (str == "Sharpen") return editor::TerrainBrushMode::Sharpen;
    if (str == "Noise") return editor::TerrainBrushMode::Noise;
    if (str == "Terrace") return editor::TerrainBrushMode::Terrace;
    if (str == "Stamp") return editor::TerrainBrushMode::Stamp;
    if (str == "Erode") return editor::TerrainBrushMode::Erode;
    if (str == "Ramp") return editor::TerrainBrushMode::Ramp;
    if (str == "PaintBase") return editor::TerrainBrushMode::PaintBase;
    if (str == "PaintLayer") return editor::TerrainBrushMode::PaintLayer;
    // Backward compatibility: the three channel brushes became one layer brush with an
    // index. Remove this branch once those editor versions are no longer supported.
    if (str == "PaintRed" || str == "PaintGreen" || str == "PaintBlue") return editor::TerrainBrushMode::PaintLayer;
    if (str == "PaintDensity") return editor::TerrainBrushMode::PaintDensity;
    if (str == "EraseDensity") return editor::TerrainBrushMode::EraseDensity;
    if (str == "PlaceObject") return editor::TerrainBrushMode::PlaceObject;
    if (str == "EraseObject") return editor::TerrainBrushMode::EraseObject;
    return editor::TerrainBrushMode::Raise;
}

std::string terrainBrushShapeToString(editor::TerrainBrushShape shape) {
    switch (shape) {
        case editor::TerrainBrushShape::Circle: return "Circle";
        case editor::TerrainBrushShape::Square: return "Square";
        default: return "Circle";
    }
}

editor::TerrainBrushShape stringToTerrainBrushShape(const std::string& str) {
    if (str == "Circle") return editor::TerrainBrushShape::Circle;
    if (str == "Square") return editor::TerrainBrushShape::Square;
    return editor::TerrainBrushShape::Circle;
}

std::string terrainBrushFalloffToString(editor::TerrainBrushFalloff falloff) {
    switch (falloff) {
        case editor::TerrainBrushFalloff::Smooth: return "Smooth";
        case editor::TerrainBrushFalloff::Linear: return "Linear";
        case editor::TerrainBrushFalloff::Constant: return "Constant";
        default: return "Smooth";
    }
}

editor::TerrainBrushFalloff stringToTerrainBrushFalloff(const std::string& str) {
    if (str == "Smooth") return editor::TerrainBrushFalloff::Smooth;
    if (str == "Linear") return editor::TerrainBrushFalloff::Linear;
    if (str == "Constant") return editor::TerrainBrushFalloff::Constant;
    return editor::TerrainBrushFalloff::Smooth;
}

} // namespace

std::string editor::Stream::containerTypeToString(ContainerType type) {
    switch (type) {
        case ContainerType::VERTICAL: return "vertical";
        case ContainerType::HORIZONTAL: return "horizontal";
        case ContainerType::VERTICAL_WRAP: return "vertical_wrap";
        case ContainerType::HORIZONTAL_WRAP: return "horizontal_wrap";
        default: return "vertical";
    }
}

ContainerType editor::Stream::stringToContainerType(const std::string& str) {
    if (str == "vertical") return ContainerType::VERTICAL;
    if (str == "horizontal") return ContainerType::HORIZONTAL;
    if (str == "vertical_wrap") return ContainerType::VERTICAL_WRAP;
    if (str == "horizontal_wrap") return ContainerType::HORIZONTAL_WRAP;
    return ContainerType::VERTICAL;
}

std::string editor::Stream::scrollbarTypeToString(ScrollbarType type) {
    switch (type) {
        case ScrollbarType::VERTICAL: return "vertical";
        case ScrollbarType::HORIZONTAL: return "horizontal";
        default: return "vertical";
    }
}

ScrollbarType editor::Stream::stringToScrollbarType(const std::string& str) {
    if (str == "horizontal") return ScrollbarType::HORIZONTAL;
    return ScrollbarType::VERTICAL;
}

std::string editor::Stream::progressbarTypeToString(ProgressbarType type) {
    switch (type) {
        case ProgressbarType::VERTICAL: return "vertical";
        case ProgressbarType::HORIZONTAL: return "horizontal";
        default: return "horizontal";
    }
}

ProgressbarType editor::Stream::stringToProgressbarType(const std::string& str) {
    if (str == "vertical") return ProgressbarType::VERTICAL;
    return ProgressbarType::HORIZONTAL;
}

std::string editor::Stream::imageFillDirectionToString(ImageFillDirection direction) {
    switch (direction) {
        case ImageFillDirection::RIGHT_TO_LEFT: return "right_to_left";
        case ImageFillDirection::TOP_TO_BOTTOM: return "top_to_bottom";
        case ImageFillDirection::BOTTOM_TO_TOP: return "bottom_to_top";
        default: return "left_to_right";
    }
}

ImageFillDirection editor::Stream::stringToImageFillDirection(const std::string& str) {
    if (str == "right_to_left") return ImageFillDirection::RIGHT_TO_LEFT;
    if (str == "top_to_bottom") return ImageFillDirection::TOP_TO_BOTTOM;
    if (str == "bottom_to_top") return ImageFillDirection::BOTTOM_TO_TOP;
    return ImageFillDirection::LEFT_TO_RIGHT;
}

std::string editor::Stream::webPortalTypeToString(WebPortalType type) {
    switch (type) {
        case WebPortalType::CRAZYGAMES: return "crazygames";
        case WebPortalType::POKI: return "poki";
        case WebPortalType::GAMEDISTRIBUTION: return "gamedistribution";
        case WebPortalType::YANDEX: return "yandex";
        case WebPortalType::YOUTUBE: return "youtube";
        case WebPortalType::NONE:
        default: return "none";
    }
}

WebPortalType editor::Stream::stringToWebPortalType(const std::string& str) {
    if (str == "crazygames") return WebPortalType::CRAZYGAMES;
    if (str == "poki") return WebPortalType::POKI;
    if (str == "gamedistribution") return WebPortalType::GAMEDISTRIBUTION;
    if (str == "yandex") return WebPortalType::YANDEX;
    if (str == "youtube") return WebPortalType::YOUTUBE;
    return WebPortalType::NONE;
}

std::string editor::Stream::scalingModeToString(Scaling mode) {
    switch (mode) {
        case Scaling::FITWIDTH: return "fitwidth";
        case Scaling::FITHEIGHT: return "fitheight";
        case Scaling::LETTERBOX: return "letterbox";
        case Scaling::CROP: return "crop";
        case Scaling::STRETCH: return "stretch";
        case Scaling::NATIVE: return "native";
        case Scaling::EXPAND: return "expand";
        default: return "fitwidth";
    }
}

Scaling editor::Stream::stringToScalingMode(const std::string& str) {
    if (str == "fitwidth") return Scaling::FITWIDTH;
    if (str == "fitheight") return Scaling::FITHEIGHT;
    if (str == "letterbox") return Scaling::LETTERBOX;
    if (str == "crop") return Scaling::CROP;
    if (str == "stretch") return Scaling::STRETCH;
    if (str == "native") return Scaling::NATIVE;
    if (str == "expand") return Scaling::EXPAND;
    return Scaling::FITWIDTH;
}

std::string editor::Stream::textureStrategyToString(TextureStrategy strategy) {
    return strategy == TextureStrategy::NONE ? "none" : "resize";
}

TextureStrategy editor::Stream::stringToTextureStrategy(const std::string& str) {
    if (str == "resize") return TextureStrategy::RESIZE;
    // older projects saved fit, read until a later version
    if (str == "fit") return TextureStrategy::RESIZE;
    return TextureStrategy::NONE;
}

std::string editor::Stream::windowModeToString(WindowMode mode) {
    switch (mode) {
        case WindowMode::WINDOWED: return "windowed";
        case WindowMode::MAXIMIZED: return "maximized";
        case WindowMode::FULLSCREEN: return "fullscreen";
        default: return "windowed";
    }
}

editor::WindowMode editor::Stream::stringToWindowMode(const std::string& str) {
    if (str == "windowed") return WindowMode::WINDOWED;
    if (str == "maximized") return WindowMode::MAXIMIZED;
    if (str == "fullscreen") return WindowMode::FULLSCREEN;
    return WindowMode::WINDOWED;
}

std::string editor::Stream::lightTypeToString(LightType type) {
    switch (type) {
        case LightType::DIRECTIONAL: return "directional";
        case LightType::POINT: return "point";
        case LightType::SPOT: return "spot";
        default: return "directional";
    }
}

LightType editor::Stream::stringToLightType(const std::string& str) {
    if (str == "directional") return LightType::DIRECTIONAL;
    if (str == "point") return LightType::POINT;
    if (str == "spot") return LightType::SPOT;
    return LightType::DIRECTIONAL; // Default
}

std::string editor::Stream::fogTypeToString(FogType type) {
    switch (type) {
        case FogType::LINEAR: return "linear";
        case FogType::EXPONENTIAL: return "exponential";
        case FogType::EXPONENTIALSQUARED: return "exponential_squared";
        default: return "linear";
    }
}

FogType editor::Stream::stringToFogType(const std::string& str) {
    if (str == "linear") return FogType::LINEAR;
    if (str == "exponential") return FogType::EXPONENTIAL;
    if (str == "exponential_squared" || str == "exponentialsquared" || str == "exponentialSquared") return FogType::EXPONENTIALSQUARED;
    return FogType::LINEAR;
}

// Scenes saved on Windows before v0.8.5 used '\' in script paths
static std::string genericScriptPath(std::string path) {
    std::replace(path.begin(), path.end(), '\\', '/');
    return path;
}

// scene keys of the default shaders' uniform values
static const std::pair<ShaderType, const char*> defaultShaderUniformKeys[] = {
    {ShaderType::MESH, "defaultMeshShaderUniforms"},
    {ShaderType::UI, "defaultUIShaderUniforms"},
    {ShaderType::SKYBOX, "defaultSkyShaderUniforms"},
    {ShaderType::POINTS, "defaultPointsShaderUniforms"},
    {ShaderType::LINES, "defaultLinesShaderUniforms"},
    {ShaderType::WATER, "defaultWaterShaderUniforms"},
};

static std::string shadowQualityToString(ShadowQuality quality) {
    switch (quality) {
        case ShadowQuality::NONE: return "none";
        case ShadowQuality::LOW: return "low";
        case ShadowQuality::MEDIUM: return "medium";
        case ShadowQuality::HIGH: return "high";
    }
    return "low";
}

static const char* filterPathToString(FilterPath path) {
    if (path == FilterPath::COMPUTE) return "compute";
    if (path == FilterPath::FRAGMENT) return "fragment";
    return "auto";
}

static FilterPath stringToFilterPath(const std::string& path) {
    if (path == "compute") return FilterPath::COMPUTE;
    if (path == "fragment") return FilterPath::FRAGMENT;
    return FilterPath::AUTO;
}

static std::string toneMappingToString(ToneMapping toneMapping) {
    switch (toneMapping) {
        case ToneMapping::REINHARD: return "reinhard";
        case ToneMapping::ACES: return "aces";
        case ToneMapping::AGX: return "agx";
        default: return "none";
    }
}

static ToneMapping stringToToneMapping(const std::string& str) {
    if (str == "reinhard") return ToneMapping::REINHARD;
    if (str == "aces") return ToneMapping::ACES;
    if (str == "agx") return ToneMapping::AGX;
    return ToneMapping::NONE;
}

static std::string fogQualityToString(FogQuality quality) {
    switch (quality) {
        case FogQuality::MEDIUM: return "medium";
        case FogQuality::HIGH: return "high";
        default: return "low";
    }
}

static FogQuality stringToFogQuality(const std::string& str) {
    if (str == "medium") return FogQuality::MEDIUM;
    if (str == "high") return FogQuality::HIGH;
    return FogQuality::LOW;
}

static ShadowQuality stringToShadowQuality(const std::string& str) {
    if (str == "none") return ShadowQuality::NONE;
    if (str == "medium") return ShadowQuality::MEDIUM;
    if (str == "high") return ShadowQuality::HIGH;
    return ShadowQuality::LOW; // Default
}

std::string editor::Stream::lightStateToString(LightState state) {
    switch (state) {
        case LightState::OFF: return "off";
        case LightState::ON: return "on";
        case LightState::AUTO: return "auto";
        default: return "auto";
    }
}

LightState editor::Stream::stringToLightState(const std::string& str) {
    if (str == "off") return LightState::OFF;
    if (str == "on") return LightState::ON;
    if (str == "auto") return LightState::AUTO;
    return LightState::AUTO; // Default
}

std::string editor::Stream::soundStateToString(SoundState state) {
    switch (state) {
        case SoundState::Playing: return "playing";
        case SoundState::Paused: return "paused";
        case SoundState::Stopped: return "stopped";
        default: return "stopped";
    }
}

SoundState editor::Stream::stringToSoundState(const std::string& str) {
    if (str == "playing") return SoundState::Playing;
    if (str == "paused") return SoundState::Paused;
    if (str == "stopped") return SoundState::Stopped;
    return SoundState::Stopped;
}

std::string editor::Stream::soundAttenuationToString(SoundAttenuation attenuation) {
    switch (attenuation) {
        case SoundAttenuation::NO_ATTENUATION: return "no_attenuation";
        case SoundAttenuation::INVERSE_DISTANCE: return "inverse_distance";
        case SoundAttenuation::LINEAR_DISTANCE: return "linear_distance";
        case SoundAttenuation::EXPONENTIAL_DISTANCE: return "exponential_distance";
        default: return "no_attenuation";
    }
}

SoundAttenuation editor::Stream::stringToSoundAttenuation(const std::string& str) {
    if (str == "no_attenuation") return SoundAttenuation::NO_ATTENUATION;
    if (str == "inverse_distance") return SoundAttenuation::INVERSE_DISTANCE;
    if (str == "linear_distance") return SoundAttenuation::LINEAR_DISTANCE;
    if (str == "exponential_distance") return SoundAttenuation::EXPONENTIAL_DISTANCE;
    return SoundAttenuation::NO_ATTENUATION;
}

std::string editor::Stream::uiEventStateToString(UIEventState state) {
    switch (state) {
        case UIEventState::NOT_SET: return "not_set";
        case UIEventState::ENABLED: return "true";
        case UIEventState::DISABLED: return "false";
        default: return "not_set";
    }
}

UIEventState editor::Stream::stringToUIEventState(const std::string& str) {
    if (str == "not_set") return UIEventState::NOT_SET;
    if (str == "true") return UIEventState::ENABLED;
    if (str == "false") return UIEventState::DISABLED;
    return UIEventState::NOT_SET; // Default
}

std::string editor::Stream::cameraTypeToString(CameraType type) {
    switch (type) {
        case CameraType::CAMERA_UI: return "camera_ui";
        case CameraType::CAMERA_ORTHO: return "camera_ortho";
        case CameraType::CAMERA_PERSPECTIVE: return "camera_perspective";
        default: return "camera_perspective";
    }
}

CameraType editor::Stream::stringToCameraType(const std::string& str) {
    if (str == "camera_ui") return CameraType::CAMERA_UI;
    if (str == "camera_ortho") return CameraType::CAMERA_ORTHO;
    if (str == "camera_perspective") return CameraType::CAMERA_PERSPECTIVE;
    return CameraType::CAMERA_PERSPECTIVE;
}

std::string editor::Stream::pivotPresetToString(PivotPreset preset) {
    switch (preset) {
        case PivotPreset::CENTER:
            return "center";
        case PivotPreset::TOP_CENTER:
            return "top_center";
        case PivotPreset::BOTTOM_CENTER:
            return "bottom_center";
        case PivotPreset::LEFT_CENTER:
            return "left_center";
        case PivotPreset::RIGHT_CENTER:
            return "right_center";
        case PivotPreset::TOP_LEFT:
            return "top_left";
        case PivotPreset::BOTTOM_LEFT:
            return "bottom_left";
        case PivotPreset::TOP_RIGHT:
            return "top_right";
        case PivotPreset::BOTTOM_RIGHT:
            return "bottom_right";
        case PivotPreset::CUSTOM:
            return "custom";
        default:
            return "bottom_left";
    }
}

std::string editor::Stream::textAlignToString(TextAlign align) {
    switch (align) {
        case TextAlign::CENTER:
            return "center";
        case TextAlign::RIGHT:
            return "right";
        case TextAlign::JUSTIFY:
            return "justify";
        default:
            return "left";
    }
}

TextAlign editor::Stream::stringToTextAlign(const std::string& str) {
    if (str == "center") return TextAlign::CENTER;
    if (str == "right") return TextAlign::RIGHT;
    if (str == "justify") return TextAlign::JUSTIFY;
    return TextAlign::LEFT;
}

PivotPreset editor::Stream::stringToPivotPreset(const std::string& str) {
    if (str == "center") return PivotPreset::CENTER;
    if (str == "top_center") return PivotPreset::TOP_CENTER;
    if (str == "bottom_center") return PivotPreset::BOTTOM_CENTER;
    if (str == "left_center") return PivotPreset::LEFT_CENTER;
    if (str == "right_center") return PivotPreset::RIGHT_CENTER;
    if (str == "top_left") return PivotPreset::TOP_LEFT;
    if (str == "bottom_left") return PivotPreset::BOTTOM_LEFT;
    if (str == "top_right") return PivotPreset::TOP_RIGHT;
    if (str == "bottom_right") return PivotPreset::BOTTOM_RIGHT;
    if (str == "custom") return PivotPreset::CUSTOM;
    return PivotPreset::BOTTOM_LEFT;
}

std::string editor::Stream::scriptTypeToString(ScriptType type) {
    switch (type) {
        case ScriptType::CPP: return "cpp";
        case ScriptType::LUA: return "lua";
        default:              return "cpp";
    }
}

ScriptType editor::Stream::stringToScriptType(const std::string& str) {
    if (str == "lua") return ScriptType::LUA;
    if (str == "cpp") return ScriptType::CPP;

    // Backward compatibility: projects saved before ScriptType was reduced to
    // CPP/LUA used these three values. Remove these branches once support for
    // scenes written by those editor versions is intentionally dropped.
    if (str == "script_lua") return ScriptType::LUA;
    if (str == "subclass" || str == "script_class") return ScriptType::CPP;

    return ScriptType::CPP;
}

YAML::Node editor::Stream::encodeVector2(const Vector2& vec){
    YAML::Node node;
    node.SetStyle(YAML::EmitterStyle::Flow);
    node.push_back(finiteOr(vec.x));
    node.push_back(finiteOr(vec.y));
    return node;
}

Vector2 editor::Stream::decodeVector2(const YAML::Node& node) {
    if (!node || !node.IsSequence() || node.size() < 2) {
        return Vector2();
    }

    return Vector2(decodeFinite(node[0], 0.0f), decodeFinite(node[1], 0.0f));
}

YAML::Node editor::Stream::encodeVector3(const Vector3& vec) {
    YAML::Node node;
    node.SetStyle(YAML::EmitterStyle::Flow);
    node.push_back(finiteOr(vec.x));
    node.push_back(finiteOr(vec.y));
    node.push_back(finiteOr(vec.z));
    return node;
}

Vector3 editor::Stream::decodeVector3(const YAML::Node& node) {
    if (!node || !node.IsSequence() || node.size() < 3) {
        return Vector3();
    }

    return Vector3(decodeFinite(node[0], 0.0f), decodeFinite(node[1], 0.0f), decodeFinite(node[2], 0.0f));
}

YAML::Node editor::Stream::encodeVector4(const Vector4& vec){
    YAML::Node node;
    node.SetStyle(YAML::EmitterStyle::Flow);
    node.push_back(finiteOr(vec.x));
    node.push_back(finiteOr(vec.y));
    node.push_back(finiteOr(vec.z));
    node.push_back(finiteOr(vec.w));
    return node;
}

Vector4 editor::Stream::decodeVector4(const YAML::Node& node) {
    if (!node || !node.IsSequence() || node.size() < 4) {
        return Vector4();
    }

    return Vector4(decodeFinite(node[0], 0.0f), decodeFinite(node[1], 0.0f), decodeFinite(node[2], 0.0f), decodeFinite(node[3], 0.0f));
}

YAML::Node editor::Stream::encodeShaderUniforms(const ShaderUniformValues& uniforms) {
    YAML::Node node;
    for (const auto& uniform : uniforms) {
        node[uniform.first] = encodeVector4(uniform.second);
    }
    return node;
}

ShaderUniformValues editor::Stream::decodeShaderUniforms(const YAML::Node& node) {
    ShaderUniformValues uniforms;
    if (node && node.IsMap()) {
        for (const auto& uniform : node) {
            uniforms.push_back({uniform.first.as<std::string>(), decodeVector4(uniform.second)});
        }
    }
    return uniforms;
}

YAML::Node editor::Stream::encodeQuaternion(const Quaternion& quat) {
    YAML::Node node;
    node.SetStyle(YAML::EmitterStyle::Flow);
    node.push_back(finiteOr(quat.w, 1.0f));
    node.push_back(finiteOr(quat.x));
    node.push_back(finiteOr(quat.y));
    node.push_back(finiteOr(quat.z));
    return node;
}

Quaternion editor::Stream::decodeQuaternion(const YAML::Node& node) {
    if (!node || !node.IsSequence() || node.size() < 4) {
        return Quaternion::IDENTITY;
    }

    return Quaternion(decodeFinite(node[0], 1.0f), decodeFinite(node[1], 0.0f), decodeFinite(node[2], 0.0f), decodeFinite(node[3], 0.0f));
}

YAML::Node editor::Stream::encodeRect(const Rect& rect) {
    YAML::Node node;
    node.SetStyle(YAML::EmitterStyle::Flow);
    node.push_back(finiteOr(rect.getX()));
    node.push_back(finiteOr(rect.getY()));
    node.push_back(finiteOr(rect.getWidth()));
    node.push_back(finiteOr(rect.getHeight()));
    return node;
}

Rect editor::Stream::decodeRect(const YAML::Node& node) {
    if (!node || !node.IsSequence() || node.size() < 4) {
        return Rect();
    }

    return Rect(decodeFinite(node[0], 0.0f), decodeFinite(node[1], 0.0f), decodeFinite(node[2], 0.0f), decodeFinite(node[3], 0.0f));
}

YAML::Node editor::Stream::encodeMatrix4(const Matrix4& mat) {
    YAML::Node node;
    node.SetStyle(YAML::EmitterStyle::Flow);
    Matrix4 safeMatrix = mat.isValid() ? mat : Matrix4();
    for (int i = 0; i < 4; i++) {
        YAML::Node row;
        row.SetStyle(YAML::EmitterStyle::Flow);
        for (int j = 0; j < 4; j++) {
            row.push_back(safeMatrix[i][j]);
        }
        node.push_back(row);
    }
    return node;
}

Matrix4 editor::Stream::decodeMatrix4(const YAML::Node& node) {
    Matrix4 mat;
    if (!node || !node.IsSequence() || node.size() < 4) {
        return mat;
    }

    for (int i = 0; i < 4; i++) {
        if (!node[i] || !node[i].IsSequence() || node[i].size() < 4) {
            return Matrix4();
        }

        for (int j = 0; j < 4; j++) {
            mat[i][j] = decodeFinite(node[i][j], i == j ? 1.0f : 0.0f);
        }
    }
    return mat;
}

// A texture known only by id, like one of a model still loading, is saved too
static bool hasTexture(const Texture& texture) {
    return !texture.empty() || !texture.getId().empty();
}

std::string editor::Stream::encodeModelTextureId(const std::string& id) {
    const size_t separator = id.find("|gltf-image|");
    if (separator == std::string::npos) return id;

    const fs::path path(id.substr(0, separator));
    if (!path.is_absolute()) return id;

    const fs::path relative = path.lexically_normal().lexically_relative(fs::path(System::instance().getAssetPath()).lexically_normal());
    if (relative.empty() || *relative.begin() == "..") return id;

    return relative.generic_string() + id.substr(separator);
}

static std::string decodeModelTextureId(const std::string& id) {
    const size_t separator = id.find("|gltf-image|");
    if (separator == std::string::npos || fs::path(id.substr(0, separator)).is_absolute()) return id;

    return MeshSystem::getModelFilenameKey(id.substr(0, separator)) + id.substr(separator);
}

// under the id of a model's image, a changed file would keep the old pixels
static std::string getEmbeddedTextureId(const std::string& id, const void* pixels, size_t size, int width, const std::string& colorFormat) {
    if (id.find("|gltf-image|") == std::string::npos) return id;

    return "embedded|" + editor::SHA1::hash(std::string(static_cast<const char*>(pixels), size)) + "|" + std::to_string(width) + colorFormat;
}

YAML::Node editor::Stream::encodeTexture(const Texture& texture, bool embedData) {
    YAML::Node node;

    // camera render-to-texture link; checked before empty() because an
    // unresolved link has no framebuffer bound yet
    Entity linkedCamera = CameraTextureLink::parse(texture.getId());
    if (linkedCamera != NULL_ENTITY) {
        node["textureType"] = "2D";
        node["source"] = "camera";
        node["camera"] = linkedCamera;
        return node;
    }

    if (!hasTexture(texture)) {
        // an empty slot keeps its sampler, as sprites and UI clamp
        return encodeTextureSampler(texture);
    }
    if (texture.isFramebuffer())
        return node;

    const bool isCube = texture.isCubeMap() || (texture.getNumFaces() == 6);
    node["textureType"] = isCube ? "CUBE" : "2D";

    // Source selection: prefer filesystem paths; fall back to id only when there is no path.
    if (!isCube) {
        const std::string path = texture.getPath(0);
        if (!path.empty()) {
            node["source"] = "path";
            node["path"] = path;
        } else {
            TextureData* embeddedData = nullptr;
            if (embedData && getEmbeddedTextureData(texture, embeddedData)) {
                node["source"] = "data";
                node["id"] = getEmbeddedTextureId(texture.getId(), embeddedData->getData(), embeddedData->getSize(), embeddedData->getWidth(), colorFormatToString(embeddedData->getColorFormat()));
                node["width"] = embeddedData->getWidth();
                node["height"] = embeddedData->getHeight();
                node["channels"] = embeddedData->getChannels();
                node["size"] = embeddedData->getSize();
                node["colorFormat"] = colorFormatToString(embeddedData->getColorFormat());
                node["data"] = Base64::encode(static_cast<const unsigned char*>(embeddedData->getData()), embeddedData->getSize());
            } else {
                node["source"] = "id";
                node["id"] = encodeModelTextureId(texture.getId());
            }
        }
    } else {
        bool hasAnyNonZeroFace = false;
        bool hasAnyEmptyFace = false;
        for (int f = 1; f < 6; f++) {
            if (!texture.getPath((size_t)f).empty()) hasAnyNonZeroFace = true;
            if (texture.getPath((size_t)f).empty()) hasAnyEmptyFace = true;
        }

        const bool singleFileCube = !texture.getPath(0).empty() && !hasAnyNonZeroFace;
        if (singleFileCube) {
            node["cubeMode"] = "single";
            node["source"] = "path";
            node["path"] = texture.getPath(0);
        } else {
            node["cubeMode"] = "faces";
            node["source"] = "paths";
            YAML::Node pathsNode;
            pathsNode.SetStyle(YAML::EmitterStyle::Flow);
            for (int f = 0; f < 6; f++) {
                pathsNode.push_back(texture.getPath((size_t)f));
            }
            node["paths"] = pathsNode;
            node["hasEmptyFaces"] = hasAnyEmptyFace;
        }
    }

    node["minFilter"] = textureFilterToString(texture.getMinFilter());
    node["magFilter"] = textureFilterToString(texture.getMagFilter());
    node["wrapU"] = textureWrapToString(texture.getWrapU());
    node["wrapV"] = textureWrapToString(texture.getWrapV());
    if (texture.getSvgScale() != 1.0f) node["svgScale"] = texture.getSvgScale();
    if (texture.getAlphaBorder() != TextureAlphaBorder::AUTO) node["alphaBorder"] = textureAlphaBorderToString(texture.getAlphaBorder());
    node["releaseDataAfterLoad"] = texture.isReleaseDataAfterLoad();
    return node;
}

YAML::Node editor::Stream::encodeTextureSampler(const Texture& texture) {
    YAML::Node node;

    const Texture defaults;
    if (texture.getMinFilter() != defaults.getMinFilter()) node["minFilter"] = textureFilterToString(texture.getMinFilter());
    if (texture.getMagFilter() != defaults.getMagFilter()) node["magFilter"] = textureFilterToString(texture.getMagFilter());
    if (texture.getWrapU() != defaults.getWrapU()) node["wrapU"] = textureWrapToString(texture.getWrapU());
    if (texture.getWrapV() != defaults.getWrapV()) node["wrapV"] = textureWrapToString(texture.getWrapV());
    return node;
}

Texture editor::Stream::decodeTexture(const YAML::Node& node) {
    Texture texture;
    if (node.IsMap()) { // Check if node has data
        const std::string textureType = node["textureType"] ? node["textureType"].as<std::string>() : std::string();
        const std::string source = node["source"] ? node["source"].as<std::string>() : std::string();

        if (textureType == "CUBE") {
            const std::string cubeMode = node["cubeMode"] ? node["cubeMode"].as<std::string>() : std::string();
            if (cubeMode == "single") {
                if (node["path"]) {
                    texture.setCubeMap(node["path"].as<std::string>());
                }
            } else {
                if (node["paths"] && node["paths"].IsSequence() && node["paths"].size() == 6) {
                    std::array<std::string, 6> paths;
                    for (size_t f = 0; f < 6; f++) {
                        paths[f] = node["paths"][f].as<std::string>();
                    }

                    // Set per-face paths individually (supports incomplete cubemaps).
                    for (size_t f = 0; f < 6; f++) {
                        texture.setCubePath(f, paths[f]);
                    }
                }
            }
        } else if (textureType == "2D") {
            if (source == "path") {
                if (node["path"]) {
                    texture.setPath(node["path"].as<std::string>());
                }
            } else if (source == "data") {
                if (node["data"] && node["width"] && node["height"] && node["channels"]) {
                    std::vector<unsigned char> decodedData = Base64::decode(node["data"].as<std::string>());
                    const int width = node["width"].as<int>();
                    const int height = node["height"].as<int>();
                    const int channels = node["channels"].as<int>();
                    const size_t expectedSize = static_cast<size_t>(width) * static_cast<size_t>(height) * static_cast<size_t>(channels);
                    const size_t dataSize = node["size"] ? node["size"].as<size_t>() : expectedSize;
                    const std::string colorFormat = node["colorFormat"] ? node["colorFormat"].as<std::string>() : std::string();
                    const std::string textureId = node["id"] ? node["id"].as<std::string>() : std::string();

                    if (dataSize == expectedSize && decodedData.size() >= dataSize) {
                        setEmbeddedTextureData(texture, getEmbeddedTextureId(textureId, decodedData.data(), dataSize, width, colorFormat), width, height, stringToColorFormat(colorFormat, channels), channels, decodedData);
                    }
                }
            } else if (source == "id") {
                if (node["id"]) {
                    texture.setId(decodeModelTextureId(node["id"].as<std::string>()));
                }
            } else if (source == "camera") {
                // framebuffer is bound later by CameraTextureLink::resolve,
                // after every entity of the scene exists
                if (node["camera"]) {
                    texture.setId(CameraTextureLink::makeId(node["camera"].as<Entity>()));
                }
            }
        }

        if (node["minFilter"]) texture.setMinFilter(stringToTextureFilter(node["minFilter"].as<std::string>()));
        if (node["magFilter"]) texture.setMagFilter(stringToTextureFilter(node["magFilter"].as<std::string>()));
        if (node["wrapU"]) texture.setWrapU(stringToTextureWrap(node["wrapU"].as<std::string>()));
        if (node["wrapV"]) texture.setWrapV(stringToTextureWrap(node["wrapV"].as<std::string>()));
        // Old scenes carry the scale inside the path ("?svgScale=N"), absorbed by setPath()
        if (node["svgScale"]) texture.setSvgScale(node["svgScale"].as<float>());
        if (node["alphaBorder"]) texture.setAlphaBorder(stringToTextureAlphaBorder(node["alphaBorder"].as<std::string>()));

        //if (node["isFramebuffer"] && node["isFramebuffer"].as<bool>()) {
        //    texture.setIsFramebuffer(true);
        //}

        //if (node["width"] && node["height"]) {
        //    texture.setWidth(node["width"].as<int>());
        //    texture.setHeight(node["height"].as<int>());
        //}

        if (node["releaseDataAfterLoad"]) texture.setReleaseDataAfterLoad(node["releaseDataAfterLoad"].as<bool>());
    }
    return texture;
}

// set textures only, under key; an empty entry is not saved
void editor::Stream::encodeShaderTextures(YAML::Node& node, const char* key, const ShaderTextureValues& textures, bool embedTextureData) {
    for (const auto& texture : textures) {
        if (!hasTexture(texture.second))
            continue;
        YAML::Node item;
        item["name"] = texture.first;
        item["texture"] = encodeTexture(texture.second, embedTextureData);
        node[key].push_back(item);
    }
}

ShaderTextureValues editor::Stream::decodeShaderTextures(const YAML::Node& node) {
    ShaderTextureValues textures;
    for (const auto& item : node) {
        if (item["name"] && item["texture"])
            textures.push_back({item["name"].as<std::string>(), decodeTexture(item["texture"])});
    }
    return textures;
}

YAML::Node editor::Stream::encodeBuffer(const Buffer& buffer) {
    YAML::Node node;

    // Encode buffer properties
    node["type"] = bufferTypeToString(buffer.getType());
    node["usage"] = bufferUsageToString(buffer.getUsage());
    node["stride"] = buffer.getStride();
    node["size"] = buffer.getSize();
    node["count"] = buffer.getCount();
    node["renderAttributes"] = buffer.isRenderAttributes();
    node["instanceBuffer"] = buffer.isInstanceBuffer();

    // Encode attributes
    YAML::Node attributesNode;
    for (const auto& [type, attr] : buffer.getAttributes()) {
        YAML::Node attrNode;
        attrNode["type"] = attributeTypeToString(type);
        attrNode["dataType"] = attributeDataTypeToString(attr.getDataType());
        attrNode["bufferName"] = attr.getBufferName();
        attrNode["elements"] = attr.getElements();
        attrNode["offset"] = attr.getOffset();
        attrNode["count"] = attr.getCount();
        attrNode["normalized"] = attr.getNormalized();
        attrNode["perInstance"] = attr.getPerInstance();
        attributesNode.push_back(attrNode);
    }
    node["attributes"] = attributesNode;

    // Encode buffer data if it exists
    if (buffer.getData() && buffer.getSize() > 0) {
        std::string base64Data = Base64::encode(buffer.getData(), buffer.getSize());
        node["data"] = base64Data;
    }

    return node;
}

void editor::Stream::decodeBuffer(Buffer& buffer, const YAML::Node& node) {
    if (!node.IsMap()) return;

    // Decode buffer properties
    buffer.setType(stringToBufferType(node["type"].as<std::string>()));
    buffer.setUsage(stringToBufferUsage(node["usage"].as<std::string>()));
    buffer.setStride(node["stride"].as<unsigned int>());
    buffer.setSize(node["size"].as<size_t>());
    buffer.setCount(node["count"].as<unsigned int>());
    buffer.setRenderAttributes(node["renderAttributes"].as<bool>());
    buffer.setInstanceBuffer(node["instanceBuffer"].as<bool>());

    // Decode attributes
    if (node["attributes"]) {
        for (const auto& attrNode : node["attributes"]) {
            AttributeType type = stringToAttributeType(attrNode["type"].as<std::string>());
            AttributeDataType dataType = stringToAttributeDataType(attrNode["dataType"].as<std::string>());
            std::string bufferName = attrNode["bufferName"].as<std::string>();
            unsigned int elements = attrNode["elements"].as<unsigned int>();
            size_t offset = attrNode["offset"].as<size_t>();
            unsigned int count = attrNode["count"].as<unsigned int>();
            bool normalized = attrNode["normalized"].as<bool>();
            bool perInstance = attrNode["perInstance"].as<bool>();

            Attribute attr(dataType, bufferName, elements, offset, count, normalized, perInstance);
            buffer.addAttribute(type, attr);
        }
    }

    // Decode buffer data if it exists
    if (node["data"]) {
        std::string base64Data = node["data"].as<std::string>();
        std::vector<unsigned char> decodedData = Base64::decode(base64Data);

        buffer.importData(decodedData.data(), decodedData.size());
    }
}

YAML::Node editor::Stream::encodeInterleavedBuffer(const InterleavedBuffer& buffer) {
    YAML::Node node = encodeBuffer(buffer);
    node["vertexSize"] = buffer.getVertexSize();
    return node;
}

// The node holds the whole buffer, so a used one is replaced, keeping its GPU handle
void editor::Stream::decodeInterleavedBuffer(InterleavedBuffer& buffer, const YAML::Node& node) {
    buffer.clearAll();
    decodeBuffer(buffer, node);

    if (node["vertexSize"]) {
        buffer.setVertexSize(node["vertexSize"].as<unsigned int>());
    }
}

YAML::Node editor::Stream::encodeIndexBuffer(const IndexBuffer& buffer) {
    YAML::Node node = encodeBuffer(buffer);
    return node;
}

void editor::Stream::decodeIndexBuffer(IndexBuffer& buffer, const YAML::Node& node) {
    buffer.clearAll();
    decodeBuffer(buffer, node);
}

YAML::Node editor::Stream::encodeSubmesh(const Submesh& submesh, bool embedTextureData) {
    YAML::Node node;

    node["material"] = encodeMaterial(submesh.material, embedTextureData);
    node["textureRect"] = encodeRect(submesh.textureRect);
    node["primitiveType"] = primitiveTypeToString(submesh.primitiveType);
    node["faceCulling"] = submesh.faceCulling;
    node["textureShadow"] = submesh.textureShadow;

    // The fields the next model load must keep instead of taking them from the file.
    if (submesh.overrideFields != 0) {
        node["overrideFields"] = submesh.overrideFields;
    }

    // the mesh load works out the other flags and the vertex count
    node["hasTextureRect"] = submesh.hasTextureRect;

    if (submesh.hasSkinningNormalization) {
        node["normAdjustJoint"] = submesh.normAdjustJoint;
        node["normAdjustWeight"] = submesh.normAdjustWeight;
    }

    return node;
}

Submesh editor::Stream::decodeSubmesh(const YAML::Node& node, const Submesh* oldSubmesh) {
    Submesh submesh;
    if (oldSubmesh) {
        submesh = *oldSubmesh;
    }

    // All optional: an absent key keeps the value the submesh already has
    if (node["material"]) submesh.material = decodeMaterial(node["material"], &submesh.material);
    if (node["textureRect"]) submesh.textureRect = decodeRect(node["textureRect"]);
    if (node["primitiveType"]) submesh.primitiveType = stringToPrimitiveType(node["primitiveType"].as<std::string>());
    if (node["faceCulling"]) submesh.faceCulling = node["faceCulling"].as<bool>();
    if (node["textureShadow"]) submesh.textureShadow = node["textureShadow"].as<bool>();

    // Omitted at its default, so an absent key is a value, not a reason to keep the old one.
    submesh.overrideFields = node["overrideFields"] ? node["overrideFields"].as<uint32_t>() : 0;

    if (node["hasTextureRect"]) submesh.hasTextureRect = node["hasTextureRect"].as<bool>();

    submesh.hasSkinningNormalization = false;
    if (node["normAdjustJoint"] || node["normAdjustWeight"]) {
        submesh.normAdjustJoint = node["normAdjustJoint"] ? node["normAdjustJoint"].as<float>() : 1.0f;
        submesh.normAdjustWeight = node["normAdjustWeight"] ? node["normAdjustWeight"].as<float>() : 1.0f;
        submesh.hasSkinningNormalization = true;
    }

    return submesh;
}

YAML::Node editor::Stream::encodeAABB(const AABB& aabb) {
    YAML::Node node;
    node["min"] = encodeVector3(aabb.getMinimum());
    node["max"] = encodeVector3(aabb.getMaximum());
    return node;
}

AABB editor::Stream::decodeAABB(const YAML::Node& node) {
    Vector3 min = decodeVector3(node["min"]);
    Vector3 max = decodeVector3(node["max"]);
    return AABB(min, max);
}

YAML::Node editor::Stream::encodeSpriteFrameData(const SpriteFrameData& frameData) {
    YAML::Node node;
    node["name"] = frameData.name;
    node["rect"] = encodeRect(frameData.rect);
    if (frameData.region != Rect())
        node["region"] = encodeRect(frameData.region);
    return node;
}

SpriteFrameData editor::Stream::decodeSpriteFrameData(const YAML::Node& node) {
    SpriteFrameData frameData;
    if (node["name"]) frameData.name = node["name"].as<std::string>();
    if (node["rect"]) frameData.rect = decodeRect(node["rect"]);
    if (node["region"]) frameData.region = decodeRect(node["region"]);
    return frameData;
}

YAML::Node editor::Stream::encodeTileRectData(const TileRectData& tileRect) {
    YAML::Node node;
    node["name"] = tileRect.name;
    node["submeshId"] = tileRect.submeshId;
    node["rect"] = encodeRect(tileRect.rect);
    node["collision"] = tileRect.collision;
    return node;
}

TileRectData editor::Stream::decodeTileRectData(const YAML::Node& node) {
    TileRectData tileRect;
    if (node["name"]) tileRect.name = node["name"].as<std::string>();
    if (node["submeshId"]) tileRect.submeshId = node["submeshId"].as<int>();
    if (node["rect"]) tileRect.rect = decodeRect(node["rect"]);
    if (node["collision"]) tileRect.collision = node["collision"].as<bool>();
    return tileRect;
}

YAML::Node editor::Stream::encodeTileData(const TileData& tile) {
    YAML::Node node;
    node["name"] = tile.name;
    node["rectId"] = tile.rectId;
    node["position"] = encodeVector2(tile.position);
    node["width"] = tile.width;
    node["height"] = tile.height;
    if (tile.flipH) node["flipH"] = tile.flipH;
    if (tile.flipV) node["flipV"] = tile.flipV;
    if (tile.flipD) node["flipD"] = tile.flipD;
    return node;
}

TileData editor::Stream::decodeTileData(const YAML::Node& node) {
    TileData tile;
    if (node["name"]) tile.name = node["name"].as<std::string>();
    if (node["rectId"]) tile.rectId = node["rectId"].as<int>();
    if (node["position"]) tile.position = decodeVector2(node["position"]);
    if (node["width"]) tile.width = node["width"].as<float>();
    if (node["height"]) tile.height = node["height"].as<float>();
    if (node["flipH"]) tile.flipH = node["flipH"].as<bool>();
    if (node["flipV"]) tile.flipV = node["flipV"].as<bool>();
    if (node["flipD"]) tile.flipD = node["flipD"].as<bool>();
    return tile;
}

YAML::Node editor::Stream::encodeTerrainEditorSettings(const TerrainEditorSettings& ts) {
    YAML::Node terrainNode;
    terrainNode["brushMode"] = terrainBrushModeToString(static_cast<TerrainBrushMode>(ts.brushMode));
    terrainNode["brushShape"] = terrainBrushShapeToString(static_cast<TerrainBrushShape>(ts.brushShape));
    terrainNode["brushFalloff"] = terrainBrushFalloffToString(static_cast<TerrainBrushFalloff>(ts.brushFalloff));
    encodePositiveFinite(terrainNode, "brushSize", ts.brushSize);
    encodeFinite(terrainNode, "brushStrength", ts.brushStrength);
    encodeFinite(terrainNode, "brushRotation", ts.brushRotation);
    terrainNode["brushMaskPath"] = ts.brushMaskPath;
    encodeFinite(terrainNode, "flattenHeight", ts.flattenHeight);
    terrainNode["terraceSteps"] = ts.terraceSteps;
    encodePositiveFinite(terrainNode, "noiseSize", ts.noiseSize);
    terrainNode["heightMapResolution"] = ts.heightMapResolution;
    terrainNode["blendMapResolution"] = ts.blendMapResolution;
    terrainNode["densityMapResolution"] = ts.densityMapResolution;
    terrainNode["normalizeBlendPaint"] = ts.normalizeBlendPaint;
    terrainNode["heightMapStartAtMiddle"] = ts.heightMapStartAtMiddle;
    terrainNode["flattenPickOnStroke"] = ts.flattenPickOnStroke;
    terrainNode["paintUseMask"] = ts.paintUseMask;
    encodeFinite(terrainNode, "paintMinSlope", ts.paintMinSlope);
    encodeFinite(terrainNode, "paintMaxSlope", ts.paintMaxSlope);
    encodeFinite(terrainNode, "paintMinHeight", ts.paintMinHeight);
    encodeFinite(terrainNode, "paintMaxHeight", ts.paintMaxHeight);
    terrainNode["placeAssetPath"] = ts.placeAssetPath;
    terrainNode["placeInstanced"] = ts.placeInstanced;
    encodePositiveFinite(terrainNode, "placeSpacing", ts.placeSpacing);
    encodePositiveFinite(terrainNode, "placeMinScale", ts.placeMinScale);
    encodePositiveFinite(terrainNode, "placeMaxScale", ts.placeMaxScale);
    encodeFinite(terrainNode, "placeRotationJitter", ts.placeRotationJitter);
    encodeFinite(terrainNode, "placeAlignToNormal", ts.placeAlignToNormal);
    return terrainNode;
}

editor::TerrainEditorSettings editor::Stream::decodeTerrainEditorSettings(const YAML::Node& tn) {
    TerrainEditorSettings ts;
    if (!tn.IsMap()) return ts;

    if (tn["brushMode"].IsDefined())          ts.brushMode          = static_cast<int>(stringToTerrainBrushMode(tn["brushMode"].as<std::string>()));
    if (tn["brushShape"].IsDefined())         ts.brushShape         = static_cast<int>(stringToTerrainBrushShape(tn["brushShape"].as<std::string>()));
    if (tn["brushFalloff"].IsDefined())       ts.brushFalloff       = static_cast<int>(stringToTerrainBrushFalloff(tn["brushFalloff"].as<std::string>()));
    if (tn["brushSize"].IsDefined())          ts.brushSize          = decodePositiveFinite(tn["brushSize"], ts.brushSize);
    if (tn["brushStrength"].IsDefined())      ts.brushStrength      = decodeFinite(tn["brushStrength"], ts.brushStrength);
    if (tn["brushRotation"].IsDefined())      ts.brushRotation      = decodeFinite(tn["brushRotation"], ts.brushRotation);
    if (tn["brushMaskPath"].IsDefined())      ts.brushMaskPath      = tn["brushMaskPath"].as<std::string>();
    if (tn["flattenHeight"].IsDefined())      ts.flattenHeight      = decodeFinite(tn["flattenHeight"], ts.flattenHeight);
    if (tn["terraceSteps"].IsDefined())       ts.terraceSteps       = tn["terraceSteps"].as<int>();
    if (tn["noiseSize"].IsDefined())          ts.noiseSize          = decodePositiveFinite(tn["noiseSize"], ts.noiseSize);
    if (tn["heightMapResolution"].IsDefined()) ts.heightMapResolution = tn["heightMapResolution"].as<int>();
    if (tn["blendMapResolution"].IsDefined()) ts.blendMapResolution = tn["blendMapResolution"].as<int>();
    if (tn["densityMapResolution"].IsDefined()) ts.densityMapResolution = tn["densityMapResolution"].as<int>();
    if (tn["normalizeBlendPaint"].IsDefined()) ts.normalizeBlendPaint = tn["normalizeBlendPaint"].as<bool>();
    if (tn["heightMapStartAtMiddle"].IsDefined()) ts.heightMapStartAtMiddle = tn["heightMapStartAtMiddle"].as<bool>();
    if (tn["flattenPickOnStroke"].IsDefined()) ts.flattenPickOnStroke = tn["flattenPickOnStroke"].as<bool>();
    else ts.brushStrength = TerrainEditorSettings{}.brushStrength; // file predates time-based flow; old per-event strengths are far too weak under the new semantics
    if (tn["paintUseMask"].IsDefined())       ts.paintUseMask       = tn["paintUseMask"].as<bool>();
    if (tn["paintMinSlope"].IsDefined())      ts.paintMinSlope      = decodeFinite(tn["paintMinSlope"], ts.paintMinSlope);
    if (tn["paintMaxSlope"].IsDefined())      ts.paintMaxSlope      = decodeFinite(tn["paintMaxSlope"], ts.paintMaxSlope);
    if (tn["paintMinHeight"].IsDefined())     ts.paintMinHeight     = decodeFinite(tn["paintMinHeight"], ts.paintMinHeight);
    if (tn["paintMaxHeight"].IsDefined())     ts.paintMaxHeight     = decodeFinite(tn["paintMaxHeight"], ts.paintMaxHeight);
    if (tn["placeAssetPath"].IsDefined())     ts.placeAssetPath     = tn["placeAssetPath"].as<std::string>();
    if (tn["placeInstanced"].IsDefined())     ts.placeInstanced     = tn["placeInstanced"].as<bool>();
    if (tn["placeSpacing"].IsDefined())       ts.placeSpacing       = decodePositiveFinite(tn["placeSpacing"], ts.placeSpacing);
    if (tn["placeMinScale"].IsDefined())      ts.placeMinScale      = decodePositiveFinite(tn["placeMinScale"], ts.placeMinScale);
    if (tn["placeMaxScale"].IsDefined())      ts.placeMaxScale      = decodePositiveFinite(tn["placeMaxScale"], ts.placeMaxScale);
    if (tn["placeRotationJitter"].IsDefined()) ts.placeRotationJitter = decodeFinite(tn["placeRotationJitter"], ts.placeRotationJitter);
    if (tn["placeAlignToNormal"].IsDefined()) ts.placeAlignToNormal = decodeFinite(tn["placeAlignToNormal"], ts.placeAlignToNormal);
    return ts;
}

namespace {

// The per-scene view keys an older project.yaml carried
const char* const sceneDisplayKeys[] = {
    "showAllJoints", "showAllBones", "showAllBodies", "hideCameraView",
    "hideLightIcons", "hideSoundIcons", "hideContainerGuides", "showOrigin",
    "showGrid3D", "hideSelectionOutline", "disableFaceCulling", "showGrid2D",
    "gridSpacing2D", "gridSpacing3D", "snapToGrid", "snapTile", "snapRotation",
    "rotationSnapDegrees",
};

} // namespace

bool editor::Stream::hasSceneDisplaySettings(const YAML::Node& node) {
    if (!node.IsMap()) return false;
    for (const char* key : sceneDisplayKeys) {
        if (node[key]) return true;
    }
    return false;
}

YAML::Node editor::Stream::encodeSceneDisplaySettings(const SceneDisplaySettings& ds) {
    YAML::Node sceneNode;
    sceneNode["showAllJoints"]        = ds.showAllJoints;
    sceneNode["showAllBones"]         = ds.showAllBones;
    sceneNode["showAllBodies"]        = ds.showAllBodies;
    sceneNode["hideCameraView"]       = ds.hideCameraView;
    sceneNode["showFullFrustum"]      = ds.showFullFrustum;
    sceneNode["hideLightIcons"]       = ds.hideLightIcons;
    sceneNode["hideSoundIcons"]       = ds.hideSoundIcons;
    sceneNode["hideContainerGuides"]  = ds.hideContainerGuides;
    sceneNode["showOrigin"]           = ds.showOrigin;
    sceneNode["showGrid3D"]           = ds.showGrid3D;
    sceneNode["hideSelectionOutline"] = ds.hideSelectionOutline;
    sceneNode["disableFaceCulling"]   = ds.disableFaceCulling;
    sceneNode["disableFog"]           = ds.disableFog;
    sceneNode["disableUnderwater"]    = ds.disableUnderwater;
    sceneNode["showGrid2D"]           = ds.showGrid2D;
    encodePositiveFinite(sceneNode, "gridSpacing2D", ds.gridSpacing2D);
    encodePositiveFinite(sceneNode, "gridSpacing3D", ds.gridSpacing3D);
    sceneNode["snapToGrid"]           = ds.snapToGrid;
    sceneNode["snapTile"]             = ds.snapTile;
    sceneNode["snapRotation"]         = ds.snapRotation;
    encodePositiveFinite(sceneNode, "rotationSnapDegrees", ds.rotationSnapDegrees);
    return sceneNode;
}

void editor::Stream::decodeSceneDisplaySettings(const YAML::Node& node, SceneDisplaySettings& ds) {
    if (!node.IsMap()) return;

    if (node["showAllJoints"])        ds.showAllJoints        = node["showAllJoints"].as<bool>();
    if (node["showAllBones"])         ds.showAllBones         = node["showAllBones"].as<bool>();
    if (node["showAllBodies"])        ds.showAllBodies        = node["showAllBodies"].as<bool>();
    if (node["hideCameraView"])       ds.hideCameraView       = node["hideCameraView"].as<bool>();
    if (node["showFullFrustum"])      ds.showFullFrustum      = node["showFullFrustum"].as<bool>();
    if (node["hideLightIcons"])       ds.hideLightIcons       = node["hideLightIcons"].as<bool>();
    if (node["hideSoundIcons"])       ds.hideSoundIcons       = node["hideSoundIcons"].as<bool>();
    if (node["hideContainerGuides"])  ds.hideContainerGuides  = node["hideContainerGuides"].as<bool>();
    if (node["showOrigin"])           ds.showOrigin           = node["showOrigin"].as<bool>();
    if (node["showGrid3D"])           ds.showGrid3D           = node["showGrid3D"].as<bool>();
    if (node["hideSelectionOutline"]) ds.hideSelectionOutline = node["hideSelectionOutline"].as<bool>();
    if (node["disableFaceCulling"])   ds.disableFaceCulling   = node["disableFaceCulling"].as<bool>();
    if (node["disableFog"])           ds.disableFog           = node["disableFog"].as<bool>();
    if (node["disableUnderwater"])    ds.disableUnderwater    = node["disableUnderwater"].as<bool>();
    if (node["showGrid2D"])           ds.showGrid2D           = node["showGrid2D"].as<bool>();
    if (node["gridSpacing2D"])        ds.gridSpacing2D        = decodePositiveFinite(node["gridSpacing2D"], ds.gridSpacing2D);
    if (node["gridSpacing3D"])        ds.gridSpacing3D        = decodePositiveFinite(node["gridSpacing3D"], ds.gridSpacing3D);
    if (node["snapToGrid"])           ds.snapToGrid           = node["snapToGrid"].as<bool>();
    if (node["snapTile"])             ds.snapTile             = node["snapTile"].as<bool>();
    if (node["snapRotation"])         ds.snapRotation         = node["snapRotation"].as<bool>();
    if (node["rotationSnapDegrees"])  ds.rotationSnapDegrees  = decodePositiveFinite(node["rotationSnapDegrees"], ds.rotationSnapDegrees);
}

YAML::Node editor::Stream::encodeProject(Project* project) {
    YAML::Node root;

    root["name"] = project->getName();

    root["canvasWidth"] = project->getCanvasWidth();
    root["canvasHeight"] = project->getCanvasHeight();

    root["scalingMode"] = scalingModeToString(project->getScalingMode());
    root["textureStrategy"] = textureStrategyToString(project->getTextureStrategy());
    root["maxAnisotropy"] = project->getMaxAnisotropy();
    root["vulkanUploadBudgetMiB"] = project->getVulkanUploadBudgetMiB();
    for (const auto& [name, tags] : project->getTextStyles()) {
        root["textStyles"][name] = tags;
    }
    for (const auto& [name, inputs] : project->getInputActions()) {
        root["inputActions"][name] = inputs;
        root["inputActions"][name].SetStyle(YAML::EmitterStyle::Flow);
    }
    root["vsync"] = project->isVSyncEnabled();

    root["windowMode"] = windowModeToString(project->getWindowMode());
    root["windowWidth"] = project->getWindowWidth();
    root["windowHeight"] = project->getWindowHeight();
    root["windowResizable"] = project->isWindowResizable();
    if (!project->getWindowTitle().empty()) {
        root["windowTitle"] = project->getWindowTitle();
    }
    if (!project->getWindowIcon().empty()) {
        root["windowIcon"] = project->getWindowIcon().generic_string();
    }

    if (!project->getAssetsDir().empty() && project->getAssetsDir() != ".") {
        root["assetsDir"] = project->getAssetsDir().generic_string();
    }
    if (!project->getLuaDir().empty()) {
        root["luaDir"] = project->getLuaDir().generic_string();
    }
    if (project->getTerrainMapsDir() != Project::defaultTerrainMapsDir) {
        root["terrainMapsDir"] = project->getTerrainMapsDir().generic_string();
    }
    if (!project->getScriptDirs().empty()) {
        YAML::Node scriptDirsNode;
        for (const fs::path& scriptDir : project->getScriptDirs()) {
            scriptDirsNode.push_back(scriptDir.generic_string());
        }
        root["scriptDirs"] = scriptDirsNode;
    }
    if (project->getCxxStandard() != Project::defaultCxxStandard) {
        root["cxxStandard"] = project->getCxxStandard();
    }
    if (project->getLogicLanguage() != Project::defaultLogicLanguage) {
        root["logicLanguage"] = LogicGraphCompiler::getLanguageName(project->getLogicLanguage());
    }
    if (project->isPhysics2DEnabled() != Project::defaultPhysics2DEnabled) {
        root["physics2D"] = project->isPhysics2DEnabled();
    }
    if (project->isPhysics3DEnabled() != Project::defaultPhysics3DEnabled) {
        root["physics3D"] = project->isPhysics3DEnabled();
    }
    if (project->isLuaEnabled() != Project::defaultLuaEnabled) {
        root["lua"] = project->isLuaEnabled();
    }
    if (!project->getDisabledPlugins().empty()) {
        YAML::Node disabledNode(YAML::NodeType::Sequence);
        for (const std::string& plugin : project->getDisabledPlugins()) {
            disabledNode.push_back(plugin);
        }
        root["disabledPlugins"] = disabledNode;
    }
    if (!project->getLibraryPlugins().empty()) {
        YAML::Node libraryNode(YAML::NodeType::Map);
        for (const auto& [name, version] : project->getLibraryPlugins()) {
            libraryNode[name] = version;
        }
        root["libraryPlugins"] = libraryNode;
    }
    const SceneMaxValues& capacities = project->getCapacities();
    YAML::Node capacitiesNode;
    if (capacities.maxSubmeshes) capacitiesNode["maxSubmeshes"] = capacities.maxSubmeshes;
    if (capacities.maxTilemapTilesRect) capacitiesNode["maxTilemapTilesRect"] = capacities.maxTilemapTilesRect;
    if (capacities.maxTilemapTiles) capacitiesNode["maxTilemapTiles"] = capacities.maxTilemapTiles;
    if (capacities.maxTilemapFrames) capacitiesNode["maxTilemapFrames"] = capacities.maxTilemapFrames;
    if (capacities.maxExternalBuffers) capacitiesNode["maxExternalBuffers"] = capacities.maxExternalBuffers;
    if (capacities.maxSpriteFrames) capacitiesNode["maxSpriteFrames"] = capacities.maxSpriteFrames;
    if (capacities.maxContainerBoxes) capacitiesNode["maxContainerBoxes"] = capacities.maxContainerBoxes;
    if (capacities.maxBones) capacitiesNode["maxBones"] = capacities.maxBones;
    if (capacities.maxShapes2D) capacitiesNode["maxShapes2D"] = capacities.maxShapes2D;
    if (capacities.maxShapePoints2D) capacitiesNode["maxShapePoints2D"] = capacities.maxShapePoints2D;
    if (capacities.maxShapes3D) capacitiesNode["maxShapes3D"] = capacities.maxShapes3D;
    if (capacities.maxShapeVertices3D) capacitiesNode["maxShapeVertices3D"] = capacities.maxShapeVertices3D;
    if (capacities.maxShapeIndices3D) capacitiesNode["maxShapeIndices3D"] = capacities.maxShapeIndices3D;
    if (capacitiesNode.size() > 0) {
        root["capacities"] = capacitiesNode;
    }
    if (project->shouldPackNativeResources() != Project::defaultPackNativeResources) {
        root["packNativeResources"] = project->shouldPackNativeResources();
    }
    if (project->shouldCompressImages() != Project::defaultCompressImages) {
        root["compressImages"] = project->shouldCompressImages();
    }
    if (project->getImageQuality() != Project::defaultImageQuality) {
        root["imageQuality"] = project->getImageQuality();
    }
    if (project->hasVersionControlMetadata() != Project::defaultVersionControlMetadata) {
        root["versionControlMetadata"] = project->hasVersionControlMetadata();
    }

    {
        YAML::Node exportNode;

        const ShaderOverrides& shaders = project->getShaderOverrides();
        if (!shaders.additions.empty()) exportNode["shaderAdditions"] = encodeShaderKeys(shaders.additions);
        if (!shaders.exclusions.empty()) exportNode["shaderExclusions"] = encodeShaderKeys(shaders.exclusions);

        const SourceCodeExportSettings& sourceCode = project->getSourceCodeExportSettings();
        if (sourceCode.graphicBackendsConfigured) {
            YAML::Node sourceCodeNode;
            sourceCodeNode["graphicBackends"] = encodeExportBackendSet(sourceCode.graphicBackends);
            exportNode["sourceCode"] = sourceCodeNode;
        }

        const DesktopExportSettings& desktop = project->getDesktopExportSettings();
        if (desktop.graphicBackendConfigured) {
            YAML::Node desktopNode;
            desktopNode["graphicBackend"] = ShaderPool::getShaderBackendCliToken(desktop.graphicBackend);
            exportNode["desktop"] = desktopNode;
        }

        if (exportNode.size() != 0) {
            root["export"] = exportNode;
        }
    }

    {
        const ApplicationSettings& application = project->getApplicationSettings();
        const ApplicationSettings defaultApplication;
        YAML::Node applicationNode;
        if (!application.name.empty()) applicationNode["name"] = application.name;
        if (application.identifier != defaultApplication.identifier) applicationNode["identifier"] = application.identifier;
        if (application.version != defaultApplication.version) applicationNode["version"] = application.version;
        if (application.build != defaultApplication.build) applicationNode["build"] = application.build;
        if (applicationNode.size() != 0) root["application"] = applicationNode;
    }

    // The platform nodes below only carry overrides; an omitted key inherits
    // from the application block.
    {
        const WebProjectSettings& web = project->getWebProjectSettings();
        const WebProjectSettings defaultWeb;
        YAML::Node webNode;
        if (!web.applicationName.empty()) webNode["applicationName"] = web.applicationName;
        if (!web.favicon.empty()) webNode["favicon"] = web.favicon.generic_string();
        if (!web.customHtmlShell.empty()) webNode["customHtmlShell"] = web.customHtmlShell.generic_string();
        if (!web.headInclude.empty()) webNode["headInclude"] = web.headInclude;
        if (web.resizeCanvasToWindow != defaultWeb.resizeCanvasToWindow) webNode["resizeCanvasToWindow"] = web.resizeCanvasToWindow;
        if (web.hideEmscriptenUI != defaultWeb.hideEmscriptenUI) webNode["hideEmscriptenUI"] = web.hideEmscriptenUI;
        if (web.maxPixelRatio != defaultWeb.maxPixelRatio) webNode["maxPixelRatio"] = web.maxPixelRatio;
        if (web.portal != defaultWeb.portal) webNode["portal"] = webPortalTypeToString(web.portal);
        if (!web.portalGameId.empty()) webNode["portalGameId"] = web.portalGameId;
        if (webNode.size() != 0) root["web"] = webNode;
    }

    {
        const LinuxProjectSettings& linuxSettings = project->getLinuxProjectSettings();
        const LinuxProjectSettings defaultLinux;
        YAML::Node linuxNode;
        if (!linuxSettings.applicationName.empty()) linuxNode["applicationName"] = linuxSettings.applicationName;
        if (!linuxSettings.comment.empty()) linuxNode["comment"] = linuxSettings.comment;
        if (linuxSettings.categories != defaultLinux.categories) linuxNode["categories"] = linuxSettings.categories;
        if (linuxNode.size() != 0) root["linux"] = linuxNode;
    }

    {
        const WindowsProjectSettings& windows = project->getWindowsProjectSettings();
        YAML::Node windowsNode;
        if (!windows.productName.empty()) windowsNode["productName"] = windows.productName;
        if (!windows.companyName.empty()) windowsNode["companyName"] = windows.companyName;
        if (!windows.fileVersion.empty()) windowsNode["fileVersion"] = windows.fileVersion;
        if (!windows.productVersion.empty()) windowsNode["productVersion"] = windows.productVersion;
        if (windowsNode.size() != 0) root["windows"] = windowsNode;
    }

    {
        const MacOSProjectSettings& macOS = project->getMacOSProjectSettings();
        const MacOSProjectSettings defaultMacOS;
        YAML::Node macOSNode;
        if (!macOS.applicationName.empty()) macOSNode["applicationName"] = macOS.applicationName;
        if (!macOS.bundleIdentifier.empty()) macOSNode["bundleIdentifier"] = macOS.bundleIdentifier;
        if (!macOS.versionName.empty()) macOSNode["versionName"] = macOS.versionName;
        if (!macOS.buildNumber.empty()) macOSNode["buildNumber"] = macOS.buildNumber;
        if (!macOS.icon.empty()) macOSNode["icon"] = macOS.icon.generic_string();
        if (macOS.highDpi != defaultMacOS.highDpi) macOSNode["highDpi"] = macOS.highDpi;
        if (macOSNode.size() != 0) root["macos"] = macOSNode;
    }

    {
        const IOSProjectSettings& ios = project->getIOSProjectSettings();
        const IOSProjectSettings defaultIOS;
        YAML::Node iosNode;
        if (!ios.applicationName.empty()) iosNode["applicationName"] = ios.applicationName;
        if (!ios.bundleIdentifier.empty()) iosNode["bundleIdentifier"] = ios.bundleIdentifier;
        if (!ios.versionName.empty()) iosNode["versionName"] = ios.versionName;
        if (!ios.buildNumber.empty()) iosNode["buildNumber"] = ios.buildNumber;
        if (!ios.icon.empty()) iosNode["icon"] = ios.icon.generic_string();
        if (ios.orientation != defaultIOS.orientation) iosNode["orientation"] = ios.orientation == IOSOrientation::Portrait ? "portrait" : "landscape";
        if (ios.hideStatusBar != defaultIOS.hideStatusBar) iosNode["hideStatusBar"] = ios.hideStatusBar;
        if (ios.hideHomeIndicator != defaultIOS.hideHomeIndicator) iosNode["hideHomeIndicator"] = ios.hideHomeIndicator;
        if (ios.supportsHighRefreshRate != defaultIOS.supportsHighRefreshRate) iosNode["supportsHighRefreshRate"] = ios.supportsHighRefreshRate;
        if (ios.admobEnabled != defaultIOS.admobEnabled) iosNode["admobEnabled"] = ios.admobEnabled;
        if (!ios.admobAppId.empty()) iosNode["admobAppId"] = ios.admobAppId;
        if (!ios.trackingUsageDescription.empty()) iosNode["trackingUsageDescription"] = ios.trackingUsageDescription;
        if (ios.storeKitEnabled != defaultIOS.storeKitEnabled) iosNode["storeKitEnabled"] = ios.storeKitEnabled;
        if (iosNode.size() != 0) root["ios"] = iosNode;
    }

    {
        const AndroidProjectSettings& android = project->getAndroidProjectSettings();
        YAML::Node androidNode;
        if (!android.applicationName.empty()) {
            androidNode["applicationName"] = android.applicationName;
        }
        const AndroidProjectSettings defaults;
        if (!android.packageName.empty()) androidNode["packageName"] = android.packageName;
        if (android.versionCode != defaults.versionCode) androidNode["versionCode"] = android.versionCode;
        if (!android.versionName.empty()) androidNode["versionName"] = android.versionName;
        if (!android.launcherIcon.empty()) {
            androidNode["launcherIcon"] = android.launcherIcon.generic_string();
        }
        if (!android.adaptiveIconForeground.empty()) {
            androidNode["adaptiveIconForeground"] = android.adaptiveIconForeground.generic_string();
        }
        if (!android.adaptiveIconBackground.empty()) {
            androidNode["adaptiveIconBackground"] = android.adaptiveIconBackground.generic_string();
        }
        if (android.minSdk != defaults.minSdk) androidNode["minSdk"] = android.minSdk;
        if (android.targetSdk != defaults.targetSdk) androidNode["targetSdk"] = android.targetSdk;
        if (android.orientation != defaults.orientation) androidNode["orientation"] = androidOrientationToString(android.orientation);

        YAML::Node abiNode;
        if (android.abiArmeabiV7a != defaults.abiArmeabiV7a) abiNode["armeabi-v7a"] = android.abiArmeabiV7a;
        if (android.abiArm64V8a != defaults.abiArm64V8a) abiNode["arm64-v8a"] = android.abiArm64V8a;
        if (android.abiX86 != defaults.abiX86) abiNode["x86"] = android.abiX86;
        if (android.abiX86_64 != defaults.abiX86_64) abiNode["x86_64"] = android.abiX86_64;
        if (abiNode.size()) androidNode["architectures"] = abiNode;

        YAML::Node permissionsNode(YAML::NodeType::Sequence);
        for (const std::string& permission : android.permissions) {
            permissionsNode.push_back(permission);
        }
        if (android.permissions != defaults.permissions) androidNode["permissions"] = permissionsNode;

        if (android.allowBackup != defaults.allowBackup) androidNode["allowBackup"] = android.allowBackup;
        if (android.fullscreen != defaults.fullscreen) androidNode["fullscreen"] = android.fullscreen;
        if (android.keepScreenOn != defaults.keepScreenOn) androidNode["keepScreenOn"] = android.keepScreenOn;
        if (android.admobEnabled != defaults.admobEnabled) androidNode["admobEnabled"] = android.admobEnabled;
        if (!android.admobAppId.empty()) androidNode["admobAppId"] = android.admobAppId;
        if (android.billingEnabled != defaults.billingEnabled) androidNode["billingEnabled"] = android.billingEnabled;
        if (androidNode.size()) root["android"] = androidNode;
    }

    if (project->getStartSceneId() != NULL_PROJECT_SCENE) {
        root["startSceneId"] = project->getStartSceneId();
    }

    {
        const LoadingSettings& loading = project->getLoadingSettings();
        const LoadingSettings defaults;
        YAML::Node loadingNode;
        if (loading.sceneId != defaults.sceneId) loadingNode["sceneId"] = loading.sceneId;
        if (loading.delay != defaults.delay) loadingNode["delay"] = loading.delay;
        if (loading.timeout != defaults.timeout) loadingNode["timeout"] = loading.timeout;
        loadingNode["asyncLoading"] = loading.asyncLoading;
        const SplashSettings& splash = loading.splash;
        const SplashSettings& initial = defaults.splash;
        YAML::Node screen;
        if (splash.enabled) screen["enabled"] = true;
        if (!splash.logo.empty()) screen["logo"] = splash.logo.generic_string();
        if (splash.background != initial.background) encodeFiniteVector3(screen, "background", splash.background);
        if (splash.duration != initial.duration) screen["duration"] = splash.duration;
        if (splash.fadeIn != initial.fadeIn) screen["fadeIn"] = splash.fadeIn;
        if (splash.fadeOut != initial.fadeOut) screen["fadeOut"] = splash.fadeOut;
        if (screen.size()) loadingNode["splash"] = screen;
        root["loading"] = loadingNode;
    }

    if (!project->getStandaloneBundles().empty()) {
        YAML::Node bundlesNode;
        for (const fs::path& bundlePath : project->getStandaloneBundles()) {
            bundlesNode.push_back(bundlePath.generic_string());
        }
        root["standaloneBundles"] = bundlesNode;
    }


    // Only the list belongs to the project; which were open, where each camera sat
    // and which guides were toggled live in the workspace
    YAML::Node scenesNode;
    {
        const auto& unresolved = project->getUnresolvedScenes();
        size_t next = 0;
        size_t position = 0;

        auto appendScene = [&scenesNode, &position](const std::string& filepath) {
            YAML::Node sceneNode;
            sceneNode["filepath"] = filepath;
            scenesNode.push_back(sceneNode);
            position++;
        };

        // A scene this checkout could not load goes back where it was, so the list
        // reads the same for whoever can. One since loaded is skipped, or the next
        // load would build two scenes from one file.
        auto isLoaded = [project](const fs::path& filepath) {
            const fs::path normalized = filepath.lexically_normal();
            for (const auto& sceneProject : project->getScenes()) {
                if (!sceneProject.filepath.empty() && sceneProject.filepath.lexically_normal() == normalized) {
                    return true;
                }
            }
            return false;
        };

        auto appendUnresolved = [&]() {
            while (next < unresolved.size() && unresolved[next].first <= position) {
                if (!isLoaded(unresolved[next].second)) {
                    appendScene(unresolved[next].second.generic_string());
                }
                next++;
            }
        };

        for (const auto& sceneProject : project->getScenes()) {
            if (sceneProject.filepath.empty()) {
                continue;
            }
            appendUnresolved();
            appendScene(sceneProject.filepath.generic_string());
        }
        appendUnresolved();
    }
    root["scenes"] = scenesNode;

    return root;
}

void editor::Stream::decodeProject(Project* project, const YAML::Node& node, const Workspace& workspace) {
    if (!node.IsMap()) return;

    if (node["name"]) {
        project->setName(node["name"].as<std::string>());
    }

    // "nextSceneId" is gone: a shared counter hands the same id to two branches.
    // The selected scene is restored at the end, since every scene loadScene() opens
    // selects itself and would overwrite a value applied here.

    if (node["canvasWidth"] && node["canvasHeight"]) {
        project->setCanvasSize(
            node["canvasWidth"].as<unsigned int>(),
            node["canvasHeight"].as<unsigned int>()
        );
    }

    if (node["scalingMode"]) {
        project->setScalingMode(stringToScalingMode(node["scalingMode"].as<std::string>()));
    }

    if (node["textureStrategy"]) {
        project->setTextureStrategy(stringToTextureStrategy(node["textureStrategy"].as<std::string>()));
    }

    project->setVulkanUploadBudgetMiB(node["vulkanUploadBudgetMiB"].as<int>(Engine::defaultVulkanUploadBudgetMiB));
    if (node["maxAnisotropy"]) {
        project->setMaxAnisotropy(node["maxAnisotropy"].as<unsigned int>());
    }

    if (node["textStyles"]) {
        project->setTextStyles(node["textStyles"].as<std::map<std::string, std::string>>());
    }

    if (node["inputActions"]) {
        project->setInputActions(node["inputActions"].as<std::map<std::string, std::vector<std::string>>>());
    }

    if (node["vsync"].IsDefined()) {
        project->setVSyncEnabled(node["vsync"].as<bool>());
    }

    if (node["windowMode"]) {
        project->setWindowMode(stringToWindowMode(node["windowMode"].as<std::string>()));
    }

    if (node["windowWidth"] && node["windowHeight"]) {
        project->setWindowSize(
            node["windowWidth"].as<unsigned int>(),
            node["windowHeight"].as<unsigned int>()
        );
    } else {
        // Projects saved before window settings existed follow the canvas size
        project->setWindowSize(project->getCanvasWidth(), project->getCanvasHeight());
    }

    if (node["windowResizable"].IsDefined()) {
        project->setWindowResizable(node["windowResizable"].as<bool>());
    }

    if (node["windowTitle"]) {
        project->setWindowTitle(node["windowTitle"].as<std::string>());
    }

    if (node["windowIcon"]) {
        project->setWindowIcon(std::filesystem::path(node["windowIcon"].as<std::string>()));
    }

    if (node["assetsDir"]) {
        project->setAssetsDir(node["assetsDir"].as<std::string>());
    }

    if (node["luaDir"]) {
        project->setLuaDir(node["luaDir"].as<std::string>());
    }

    if (node["terrainMapsDir"]) {
        const fs::path terrainMapsDir = node["terrainMapsDir"].as<std::string>();
        const std::string invalid = project->checkTerrainMapsDir(terrainMapsDir, project->getAssetsDir());
        if (invalid.empty()) {
            project->setTerrainMapsDir(terrainMapsDir);
        } else {
            Out::warning("%s, using \"%s\".", invalid.c_str(), Project::defaultTerrainMapsDir);
        }
    }

    if (node["scriptDirs"]) {
        std::vector<fs::path> scriptDirs;
        for (const auto& dirNode : node["scriptDirs"]) {
            scriptDirs.push_back(dirNode.as<std::string>());
        }
        project->setScriptDirs(std::move(scriptDirs));
    }

    if (node["cxxStandard"]) {
        project->setCxxStandard(node["cxxStandard"].as<int>());
    }

    if (node["logicLanguage"]) {
        LogicLanguage language = Project::defaultLogicLanguage;
        LogicGraphCompiler::findLanguage(node["logicLanguage"].as<std::string>(), language);
        project->setLogicLanguage(language);
    }

    if (node["physics2D"]) {
        project->setPhysics2DEnabled(node["physics2D"].as<bool>());
    }
    if (node["disabledPlugins"] && node["disabledPlugins"].IsSequence()) {
        std::set<std::string> disabled;
        for (const auto& pluginNode : node["disabledPlugins"]) {
            disabled.insert(pluginNode.as<std::string>());
        }
        project->setDisabledPlugins(disabled);
    }
    if (node["libraryPlugins"] && node["libraryPlugins"].IsMap()) {
        std::map<std::string, std::string> plugins;
        for (const auto& entry : node["libraryPlugins"]) {
            const std::string version = entry.second.IsScalar() ? entry.second.as<std::string>() : std::string();
            plugins[entry.first.as<std::string>()] = version;
        }
        project->setLibraryPlugins(plugins);
    }
    if (node["physics3D"]) {
        project->setPhysics3DEnabled(node["physics3D"].as<bool>());
    }
    if (node["lua"]) {
        project->setLuaEnabled(node["lua"].as<bool>());
    }
    if (node["capacities"] && node["capacities"].IsMap()) {
        const YAML::Node& capacitiesNode = node["capacities"];
        SceneMaxValues capacities;
        if (capacitiesNode["maxSubmeshes"]) capacities.maxSubmeshes = capacitiesNode["maxSubmeshes"].as<unsigned int>();
        if (capacitiesNode["maxTilemapTilesRect"]) capacities.maxTilemapTilesRect = capacitiesNode["maxTilemapTilesRect"].as<unsigned int>();
        if (capacitiesNode["maxTilemapTiles"]) capacities.maxTilemapTiles = capacitiesNode["maxTilemapTiles"].as<unsigned int>();
        if (capacitiesNode["maxTilemapFrames"]) capacities.maxTilemapFrames = capacitiesNode["maxTilemapFrames"].as<unsigned int>();
        if (capacitiesNode["maxExternalBuffers"]) capacities.maxExternalBuffers = capacitiesNode["maxExternalBuffers"].as<unsigned int>();
        if (capacitiesNode["maxSpriteFrames"]) capacities.maxSpriteFrames = capacitiesNode["maxSpriteFrames"].as<unsigned int>();
        if (capacitiesNode["maxContainerBoxes"]) capacities.maxContainerBoxes = capacitiesNode["maxContainerBoxes"].as<unsigned int>();
        if (capacitiesNode["maxBones"]) capacities.maxBones = capacitiesNode["maxBones"].as<unsigned int>();
        if (capacitiesNode["maxShapes2D"]) capacities.maxShapes2D = capacitiesNode["maxShapes2D"].as<unsigned int>();
        if (capacitiesNode["maxShapePoints2D"]) capacities.maxShapePoints2D = capacitiesNode["maxShapePoints2D"].as<unsigned int>();
        if (capacitiesNode["maxShapes3D"]) capacities.maxShapes3D = capacitiesNode["maxShapes3D"].as<unsigned int>();
        if (capacitiesNode["maxShapeVertices3D"]) capacities.maxShapeVertices3D = capacitiesNode["maxShapeVertices3D"].as<unsigned int>();
        if (capacitiesNode["maxShapeIndices3D"]) capacities.maxShapeIndices3D = capacitiesNode["maxShapeIndices3D"].as<unsigned int>();
        project->setCapacities(capacities);
    }

    // Backward compatibility: the compiler and job count used to live here before
    // moving to the editor settings, still per project. Migrated once, never over an
    // entry this machine already has. Remove this block with support for them.
    if (node["cmakeCCompiler"] || node["cmakeCxxCompiler"] || node["cmakeGenerator"] || node["cmakeBuildJobs"]) {
        const fs::path projectFile = project->getProjectPath() / "project.yaml";
        if (!AppSettings::getBuildSettings(projectFile).configured) {
            LocalBuildSettings build;
            if (node["cmakeCCompiler"]) build.cCompiler = node["cmakeCCompiler"].as<std::string>();
            if (node["cmakeCxxCompiler"]) build.cxxCompiler = node["cmakeCxxCompiler"].as<std::string>();
            if (node["cmakeGenerator"]) build.generator = node["cmakeGenerator"].as<std::string>();
            if (node["cmakeBuildJobs"]) {
                const long long jobs = node["cmakeBuildJobs"].as<long long>();
                const long long maxJobs = static_cast<long long>(Generator::MAX_SUPPORTED_PARALLEL_BUILD_JOBS);
                build.buildJobs = static_cast<unsigned int>(std::clamp(jobs, 0LL, maxJobs));
            }
            AppSettings::setBuildSettings(projectFile, build);
        }
    }

    if (node["packNativeResources"].IsDefined()) {
        project->setPackNativeResources(node["packNativeResources"].as<bool>());
    }
    if (node["compressImages"].IsDefined()) {
        project->setCompressImages(node["compressImages"].as<bool>());
    }
    if (node["imageQuality"].IsDefined()) {
        project->setImageQuality(node["imageQuality"].as<int>());
    }

    if (node["versionControlMetadata"].IsDefined()) {
        project->setVersionControlMetadata(node["versionControlMetadata"].as<bool>());
    }

    if (node["export"] && node["export"].IsMap()) {
        const YAML::Node& exportNode = node["export"];

        ShaderOverrides& shaders = project->getShaderOverrides();
        for (ShaderKey key : decodeShaderKeys(exportNode["shaderAdditions"])) shaders.additions.insert(key);
        for (ShaderKey key : decodeShaderKeys(exportNode["shaderExclusions"])) {
            shaders.exclusions.insert(key);
            shaders.additions.erase(key);
        }

        if (exportNode["sourceCode"] && exportNode["sourceCode"].IsMap()) {
            const YAML::Node& sourceCodeNode = exportNode["sourceCode"];
            SourceCodeExportSettings& sourceCode = project->getSourceCodeExportSettings();
            if (sourceCodeNode["graphicBackends"]) {
                sourceCode.graphicBackends = decodeExportBackendSet(sourceCodeNode["graphicBackends"]);
                sourceCode.graphicBackendsConfigured = true;
            }
        }

        if (exportNode["desktop"] && exportNode["desktop"].IsMap()) {
            const YAML::Node& desktopNode = exportNode["desktop"];
            DesktopExportSettings& desktop = project->getDesktopExportSettings();
            if (desktopNode["graphicBackend"]) {
                ShaderBackend backend;
                if (ShaderPool::parseShaderBackend(desktopNode["graphicBackend"].as<std::string>(), backend)) {
                    desktop.graphicBackend = backend;
                    desktop.graphicBackendConfigured = true;
                }
            }
        }
    }

    if (node["application"] && node["application"].IsMap()) {
        const YAML::Node& applicationNode = node["application"];
        ApplicationSettings& application = project->getApplicationSettings();
        if (applicationNode["name"]) application.name = applicationNode["name"].as<std::string>();
        if (applicationNode["identifier"]) application.identifier = applicationNode["identifier"].as<std::string>();
        if (applicationNode["version"]) application.version = applicationNode["version"].as<std::string>();
        if (applicationNode["build"]) application.build = std::max(1u, applicationNode["build"].as<unsigned int>());
    }

    if (node["web"] && node["web"].IsMap()) {
        const YAML::Node& webNode = node["web"];
        WebProjectSettings& web = project->getWebProjectSettings();
        if (webNode["applicationName"]) web.applicationName = webNode["applicationName"].as<std::string>();
        if (webNode["favicon"]) web.favicon = webNode["favicon"].as<std::string>();
        if (webNode["customHtmlShell"]) web.customHtmlShell = webNode["customHtmlShell"].as<std::string>();
        if (webNode["headInclude"]) web.headInclude = webNode["headInclude"].as<std::string>();
        if (webNode["resizeCanvasToWindow"].IsDefined()) web.resizeCanvasToWindow = webNode["resizeCanvasToWindow"].as<bool>();
        if (webNode["hideEmscriptenUI"].IsDefined()) web.hideEmscriptenUI = webNode["hideEmscriptenUI"].as<bool>();
        if (webNode["maxPixelRatio"]) web.maxPixelRatio = std::max(1.0f, webNode["maxPixelRatio"].as<float>());
        if (webNode["portal"]) web.portal = stringToWebPortalType(webNode["portal"].as<std::string>());
        if (webNode["portalGameId"]) web.portalGameId = webNode["portalGameId"].as<std::string>();
    }

    if (node["linux"] && node["linux"].IsMap()) {
        const YAML::Node& linuxNode = node["linux"];
        LinuxProjectSettings& linuxSettings = project->getLinuxProjectSettings();
        if (linuxNode["applicationName"]) linuxSettings.applicationName = linuxNode["applicationName"].as<std::string>();
        if (linuxNode["comment"]) linuxSettings.comment = linuxNode["comment"].as<std::string>();
        if (linuxNode["categories"]) linuxSettings.categories = linuxNode["categories"].as<std::string>();
    }

    if (node["windows"] && node["windows"].IsMap()) {
        const YAML::Node& windowsNode = node["windows"];
        WindowsProjectSettings& windows = project->getWindowsProjectSettings();
        if (windowsNode["productName"]) windows.productName = windowsNode["productName"].as<std::string>();
        if (windowsNode["companyName"]) windows.companyName = windowsNode["companyName"].as<std::string>();
        if (windowsNode["fileVersion"]) windows.fileVersion = windowsNode["fileVersion"].as<std::string>();
        if (windowsNode["productVersion"]) windows.productVersion = windowsNode["productVersion"].as<std::string>();
    }

    if (node["macos"] && node["macos"].IsMap()) {
        const YAML::Node& macOSNode = node["macos"];
        MacOSProjectSettings& macOS = project->getMacOSProjectSettings();
        if (macOSNode["applicationName"]) macOS.applicationName = macOSNode["applicationName"].as<std::string>();
        if (macOSNode["bundleIdentifier"]) macOS.bundleIdentifier = macOSNode["bundleIdentifier"].as<std::string>();
        if (macOSNode["versionName"]) macOS.versionName = macOSNode["versionName"].as<std::string>();
        if (macOSNode["buildNumber"]) macOS.buildNumber = macOSNode["buildNumber"].as<std::string>();
        if (macOSNode["icon"]) macOS.icon = macOSNode["icon"].as<std::string>();
        if (macOSNode["highDpi"].IsDefined()) macOS.highDpi = macOSNode["highDpi"].as<bool>();
    }

    if (node["ios"] && node["ios"].IsMap()) {
        const YAML::Node& iosNode = node["ios"];
        IOSProjectSettings& ios = project->getIOSProjectSettings();
        if (iosNode["applicationName"]) ios.applicationName = iosNode["applicationName"].as<std::string>();
        if (iosNode["bundleIdentifier"]) ios.bundleIdentifier = iosNode["bundleIdentifier"].as<std::string>();
        if (iosNode["versionName"]) ios.versionName = iosNode["versionName"].as<std::string>();
        if (iosNode["buildNumber"]) ios.buildNumber = iosNode["buildNumber"].as<std::string>();
        if (iosNode["icon"]) ios.icon = iosNode["icon"].as<std::string>();
        if (iosNode["orientation"]) {
            const std::string orientation = iosNode["orientation"].as<std::string>();
            ios.orientation = orientation == "portrait" ? IOSOrientation::Portrait
                : orientation == "landscape" ? IOSOrientation::Landscape : IOSOrientation::Any;
        }
        if (iosNode["hideStatusBar"].IsDefined()) ios.hideStatusBar = iosNode["hideStatusBar"].as<bool>();
        if (iosNode["hideHomeIndicator"].IsDefined()) ios.hideHomeIndicator = iosNode["hideHomeIndicator"].as<bool>();
        if (iosNode["supportsHighRefreshRate"].IsDefined()) ios.supportsHighRefreshRate = iosNode["supportsHighRefreshRate"].as<bool>();
        if (iosNode["admobEnabled"].IsDefined()) ios.admobEnabled = iosNode["admobEnabled"].as<bool>();
        if (iosNode["admobAppId"]) ios.admobAppId = iosNode["admobAppId"].as<std::string>();
        if (iosNode["trackingUsageDescription"]) ios.trackingUsageDescription = iosNode["trackingUsageDescription"].as<std::string>();
        if (iosNode["storeKitEnabled"].IsDefined()) ios.storeKitEnabled = iosNode["storeKitEnabled"].as<bool>();
    }

    if (node["android"] && node["android"].IsMap()) {
        const YAML::Node& androidNode = node["android"];
        AndroidProjectSettings& android = project->getAndroidProjectSettings();

        if (androidNode["applicationName"]) android.applicationName = androidNode["applicationName"].as<std::string>();
        if (androidNode["packageName"]) android.packageName = androidNode["packageName"].as<std::string>();
        if (androidNode["versionCode"]) android.versionCode = androidNode["versionCode"].as<unsigned int>();
        if (androidNode["versionName"]) android.versionName = androidNode["versionName"].as<std::string>();
        if (androidNode["launcherIcon"]) android.launcherIcon = androidNode["launcherIcon"].as<std::string>();
        if (androidNode["adaptiveIconForeground"]) android.adaptiveIconForeground = androidNode["adaptiveIconForeground"].as<std::string>();
        if (androidNode["adaptiveIconBackground"]) android.adaptiveIconBackground = androidNode["adaptiveIconBackground"].as<std::string>();
        if (androidNode["minSdk"]) android.minSdk = std::max(1u, androidNode["minSdk"].as<unsigned int>());
        if (androidNode["targetSdk"]) android.targetSdk = std::max(android.minSdk, androidNode["targetSdk"].as<unsigned int>());
        if (androidNode["orientation"]) android.orientation = stringToAndroidOrientation(androidNode["orientation"].as<std::string>());

        if (androidNode["architectures"] && androidNode["architectures"].IsMap()) {
            const YAML::Node& abiNode = androidNode["architectures"];
            if (abiNode["armeabi-v7a"].IsDefined()) android.abiArmeabiV7a = abiNode["armeabi-v7a"].as<bool>();
            if (abiNode["arm64-v8a"].IsDefined()) android.abiArm64V8a = abiNode["arm64-v8a"].as<bool>();
            if (abiNode["x86"].IsDefined()) android.abiX86 = abiNode["x86"].as<bool>();
            if (abiNode["x86_64"].IsDefined()) android.abiX86_64 = abiNode["x86_64"].as<bool>();
        }

        if (androidNode["permissions"] && androidNode["permissions"].IsSequence()) {
            android.permissions.clear();
            for (const auto& permissionNode : androidNode["permissions"]) {
                android.permissions.insert(permissionNode.as<std::string>());
            }
        }

        if (androidNode["allowBackup"].IsDefined()) android.allowBackup = androidNode["allowBackup"].as<bool>();
        if (androidNode["fullscreen"].IsDefined()) android.fullscreen = androidNode["fullscreen"].as<bool>();
        if (androidNode["keepScreenOn"].IsDefined()) android.keepScreenOn = androidNode["keepScreenOn"].as<bool>();
        if (androidNode["admobEnabled"].IsDefined()) android.admobEnabled = androidNode["admobEnabled"].as<bool>();
        if (androidNode["admobAppId"]) android.admobAppId = androidNode["admobAppId"].as<std::string>();
        if (androidNode["billingEnabled"].IsDefined()) android.billingEnabled = androidNode["billingEnabled"].as<bool>();
    }

    if (node["startSceneId"]) {
        project->setStartSceneId(node["startSceneId"].as<uint32_t>());
    }

    // Backward compatibility: projects used to start with it off and save it only when on
    project->getLoadingSettings().asyncLoading = false;
    if (node["loading"]) {
        const YAML::Node loadingNode = node["loading"];
        LoadingSettings& loading = project->getLoadingSettings();
        if (loadingNode["sceneId"]) loading.sceneId = loadingNode["sceneId"].as<uint32_t>();
        loading.delay = std::max(0.0f, decodeFinite(loadingNode["delay"], loading.delay));
        loading.timeout = std::max(0.0f, decodeFinite(loadingNode["timeout"], loading.timeout));
        if (loadingNode["asyncLoading"]) loading.asyncLoading = loadingNode["asyncLoading"].as<bool>();
        if (const auto screen = loadingNode["splash"]; screen && screen.IsMap()) {
            SplashSettings& splash = loading.splash;
            splash.enabled = screen["enabled"].as<bool>(false);
            splash.logo = screen["logo"].as<std::string>("");
            Vector3 rgb = decodeFiniteVector3(screen["background"], splash.background);
            splash.background = Vector3(std::clamp(rgb.x, 0.0f, 1.0f), std::clamp(rgb.y, 0.0f, 1.0f), std::clamp(rgb.z, 0.0f, 1.0f));
            splash.duration = std::max(0.0f, decodeFinite(screen["duration"], splash.duration));
            splash.fadeIn = std::max(0.0f, decodeFinite(screen["fadeIn"], splash.fadeIn));
            splash.fadeOut = std::max(0.0f, decodeFinite(screen["fadeOut"], splash.fadeOut));
        }
    }

    if (node["standaloneBundles"]) {
        std::vector<fs::path> bundlePaths;
        for (const auto& pathNode : node["standaloneBundles"]) {
            bundlePaths.push_back(pathNode.as<std::string>());
        }
        project->setStandaloneBundles(std::move(bundlePaths));
    }

    if (workspace.hasTerrainEditorSettings()) {
        project->getTerrainEditorSettings() = workspace.getTerrainEditorSettings();
    }

    project->setSimulateTouch(workspace.isSimulateTouch());
    project->setPlayAspect(workspace.getPlayAspect());

    // Which scenes are open is a per-user choice, so the tab list decides it. With no
    // workspace yet, the first scene opens, as it does for a fresh clone.
    std::set<std::string> openedScenePaths;
    const bool hasTabs = workspace.hasTabs();
    if (hasTabs) {
        for (const TabEntry& tab : workspace.getTabs()) {
            if (tab.type == TabType::SCENE) {
                // matched against the scene list, which reads backslashes as separators
                std::string tabPath = tab.filepath;
                std::replace(tabPath.begin(), tabPath.end(), '\\', '/');
                openedScenePaths.insert(tabPath);
            }
            project->addTab(tab.type, tab.filepath);
        }
    }

    bool isFirstScene = true;
    size_t listPosition = 0;
    if (node["scenes"]) {
        for (const auto& sceneNode : node["scenes"]) {
            if (!sceneNode["filepath"]) {
                continue;
            }

            // Windows editors up to v0.8.4 listed scenes in folders with backslashes
            std::string relStr = sceneNode["filepath"].as<std::string>();
            std::replace(relStr.begin(), relStr.end(), '\\', '/');
            fs::path scenePath = relStr;
            if (scenePath.is_relative()) {
                scenePath = project->getProjectPath() / scenePath;
            }

            // Saving over another scene file could list it twice
            if (project->findSceneByPath(scenePath) != NULL_PROJECT_SCENE) {
                Out::warning("Scene file is listed twice in the project, loading it once: %s", relStr.c_str());
                continue;
            }
            const size_t position = listPosition++;

            const bool opened = hasTabs ? openedScenePaths.count(relStr) > 0 : isFirstScene;

            // Absent or unreadable, the scene is one this checkout cannot show, and
            // remembering it stops a later save from taking it from everyone else.
            // loadScene() drops what it built, so scenes.back() is an earlier scene.
            if (!fs::exists(scenePath)) {
                Out::warning("Scene file not found, keeping it listed in the project: %s", relStr.c_str());
                project->addUnresolvedScene(position, relStr);
                continue;
            }
            if (!project->loadScene(scenePath, opened, true, opened)) {
                project->addUnresolvedScene(position, relStr);
                continue;
            }

            // Only a scene that opened uses up the slot, or a checkout whose first
            // scene is missing would start with nothing open
            isFirstScene = false;

            auto& scenes = project->getScenes();
            if (scenes.empty()) {
                continue;
            }

            const Workspace::SceneState* state = workspace.getSceneState(relStr);
            if (!state) {
                continue;
            }

            SceneProject& loadedScene = scenes.back();
            if (state->hasDisplaySettings) {
                loadedScene.displaySettings = state->displaySettings;
            }
            if (!state->editorCamera.IsDefined()) {
                continue;
            }

            loadedScene.editorCameraState = YAML::Clone(state->editorCamera);
            if (!loadedScene.sceneRender) {
                continue;
            }
            Camera* editorCam = loadedScene.sceneRender->getCamera();
            if (!editorCam) {
                continue;
            }

            float zoom = 0.0f;
            float walkSpeedOffset = 0.0f;
            Stream::decodeEditorCamera(editorCam, state->editorCamera, zoom, walkSpeedOffset);
            if ((loadedScene.sceneType == SceneType::SCENE_2D || loadedScene.sceneType == SceneType::SCENE_UI) && zoom > 0.0f) {
                static_cast<SceneRender2D*>(loadedScene.sceneRender)->setZoom(zoom);
            }
            if (loadedScene.sceneType == SceneType::SCENE_3D) {
                static_cast<SceneRender3D*>(loadedScene.sceneRender)->setWalkSpeedOffset(walkSpeedOffset);
            }
        }
    }

    // Every scene has had its turn at selecting itself, so the saved choice goes back
    // now. One naming a scene this checkout cannot open leaves the loop's standing.
    if (workspace.hasSelectedScene()) {
        const uint32_t savedSelection = workspace.getSelectedScene();
        const SceneProject* saved = project->getScene(savedSelection);
        if (saved && saved->opened) {
            project->setSelectedSceneId(savedSelection);
        }
    }
}

namespace {

// Older files hid the children of a hidden entity too, and showing it showed them.
// Entities in keep took their flag from another file and are left as they are
void showChildrenOfHiddenEntities(EntityRegistry* registry, const std::vector<Entity>& entities, const std::unordered_set<Entity>& keep = {}) {
    std::unordered_set<Entity> hidden;
    for (Entity entity : entities) {
        const Transform* transform = registry->findComponent<Transform>(entity);
        if (transform && !transform->visible) {
            hidden.insert(entity);
        }
    }
    if (hidden.empty()) return;

    for (Entity entity : entities) {
        if (keep.count(entity)) continue;
        Transform* transform = registry->findComponent<Transform>(entity);
        Entity ancestor = transform ? transform->parent : NULL_ENTITY;
        while (ancestor != NULL_ENTITY && !hidden.count(ancestor)) {
            const Transform* ancestorTransform = registry->findComponent<Transform>(ancestor);
            ancestor = ancestorTransform ? ancestorTransform->parent : NULL_ENTITY;
        }
        if (ancestor != NULL_ENTITY) {
            transform->visible = true;
        }
    }
}

// tracks encoded without keys, and the ones a file marks pending
thread_local const EntityRegistry* savingRegistry = nullptr;
thread_local const std::unordered_set<Entity>* savingModelTracks = nullptr;
thread_local const std::unordered_set<Entity>* savingPendingTracks = nullptr;

const std::unordered_set<Entity>* getSavingModelTracks(const EntityRegistry* registry) {
    return registry == savingRegistry ? savingModelTracks : nullptr;
}

const std::unordered_set<Entity>* getSavingPendingTracks(const EntityRegistry* registry) {
    return registry == savingRegistry ? savingPendingTracks : nullptr;
}

// what the scene's own entities and overrides refer to
thread_local const std::unordered_set<Entity>* savingReferences = nullptr;

void addReferences(EntityRegistry* registry, Entity entity, const editor::ComponentMask* overrides, std::unordered_set<Entity>& references) {
    for (editor::ComponentType type : editor::Catalog::findComponents(registry, entity)) {
        if (overrides && (*overrides & editor::Catalog::componentTypeToMask(type)).none()) continue;
        for (const auto& [name, property] : editor::Catalog::findEntityProperties(registry, entity, type)) {
            if (!property.ref) continue;
            if (property.type == editor::PropertyType::Entity) {
                references.insert(*static_cast<const Entity*>(property.ref));
            } else if (property.type == editor::PropertyType::EntityReference) {
                const EntityReference* reference = static_cast<const EntityReference*>(property.ref);
                if (reference->sceneId == 0) references.insert(reference->entity);
            } else if (property.type == editor::PropertyType::Texture) {
                references.insert(editor::CameraTextureLink::parse(static_cast<const Texture*>(property.ref)->getId()));
            }
        }
    }
}

std::unordered_set<Entity> getSceneReferences(const editor::Project* project, const editor::SceneProject* sceneProject) {
    std::unordered_set<Entity> references;
    const auto bundles = project->getEntityBundles(sceneProject->id);
    if (bundles.empty()) return references;

    std::unordered_set<Entity> members;
    for (const auto& [path, bundle] : bundles) {
        for (const auto& instance : bundle->instances.at(sceneProject->id)) {
            for (const auto& member : instance.members) {
                members.insert(member.localEntity);
            }
            for (const auto& [entity, mask] : instance.overrides) {
                addReferences(sceneProject->scene, entity, &mask, references);
            }
        }
    }
    for (Entity entity : sceneProject->entities) {
        if (!members.count(entity)) addReferences(sceneProject->scene, entity, nullptr, references);
    }
    references.insert(sceneProject->mainCamera);
    references.insert(sceneProject->unselectableEntities.begin(), sceneProject->unselectableEntities.end());
    return references;
}

// their ids, in a scene file only the ones it refers to; nested instances inside their root
YAML::Node encodeBundleMembers(const EntityRegistry* registry, const editor::Project* project, uint32_t sceneId, Entity rootEntity) {
    YAML::Node membersNode;
    if (!registry->getSignature(rootEntity).test(registry->getComponentId<BundleComponent>())) return membersNode;

    const editor::EntityBundle* bundle = project->getEntityBundle(registry->getComponent<BundleComponent>(rootEntity).path);
    const editor::EntityBundle::Instance* instance = bundle ? bundle->getInstance(sceneId, rootEntity) : nullptr;
    if (!instance) return membersNode;

    for (const auto& member : instance->members) {
        YAML::Node entry;
        entry["registryEntity"] = member.registryEntity;
        if (!savingReferences || savingReferences->count(member.localEntity)) {
            entry["entity"] = member.localEntity;
        }
        YAML::Node nestedNode = encodeBundleMembers(registry, project, sceneId, member.localEntity);
        if (nestedNode.size() > 0) {
            entry["bundleMembers"] = nestedNode;
        }
        if (entry.size() > 1) {
            membersNode.push_back(entry);
        }
    }
    return membersNode;
}

} // namespace

// An override keeps only the model's file when the nodes are built by the load, which is
// the case unless they were made in the editor and are saved with the scene
static YAML::Node encodeOverrideComponents(Entity entity, const EntityRegistry* registry, Signature signature, const editor::SceneProject* sceneProject) {
    YAML::Node components = editor::Stream::encodeComponents(entity, registry, signature);
    if (signature.test(registry->getComponentId<ModelComponent>())) {
        ModelComponent model = registry->getComponent<ModelComponent>(entity);
        const bool onlyFile = !editor::ProjectUtils::hasTrackedModelEntities(sceneProject->scene, model, sceneProject->entities);
        if (onlyFile || editor::ProjectUtils::removeUntrackedModelNodes(model, sceneProject->entities)) {
            components[editor::Catalog::getComponentName(editor::ComponentType::ModelComponent, true)] = editor::Stream::encodeModelComponent(model, onlyFile, getSavingPendingTracks(registry));
        }
    }
    return components;
}

YAML::Node editor::Stream::encodeSceneProject(const Project* project, const SceneProject* sceneProject) {
    YAML::Node root;
    root["id"] = sceneProject->id;
    root["name"] = sceneProject->name;
    root["scene"] = encodeScene(sceneProject->scene);
    root["sceneType"] = sceneTypeToString(sceneProject->sceneType);
    root["mainCamera"] = sceneProject->mainCamera;
    root["visibilityInherited"] = true;

    YAML::Node maxValuesNode;
    maxValuesNode["maxSubmeshes"] = sceneProject->maxValues.maxSubmeshes;
    maxValuesNode["maxTilemapTilesRect"] = sceneProject->maxValues.maxTilemapTilesRect;
    maxValuesNode["maxTilemapTiles"] = sceneProject->maxValues.maxTilemapTiles;
    maxValuesNode["maxTilemapFrames"] = sceneProject->maxValues.maxTilemapFrames;
    maxValuesNode["maxExternalBuffers"] = sceneProject->maxValues.maxExternalBuffers;
    maxValuesNode["maxSpriteFrames"] = sceneProject->maxValues.maxSpriteFrames;
    maxValuesNode["maxSpriteAnimationFrames"] = sceneProject->maxValues.maxSpriteAnimationFrames;
    maxValuesNode["maxContainerBoxes"] = sceneProject->maxValues.maxContainerBoxes;
    maxValuesNode["maxBones"] = sceneProject->maxValues.maxBones;
    maxValuesNode["maxShapes2D"] = sceneProject->maxValues.maxShapes2D;
    maxValuesNode["maxShapePoints2D"] = sceneProject->maxValues.maxShapePoints2D;
    maxValuesNode["maxShapes3D"] = sceneProject->maxValues.maxShapes3D;
    maxValuesNode["maxShapeVertices3D"] = sceneProject->maxValues.maxShapeVertices3D;
    maxValuesNode["maxShapeIndices3D"] = sceneProject->maxValues.maxShapeIndices3D;
    root["maxValues"] = maxValuesNode;

    YAML::Node shaderKeysNode = encodeShaderKeys(sceneProject->shaderKeys);
    if (shaderKeysNode.size()) {
        root["shaderKeys"] = shaderKeysNode;
    }

    if (!sceneProject->childScenes.empty()) {
        YAML::Node childScenesNode;
        for (const ChildSceneRef& childSceneRef : sceneProject->childScenes) {
            YAML::Node childSceneNode;
            childSceneNode["id"] = childSceneRef.id;
            childSceneNode["startActive"] = childSceneRef.startActive;
            childScenesNode.push_back(childSceneNode);
        }
        root["childScenes"] = childScenesNode;
    }

    if (!sceneProject->cppScripts.empty()) {
        YAML::Node scriptsNode;
        for (const auto& script : sceneProject->cppScripts) {
            YAML::Node scriptNode;
            scriptNode["path"] = script.path.generic_string();
            if (!script.headerPath.empty()) {
                scriptNode["headerPath"] = script.headerPath.generic_string();
            }
            if (!script.className.empty()) {
                scriptNode["className"] = script.className;
            }

            if (!script.properties.empty()) {
                YAML::Node propertiesNode;
                for (const auto& prop : script.properties) {
                    YAML::Node propNode;
                    propNode["name"] = prop.name;
                    propNode["isPtr"] = prop.isPtr;
                    if (!prop.ptrTypeName.empty()) {
                        propNode["ptrTypeName"] = prop.ptrTypeName;
                    }
                    if (prop.isButton) {
                        propNode["isButton"] = true;
                    }
                    propertiesNode.push_back(propNode);
                }
                scriptNode["properties"] = propertiesNode;
            }

            scriptsNode.push_back(scriptNode);
        }
        root["cppScripts"] = scriptsNode;
    }

    if (!sceneProject->bundles.empty()) {
        YAML::Node bundlesNode;
        for (const auto& bundle : sceneProject->bundles) {
            bundlesNode.push_back(bundle.bundlePath.generic_string());
        }
        root["bundles"] = bundlesNode;
    }

    if (!sceneProject->imports.empty()) {
        YAML::Node importsNode;
        for (const auto& [path, id] : sceneProject->imports) {
            importsNode[path] = id;
        }
        root["imports"] = importsNode;
    }

    std::unordered_set<Entity> pendingTracks;
    std::unordered_set<Entity> modelTracks;
    if (project) {
        modelTracks = getModelBackedTracks(sceneProject->scene, &pendingTracks);
        // a bundle member keeps its keys, in its file and overrides
        for (auto it = modelTracks.begin(); it != modelTracks.end();) {
            it = project->findEntityBundlePathFor(sceneProject->id, *it).empty() ? std::next(it) : modelTracks.erase(it);
        }
        for (auto it = pendingTracks.begin(); it != pendingTracks.end();) {
            it = project->findEntityBundlePathFor(sceneProject->id, *it).empty() ? std::next(it) : pendingTracks.erase(it);
        }
    } else {
        // Play's snapshot has no project, it keeps all keys and the flags in memory
        auto tracks = sceneProject->scene->getComponentArray<KeyframeTracksComponent>();
        for (size_t i = 0; i < tracks->size(); i++) {
            modelTracks.insert(tracks->getEntity(i));
        }
    }
    struct ModelTracksScope {
        ModelTracksScope(const EntityRegistry* registry, const std::unordered_set<Entity>* tracks, const std::unordered_set<Entity>* pending) {
            savingRegistry = registry;
            savingModelTracks = tracks;
            savingPendingTracks = pending;
        }
        ~ModelTracksScope() {
            savingRegistry = nullptr;
            savingModelTracks = nullptr;
            savingPendingTracks = nullptr;
            savingReferences = nullptr;
        }
    } modelTracksScope(sceneProject->scene, &modelTracks, project ? &pendingTracks : nullptr);

    std::unordered_set<Entity> references;
    if (project) {
        references = getSceneReferences(project, sceneProject);
        savingReferences = &references;
    }

    // filled in place, as an assignment copies the list of all nodes
    YAML::Node entitiesNode = root["entities"];
    for (Entity entity : sceneProject->entities) {
        // Skip bundle children (they are stored in the bundle file)
        if (project) {
            fs::path bundlePath = project->findEntityBundlePathFor(sceneProject->id, entity);
            if (!bundlePath.empty()) {
                const EntityBundle* bundle = project->getEntityBundle(bundlePath);
                if (bundle && bundle->getRootEntity(sceneProject->id, entity) != entity) {
                    continue;
                }
            }
        }

        if (Transform* transform = sceneProject->scene->findComponent<Transform>(entity)) {
            if (transform->parent == NULL_ENTITY) {
                entitiesNode.push_back(encodeEntity(entity, sceneProject->scene, project, sceneProject));
            }
        }else{
            entitiesNode.push_back(encodeEntity(entity, sceneProject->scene, project, sceneProject));
        }
    }

    if (!entitiesNode.IsDefined()) {
        root["entities"] = YAML::Node();
    }

    for (Entity entity : sceneProject->unselectableEntities) {
        if (sceneProject->scene->isEntityCreated(entity)) {
            root["unselectableEntities"].push_back(entity);
        }
    }

    return root;
}

void editor::Stream::decodeSceneProject(SceneProject* sceneProject, const YAML::Node& node, bool loadScene) {
    if (node["id"]) sceneProject->id = node["id"].as<uint32_t>();
    if (node["name"]) sceneProject->name = node["name"].as<std::string>();
    if (loadScene){
        if (node["scene"]) sceneProject->scene = decodeScene(sceneProject->scene, node["scene"]);
    }
    if (node["sceneType"]) sceneProject->sceneType = stringToSceneType(node["sceneType"].as<std::string>());
    if (node["mainCamera"]) sceneProject->mainCamera = node["mainCamera"].as<Entity>();

    sceneProject->maxValues = {};
    if (node["maxValues"]) {
        const YAML::Node& maxValuesNode = node["maxValues"];
        if (maxValuesNode["maxSubmeshes"]) sceneProject->maxValues.maxSubmeshes = maxValuesNode["maxSubmeshes"].as<unsigned int>();
        if (maxValuesNode["maxTilemapTilesRect"]) sceneProject->maxValues.maxTilemapTilesRect = maxValuesNode["maxTilemapTilesRect"].as<unsigned int>();
        if (maxValuesNode["maxTilemapTiles"]) sceneProject->maxValues.maxTilemapTiles = maxValuesNode["maxTilemapTiles"].as<unsigned int>();
        if (maxValuesNode["maxTilemapFrames"]) sceneProject->maxValues.maxTilemapFrames = maxValuesNode["maxTilemapFrames"].as<unsigned int>();
        if (maxValuesNode["maxExternalBuffers"]) sceneProject->maxValues.maxExternalBuffers = maxValuesNode["maxExternalBuffers"].as<unsigned int>();
        if (maxValuesNode["maxSpriteFrames"]) sceneProject->maxValues.maxSpriteFrames = maxValuesNode["maxSpriteFrames"].as<unsigned int>();
        if (maxValuesNode["maxSpriteAnimationFrames"]) sceneProject->maxValues.maxSpriteAnimationFrames = maxValuesNode["maxSpriteAnimationFrames"].as<unsigned int>();
        if (maxValuesNode["maxContainerBoxes"]) sceneProject->maxValues.maxContainerBoxes = maxValuesNode["maxContainerBoxes"].as<unsigned int>();
        if (maxValuesNode["maxBones"]) sceneProject->maxValues.maxBones = maxValuesNode["maxBones"].as<unsigned int>();
        if (maxValuesNode["maxShapes2D"]) sceneProject->maxValues.maxShapes2D = maxValuesNode["maxShapes2D"].as<unsigned int>();
        if (maxValuesNode["maxShapePoints2D"]) sceneProject->maxValues.maxShapePoints2D = maxValuesNode["maxShapePoints2D"].as<unsigned int>();
        if (maxValuesNode["maxShapes3D"]) sceneProject->maxValues.maxShapes3D = maxValuesNode["maxShapes3D"].as<unsigned int>();
        if (maxValuesNode["maxShapeVertices3D"]) sceneProject->maxValues.maxShapeVertices3D = maxValuesNode["maxShapeVertices3D"].as<unsigned int>();
        if (maxValuesNode["maxShapeIndices3D"]) sceneProject->maxValues.maxShapeIndices3D = maxValuesNode["maxShapeIndices3D"].as<unsigned int>();
    }

    sceneProject->shaderKeys.clear();
    for (ShaderKey key : decodeShaderKeys(node["shaderKeys"])) {
        sceneProject->shaderKeys.insert(key);
    }

    sceneProject->childScenes.clear();
    if (node["childScenes"]) {
        for (const auto& childSceneNode : node["childScenes"]) {
            ChildSceneRef childSceneRef;
            if (!childSceneNode.IsMap() || !childSceneNode["id"]) {
                continue;
            }

            childSceneRef.id = childSceneNode["id"].as<uint32_t>();
            if (childSceneNode["startActive"]) {
                childSceneRef.startActive = childSceneNode["startActive"].as<bool>();
            }
            sceneProject->childScenes.push_back(childSceneRef);
        }
    }

    sceneProject->cppScripts.clear();
    if (node["cppScripts"]) {
        for (const auto& scriptNode : node["cppScripts"]) {
            SceneScriptSource script;

            if (scriptNode["path"]) {
                script.path = fs::path(genericScriptPath(scriptNode["path"].as<std::string>()));
            }
            if (scriptNode["headerPath"]) {
                script.headerPath = fs::path(genericScriptPath(scriptNode["headerPath"].as<std::string>()));
            }
            if (scriptNode["className"]) {
                script.className = scriptNode["className"].as<std::string>();
            }
            if (scriptNode["properties"]) {
                for (const auto& propNode : scriptNode["properties"]) {
                    ScriptPropertyInfo prop;
                    if (propNode["name"]) {
                        prop.name = propNode["name"].as<std::string>();
                    }
                    if (propNode["isPtr"]) {
                        prop.isPtr = propNode["isPtr"].as<bool>();
                    }
                    if (propNode["ptrTypeName"]) {
                        prop.ptrTypeName = propNode["ptrTypeName"].as<std::string>();
                    }
                    if (propNode["isButton"]) {
                        prop.isButton = propNode["isButton"].as<bool>();
                    }
                    script.properties.push_back(prop);
                }
            }

            sceneProject->cppScripts.push_back(script);
        }
    } else if (node["cppScriptPaths"]) {
        for (const auto& pathNode : node["cppScriptPaths"]) {
            SceneScriptSource script;
            script.path = fs::path(genericScriptPath(pathNode.as<std::string>()));
            sceneProject->cppScripts.push_back(script);
        }
    }

    sceneProject->bundles.clear();
    if (node["bundles"]) {
        for (const auto& pathNode : node["bundles"]) {
            BundleSceneInfo info;
            info.bundlePath = pathNode.as<std::string>();
            info.functionName = Factory::bundleToFunctionName(info.bundlePath);
            sceneProject->bundles.push_back(std::move(info));
        }
    }

    sceneProject->imports.clear();
    if (node["imports"] && node["imports"].IsMap()) {
        for (const auto& entry : node["imports"]) {
            sceneProject->imports[entry.first.as<std::string>()] = entry.second.as<std::string>();
        }
    }

    sceneProject->unselectableEntities.clear();
    for (const auto& entityNode : node["unselectableEntities"]) {
        sceneProject->unselectableEntities.insert(entityNode.as<Entity>());
    }
}

namespace {

// Only the keys that hold entity nodes: a component carries entity ids of its own, a model's
// bones for one, and those are not ids this scene hands out.
void collectSerializedEntities(const YAML::Node& entityNode, std::unordered_set<Entity>& ids) {
    if (!entityNode || !entityNode.IsMap())
        return;

    if (entityNode["entity"]) {
        ids.insert(entityNode["entity"].as<Entity>());
    }

    if (entityNode["children"] && entityNode["children"].IsSequence()) {
        for (const auto& child : entityNode["children"]) {
            collectSerializedEntities(child, ids);
        }
    }

    // the scene entities an instance keeps under its bundle root, stored nowhere else
    if (entityNode["bundleLocalEntities"] && entityNode["bundleLocalEntities"].IsSequence()) {
        for (const auto& local : entityNode["bundleLocalEntities"]) {
            collectSerializedEntities(local, ids);
        }
    }

    if (entityNode["bundleMembers"] && entityNode["bundleMembers"].IsSequence()) {
        for (const auto& member : entityNode["bundleMembers"]) {
            collectSerializedEntities(member, ids);
        }
    }
}

// scene ids not decoded yet, which bundle members decoded first leave free
thread_local const EntityRegistry* pendingSceneRegistry = nullptr;
thread_local std::unordered_set<Entity>* pendingSceneEntities = nullptr;

}

void editor::Stream::decodeSceneProjectEntities(Project* project, SceneProject* sceneProject, const YAML::Node& node){
    sceneProject->entities.clear();
    sceneProject->selectedEntities.clear();

    auto entitiesNode = node["entities"];

    // a bundle instance is rebuilt as the root holding it is decoded, so its members draw from
    // the allocator while entities further down the file are still waiting to be recreated
    std::unordered_set<Entity> sceneIds;
    for (const auto& entityNode : entitiesNode){
        collectSerializedEntities(entityNode, sceneIds);
    }
    Entity lastEntity = NULL_ENTITY;
    for (Entity id : sceneIds){
        lastEntity = std::max(lastEntity, id);
    }
    sceneProject->scene->setLastEntity(lastEntity);

    struct PendingScope {
        PendingScope(const EntityRegistry* registry, std::unordered_set<Entity>* ids) {
            pendingSceneRegistry = registry;
            pendingSceneEntities = ids;
        }
        ~PendingScope() {
            pendingSceneRegistry = nullptr;
            pendingSceneEntities = nullptr;
        }
    } pendingScope(sceneProject->scene, &sceneIds);

    for (const auto& entityNode : entitiesNode){
        decodeEntity(entityNode, sceneProject->scene, &sceneProject->entities, project, sceneProject);
    }

    if (!node["visibilityInherited"]) {
        // a bundle member's Transform comes from its bundle file, already migrated by its own
        // marker, unless this scene overrides it
        std::unordered_set<Entity> bundleMembers;
        const size_t transformBit = static_cast<size_t>(ComponentType::Transform);
        for (const auto& [path, bundle] : project->getEntityBundles(sceneProject->id)) {
            for (const auto& instance : bundle->instances.at(sceneProject->id)) {
                for (const auto& member : instance.members) {
                    auto overrideIt = instance.overrides.find(member.localEntity);
                    if (overrideIt == instance.overrides.end() || !overrideIt->second.test(transformBit)) {
                        bundleMembers.insert(member.localEntity);
                    }
                }
            }
        }
        showChildrenOfHiddenEntities(sceneProject->scene, sceneProject->entities, bundleMembers);
    }

    CameraTextureLink::resolve(sceneProject->scene);
}

YAML::Node editor::Stream::encodeEditorCamera(Camera* camera, float zoom, float walkSpeedOffset) {
    if (!camera) return YAML::Node();
    Entity camEntity = camera->getEntity();
    Scene* scene = camera->getScene();
    CameraComponent& camComp = scene->getComponent<CameraComponent>(camEntity);
    Transform& camTransform = scene->getComponent<Transform>(camEntity);
    YAML::Node camNode;
    camNode["type"] = cameraTypeToString(camComp.type);
    encodeFiniteVector3(camNode, "target", camComp.target);
    encodeFiniteVector3(camNode, "up", camComp.up);
    encodePositiveFinite(camNode, "yfov", camComp.yfov);
    encodePositiveFinite(camNode, "aspect", camComp.aspect);
    encodeFinite(camNode, "nearClip", camComp.nearClip);
    encodeFinite(camNode, "farClip", camComp.farClip);
    encodeFiniteVector3(camNode, "position", camTransform.position);
    encodePositiveFinite(camNode, "zoom", zoom);
    if (walkSpeedOffset != 0.0f) {
        encodeFinite(camNode, "walkSpeed", walkSpeedOffset);
    }
    return camNode;
}

void editor::Stream::decodeEditorCamera(Camera* camera, const YAML::Node& node, float& zoom, float& walkSpeedOffset) {
    zoom = 0.0f;
    walkSpeedOffset = 0.0f;
    if (!camera || !node) return;
    Entity camEntity = camera->getEntity();
    Scene* scene = camera->getScene();
    CameraComponent& camComp = scene->getComponent<CameraComponent>(camEntity);
    Transform& camTransform = scene->getComponent<Transform>(camEntity);
    // saved while the scene had another type
    if (node["type"] && stringToCameraType(node["type"].as<std::string>()) != camComp.type) return;
    camComp.target = decodeFiniteVector3(node["target"], camComp.target);
    camComp.up = decodeFiniteVector3(node["up"], camComp.up);
    camComp.yfov = std::clamp(decodePositiveFinite(node["yfov"], camComp.yfov), Angle::degToRad(MIN_EDITOR_CAMERA_FOV), Angle::degToRad(MAX_EDITOR_CAMERA_FOV));
    camComp.aspect = decodePositiveFinite(node["aspect"], camComp.aspect);
    camComp.nearClip = decodeFinite(node["nearClip"], camComp.nearClip);
    camComp.farClip = decodeFinite(node["farClip"], camComp.farClip);
    camTransform.position = decodeFiniteVector3(node["position"], camTransform.position);
    camComp.needUpdate = true;
    if (node["zoom"]) {
        float decodedZoom = decodeFinite(node["zoom"], 0.0f);
        if (decodedZoom > 0.0f) {
            zoom = decodedZoom;
        }
    }
    walkSpeedOffset = decodeFinite(node["walkSpeed"], 0.0f);
}

YAML::Node editor::Stream::encodeScene(Scene* scene) {
    YAML::Node sceneNode;

    sceneNode["backgroundColor"] = encodeVector4(scene->getBackgroundColor());
    sceneNode["shadowQuality"] = shadowQualityToString(scene->getShadowQuality());
    sceneNode["clusteredLighting"] = scene->isClusteredLighting();
    sceneNode["computeSkinning"] = scene->isComputeSkinning();
    sceneNode["meshLodEnabled"] = scene->isMeshLodEnabled();
    sceneNode["meshLodThreshold"] = scene->getMeshLodThreshold();
    sceneNode["depthPrepassEnabled"] = scene->isDepthPrepassEnabled();
    sceneNode["lightState"] = lightStateToString(scene->getLightState());
    sceneNode["globalIlluminationIntensity"] = scene->getGlobalIlluminationIntensity();
    sceneNode["globalIlluminationColor"] = encodeVector3(scene->getGlobalIlluminationColor());
    sceneNode["skyLightingIntensity"] = scene->getSkyLightingIntensity();
    sceneNode["skyLightingColor"] = encodeVector3(scene->getSkyLightingColor());
    sceneNode["ambientLight2DIntensity"] = scene->getAmbientLight2DIntensity();
    sceneNode["ambientLight2DColor"] = encodeVector3(scene->getAmbientLight2DColor());
    sceneNode["shadow2DQuality"] = shadowQualityToString(scene->getShadow2DQuality());
    sceneNode["gtaoEnabled"] = scene->isGTAOEnabled();
    sceneNode["gtaoRadius"] = scene->getGTAORadius();
    sceneNode["gtaoIntensity"] = scene->getGTAOIntensity();
    sceneNode["gtaoThinOccluders"] = scene->getGTAOThinOccluders();
    sceneNode["gtaoHalfResolution"] = scene->isGTAOHalfResolution();
    sceneNode["ssrEnabled"] = scene->isSSREnabled();
    sceneNode["ssrMaxDistance"] = scene->getSSRMaxDistance();
    sceneNode["ssrThickness"] = scene->getSSRThickness();
    sceneNode["ssrMaxSteps"] = scene->getSSRMaxSteps();
    sceneNode["ssrIntensity"] = scene->getSSRIntensity();
    sceneNode["ssrBlur"] = scene->getSSRBlur();
    sceneNode["bloomEnabled"] = scene->isBloomEnabled();
    sceneNode["bloomThreshold"] = scene->getBloomThreshold();
    sceneNode["bloomKnee"] = scene->getBloomKnee();
    sceneNode["bloomIntensity"] = scene->getBloomIntensity();
    sceneNode["bloomRadius"] = scene->getBloomRadius();
    sceneNode["hdrEnabled"] = scene->isHDREnabled();
    sceneNode["exposure"] = scene->getExposure();
    sceneNode["gtaoFilterPath"] = filterPathToString(scene->getGTAOFilterPath());
    sceneNode["bloomFilterPath"] = filterPathToString(scene->getBloomFilterPath());
    sceneNode["toneMapping"] = toneMappingToString(scene->getToneMapping());
    sceneNode["gravity2D"] = encodeVector2(scene->getGravity2D());
    sceneNode["gravity3D"] = encodeVector3(scene->getGravity3D());
    if (scene->isWind2DEnabled())
        sceneNode["wind2DEnabled"] = true;
    if (scene->getWind2DVelocity() != Vector2(0.0f, 0.0f))
        sceneNode["wind2DVelocity"] = encodeVector2(scene->getWind2DVelocity());
    if (!scene->getShaderParameterDefaults().empty())
        sceneNode["shaderParameters"] = encodeShaderUniforms(scene->getShaderParameterDefaults());
    sceneNode["fixedResolutionEnabled"] = scene->isFixedResolutionEnabled();
    sceneNode["fixedResolutionWidth"] = scene->getFixedResolutionWidth();
    sceneNode["fixedResolutionHeight"] = scene->getFixedResolutionHeight();
    sceneNode["fixedResolutionFilter"] = textureFilterToString(scene->getFixedResolutionFilter());
    if (scene->isFixedResolutionIntegerScale())
        sceneNode["fixedResolutionIntegerScale"] = true;
    if (scene->isFixedResolutionSmoothScroll())
        sceneNode["fixedResolutionSmoothScroll"] = true;
    if (scene->getFixedResolutionScale() > 0)
        sceneNode["fixedResolutionScale"] = scene->getFixedResolutionScale();
    sceneNode["enableUIEvents"] = uiEventStateToString(scene->getEnableUIEvents());

    if (!scene->getDefaultMeshShader().empty())
        sceneNode["defaultMeshShader"] = scene->getDefaultMeshShader();
    if (!scene->getDefaultUIShader().empty())
        sceneNode["defaultUIShader"] = scene->getDefaultUIShader();
    if (!scene->getDefaultSkyShader().empty())
        sceneNode["defaultSkyShader"] = scene->getDefaultSkyShader();
    if (!scene->getDefaultPointsShader().empty())
        sceneNode["defaultPointsShader"] = scene->getDefaultPointsShader();
    if (!scene->getDefaultLinesShader().empty())
        sceneNode["defaultLinesShader"] = scene->getDefaultLinesShader();
    if (!scene->getDefaultWaterShader().empty())
        sceneNode["defaultWaterShader"] = scene->getDefaultWaterShader();

    for (const auto& [type, key] : defaultShaderUniformKeys) {
        const ShaderUniformValues& values = scene->getDefaultShaderUniforms(type);
        if (!values.empty())
            sceneNode[key] = encodeShaderUniforms(values);
    }

    for (const PostProcessPass& pass : scene->getPostProcessPasses()) {
        YAML::Node passNode;
        passNode["shader"] = pass.shader;
        passNode["enabled"] = pass.enabled;
        if (!pass.uniforms.empty())
            passNode["uniforms"] = encodeShaderUniforms(pass.uniforms);
        encodeShaderTextures(passNode, "textures", pass.textures);
        sceneNode["postProcess"].push_back(passNode);
    }

    return sceneNode;
}

Scene* editor::Stream::decodeScene(Scene* scene, const YAML::Node& node) {
    if (!scene){
        scene = new Scene();
    }

    if (node["backgroundColor"]) {
        scene->setBackgroundColor(decodeVector4(node["backgroundColor"]));
    }

    if (node["shadowQuality"]) {
        scene->setShadowQuality(stringToShadowQuality(node["shadowQuality"].as<std::string>()));
    }
    if (node["clusteredLighting"]) {
        scene->setClusteredLighting(node["clusteredLighting"].as<bool>());
    }
    if (node["computeSkinning"]) {
        scene->setComputeSkinning(node["computeSkinning"].as<bool>());
    }
    if (node["meshLodEnabled"]) {
        scene->setMeshLodEnabled(node["meshLodEnabled"].as<bool>());
    }
    if (node["meshLodThreshold"]) {
        scene->setMeshLodThreshold(decodeFinite(node["meshLodThreshold"], scene->getMeshLodThreshold()));
    }
    if (node["depthPrepassEnabled"]) {
        scene->setDepthPrepassEnabled(node["depthPrepassEnabled"].as<bool>());
    }

    if (node["lightState"]) {
        scene->setLightState(stringToLightState(node["lightState"].as<std::string>()));
    }

    if (node["globalIlluminationIntensity"] && node["globalIlluminationColor"]) {
        scene->setGlobalIllumination(
            node["globalIlluminationIntensity"].as<float>(),
            decodeVector3(node["globalIlluminationColor"])
        );
    } else if (node["globalIlluminationIntensity"]) {
        scene->setGlobalIllumination(node["globalIlluminationIntensity"].as<float>());
    } else if (node["globalIlluminationColor"]) {
        scene->setGlobalIllumination(decodeVector3(node["globalIlluminationColor"]));
    }

    if (node["skyLightingIntensity"]) {
        scene->setSkyLighting(decodeFinite(node["skyLightingIntensity"], scene->getSkyLightingIntensity()));
    }
    if (node["skyLightingColor"]) {
        scene->setSkyLighting(decodeFiniteVector3(node["skyLightingColor"], scene->getSkyLightingColor()));
    }

    if (node["ambientLight2DIntensity"] && node["ambientLight2DColor"]) {
        scene->setAmbientLight2D(
            node["ambientLight2DIntensity"].as<float>(),
            decodeVector3(node["ambientLight2DColor"])
        );
    } else if (node["ambientLight2DIntensity"]) {
        scene->setAmbientLight2D(node["ambientLight2DIntensity"].as<float>());
    } else if (node["ambientLight2DColor"]) {
        scene->setAmbientLight2D(decodeVector3(node["ambientLight2DColor"]));
    }

    if (node["shadow2DQuality"]) {
        scene->setShadow2DQuality(stringToShadowQuality(node["shadow2DQuality"].as<std::string>()));
    }

    // older scenes saved ssao* keys, read until a later version
    auto gtaoNode = [&node](const char* key, const char* oldKey){ return node[key] ? node[key] : node[oldKey]; };
    if (auto value = gtaoNode("gtaoEnabled", "ssaoEnabled")) {
        scene->setGTAOEnabled(value.as<bool>());
    }
    if (auto value = gtaoNode("gtaoRadius", "ssaoRadius")) {
        scene->setGTAORadius(value.as<float>());
    }
    if (auto value = gtaoNode("gtaoIntensity", "ssaoIntensity")) {
        scene->setGTAOIntensity(value.as<float>());
    }
    if (node["gtaoThinOccluders"]) {
        scene->setGTAOThinOccluders(node["gtaoThinOccluders"].as<float>());
    }
    if (auto value = gtaoNode("gtaoHalfResolution", "ssaoHalfResolution")) {
        scene->setGTAOHalfResolution(value.as<bool>());
    }
    if (node["ssrEnabled"]) {
        scene->setSSREnabled(node["ssrEnabled"].as<bool>());
    }
    if (node["ssrMaxDistance"]) {
        scene->setSSRMaxDistance(node["ssrMaxDistance"].as<float>());
    }
    if (node["ssrThickness"]) {
        scene->setSSRThickness(node["ssrThickness"].as<float>());
    }
    if (node["ssrMaxSteps"]) {
        scene->setSSRMaxSteps(node["ssrMaxSteps"].as<int>());
    }
    if (node["ssrIntensity"]) {
        scene->setSSRIntensity(node["ssrIntensity"].as<float>());
    }
    if (node["ssrBlur"]) {
        scene->setSSRBlur(node["ssrBlur"].as<float>());
    }
    if (node["bloomEnabled"]) {
        scene->setBloomEnabled(node["bloomEnabled"].as<bool>());
    }
    if (node["bloomThreshold"]) {
        scene->setBloomThreshold(node["bloomThreshold"].as<float>());
    }
    if (node["bloomKnee"]) {
        scene->setBloomKnee(node["bloomKnee"].as<float>());
    }
    if (node["bloomIntensity"]) {
        scene->setBloomIntensity(node["bloomIntensity"].as<float>());
    }
    if (node["bloomRadius"]) {
        scene->setBloomRadius(node["bloomRadius"].as<float>());
    }
    if (node["hdrEnabled"]) {
        scene->setHDREnabled(node["hdrEnabled"].as<bool>());
    }
    if (node["exposure"]) {
        scene->setExposure(node["exposure"].as<float>());
    }
    scene->setGTAOFilterPath(stringToFilterPath(node["gtaoFilterPath"].as<std::string>("auto")));
    scene->setBloomFilterPath(stringToFilterPath(node["bloomFilterPath"].as<std::string>("auto")));
    if (node["toneMapping"]) {
        scene->setToneMapping(stringToToneMapping(node["toneMapping"].as<std::string>()));
    }

    // absent key restores the engine default so decoding into a reused scene (play restore) is exact
    scene->setGravity2D(node["gravity2D"] ? decodeVector2(node["gravity2D"]) : Vector2(0.0f, -9.81f));
    scene->setGravity3D(node["gravity3D"] ? decodeVector3(node["gravity3D"]) : Vector3(0.0f, -9.81f, 0.0f));
    scene->setWind2DEnabled(node["wind2DEnabled"].as<bool>(false));
    scene->setWind2DVelocity(node["wind2DVelocity"] ? decodeVector2(node["wind2DVelocity"]) : Vector2(0.0f, 0.0f));
    // runtime values a Play session set go with the restore
    scene->setShaderParameterDefaults(decodeShaderUniforms(node["shaderParameters"]));
    scene->resetRuntimeShaderParameters();

    if (node["fixedResolutionEnabled"]) {
        scene->setFixedResolutionEnabled(node["fixedResolutionEnabled"].as<bool>());
    }
    if (node["fixedResolutionWidth"]) {
        scene->setFixedResolutionWidth(decodePixelSize(node["fixedResolutionWidth"]));
    }
    if (node["fixedResolutionHeight"]) {
        scene->setFixedResolutionHeight(decodePixelSize(node["fixedResolutionHeight"]));
    }
    if (node["fixedResolutionFilter"]) {
        scene->setFixedResolutionFilter(stringToTextureFilter(node["fixedResolutionFilter"].as<std::string>()));
    }
    scene->setFixedResolutionIntegerScale(node["fixedResolutionIntegerScale"] && node["fixedResolutionIntegerScale"].as<bool>());
    scene->setFixedResolutionSmoothScroll(node["fixedResolutionSmoothScroll"] && node["fixedResolutionSmoothScroll"].as<bool>());
    scene->setFixedResolutionScale(decodeFinite(node["fixedResolutionScale"], 0.0f));

    if (node["enableUIEvents"]) {
        scene->setEnableUIEvents(stringToUIEventState(node["enableUIEvents"].as<std::string>()));
    }

    // a v0.8.5 fork names no file, warned about until a later version
    auto shaderFile = [](const YAML::Node& value, const char* owner) {
        const std::string path = (value && value.IsScalar()) ? value.Scalar() : std::string();
        if (path.empty() || Util::isShaderFile(path))
            return path;
        Out::warning("%s shader fork '%s' is from v0.8.5 and no longer read; port it to a shader file", owner, path.c_str());
        return std::string();
    };

    // absent key clears the default so decoding into a reused scene (play restore) is exact
    scene->setDefaultMeshShader(shaderFile(node["defaultMeshShader"], "Scene default mesh"));
    scene->setDefaultUIShader(shaderFile(node["defaultUIShader"], "Scene default UI"));
    scene->setDefaultSkyShader(shaderFile(node["defaultSkyShader"], "Scene default sky"));
    scene->setDefaultPointsShader(shaderFile(node["defaultPointsShader"], "Scene default points"));
    scene->setDefaultLinesShader(shaderFile(node["defaultLinesShader"], "Scene default lines"));
    scene->setDefaultWaterShader(shaderFile(node["defaultWaterShader"], "Scene default water"));
    for (const auto& [type, key] : defaultShaderUniformKeys) {
        scene->setDefaultShaderUniforms(type, decodeShaderUniforms(node[key]));
    }

    // absent key clears the chain so decoding into a reused scene (play restore) is exact
    std::vector<PostProcessPass> postProcess;
    if (node["postProcess"]) {
        for (const auto& passNode : node["postProcess"]) {
            PostProcessPass pass;
            pass.shader = shaderFile(passNode["shader"], "Post-process pass");
            pass.enabled = passNode["enabled"] ? passNode["enabled"].as<bool>() : true;
            pass.uniforms = decodeShaderUniforms(passNode["uniforms"]);
            pass.textures = decodeShaderTextures(passNode["textures"]);
            postProcess.push_back(pass);
        }
    }
    scene->setPostProcessPasses(postProcess);

    return scene;
}

YAML::Node editor::Stream::encodeEntitySelection(const std::vector<Entity>& entities, const EntityRegistry* registry, const Project* project, const SceneProject* sceneProject) {
    if (entities.size() == 1) {
        YAML::Node entityNode = encodeEntity(entities[0], registry, project, sceneProject);
        entityNode["visibilityInherited"] = true;
        return entityNode;
    }

    YAML::Node bundleNode;
    bundleNode["type"] = "EntityBundle";
    bundleNode["visibilityInherited"] = true;
    YAML::Node membersNode(YAML::NodeType::Sequence);
    for (Entity entity : entities) {
        membersNode.push_back(encodeEntity(entity, registry, project, sceneProject));
    }
    bundleNode["members"] = membersNode;

    return bundleNode;
}

void editor::Stream::applyBundleMembers(YAML::Node bundleNode, const YAML::Node& membersNode) {
    std::unordered_map<Entity, Entity> memberIds;
    for (const auto& member : membersNode) {
        if (member["registryEntity"] && member["entity"]) {
            memberIds[member["registryEntity"].as<Entity>()] = member["entity"].as<Entity>();
        }
    }

    // the other members get new ids, theirs could be one of these
    auto apply = [&](auto&& self, YAML::Node node) -> void {
        auto id = node["entity"] ? memberIds.find(node["entity"].as<Entity>()) : memberIds.end();
        if (id == memberIds.end()) {
            node.remove("entity");
        } else {
            node["entity"] = id->second;
            if (pendingSceneEntities) pendingSceneEntities->erase(id->second);
        }
        for (const char* list : {"members", "children"}) {
            if (!node[list] || !node[list].IsSequence()) continue;
            for (YAML::Node child : node[list]) {
                self(self, child);
            }
        }
    };
    if (!memberIds.empty()) {
        apply(apply, bundleNode);
    }
}

std::vector<Entity> editor::Stream::decodeEntitySelection(const YAML::Node& entityNode, EntityRegistry* registry, std::vector<Entity>* entities, Project* project, SceneProject* sceneProject, Entity parent, bool createNewIfExists, std::unordered_map<Entity, Entity>* entityRemap) {
    if (!entityNode || !entityNode.IsMap()) {
        return {};
    }

    std::vector<Entity> allEntities;
    if (entityNode["members"] && entityNode["members"].IsSequence()) {
        for (const auto& memberNode : entityNode["members"]) {
            std::vector<Entity> memberEntities = decodeEntity(memberNode, registry, entities, project, sceneProject, parent, createNewIfExists, false, entityRemap);
            allEntities.insert(allEntities.end(), memberEntities.begin(), memberEntities.end());
        }
    } else {
        allEntities = decodeEntity(entityNode, registry, entities, project, sceneProject, parent, createNewIfExists, false, entityRemap);
    }

    if (!entityNode["visibilityInherited"]) {
        showChildrenOfHiddenEntities(registry, allEntities);
    }
    return allEntities;
}

YAML::Node editor::Stream::encodeEntity(const Entity entity, const EntityRegistry* registry,
        const Project* project, const SceneProject* sceneProject) {
    return encodeEntity(entity, registry, project, sceneProject, false);
}

YAML::Node editor::Stream::encodeEntity(const Entity entity, const EntityRegistry* registry,
        const Project* project, const SceneProject* sceneProject, bool ignoreContainingBundle) {
    std::map<Entity, YAML::Node> entityNodes;

    auto importedBundlePath = [&](Entity candidate) {
        fs::path path;
        if (!project || !sceneProject) {
            return path;
        }
        Signature signature = registry->getSignature(candidate);
        if (!signature.test(registry->getComponentId<BundleComponent>())) {
            return path;
        }
        const BundleComponent& component = registry->getComponent<BundleComponent>(candidate);
        const EntityBundle* bundle = project->getEntityBundle(component.path);
        const EntityBundle::Instance* instance = bundle ?
            bundle->getInstance(sceneProject->id, candidate) : nullptr;
        if (instance && instance->rootEntity == candidate) {
            path = component.path;
        }
        return path;
    };

    bool hasCurrentEntity = !sceneProject ||
        std::find(sceneProject->entities.begin(), sceneProject->entities.end(), entity) != sceneProject->entities.end();

    if (hasCurrentEntity) {
        fs::path currentBundlePath = ignoreContainingBundle ? fs::path{} : importedBundlePath(entity);
        YAML::Node& currentNode = entityNodes[entity];
        currentNode = ignoreContainingBundle ? encodeEntityAux(entity, registry) :
            encodeEntityAux(entity, registry, project, sceneProject, currentBundlePath);

        // Imported children are represented by the bundle root and its overrides.
        if (!ignoreContainingBundle && project && registry->getSignature(entity).test(registry->getComponentId<BundleComponent>()) &&
            (!sceneProject || !currentBundlePath.empty())) {
            return entityNodes[entity];
        }

        Signature signature = registry->getSignature(entity);

        if (signature.test(registry->getComponentId<Transform>())) {
            auto transforms = registry->getComponentArray<Transform>();
            size_t firstIndex = transforms->getIndex(entity);
            std::unordered_set<Entity> skippedBundleBranch;

            for (size_t i = firstIndex + 1; i < transforms->size(); ++i) {
                Entity currentEntity = transforms->getEntity(i);
                const Transform& transform = transforms->getComponentFromIndex(i);

                if (skippedBundleBranch.count(transform.parent)) {
                    skippedBundleBranch.insert(currentEntity);
                    continue;
                }

                hasCurrentEntity = !sceneProject ||
                    std::find(sceneProject->entities.begin(), sceneProject->entities.end(), currentEntity) != sceneProject->entities.end();
                if (hasCurrentEntity) {
                    if (entityNodes.find(transform.parent) == entityNodes.end()) {
                        break; // No more childs
                    }

                    fs::path currentBundlePath = importedBundlePath(currentEntity);
                    YAML::Node& currentNode = entityNodes[currentEntity];
                    currentNode = ignoreContainingBundle && currentBundlePath.empty() ?
                        encodeEntityAux(currentEntity, registry) :
                        encodeEntityAux(currentEntity, registry, project, sceneProject, currentBundlePath);

                    YAML::Node& parentNode = entityNodes[transform.parent];
                    if (!parentNode["children"]) {
                        parentNode["children"] = YAML::Node();
                    }
                    parentNode["children"].push_back(currentNode);
                    if (project && registry->getSignature(currentEntity).test(registry->getComponentId<BundleComponent>()) &&
                        (!sceneProject || !currentBundlePath.empty())) {
                        skippedBundleBranch.insert(currentEntity);
                    }
                }
            }
        }
    }

    return entityNodes[entity];
}

YAML::Node editor::Stream::encodeEntityAux(const Entity entity, const EntityRegistry* registry,
        const Project* project, const SceneProject* sceneProject, const std::filesystem::path& bundlePathOverride) {
    YAML::Node entityNode;

    fs::path bundlePath = bundlePathOverride;
    if (bundlePath.empty() && project && sceneProject) {
        bundlePath = project->findEntityBundlePathFor(sceneProject->id, entity);
    }

    if (!bundlePath.empty()) {
        const EntityBundle* bundle = project->getEntityBundle(bundlePath);
        const Entity rootEntity = bundle->getRootEntity(sceneProject->id, entity);

        if (rootEntity == entity) {
                // Bundle root: encode as normal Entity (BundleComponent carries the path)
                entityNode["type"] = "Entity";
                entityNode["entity"] = entity;
                entityNode["name"] = registry->getEntityName(entity);

                Signature signature = registry->getSignature(entity);
                YAML::Node components = encodeComponents(entity, registry, signature);

                if ((components.IsMap() && components.size() > 0)){
                    entityNode["components"] = components;
                }

                // Encode bundle overrides and local entities
                auto sceneIt = bundle->instances.find(sceneProject->id);
                if (sceneIt != bundle->instances.end()) {
                    for (const auto& instance : sceneIt->second) {
                        if (instance.rootEntity != entity) continue;

                        // Encode component overrides keyed by registryEntity
                        YAML::Node overridesNode;
                        for (const auto& member : instance.members) {
                            auto overrideIt = instance.overrides.find(member.localEntity);
                            if (overrideIt != instance.overrides.end() && overrideIt->second.any()) {
                                YAML::Node entry;
                                entry["registryEntity"] = member.registryEntity;
                                Signature sig = Catalog::componentMaskToSignature(registry, overrideIt->second);
                                YAML::Node overrideComps = encodeOverrideComponents(member.localEntity, registry, sig, sceneProject);
                                if (overrideComps.IsMap() && overrideComps.size() > 0) {
                                    entry["components"] = overrideComps;
                                }
                                overridesNode.push_back(entry);
                            }
                        }

                        // Encode nested bundle overrides (tagged with bundlePath)
                        for (const auto& member : instance.members) {
                            if (!registry->getSignature(member.localEntity).test(registry->getComponentId<BundleComponent>())) continue;
                            const BundleComponent& nestedBC = registry->getComponent<BundleComponent>(member.localEntity);
                            if (nestedBC.path.empty()) continue;

                            const EntityBundle* nestedBundle = project->getEntityBundle(nestedBC.path);
                            if (!nestedBundle) continue;

                            auto nestedSceneIt = nestedBundle->instances.find(sceneProject->id);
                            if (nestedSceneIt == nestedBundle->instances.end()) continue;

                            for (const auto& nestedInst : nestedSceneIt->second) {
                                if (nestedInst.rootEntity != member.localEntity) continue;

                                for (const auto& nestedMember : nestedInst.members) {
                                    auto nOverrideIt = nestedInst.overrides.find(nestedMember.localEntity);
                                    if (nOverrideIt != nestedInst.overrides.end() && nOverrideIt->second.any()) {
                                        YAML::Node entry;
                                        entry["registryEntity"] = nestedMember.registryEntity;
                                        entry["bundlePath"] = nestedBC.path;
                                        entry["bundleRootRegistryEntity"] = member.registryEntity;
                                        Signature sig = Catalog::componentMaskToSignature(registry, nOverrideIt->second);
                                        YAML::Node overrideComps = encodeOverrideComponents(nestedMember.localEntity, registry, sig, sceneProject);
                                        if (overrideComps.IsMap() && overrideComps.size() > 0) {
                                            entry["components"] = overrideComps;
                                        }
                                        overridesNode.push_back(entry);
                                    }
                                }
                                break;
                            }
                        }

                        if (overridesNode.size() > 0) {
                            entityNode["bundleOverrides"] = overridesNode;
                        }

                        YAML::Node membersNode = encodeBundleMembers(registry, project, sceneProject->id, entity);
                        if (membersNode.size() > 0) {
                            entityNode["bundleMembers"] = membersNode;
                        }

                        // Encode scene-specific local entities (children of bundle members/root not in members list)
                        YAML::Node localEntsNode;
                        std::unordered_set<Entity> memberSet;
                        memberSet.insert(instance.rootEntity);
                        for (const auto& m : instance.members) {
                            memberSet.insert(m.localEntity);

                            // Also add nested bundle members to memberSet
                            if (registry->getSignature(m.localEntity).test(registry->getComponentId<BundleComponent>())) {
                                const BundleComponent& nbc = registry->getComponent<BundleComponent>(m.localEntity);
                                if (!nbc.path.empty()) {
                                    const EntityBundle* nb = project->getEntityBundle(nbc.path);
                                    if (nb) {
                                        auto nsi = nb->instances.find(sceneProject->id);
                                        if (nsi != nb->instances.end()) {
                                            for (const auto& ni : nsi->second) {
                                                if (ni.rootEntity == m.localEntity) {
                                                    for (const auto& nm : ni.members) {
                                                        memberSet.insert(nm.localEntity);
                                                    }
                                                    break;
                                                }
                                            }
                                        }
                                    }
                                }
                            }
                        }

                        // Check root and each member for non-member children
                        // Skip nested bundle roots (their local entities are handled separately)
                        std::vector<std::pair<Entity, Entity>> parentCandidates; // {parentLocal, parentRegistry}
                        parentCandidates.push_back({instance.rootEntity, NULL_ENTITY});
                        for (const auto& m : instance.members) {
                            if (registry->getSignature(m.localEntity).test(registry->getComponentId<BundleComponent>())) {
                                continue;
                            }
                            parentCandidates.push_back({m.localEntity, m.registryEntity});
                        }

                        for (const auto& [parentLocal, parentReg] : parentCandidates) {
                            if (!registry->getSignature(parentLocal).test(registry->getComponentId<Transform>())) continue;
                            auto transforms = registry->getComponentArray<Transform>();
                            size_t parentIdx = transforms->getIndex(parentLocal);
                            size_t childPos = 0;
                            for (size_t ti = parentIdx + 1; ti < transforms->size(); ti++) {
                                Transform& t = transforms->getComponentFromIndex(ti);
                                Entity childEnt = transforms->getEntity(ti);
                                if (t.parent != parentLocal) {
                                    if (t.parent == NULL_ENTITY) break;
                                    // Skip deeper descendants
                                    continue;
                                }
                                if (memberSet.find(childEnt) == memberSet.end()) {
                                    // This is a local entity
                                    YAML::Node localEntNode = encodeEntity(childEnt, registry, project, sceneProject);
                                    if (!localEntNode.IsMap()) continue; // made by the load of a model
                                    localEntNode["parentRegistryEntity"] = parentReg;
                                    localEntNode["childIndex"] = childPos;
                                    localEntsNode.push_back(localEntNode);
                                }
                                childPos++;
                            }
                        }

                        // Encode nested bundle local entities (tagged with bundlePath)
                        for (const auto& member : instance.members) {
                            if (!registry->getSignature(member.localEntity).test(registry->getComponentId<BundleComponent>())) continue;
                            const BundleComponent& nestedBCLoc = registry->getComponent<BundleComponent>(member.localEntity);
                            if (nestedBCLoc.path.empty()) continue;

                            const EntityBundle* nestedBundle = project->getEntityBundle(nestedBCLoc.path);
                            if (!nestedBundle) continue;

                            auto nestedSceneIt = nestedBundle->instances.find(sceneProject->id);
                            if (nestedSceneIt == nestedBundle->instances.end()) continue;

                            for (const auto& nestedInst : nestedSceneIt->second) {
                                if (nestedInst.rootEntity != member.localEntity) continue;

                                std::unordered_set<Entity> nestedMemberSet;
                                nestedMemberSet.insert(nestedInst.rootEntity);
                                for (const auto& nm : nestedInst.members) {
                                    nestedMemberSet.insert(nm.localEntity);
                                }

                                std::vector<std::pair<Entity, Entity>> nestedParentCandidates;
                                nestedParentCandidates.push_back({nestedInst.rootEntity, NULL_ENTITY});
                                for (const auto& nm : nestedInst.members) {
                                    nestedParentCandidates.push_back({nm.localEntity, nm.registryEntity});
                                }

                                for (const auto& [nParentLocal, nParentReg] : nestedParentCandidates) {
                                    if (!registry->getSignature(nParentLocal).test(registry->getComponentId<Transform>())) continue;
                                    auto transforms = registry->getComponentArray<Transform>();
                                    size_t nParentIdx = transforms->getIndex(nParentLocal);
                                    size_t nChildPos = 0;
                                    for (size_t ti = nParentIdx + 1; ti < transforms->size(); ti++) {
                                        Transform& t = transforms->getComponentFromIndex(ti);
                                        Entity childEnt = transforms->getEntity(ti);
                                        if (t.parent != nParentLocal) {
                                            if (t.parent == NULL_ENTITY) break;
                                            continue;
                                        }
                                        if (nestedMemberSet.find(childEnt) == nestedMemberSet.end()) {
                                            YAML::Node localEntNode = encodeEntity(childEnt, registry, project, sceneProject);
                                            if (!localEntNode.IsMap()) continue;
                                            localEntNode["parentRegistryEntity"] = nParentReg;
                                            localEntNode["childIndex"] = nChildPos;
                                            localEntNode["bundlePath"] = nestedBCLoc.path;
                                            localEntNode["bundleRootRegistryEntity"] = member.registryEntity;
                                            localEntsNode.push_back(localEntNode);
                                        }
                                        nChildPos++;
                                    }
                                }
                                break;
                            }
                        }

                        if (localEntsNode.size() > 0) {
                            entityNode["bundleLocalEntities"] = localEntsNode;
                        }

                        break;
                    }
                }
            }
        // Bundle children are not encoded (they live in the bundle file)
    }else{
        entityNode["type"] = "Entity";

        entityNode["entity"] = entity;
        entityNode["name"] = registry->getEntityName(entity);

        Signature signature = registry->getSignature(entity);
        YAML::Node components = encodeComponents(entity, registry, signature);
        // the load builds the nodes the scene doesn't list
        if (sceneProject && signature.test(registry->getComponentId<ModelComponent>())) {
            ModelComponent model = registry->getComponent<ModelComponent>(entity);
            // but the snapshot of Play goes back onto the nodes that are alive
            const bool onlyFile = project ? !ProjectUtils::hasTrackedModelEntities(sceneProject->scene, model, sceneProject->entities)
                : ProjectUtils::hasUntrackedModelEntities(sceneProject->scene, model, sceneProject->entities);
            if (onlyFile || (project && ProjectUtils::removeUntrackedModelNodes(model, sceneProject->entities))) {
                components[Catalog::getComponentName(ComponentType::ModelComponent, true)] = encodeModelComponent(model, onlyFile, getSavingPendingTracks(registry));
            }
        }

        if ((components.IsMap() && components.size() > 0)){
            entityNode["components"] = components;
        }
    }

    return entityNode;
}

YAML::Node editor::Stream::encodeScriptProperty(const ScriptProperty& prop) {
    YAML::Node node;
    node["name"] = prop.name;
    node["displayName"] = prop.displayName;
    node["type"] = scriptPropertyTypeToString(prop.type);

    // Store ptrTypeName if it's a pointer type
    if (prop.type == ScriptPropertyType::EntityReference && !prop.ptrTypeName.empty()) {
        node["ptrTypeName"] = prop.ptrTypeName;
    }

    // names, and the values of an Int
    for (const ScriptPropertyOption& option : prop.options) {
        if (prop.type == ScriptPropertyType::Int) {
            YAML::Node optionNode;
            optionNode["name"] = option.name;
            optionNode["value"] = option.value;
            node["options"].push_back(optionNode);
        } else {
            node["options"].push_back(option.name);
        }
    }
    if (!prop.options.empty()) {
        node["options"].SetStyle(YAML::EmitterStyle::Flow);
    }
    if (prop.minimum < prop.maximum) {
        node["range"].push_back(prop.minimum);
        node["range"].push_back(prop.maximum);
        node["range"].SetStyle(YAML::EmitterStyle::Flow);
    }

    // getValue falls back to the type default instead of throwing on a stale value
    switch (prop.type) {
        case ScriptPropertyType::Bool:
            node["value"] = prop.getValue<bool>();
            node["defaultValue"] = prop.getDefaultValue<bool>();
            break;
        case ScriptPropertyType::Int:
            node["value"] = prop.getValue<int>();
            node["defaultValue"] = prop.getDefaultValue<int>();
            break;
        case ScriptPropertyType::Float:
            node["value"] = prop.getValue<float>();
            node["defaultValue"] = prop.getDefaultValue<float>();
            break;
        case ScriptPropertyType::String:
            node["value"] = prop.getValue<std::string>();
            node["defaultValue"] = prop.getDefaultValue<std::string>();
            break;
        case ScriptPropertyType::Vector2:
            node["value"] = encodeVector2(prop.getValue<Vector2>());
            node["defaultValue"] = encodeVector2(prop.getDefaultValue<Vector2>());
            break;
        case ScriptPropertyType::Vector3:
        case ScriptPropertyType::Color3:
            node["value"] = encodeVector3(prop.getValue<Vector3>());
            node["defaultValue"] = encodeVector3(prop.getDefaultValue<Vector3>());
            break;
        case ScriptPropertyType::Vector4:
        case ScriptPropertyType::Color4:
            node["value"] = encodeVector4(prop.getValue<Vector4>());
            node["defaultValue"] = encodeVector4(prop.getDefaultValue<Vector4>());
            break;
        case ScriptPropertyType::EntityReference: {
            const EntityReference entRef = prop.getValue<EntityReference>();
            node["value"] = entRef.entity;
            node["defaultValue"] = prop.getDefaultValue<EntityReference>().entity;
            if (entRef.sceneId != 0) {
                node["sceneId"] = entRef.sceneId;
            }
            break;
        }
        case ScriptPropertyType::Button:
            break;
    }

    return node;
}

ScriptProperty editor::Stream::decodeScriptProperty(const YAML::Node& node) {
    ScriptProperty prop;

    if (node["name"]) prop.name = node["name"].as<std::string>();
    if (node["displayName"]) prop.displayName = node["displayName"].as<std::string>();
    if (node["type"]) prop.type = stringToScriptPropertyType(node["type"].as<std::string>());

    // Restore ptrTypeName if it exists
    if (node["ptrTypeName"]) {
        prop.ptrTypeName = node["ptrTypeName"].as<std::string>();
    }

    if (node["range"] && node["range"].IsSequence() && node["range"].size() == 2) {
        prop.minimum = node["range"][0].as<int>(0);
        prop.maximum = node["range"][1].as<int>(0);
    }

    if (node["options"]) {
        for (const auto& optionNode : node["options"]) {
            if (optionNode.IsMap()) {
                prop.options.push_back({optionNode["name"].as<std::string>(""), optionNode["value"].as<int>(0)});
            } else {
                prop.options.push_back({optionNode.as<std::string>(""), 0});
            }
        }
    }

    if (node["value"]) {
        switch (prop.type) {
            case ScriptPropertyType::Bool:
                prop.value = node["value"].as<bool>();
                prop.defaultValue = node["defaultValue"] ? node["defaultValue"].as<bool>() : false;
                break;
            case ScriptPropertyType::Int:
                prop.value = node["value"].as<int>();
                prop.defaultValue = node["defaultValue"] ? node["defaultValue"].as<int>() : 0;
                break;
            case ScriptPropertyType::Float:
                prop.value = node["value"].as<float>();
                prop.defaultValue = node["defaultValue"] ? node["defaultValue"].as<float>() : 0.0f;
                break;
            case ScriptPropertyType::String:
                prop.value = node["value"].as<std::string>();
                prop.defaultValue = node["defaultValue"] ? node["defaultValue"].as<std::string>() : std::string("");
                break;
            case ScriptPropertyType::Vector2:
                prop.value = decodeVector2(node["value"]);
                prop.defaultValue = node["defaultValue"] ? decodeVector2(node["defaultValue"]) : Vector2();
                break;
            case ScriptPropertyType::Vector3:
            case ScriptPropertyType::Color3:
                prop.value = decodeVector3(node["value"]);
                prop.defaultValue = node["defaultValue"] ? decodeVector3(node["defaultValue"]) : Vector3();
                break;
            case ScriptPropertyType::Vector4:
            case ScriptPropertyType::Color4:
                prop.value = decodeVector4(node["value"]);
                prop.defaultValue = node["defaultValue"] ? decodeVector4(node["defaultValue"]) : Vector4();
                break;
            case ScriptPropertyType::EntityReference: {
                uint32_t sid = node["sceneId"] ? node["sceneId"].as<uint32_t>(0) : 0;
                prop.value = EntityReference{node["value"].as<Entity>(NULL_ENTITY), sid};
                prop.defaultValue = EntityReference{node["defaultValue"] ? node["defaultValue"].as<Entity>(NULL_ENTITY) : Entity(NULL_ENTITY), 0};
                break;
            }
            case ScriptPropertyType::Button:
                break;
        }
    } else {
        // Initialize with default values if no value is provided
        switch (prop.type) {
            case ScriptPropertyType::Bool: prop.value = false; prop.defaultValue = false; break;
            case ScriptPropertyType::Int: prop.value = 0; prop.defaultValue = 0; break;
            case ScriptPropertyType::Float: prop.value = 0.0f; prop.defaultValue = 0.0f; break;
            case ScriptPropertyType::String: prop.value = std::string(""); prop.defaultValue = std::string(""); break;
            case ScriptPropertyType::Vector2: prop.value = Vector2(); prop.defaultValue = Vector2(); break;
            case ScriptPropertyType::Vector3:
            case ScriptPropertyType::Color3: prop.value = Vector3(); prop.defaultValue = Vector3(); break;
            case ScriptPropertyType::Vector4:
            case ScriptPropertyType::Color4: prop.value = Vector4(); prop.defaultValue = Vector4(); break;
            case ScriptPropertyType::EntityReference: prop.value = EntityReference{NULL_ENTITY, 0}; prop.defaultValue = EntityReference{NULL_ENTITY, 0}; break;
            case ScriptPropertyType::Button: break;
        }
    }

    return prop;
}

std::vector<Entity> editor::Stream::decodeEntity(const YAML::Node& entityNode, EntityRegistry* registry, std::vector<Entity>* entities, Project* project, SceneProject* sceneProject, Entity parent, bool createNewIfExists, bool removeMissingComponents, std::unordered_map<Entity, Entity>* entityRemap) {
    editor::getEditorHost().reportLoadingProgress();

    std::vector<Entity> allEntities;

    if (!entityNode || !entityNode.IsMap() || !entityNode["type"]) {
        return allEntities;
    }

    std::string entityType = entityNode["type"].as<std::string>();

    if (entityType == "Entity") {

        Entity entity = NULL_ENTITY;
        if (entityNode["entity"]){
            Entity serializedEntity = entityNode["entity"].as<Entity>();
            entity = serializedEntity;

            // bundle members are decoded without a scene project, scene entities with one
            const bool loadingScene = pendingSceneEntities && registry == pendingSceneRegistry;
            if (loadingScene && !sceneProject && pendingSceneEntities->count(serializedEntity)){
                entity = registry->createUserEntity();
            }else if (!registry->recreateEntity(entity)){
                if (createNewIfExists){
                    entity = registry->createUserEntity();
                }
            }
            if (loadingScene && sceneProject){
                pendingSceneEntities->erase(serializedEntity);
            }
            if (entityRemap && entity != serializedEntity) {
                (*entityRemap)[serializedEntity] = entity;
            }
        }else{
            entity = registry->createUserEntity();
        }

        allEntities.push_back(entity);

        if (entities){
            entities->push_back(entity);
        }

        std::string name = entityNode["name"] ? entityNode["name"].as<std::string>() : "Entity";
        registry->setEntityName(entity, name);

        if (entityNode["components"]){
            // yaml-cpp only names the key it failed on, so point at the entity holding it
            try {
                decodeComponents(entity, parent, registry, entityNode["components"]);
            } catch (const std::exception& e) {
                throw std::runtime_error("entity '" + name + "' (id " + std::to_string(entity) + "): " + e.what());
            }
        }

        // Components added to a live entity after it was encoded, like a script calling
        // getBody3D(), are not removed by decodeComponents
        if (removeMissingComponents){
            YAML::Node savedComponents = entityNode["components"];
            std::vector<Entity> unusedEntities;
            std::vector<Entity>& sceneEntities = entities ? *entities : (sceneProject ? sceneProject->entities : unusedEntities);

            for (ComponentType cpType : Catalog::findComponents(registry, entity)){
                if (savedComponents && savedComponents[Catalog::getComponentName(cpType, true)]) continue;
                if (cpType == ComponentType::SkinComponent){
                    // skins of model and generated meshes are not encoded
                    Signature signature = registry->getSignature(entity);
                    if (isModelBackedMesh(entity, registry, signature) || isGeneratedMesh(registry, signature)) continue;
                }
                ProjectUtils::removeEntityComponent(registry, entity, cpType, sceneEntities);
            }
        }

        // If entity has BundleComponent, import bundle children from its path
        if (project && sceneProject) {
            BundleComponent* bundleComp = registry->findComponent<BundleComponent>(entity);
            if (bundleComp && !bundleComp->path.empty()) {
                std::vector<Entity> bundleEntities = project->importEntityBundle(
                    sceneProject, entities, bundleComp->path, entity, false,
                    entityNode["bundleOverrides"], entityNode["bundleLocalEntities"], entityNode["bundleMembers"], entityRemap);
                allEntities.insert(allEntities.end(), bundleEntities.begin(), bundleEntities.end());
            }
        }

        // Decode children from actualNode
        if (entityNode["children"]) {
            for (const auto& childNode : entityNode["children"]) {
                std::vector<Entity> childEntities = decodeEntity(childNode, registry, entities, project, sceneProject, entity, createNewIfExists, removeMissingComponents, entityRemap);
                std::copy(childEntities.begin(), childEntities.end(), std::back_inserter(allEntities));
            }
        }

        // until a later version: a container of an older file
        YAML::Node containerNode = entityNode["components"] ? entityNode["components"][Catalog::getComponentName(ComponentType::UIContainerComponent, true)] : YAML::Node();
        if (containerNode && !containerNode["fitChildren"]) {
            YAML::Node boxExpand = containerNode["boxExpand"];
            for (Entity child : allEntities) {
                UILayoutComponent* layout = registry->findComponent<UILayoutComponent>(child);
                if (!layout || child == entity || ProjectUtils::findLayoutParent(registry, child) != entity) continue;
                // it gave top left, and kept expand by box
                if (layout->usingAnchors && layout->anchorPreset == AnchorPreset::TOP_LEFT) layout->anchorPreset = AnchorPreset::AUTO;
                if (containerNode["expandBoxes"]) layout->expand = containerNode["expandBoxes"].as<bool>();
                if (boxExpand.IsMap() && layout->containerBoxIndex >= 0 && boxExpand[std::to_string(layout->containerBoxIndex)]) {
                    layout->expand = boxExpand[std::to_string(layout->containerBoxIndex)].as<bool>();
                }
            }
        }
    }

    return allEntities;
}

YAML::Node editor::Stream::encodeSpriteSheet(const SpriteSheet& sheet) {
    YAML::Node node;

    YAML::Node imagesNode(YAML::NodeType::Sequence);
    for (const SpriteSheet::Entry& entry : sheet.entries) {
        YAML::Node entryNode;
        entryNode[entry.folder ? "folder" : "path"] = entry.path;
        if (!entry.name.empty()) {
            entryNode["name"] = entry.name;
        }
        imagesNode.push_back(entryNode);
    }
    node["images"] = imagesNode;

    node["padding"] = sheet.padding;
    node["extrude"] = sheet.extrude;
    node["maxSize"] = sheet.maxSize;
    node["powerOfTwo"] = sheet.powerOfTwo;
    node["trim"] = sheet.trim;
    node["sameFrameSize"] = sheet.sameFrameSize;
    node["anchor"] = pivotPresetToString(sheet.anchor);
    node["exportImages"] = sheet.exportImages;

    return node;
}

editor::SpriteSheet editor::Stream::decodeSpriteSheet(const YAML::Node& node) {
    SpriteSheet sheet;

    // a new sheet is an empty file
    if (!node || node.IsNull()) {
        return sheet;
    }
    if (!node.IsMap()) {
        throw std::runtime_error("The file is not a sprite sheet");
    }

    if (node["images"] && node["images"].IsSequence()) {
        for (const YAML::Node& entryNode : node["images"]) {
            SpriteSheet::Entry entry;
            entry.folder = entryNode["folder"].IsDefined();
            const YAML::Node pathNode = entryNode[entry.folder ? "folder" : "path"];
            if (!pathNode) {
                continue;
            }
            entry.path = pathNode.as<std::string>();
            if (entryNode["name"]) entry.name = entryNode["name"].as<std::string>();
            sheet.entries.push_back(entry);
        }
    }

    if (node["padding"]) sheet.padding = std::min(node["padding"].as<unsigned int>(), 64u);
    if (node["extrude"]) sheet.extrude = std::min(node["extrude"].as<unsigned int>(), 16u);
    if (node["maxSize"]) {
        // the largest power of two in it
        sheet.maxSize = std::clamp(node["maxSize"].as<unsigned int>(), 16u, 16384u);
        while (sheet.maxSize & (sheet.maxSize - 1)) {
            sheet.maxSize &= sheet.maxSize - 1;
        }
    }
    if (node["powerOfTwo"]) sheet.powerOfTwo = node["powerOfTwo"].as<bool>();
    if (node["trim"]) sheet.trim = node["trim"].as<bool>();
    if (node["sameFrameSize"]) sheet.sameFrameSize = node["sameFrameSize"].as<bool>();
    if (node["anchor"]) {
        const std::string anchor = node["anchor"].as<std::string>();
        sheet.anchor = stringToPivotPreset(anchor);
        if (sheet.anchor == PivotPreset::CUSTOM || pivotPresetToString(sheet.anchor) != anchor) {
            throw std::runtime_error("Unknown sprite sheet anchor: " + anchor);
        }
    }
    if (node["exportImages"]) sheet.exportImages = node["exportImages"].as<bool>();

    return sheet;
}

YAML::Node editor::Stream::encodePackedSheet(const PackedSheet& packed) {
    YAML::Node node;
    node["source"] = packed.sourceId;
    node["width"] = packed.width;
    node["height"] = packed.height;

    YAML::Node framesNode(YAML::NodeType::Sequence);
    for (const SheetFrame& frame : packed.frames) {
        YAML::Node frameNode;
        frameNode["name"] = frame.name;
        frameNode["image"] = frame.image;
        frameNode["rect"] = encodeRect(frame.rect);
        frameNode["region"] = encodeRect(frame.region);
        frameNode["width"] = frame.width;
        frameNode["height"] = frame.height;
        framesNode.push_back(frameNode);
    }
    node["frames"] = framesNode;

    return node;
}

editor::PackedSheet editor::Stream::decodePackedSheet(const YAML::Node& node) {
    PackedSheet packed;
    packed.sourceId = node["source"].as<std::string>();
    packed.width = node["width"].as<unsigned int>();
    packed.height = node["height"].as<unsigned int>();

    for (const YAML::Node& frameNode : node["frames"]) {
        SheetFrame frame;
        frame.name = frameNode["name"].as<std::string>();
        frame.image = frameNode["image"].as<std::string>();
        frame.rect = decodeRect(frameNode["rect"]);
        frame.region = decodeRect(frameNode["region"]);
        frame.width = frameNode["width"].as<unsigned int>();
        frame.height = frameNode["height"].as<unsigned int>();
        packed.frames.push_back(frame);
    }

    return packed;
}

YAML::Node editor::Stream::encodeMaterial(const Material& material, bool embedTextureData) {
    YAML::Node node;

    // Encode shader part properties
    node["baseColorFactor"] = encodeVector4(material.baseColorFactor);
    node["metallicFactor"] = material.metallicFactor;
    node["roughnessFactor"] = material.roughnessFactor;
    node["alphaCutoff"] = material.alphaCutoff;
    node["foliageTransmission"] = material.foliageTransmission;
    node["alphaMode"] = materialAlphaModeToString(material.alphaMode);
    node["emissiveFactor"] = encodeVector3(material.emissiveFactor);

    // an empty one is left out, unless it keeps a sampler
    auto encodeSlot = [&](const char* name, const Texture& texture) {
        YAML::Node textureNode = encodeTexture(texture, embedTextureData);
        if (hasTexture(texture) || textureNode.IsMap()) {
            node[name] = textureNode;
        }
    };
    encodeSlot("baseColorTexture", material.baseColorTexture);
    encodeSlot("emissiveTexture", material.emissiveTexture);
    encodeSlot("metallicRoughnessTexture", material.metallicRoughnessTexture);
    encodeSlot("occlusionTexture", material.occlusionTexture);
    encodeSlot("normalTexture", material.normalTexture);

    // Per-texture UV set (glTF texCoord): 0 = a_texcoord1, 1 = a_texcoord2
    node["baseColorTexCoord"] = material.baseColorTexCoord;
    node["metallicRoughnessTexCoord"] = material.metallicRoughnessTexCoord;
    node["occlusionTexCoord"] = material.occlusionTexCoord;
    node["emissiveTexCoord"] = material.emissiveTexCoord;
    node["normalTexCoord"] = material.normalTexCoord;

    // Encode material name
    node["name"] = material.name;

    if (!material.shader.empty())
        node["shader"] = material.shader;
    if (!material.shaderUniforms.empty())
        node["shaderUniforms"] = encodeShaderUniforms(material.shaderUniforms);
    encodeShaderTextures(node, "shaderTextures", material.shaderTextures, embedTextureData);

    return node;
}

Material editor::Stream::decodeMaterial(const YAML::Node& node, const Material* oldMaterial) {
    Material material;
    if (oldMaterial) {
        material = *oldMaterial;
    }

    // Scalars are optional, so a partial block only changes the ones it names
    if (node["baseColorFactor"]) material.baseColorFactor = decodeVector4(node["baseColorFactor"]);
    material.metallicFactor = decodeFinite(node["metallicFactor"], material.metallicFactor);
    material.roughnessFactor = decodeFinite(node["roughnessFactor"], material.roughnessFactor);
    material.alphaCutoff = decodeFinite(node["alphaCutoff"], material.alphaCutoff);
    material.foliageTransmission = std::clamp(decodeFinite(node["foliageTransmission"], material.foliageTransmission), 0.0f, 1.0f);
    if (node["alphaMode"]) {
        material.alphaMode = stringToMaterialAlphaMode(node["alphaMode"].as<std::string>());
    }
    if (node["emissiveFactor"]) material.emissiveFactor = decodeVector3(node["emissiveFactor"]);

    // Not merged: encodeMaterial omits an empty texture, so an absent key means none
    auto texture = [&node](const char* name) {
        return node[name] ? decodeTexture(node[name]) : Texture();
    };
    material.baseColorTexture = texture("baseColorTexture");
    material.emissiveTexture = texture("emissiveTexture");
    material.metallicRoughnessTexture = texture("metallicRoughnessTexture");
    material.occlusionTexture = texture("occlusionTexture");
    material.normalTexture = texture("normalTexture");

    if (node["baseColorTexCoord"]) material.baseColorTexCoord = node["baseColorTexCoord"].as<int>();
    if (node["metallicRoughnessTexCoord"]) material.metallicRoughnessTexCoord = node["metallicRoughnessTexCoord"].as<int>();
    if (node["occlusionTexCoord"]) material.occlusionTexCoord = node["occlusionTexCoord"].as<int>();
    if (node["emissiveTexCoord"]) material.emissiveTexCoord = node["emissiveTexCoord"].as<int>();
    if (node["normalTexCoord"]) material.normalTexCoord = node["normalTexCoord"].as<int>();

    if (node["name"]) material.name = node["name"].as<std::string>();

    // Written only when set
    material.shader = node["shader"] ? node["shader"].as<std::string>() : "";
    material.shaderUniforms = decodeShaderUniforms(node["shaderUniforms"]);
    material.shaderTextures = decodeShaderTextures(node["shaderTextures"]);

    return material;
}

// A mesh whose geometry is regenerated from a model's source file on load must not
// serialize its buffers/embedded textures (they are large and redundant). This holds
// for an entity carrying the ModelComponent itself, and for the per-node child mesh
// entities a multi-node model spreads its geometry across (tracked in meshNodesMapping).
bool editor::Stream::isModelBackedMesh(const Entity entity, const EntityRegistry* registry, Signature signature) {
    const auto modelId = registry->getComponentId<ModelComponent>();
    const auto transformId = registry->getComponentId<Transform>();

    if (signature.test(modelId) && !registry->getComponent<ModelComponent>(entity).filename.empty()) {
        return true;
    }
    if (!signature.test(transformId)) {
        return false;
    }
    // Walk up to the owning model: a child mesh is model-backed only if that model has a
    // source file and lists this entity among its generated nodes (manually added child
    // meshes are not in meshNodesMapping and must still serialize their geometry).
    Entity ancestor = registry->getComponent<Transform>(entity).parent;
    while (ancestor != NULL_ENTITY) {
        Signature aSig = registry->getSignature(ancestor);
        if (aSig.test(modelId)) {
            const ModelComponent& model = registry->getComponent<ModelComponent>(ancestor);
            if (!model.filename.empty()) {
                for (const auto& [nodeIdx, mappedEntity] : model.meshNodesMapping) {
                    if (mappedEntity == entity) {
                        return true;
                    }
                }
            }
            return false; // owning model found, but this entity is not one of its meshes
        }
        if (!aSig.test(transformId)) {
            break;
        }
        ancestor = registry->getComponent<Transform>(ancestor).parent;
    }
    return false;
}

template<typename T>
static bool hasTrackValues(const EntityRegistry* registry, Entity track, const T& keys, bool used) {
    if (!registry->getSignature(track).test(registry->getComponentId<T>())) {
        return !used;
    }
    const T& tracks = registry->getComponent<T>(track);

    return used && tracks.values == keys.values && tracks.inTangents == keys.inTangents && tracks.outTangents == keys.outTangents;
}

template<typename T>
static bool hasValues(const EntityRegistry* registry, Entity track) {
    return registry->getSignature(track).test(registry->getComponentId<T>()) && !registry->getComponent<T>(track).values.empty();
}

static bool hasPathValues(const EntityRegistry* registry, Entity track, const std::string& path) {
    if (path == "translation") return hasValues<TranslateTracksComponent>(registry, track);
    if (path == "rotation") return hasValues<RotateTracksComponent>(registry, track);
    if (path == "scale") return hasValues<ScaleTracksComponent>(registry, track);
    if (path == "weights") return hasValues<MorphTracksComponent>(registry, track);
    return false;
}

std::unordered_set<Entity> editor::Stream::getModelBackedTracks(const EntityRegistry* registry, std::unordered_set<Entity>* pendingTracks, Entity modelEntity) {
    std::unordered_set<Entity> modelTracks;

    auto models = registry->getComponentArray<ModelComponent>();
    for (size_t i = 0; i < models->size(); i++) {
        const ModelComponent& model = models->getComponentFromIndex(i);
        if (modelEntity != NULL_ENTITY && models->getEntity(i) != modelEntity) {
            continue;
        }

        // the parsed file counts only while the model still uses it
        const bool fileLoaded = !model.filename.empty() && model.loadedFilename == MeshSystem::getModelFilenameKey(model.filename);

        // the length on a track's first frame follows the file too
        std::unordered_map<Entity, float> frameDurations;
        for (Entity anim : model.animations) {
            if (registry->isEntityCreated(anim) && registry->getSignature(anim).test(registry->getComponentId<AnimationComponent>())) {
                for (const ActionFrame& frame : registry->getComponent<AnimationComponent>(anim).actions) {
                    frameDurations.emplace(frame.action, frame.duration);
                }
            }
        }

        for (const auto& [source, track] : model.animationTracksMapping) {
            if (!registry->isEntityCreated(track.entity) || !registry->getSignature(track.entity).test(registry->getComponentId<KeyframeTracksComponent>())) {
                continue;
            }
            const KeyframeTracksComponent& keyframe = registry->getComponent<KeyframeTracksComponent>(track.entity);

            const auto& [animation, node, path] = source;

            // still waiting for the file, keys set meanwhile are kept
            if (track.pending) {
                const bool hasTimes = !keyframe.times.empty();
                const bool hasPath = hasPathValues(registry, track.entity, path);
                if (!hasTimes && !hasPath) {
                    modelTracks.insert(track.entity);
                }
                if (pendingTracks && (!hasTimes || !hasPath)) {
                    pendingTracks->insert(track.entity);
                }
                continue;
            }

            ModelTrackKeys keys;
            if (!fileLoaded || !MeshSystem::getModelTrackKeys(model, animation, node, path, keys)) {
                continue;
            }
            auto frame = frameDurations.find(track.entity);
            if ((frame == frameDurations.end() || frame->second == keys.keyframe.times.back()) &&
                    keyframe.times == keys.keyframe.times && keyframe.easings == keys.keyframe.easings &&
                    hasTrackValues(registry, track.entity, keys.translate, keys.path == "translation") &&
                    hasTrackValues(registry, track.entity, keys.rotate, keys.path == "rotation") &&
                    hasTrackValues(registry, track.entity, keys.scale, keys.path == "scale") &&
                    hasTrackValues(registry, track.entity, keys.morph, keys.path == "weights")) {
                modelTracks.insert(track.entity);
                if (pendingTracks) {
                    pendingTracks->insert(track.entity);
                }
            }
        }
    }

    return modelTracks;
}

bool editor::Stream::isGeneratedMesh(const EntityRegistry* registry, Signature signature) {
    return signature.test(registry->getComponentId<SpriteComponent>()) ||
           signature.test(registry->getComponentId<TilemapComponent>()) ||
           signature.test(registry->getComponentId<MeshPolygonComponent>()) ||
           signature.test(registry->getComponentId<TerrainComponent>());
}

bool editor::Stream::isGeneratedUI(const EntityRegistry* registry, Signature signature) {
    return signature.test(registry->getComponentId<ImageComponent>()) ||
           signature.test(registry->getComponentId<TextComponent>()) ||
           signature.test(registry->getComponentId<PolygonComponent>());
}

YAML::Node editor::Stream::encodeComponents(const Entity entity, const EntityRegistry* registry, Signature signature) {
    YAML::Node compNode;

    // the model's file gives these tracks their keys on load
    const std::unordered_set<Entity>* modelTracks = getSavingModelTracks(registry);
    const bool modelTrack = modelTracks && modelTracks->count(entity);

    if (signature.test(registry->getComponentId<Transform>())) {
        Transform transform = registry->getComponent<Transform>(entity);
        compNode[Catalog::getComponentName(ComponentType::Transform, true)] = encodeTransform(transform);
    }

    if (signature.test(registry->getComponentId<MeshComponent>())) {
        // Only treat the mesh as model-backed (and skip encoding its buffers and
        // embedded textures) when its geometry is regenerated from a model source file
        // at runtime. This covers the ModelComponent root and the per-node child mesh
        // entities a multi-node model spreads its geometry across. An empty filename (or
        // a manually added mesh) loads no geometry, so the mesh data must still be
        // encoded to remain visible.
        bool isModel = isModelBackedMesh(entity, registry, signature);
        // a generated mesh rebuilds its buffers on load, but not its textures
        bool isGenerated = isModel || isGeneratedMesh(registry, signature);
        MeshComponent mesh = registry->getComponent<MeshComponent>(entity);
        compNode[Catalog::getComponentName(ComponentType::MeshComponent, true)] = encodeMeshComponent(mesh, !isGenerated, !isModel);
    }

    if (signature.test(registry->getComponentId<UIComponent>())) {
        const bool isText = signature.test(registry->getComponentId<TextComponent>());
        bool isGenerated = isGeneratedUI(registry, signature);
        UIComponent ui = registry->getComponent<UIComponent>(entity);
        compNode[Catalog::getComponentName(ComponentType::UIComponent, true)] = encodeUIComponent(ui, !isGenerated, isText);
    }

    if (signature.test(registry->getComponentId<ButtonComponent>())) {
        ButtonComponent button = registry->getComponent<ButtonComponent>(entity);
        compNode[Catalog::getComponentName(ComponentType::ButtonComponent, true)] = encodeButtonComponent(button);
    }

    if (signature.test(registry->getComponentId<ScrollbarComponent>())) {
        ScrollbarComponent scrollbar = registry->getComponent<ScrollbarComponent>(entity);
        compNode[Catalog::getComponentName(ComponentType::ScrollbarComponent, true)] = encodeScrollbarComponent(scrollbar);
    }

    if (signature.test(registry->getComponentId<ScrollViewComponent>())) {
        ScrollViewComponent view = registry->getComponent<ScrollViewComponent>(entity);
        compNode[Catalog::getComponentName(ComponentType::ScrollViewComponent, true)] = encodeScrollViewComponent(view);
    }

    if (signature.test(registry->getComponentId<ProgressbarComponent>())) {
        ProgressbarComponent progressbar = registry->getComponent<ProgressbarComponent>(entity);
        compNode[Catalog::getComponentName(ComponentType::ProgressbarComponent, true)] = encodeProgressbarComponent(progressbar);
    }

    if (signature.test(registry->getComponentId<TextEditComponent>())) {
        TextEditComponent textedit = registry->getComponent<TextEditComponent>(entity);
        compNode[Catalog::getComponentName(ComponentType::TextEditComponent, true)] = encodeTextEditComponent(textedit);
    }

    if (signature.test(registry->getComponentId<PanelComponent>())) {
        PanelComponent panel = registry->getComponent<PanelComponent>(entity);
        compNode[Catalog::getComponentName(ComponentType::PanelComponent, true)] = encodePanelComponent(panel);
    }

    if (signature.test(registry->getComponentId<UILayoutComponent>())) {
        UILayoutComponent layout = registry->getComponent<UILayoutComponent>(entity);
        compNode[Catalog::getComponentName(ComponentType::UILayoutComponent, true)] = encodeUILayoutComponent(layout);
    }

    if (signature.test(registry->getComponentId<UIContainerComponent>())) {
        UIContainerComponent container = registry->getComponent<UIContainerComponent>(entity);
        compNode[Catalog::getComponentName(ComponentType::UIContainerComponent, true)] = encodeUIContainerComponent(container);
    }

    if (signature.test(registry->getComponentId<TextComponent>())) {
        TextComponent text = registry->getComponent<TextComponent>(entity);
        compNode[Catalog::getComponentName(ComponentType::TextComponent, true)] = encodeTextComponent(text);
    }

    if (signature.test(registry->getComponentId<ImageComponent>())) {
        ImageComponent image = registry->getComponent<ImageComponent>(entity);
        compNode[Catalog::getComponentName(ComponentType::ImageComponent, true)] = encodeImageComponent(image);
    }

    if (signature.test(registry->getComponentId<SpriteComponent>())) {
        SpriteComponent sprite = registry->getComponent<SpriteComponent>(entity);
        compNode[Catalog::getComponentName(ComponentType::SpriteComponent, true)] = encodeSpriteComponent(sprite);
    }

    if (signature.test(registry->getComponentId<TilemapComponent>())) {
        TilemapComponent tilemap = registry->getComponent<TilemapComponent>(entity);
        compNode[Catalog::getComponentName(ComponentType::TilemapComponent, true)] = encodeTilemapComponent(tilemap);
    }

    if (signature.test(registry->getComponentId<TerrainComponent>())) {
        TerrainComponent terrain = registry->getComponent<TerrainComponent>(entity);
        compNode[Catalog::getComponentName(ComponentType::TerrainComponent, true)] = encodeTerrainComponent(terrain);
    }

    if (signature.test(registry->getComponentId<LightComponent>())) {
        LightComponent light = registry->getComponent<LightComponent>(entity);
        compNode[Catalog::getComponentName(ComponentType::LightComponent, true)] = encodeLightComponent(light);
    }

    if (signature.test(registry->getComponentId<Light2DComponent>())) {
        Light2DComponent light2d = registry->getComponent<Light2DComponent>(entity);
        compNode[Catalog::getComponentName(ComponentType::Light2DComponent, true)] = encodeLight2DComponent(light2d);
    }

    if (signature.test(registry->getComponentId<Occluder2DComponent>())) {
        Occluder2DComponent occluder2d = registry->getComponent<Occluder2DComponent>(entity);
        compNode[Catalog::getComponentName(ComponentType::Occluder2DComponent, true)] = encodeOccluder2DComponent(occluder2d);
    }

    if (signature.test(registry->getComponentId<FogComponent>())) {
        FogComponent fog = registry->getComponent<FogComponent>(entity);
        compNode[Catalog::getComponentName(ComponentType::FogComponent, true)] = encodeFogComponent(fog);
    }

    if (signature.test(registry->getComponentId<MirrorComponent>())) {
        MirrorComponent mirror = registry->getComponent<MirrorComponent>(entity);
        compNode[Catalog::getComponentName(ComponentType::MirrorComponent, true)] = encodeMirrorComponent(mirror);
    }

    if (signature.test(registry->getComponentId<NetworkComponent>())) {
        NetworkComponent network = registry->getComponent<NetworkComponent>(entity);
        compNode[Catalog::getComponentName(ComponentType::NetworkComponent, true)] = encodeNetworkComponent(network);
    }

    if (signature.test(registry->getComponentId<ReflectionProbeComponent>())) {
        ReflectionProbeComponent probe = registry->getComponent<ReflectionProbeComponent>(entity);
        compNode[Catalog::getComponentName(ComponentType::ReflectionProbeComponent, true)] = encodeReflectionProbeComponent(probe);
    }

    if (signature.test(registry->getComponentId<CameraComponent>())) {
        CameraComponent camera = registry->getComponent<CameraComponent>(entity);
        compNode[Catalog::getComponentName(ComponentType::CameraComponent, true)] = encodeCameraComponent(camera);
    }

    if (signature.test(registry->getComponentId<SoundComponent>())) {
        SoundComponent audio = registry->getComponent<SoundComponent>(entity);
        compNode[Catalog::getComponentName(ComponentType::SoundComponent, true)] = encodeSoundComponent(audio);
    }

    if (signature.test(registry->getComponentId<ScriptComponent>())) {
        ScriptComponent script = registry->getComponent<ScriptComponent>(entity);
        compNode[Catalog::getComponentName(ComponentType::ScriptComponent, true)] = encodeScriptComponent(script);
    }

    if (signature.test(registry->getComponentId<SkyComponent>())) {
        SkyComponent sky = registry->getComponent<SkyComponent>(entity);
        compNode[Catalog::getComponentName(ComponentType::SkyComponent, true)] = encodeSkyComponent(sky);
    }

    if (signature.test(registry->getComponentId<WaterComponent>())) {
        compNode[Catalog::getComponentName(ComponentType::WaterComponent, true)] = encodeWaterComponent(registry->getComponent<WaterComponent>(entity));
    }

    if (signature.test(registry->getComponentId<WaterExclusionComponent>())) {
        compNode[Catalog::getComponentName(ComponentType::WaterExclusionComponent, true)] = encodeWaterExclusionComponent(registry->getComponent<WaterExclusionComponent>(entity));
    }

    if (signature.test(registry->getComponentId<ModelComponent>())) {
        ModelComponent model = registry->getComponent<ModelComponent>(entity);
        compNode[Catalog::getComponentName(ComponentType::ModelComponent, true)] = encodeModelComponent(model, false, getSavingPendingTracks(registry));
    }

    if (signature.test(registry->getComponentId<Body2DComponent>())) {
        Body2DComponent body = registry->getComponent<Body2DComponent>(entity);
        compNode[Catalog::getComponentName(ComponentType::Body2DComponent, true)] = encodeBody2DComponent(body);
    }

    if (signature.test(registry->getComponentId<Body3DComponent>())) {
        Body3DComponent body = registry->getComponent<Body3DComponent>(entity);
        compNode[Catalog::getComponentName(ComponentType::Body3DComponent, true)] = encodeBody3DComponent(body);
    }

    if (signature.test(registry->getComponentId<Joint2DComponent>())) {
        Joint2DComponent joint = registry->getComponent<Joint2DComponent>(entity);
        compNode[Catalog::getComponentName(ComponentType::Joint2DComponent, true)] = encodeJoint2DComponent(joint);
    }

    if (signature.test(registry->getComponentId<Joint3DComponent>())) {
        Joint3DComponent joint = registry->getComponent<Joint3DComponent>(entity);
        compNode[Catalog::getComponentName(ComponentType::Joint3DComponent, true)] = encodeJoint3DComponent(joint);
    }

    if (signature.test(registry->getComponentId<Character3DComponent>())) {
        compNode[Catalog::getComponentName(ComponentType::Character3DComponent, true)] = encodeCharacter3DComponent(registry->getComponent<Character3DComponent>(entity));
    }

    if (signature.test(registry->getComponentId<Character2DComponent>())) {
        compNode[Catalog::getComponentName(ComponentType::Character2DComponent, true)] = encodeCharacter2DComponent(registry->getComponent<Character2DComponent>(entity));
    }

    if (signature.test(registry->getComponentId<SoftBody3DComponent>())) {
        compNode[Catalog::getComponentName(ComponentType::SoftBody3DComponent, true)] = encodeSoftBody3DComponent(registry->getComponent<SoftBody3DComponent>(entity));
    }

    if (signature.test(registry->getComponentId<Ragdoll3DComponent>())) {
        compNode[Catalog::getComponentName(ComponentType::Ragdoll3DComponent, true)] = encodeRagdoll3DComponent(registry->getComponent<Ragdoll3DComponent>(entity));
    }

    if (signature.test(registry->getComponentId<Vehicle3DComponent>())) {
        compNode[Catalog::getComponentName(ComponentType::Vehicle3DComponent, true)] = encodeVehicle3DComponent(registry->getComponent<Vehicle3DComponent>(entity));
    }

    if (signature.test(registry->getComponentId<Bone2DComponent>())) {
        compNode[Catalog::getComponentName(ComponentType::Bone2DComponent, true)] = encodeBone2DComponent(registry->getComponent<Bone2DComponent>(entity));
    }

    if (signature.test(registry->getComponentId<IK2DComponent>())) {
        compNode[Catalog::getComponentName(ComponentType::IK2DComponent, true)] = encodeIK2DComponent(registry->getComponent<IK2DComponent>(entity));
    }

    if (signature.test(registry->getComponentId<Ragdoll2DComponent>())) {
        compNode[Catalog::getComponentName(ComponentType::Ragdoll2DComponent, true)] = encodeRagdoll2DComponent(registry->getComponent<Ragdoll2DComponent>(entity));
    }

    if (signature.test(registry->getComponentId<Skin2DComponent>())) {
        compNode[Catalog::getComponentName(ComponentType::Skin2DComponent, true)] = encodeSkin2DComponent(registry->getComponent<Skin2DComponent>(entity));
    }

    if (signature.test(registry->getComponentId<IK3DComponent>())) {
        compNode[Catalog::getComponentName(ComponentType::IK3DComponent, true)] = encodeIK3DComponent(registry->getComponent<IK3DComponent>(entity));
    }

    if (signature.test(registry->getComponentId<ActionComponent>())) {
        ActionComponent action = registry->getComponent<ActionComponent>(entity);
        compNode[Catalog::getComponentName(ComponentType::ActionComponent, true)] = encodeActionComponent(action);
    }

    if (signature.test(registry->getComponentId<TimedActionComponent>())) {
        TimedActionComponent timed = registry->getComponent<TimedActionComponent>(entity);
        compNode[Catalog::getComponentName(ComponentType::TimedActionComponent, true)] = encodeTimedActionComponent(timed);
    }

    if (signature.test(registry->getComponentId<PositionActionComponent>())) {
        PositionActionComponent posAction = registry->getComponent<PositionActionComponent>(entity);
        compNode[Catalog::getComponentName(ComponentType::PositionActionComponent, true)] = encodePositionActionComponent(posAction);
    }

    if (signature.test(registry->getComponentId<RotationActionComponent>())) {
        RotationActionComponent rotAction = registry->getComponent<RotationActionComponent>(entity);
        compNode[Catalog::getComponentName(ComponentType::RotationActionComponent, true)] = encodeRotationActionComponent(rotAction);
    }

    if (signature.test(registry->getComponentId<ScaleActionComponent>())) {
        ScaleActionComponent scaleAction = registry->getComponent<ScaleActionComponent>(entity);
        compNode[Catalog::getComponentName(ComponentType::ScaleActionComponent, true)] = encodeScaleActionComponent(scaleAction);
    }

    if (signature.test(registry->getComponentId<ColorActionComponent>())) {
        ColorActionComponent colorAction = registry->getComponent<ColorActionComponent>(entity);
        compNode[Catalog::getComponentName(ComponentType::ColorActionComponent, true)] = encodeColorActionComponent(colorAction);
    }

    if (signature.test(registry->getComponentId<AlphaActionComponent>())) {
        AlphaActionComponent alphaAction = registry->getComponent<AlphaActionComponent>(entity);
        compNode[Catalog::getComponentName(ComponentType::AlphaActionComponent, true)] = encodeAlphaActionComponent(alphaAction);
    }

    if (signature.test(registry->getComponentId<SpriteAnimationComponent>())) {
        SpriteAnimationComponent spriteanim = registry->getComponent<SpriteAnimationComponent>(entity);
        compNode[Catalog::getComponentName(ComponentType::SpriteAnimationComponent, true)] = encodeSpriteAnimationComponent(spriteanim);
    }

    if (signature.test(registry->getComponentId<AnimationComponent>())) {
        AnimationComponent animation = registry->getComponent<AnimationComponent>(entity);
        compNode[Catalog::getComponentName(ComponentType::AnimationComponent, true)] = encodeAnimationComponent(animation);
    }

    if (signature.test(registry->getComponentId<BoneComponent>())) {
        BoneComponent bone = registry->getComponent<BoneComponent>(entity);
        compNode[Catalog::getComponentName(ComponentType::BoneComponent, true)] = encodeBoneComponent(bone);
    }

    // a model builds the skins of its meshes again when it loads
    if (signature.test(registry->getComponentId<SkinComponent>()) && !isModelBackedMesh(entity, registry, signature) &&
            !isGeneratedMesh(registry, signature)) {
        const SkinComponent& skin = registry->getComponent<SkinComponent>(entity);
        compNode[Catalog::getComponentName(ComponentType::SkinComponent, true)] = encodeSkinComponent(skin);
    }

    if (signature.test(registry->getComponentId<KeyframeTracksComponent>())) {
        KeyframeTracksComponent tracks = registry->getComponent<KeyframeTracksComponent>(entity);
        if (modelTrack) {
            tracks.times.clear();
            tracks.easings.clear();
        }
        compNode[Catalog::getComponentName(ComponentType::KeyframeTracksComponent, true)] = encodeKeyframeTracksComponent(tracks);
    }

    if (signature.test(registry->getComponentId<TranslateTracksComponent>())) {
        TranslateTracksComponent tracks = modelTrack ? TranslateTracksComponent() : registry->getComponent<TranslateTracksComponent>(entity);
        compNode[Catalog::getComponentName(ComponentType::TranslateTracksComponent, true)] = encodeTranslateTracksComponent(tracks);
    }

    if (signature.test(registry->getComponentId<RotateTracksComponent>())) {
        RotateTracksComponent tracks = modelTrack ? RotateTracksComponent() : registry->getComponent<RotateTracksComponent>(entity);
        compNode[Catalog::getComponentName(ComponentType::RotateTracksComponent, true)] = encodeRotateTracksComponent(tracks);
    }

    if (signature.test(registry->getComponentId<ScaleTracksComponent>())) {
        ScaleTracksComponent tracks = modelTrack ? ScaleTracksComponent() : registry->getComponent<ScaleTracksComponent>(entity);
        compNode[Catalog::getComponentName(ComponentType::ScaleTracksComponent, true)] = encodeScaleTracksComponent(tracks);
    }

    if (signature.test(registry->getComponentId<MorphTracksComponent>())) {
        MorphTracksComponent tracks = modelTrack ? MorphTracksComponent() : registry->getComponent<MorphTracksComponent>(entity);
        compNode[Catalog::getComponentName(ComponentType::MorphTracksComponent, true)] = encodeMorphTracksComponent(tracks);
    }

    if (signature.test(registry->getComponentId<ParticlesComponent>())) {
        ParticlesComponent particles = registry->getComponent<ParticlesComponent>(entity);
        compNode[Catalog::getComponentName(ComponentType::ParticlesComponent, true)] = encodeParticlesComponent(particles);
    }

    if (signature.test(registry->getComponentId<PointsComponent>())) {
        PointsComponent pts = registry->getComponent<PointsComponent>(entity);
        compNode[Catalog::getComponentName(ComponentType::PointsComponent, true)] = encodePointsComponent(pts);
    }

    if (signature.test(registry->getComponentId<LinesComponent>())) {
        LinesComponent lines = registry->getComponent<LinesComponent>(entity);
        compNode[Catalog::getComponentName(ComponentType::LinesComponent, true)] = encodeLinesComponent(lines);
    }

    if (signature.test(registry->getComponentId<PolygonComponent>())) {
        PolygonComponent polygon = registry->getComponent<PolygonComponent>(entity);
        compNode[Catalog::getComponentName(ComponentType::PolygonComponent, true)] = encodePolygonComponent(polygon);
    }

    if (signature.test(registry->getComponentId<MeshPolygonComponent>())) {
        MeshPolygonComponent polygon = registry->getComponent<MeshPolygonComponent>(entity);
        compNode[Catalog::getComponentName(ComponentType::MeshPolygonComponent, true)] = encodeMeshPolygonComponent(polygon);
    }

    if (signature.test(registry->getComponentId<InstancedMeshComponent>())) {
        InstancedMeshComponent instmesh = registry->getComponent<InstancedMeshComponent>(entity);
        compNode[Catalog::getComponentName(ComponentType::InstancedMeshComponent, true)] = encodeInstancedMeshComponent(instmesh);
    }

    if (signature.test(registry->getComponentId<BundleComponent>())) {
        BundleComponent bundle = registry->getComponent<BundleComponent>(entity);
        compNode[Catalog::getComponentName(ComponentType::BundleComponent, true)] = encodeBundleComponent(bundle);
    }

    return compNode;
}

// Appended last, a child is in place if its branch ends there
static bool endsInBranch(EntityRegistry* registry, Entity parent){
    auto transforms = registry->getComponentArray<Transform>();
    Entity entity = transforms->size() > 0 ? transforms->getEntity(transforms->size() - 1) : NULL_ENTITY;
    while (entity != NULL_ENTITY && entity != parent){
        const Transform* transform = registry->findComponent<Transform>(entity);
        entity = transform ? transform->parent : NULL_ENTITY;
    }
    return entity == parent;
}

void editor::Stream::decodeComponents(Entity entity, Entity parent, EntityRegistry* registry, const YAML::Node& compNode){
    std::string compName;

    Signature signature = registry->getSignature(entity);
    bool joinsBranch = false;

    compName = Catalog::getComponentName(ComponentType::Transform, true);
    if (compNode[compName]) {
        Transform* existing = registry->findComponent<Transform>(entity);
        Transform transform = decodeTransform(compNode[compName], existing);
        transform.parent = parent;
        if (!signature.test(registry->getComponentId<Transform>())){
            if (parent != NULL_ENTITY && !endsInBranch(registry, parent)){
                // its parent kept its place: it joins the branch below
                transform.parent = NULL_ENTITY;
                registry->addComponent<Transform>(entity, transform);
                joinsBranch = true;
            }else{
                registry->addComponent<Transform>(entity, transform);
            }
        }else{
            uint64_t flags = Catalog::getChangedUpdateFlags(ComponentType::Transform, existing, &transform);
            registry->addEntityChild(transform.parent, entity, false);
            registry->getComponent<Transform>(entity) = transform;
            Catalog::updateEntity(registry, entity, flags);
        }
    }

    compName = Catalog::getComponentName(ComponentType::MeshComponent, true);
    if (compNode[compName]) {
        warnRetiredShaderKeys(compNode[compName], "mesh", registry->getEntityName(entity));
        MeshComponent* existing = registry->findComponent<MeshComponent>(entity);
        MeshComponent mesh = decodeMeshComponent(compNode[compName], existing);
        if (!signature.test(registry->getComponentId<MeshComponent>())){
            registry->addComponent<MeshComponent>(entity, mesh);
        }else{
            uint64_t flags = Catalog::getChangedUpdateFlags(ComponentType::MeshComponent, existing, &mesh);
            registry->getComponent<MeshComponent>(entity) = mesh;
            Catalog::updateEntity(registry, entity, flags);
        }
    }

    compName = Catalog::getComponentName(ComponentType::UIComponent, true);
    if (compNode[compName]) {
        warnRetiredShaderKeys(compNode[compName], "UI", registry->getEntityName(entity));
        UIComponent* existing = registry->findComponent<UIComponent>(entity);
        UIComponent ui = decodeUIComponent(compNode[compName], existing);
        if (!signature.test(registry->getComponentId<UIComponent>())){
            registry->addComponent<UIComponent>(entity, ui);
        }else{
            uint64_t flags = Catalog::getChangedUpdateFlags(ComponentType::UIComponent, existing, &ui);
            registry->getComponent<UIComponent>(entity) = ui;
            Catalog::updateEntity(registry, entity, flags);
        }
    }

    compName = Catalog::getComponentName(ComponentType::ButtonComponent, true);
    if (compNode[compName]) {
        ButtonComponent* existing = registry->findComponent<ButtonComponent>(entity);
        ButtonComponent button = decodeButtonComponent(compNode[compName], existing);
        if (!signature.test(registry->getComponentId<ButtonComponent>())){
            registry->addComponent<ButtonComponent>(entity, button);
        }else{
            uint64_t flags = Catalog::getChangedUpdateFlags(ComponentType::ButtonComponent, existing, &button);
            registry->getComponent<ButtonComponent>(entity) = button;
            Catalog::updateEntity(registry, entity, flags);
        }
    }

    compName = Catalog::getComponentName(ComponentType::ScrollbarComponent, true);
    if (compNode[compName]) {
        ScrollbarComponent* existing = registry->findComponent<ScrollbarComponent>(entity);
        ScrollbarComponent scrollbar = decodeScrollbarComponent(compNode[compName], existing);
        if (!signature.test(registry->getComponentId<ScrollbarComponent>())){
            registry->addComponent<ScrollbarComponent>(entity, scrollbar);
        }else{
            uint64_t flags = Catalog::getChangedUpdateFlags(ComponentType::ScrollbarComponent, existing, &scrollbar);
            registry->getComponent<ScrollbarComponent>(entity) = scrollbar;
            Catalog::updateEntity(registry, entity, flags);
        }
    }

    compName = Catalog::getComponentName(ComponentType::ScrollViewComponent, true);
    if (compNode[compName]) {
        ScrollViewComponent* existing = registry->findComponent<ScrollViewComponent>(entity);
        ScrollViewComponent view = decodeScrollViewComponent(compNode[compName], existing);
        if (!signature.test(registry->getComponentId<ScrollViewComponent>())){
            registry->addComponent<ScrollViewComponent>(entity, view);
        }else{
            registry->getComponent<ScrollViewComponent>(entity) = view;
        }
    }

    compName = Catalog::getComponentName(ComponentType::ProgressbarComponent, true);
    if (compNode[compName]) {
        ProgressbarComponent* existing = registry->findComponent<ProgressbarComponent>(entity);
        ProgressbarComponent progressbar = decodeProgressbarComponent(compNode[compName], existing);
        if (!signature.test(registry->getComponentId<ProgressbarComponent>())){
            registry->addComponent<ProgressbarComponent>(entity, progressbar);
        }else{
            uint64_t flags = Catalog::getChangedUpdateFlags(ComponentType::ProgressbarComponent, existing, &progressbar);
            registry->getComponent<ProgressbarComponent>(entity) = progressbar;
            Catalog::updateEntity(registry, entity, flags);
        }
    }

    compName = Catalog::getComponentName(ComponentType::TextEditComponent, true);
    if (compNode[compName]) {
        TextEditComponent* existing = registry->findComponent<TextEditComponent>(entity);
        TextEditComponent textedit = decodeTextEditComponent(compNode[compName], existing);
        if (!signature.test(registry->getComponentId<TextEditComponent>())){
            registry->addComponent<TextEditComponent>(entity, textedit);
        }else{
            uint64_t flags = Catalog::getChangedUpdateFlags(ComponentType::TextEditComponent, existing, &textedit);
            registry->getComponent<TextEditComponent>(entity) = textedit;
            Catalog::updateEntity(registry, entity, flags);
        }
    }

    compName = Catalog::getComponentName(ComponentType::PanelComponent, true);
    if (compNode[compName]) {
        PanelComponent* existing = registry->findComponent<PanelComponent>(entity);
        PanelComponent panel = decodePanelComponent(compNode[compName], existing);
        if (!signature.test(registry->getComponentId<PanelComponent>())){
            registry->addComponent<PanelComponent>(entity, panel);
        }else{
            uint64_t flags = Catalog::getChangedUpdateFlags(ComponentType::PanelComponent, existing, &panel);
            registry->getComponent<PanelComponent>(entity) = panel;
            Catalog::updateEntity(registry, entity, flags);
        }
    }

    compName = Catalog::getComponentName(ComponentType::UILayoutComponent, true);
    if (compNode[compName]) {
        UILayoutComponent* existing = registry->findComponent<UILayoutComponent>(entity);
        UILayoutComponent layout = decodeUILayoutComponent(compNode[compName], existing);
        if (!signature.test(registry->getComponentId<UILayoutComponent>())){
            registry->addComponent<UILayoutComponent>(entity, layout);
        }else{
            uint64_t flags = Catalog::getChangedUpdateFlags(ComponentType::UILayoutComponent, existing, &layout);
            registry->getComponent<UILayoutComponent>(entity) = layout;
            Catalog::updateEntity(registry, entity, flags);
        }
    }

    compName = Catalog::getComponentName(ComponentType::UIContainerComponent, true);
    if (compNode[compName]) {
        UIContainerComponent* existing = registry->findComponent<UIContainerComponent>(entity);
        UIContainerComponent container = decodeUIContainerComponent(compNode[compName], existing);
        if (!signature.test(registry->getComponentId<UIContainerComponent>())){
            registry->addComponent<UIContainerComponent>(entity, container);
        }else{
            uint64_t flags = Catalog::getChangedUpdateFlags(ComponentType::UIContainerComponent, existing, &container);
            registry->getComponent<UIContainerComponent>(entity) = container;
            Catalog::updateEntity(registry, entity, flags);
        }
    }

    compName = Catalog::getComponentName(ComponentType::TextComponent, true);
    if (compNode[compName]) {
        TextComponent* existing = registry->findComponent<TextComponent>(entity);
        TextComponent text = decodeTextComponent(compNode[compName], existing);
        if (!signature.test(registry->getComponentId<TextComponent>())){
            registry->addComponent<TextComponent>(entity, text);
        }else{
            uint64_t flags = Catalog::getChangedUpdateFlags(ComponentType::TextComponent, existing, &text);
            registry->getComponent<TextComponent>(entity) = text;
            Catalog::updateEntity(registry, entity, flags);
        }
    }

    compName = Catalog::getComponentName(ComponentType::ImageComponent, true);
    if (compNode[compName]) {
        ImageComponent* existing = registry->findComponent<ImageComponent>(entity);
        ImageComponent image = decodeImageComponent(compNode[compName], existing);
        if (!signature.test(registry->getComponentId<ImageComponent>())){
            registry->addComponent<ImageComponent>(entity, image);
        }else{
            uint64_t flags = Catalog::getChangedUpdateFlags(ComponentType::ImageComponent, existing, &image);
            registry->getComponent<ImageComponent>(entity) = image;
            Catalog::updateEntity(registry, entity, flags);
        }
    }

    compName = Catalog::getComponentName(ComponentType::SpriteComponent, true);
    if (compNode[compName]) {
        SpriteComponent* existing = registry->findComponent<SpriteComponent>(entity);
        SpriteComponent sprite = decodeSpriteComponent(compNode[compName], existing);
        if (!signature.test(registry->getComponentId<SpriteComponent>())){
            registry->addComponent<SpriteComponent>(entity, sprite);
        }else{
            uint64_t flags = Catalog::getChangedUpdateFlags(ComponentType::SpriteComponent, existing, &sprite);
            registry->getComponent<SpriteComponent>(entity) = sprite;
            Catalog::updateEntity(registry, entity, flags);
        }
    }

    compName = Catalog::getComponentName(ComponentType::TilemapComponent, true);
    if (compNode[compName]) {
        TilemapComponent* existing = registry->findComponent<TilemapComponent>(entity);
        TilemapComponent tilemap = decodeTilemapComponent(compNode[compName], existing);
        if (!signature.test(registry->getComponentId<TilemapComponent>())){
            registry->addComponent<TilemapComponent>(entity, tilemap);
        }else{
            uint64_t flags = Catalog::getChangedUpdateFlags(ComponentType::TilemapComponent, existing, &tilemap);
            registry->getComponent<TilemapComponent>(entity) = tilemap;
            Catalog::updateEntity(registry, entity, flags);
        }
    }

    compName = Catalog::getComponentName(ComponentType::TerrainComponent, true);
    if (compNode[compName]) {
        TerrainComponent* existing = registry->findComponent<TerrainComponent>(entity);
        TerrainComponent terrain = decodeTerrainComponent(compNode[compName], existing);
        if (!signature.test(registry->getComponentId<TerrainComponent>())){
            registry->addComponent<TerrainComponent>(entity, terrain);
        }else{
            uint64_t flags = Catalog::getChangedUpdateFlags(ComponentType::TerrainComponent, existing, &terrain);
            registry->getComponent<TerrainComponent>(entity) = terrain;
            Catalog::updateEntity(registry, entity, flags);
        }
    }

    compName = Catalog::getComponentName(ComponentType::LightComponent, true);
    if (compNode[compName]) {
        LightComponent* existing = registry->findComponent<LightComponent>(entity);
        LightComponent light = decodeLightComponent(compNode[compName], existing);
        if (!signature.test(registry->getComponentId<LightComponent>())){
            registry->addComponent<LightComponent>(entity, light);
            Catalog::updateEntity(registry, entity, Catalog::getComponentStructuralUpdateFlags(ComponentType::LightComponent));
        }else{
            uint64_t flags = Catalog::getChangedUpdateFlags(ComponentType::LightComponent, existing, &light);
            registry->getComponent<LightComponent>(entity) = light;
            Catalog::updateEntity(registry, entity, flags);
        }
    }

    compName = Catalog::getComponentName(ComponentType::Light2DComponent, true);
    if (compNode[compName]) {
        Light2DComponent* existing = registry->findComponent<Light2DComponent>(entity);
        Light2DComponent light2d = decodeLight2DComponent(compNode[compName], existing);
        if (!signature.test(registry->getComponentId<Light2DComponent>())){
            registry->addComponent<Light2DComponent>(entity, light2d);
            Catalog::updateEntity(registry, entity, Catalog::getComponentStructuralUpdateFlags(ComponentType::Light2DComponent));
        }else{
            uint64_t flags = Catalog::getChangedUpdateFlags(ComponentType::Light2DComponent, existing, &light2d);
            registry->getComponent<Light2DComponent>(entity) = light2d;
            Catalog::updateEntity(registry, entity, flags);
        }
    }

    compName = Catalog::getComponentName(ComponentType::Occluder2DComponent, true);
    if (compNode[compName]) {
        Occluder2DComponent* existing = registry->findComponent<Occluder2DComponent>(entity);
        Occluder2DComponent occluder2d = decodeOccluder2DComponent(compNode[compName], existing);
        if (!signature.test(registry->getComponentId<Occluder2DComponent>())){
            registry->addComponent<Occluder2DComponent>(entity, occluder2d);
            Catalog::updateEntity(registry, entity, Catalog::getComponentStructuralUpdateFlags(ComponentType::Occluder2DComponent));
        }else{
            uint64_t flags = Catalog::getChangedUpdateFlags(ComponentType::Occluder2DComponent, existing, &occluder2d);
            registry->getComponent<Occluder2DComponent>(entity) = occluder2d;
            Catalog::updateEntity(registry, entity, flags);
        }
    }

    compName = Catalog::getComponentName(ComponentType::FogComponent, true);
    if (compNode[compName]) {
        FogComponent* existing = registry->findComponent<FogComponent>(entity);
        FogComponent fog = decodeFogComponent(compNode[compName], existing);
        if (!signature.test(registry->getComponentId<FogComponent>())){
            registry->addComponent<FogComponent>(entity, fog);
            Catalog::updateEntity(registry, entity, Catalog::getComponentStructuralUpdateFlags(ComponentType::FogComponent));
        }else{
            uint64_t flags = Catalog::getChangedUpdateFlags(ComponentType::FogComponent, existing, &fog);
            registry->getComponent<FogComponent>(entity) = fog;
            Catalog::updateEntity(registry, entity, flags);
        }
    }

    compName = Catalog::getComponentName(ComponentType::MirrorComponent, true);
    if (compNode[compName]) {
        MirrorComponent* existing = registry->findComponent<MirrorComponent>(entity);
        MirrorComponent mirror = decodeMirrorComponent(compNode[compName], existing);
        if (!signature.test(registry->getComponentId<MirrorComponent>())){
            registry->addComponent<MirrorComponent>(entity, mirror);
            Catalog::updateEntity(registry, entity, Catalog::getComponentStructuralUpdateFlags(ComponentType::MirrorComponent));
        }else{
            uint64_t flags = Catalog::getChangedUpdateFlags(ComponentType::MirrorComponent, existing, &mirror);
            registry->getComponent<MirrorComponent>(entity) = mirror;
            Catalog::updateEntity(registry, entity, flags);
        }
    }

    compName = Catalog::getComponentName(ComponentType::NetworkComponent, true);
    if (compNode[compName]) {
        NetworkComponent* existing = registry->findComponent<NetworkComponent>(entity);
        NetworkComponent network = decodeNetworkComponent(compNode[compName], existing);
        if (!signature.test(registry->getComponentId<NetworkComponent>())){
            registry->addComponent<NetworkComponent>(entity, network);
        }else{
            registry->getComponent<NetworkComponent>(entity) = network;
        }
    }

    compName = Catalog::getComponentName(ComponentType::ReflectionProbeComponent, true);
    if (compNode[compName]) {
        ReflectionProbeComponent* existing = registry->findComponent<ReflectionProbeComponent>(entity);
        ReflectionProbeComponent probe = decodeReflectionProbeComponent(compNode[compName], existing);
        if (!signature.test(registry->getComponentId<ReflectionProbeComponent>())){
            registry->addComponent<ReflectionProbeComponent>(entity, probe);
            Catalog::updateEntity(registry, entity, Catalog::getComponentStructuralUpdateFlags(ComponentType::ReflectionProbeComponent));
        }else{
            uint64_t flags = Catalog::getChangedUpdateFlags(ComponentType::ReflectionProbeComponent, existing, &probe);
            registry->getComponent<ReflectionProbeComponent>(entity) = probe;
            Catalog::updateEntity(registry, entity, flags);
        }
    }

    compName = Catalog::getComponentName(ComponentType::CameraComponent, true);
    if (compNode[compName]) {
        CameraComponent* existing = registry->findComponent<CameraComponent>(entity);
        CameraComponent camera = decodeCameraComponent(compNode[compName], existing);
        if (!signature.test(registry->getComponentId<CameraComponent>())){
            registry->addComponent<CameraComponent>(entity, camera);
        }else{
            uint64_t flags = Catalog::getChangedUpdateFlags(ComponentType::CameraComponent, existing, &camera);
            registry->getComponent<CameraComponent>(entity) = camera;
            Catalog::updateEntity(registry, entity, flags);
        }
    }

    compName = Catalog::getComponentName(ComponentType::SoundComponent, true);
    if (compNode[compName]) {
        SoundComponent* existing = registry->findComponent<SoundComponent>(entity);
        SoundComponent audio = decodeSoundComponent(compNode[compName], existing);
        if (!signature.test(registry->getComponentId<SoundComponent>())){
            registry->addComponent<SoundComponent>(entity, audio);
        }else{
            uint64_t flags = Catalog::getChangedUpdateFlags(ComponentType::SoundComponent, existing, &audio);
            registry->getComponent<SoundComponent>(entity) = audio;
            Catalog::updateEntity(registry, entity, flags);
        }
    }

    compName = Catalog::getComponentName(ComponentType::ScriptComponent, true);
    if (compNode[compName]) {
        ScriptComponent* existing = registry->findComponent<ScriptComponent>(entity);
        ScriptComponent script = decodeScriptComponent(compNode[compName], existing);
        if (!signature.test(registry->getComponentId<ScriptComponent>())){
            registry->addComponent<ScriptComponent>(entity, script);
        }else{
            uint64_t flags = Catalog::getChangedUpdateFlags(ComponentType::ScriptComponent, existing, &script);
            registry->getComponent<ScriptComponent>(entity) = script;
            Catalog::updateEntity(registry, entity, flags);
        }
    }

    compName = Catalog::getComponentName(ComponentType::SkyComponent, true);
    if (compNode[compName]) {
        warnRetiredShaderKeys(compNode[compName], "sky", registry->getEntityName(entity));
        SkyComponent* existing = registry->findComponent<SkyComponent>(entity);
        SkyComponent sky = decodeSkyComponent(compNode[compName], existing);
        if (!signature.test(registry->getComponentId<SkyComponent>())){
            registry->addComponent<SkyComponent>(entity, sky);
        }else{
            uint64_t flags = Catalog::getChangedUpdateFlags(ComponentType::SkyComponent, existing, &sky);
            registry->getComponent<SkyComponent>(entity) = sky;
            Catalog::updateEntity(registry, entity, flags);
        }
    }

    compName = Catalog::getComponentName(ComponentType::WaterComponent, true);
    if (compNode[compName]) {
        warnRetiredShaderKeys(compNode[compName], "water", registry->getEntityName(entity));
        WaterComponent* existing = registry->findComponent<WaterComponent>(entity);
        WaterComponent water = decodeWaterComponent(compNode[compName], existing);
        if (!signature.test(registry->getComponentId<WaterComponent>())){
            registry->addComponent<WaterComponent>(entity, water);
        }else{
            uint64_t flags = Catalog::getChangedUpdateFlags(ComponentType::WaterComponent, existing, &water);
            registry->getComponent<WaterComponent>(entity) = water;
            Catalog::updateEntity(registry, entity, flags);
        }
    }

    compName = Catalog::getComponentName(ComponentType::WaterExclusionComponent, true);
    if (compNode[compName]) {
        WaterExclusionComponent* existing = registry->findComponent<WaterExclusionComponent>(entity);
        WaterExclusionComponent exclusion = decodeWaterExclusionComponent(compNode[compName], existing);
        if (!signature.test(registry->getComponentId<WaterExclusionComponent>())){
            registry->addComponent<WaterExclusionComponent>(entity, exclusion);
        }else{
            uint64_t flags = Catalog::getChangedUpdateFlags(ComponentType::WaterExclusionComponent, existing, &exclusion);
            registry->getComponent<WaterExclusionComponent>(entity) = exclusion;
            Catalog::updateEntity(registry, entity, flags);
        }
    }

    compName = Catalog::getComponentName(ComponentType::ModelComponent, true);
    if (compNode[compName]) {
        ModelComponent* existing = registry->findComponent<ModelComponent>(entity);
        ModelComponent model = decodeModelComponent(compNode[compName], existing);
        if (!signature.test(registry->getComponentId<ModelComponent>())){
            registry->addComponent<ModelComponent>(entity, model);
        }else{
            uint64_t flags = Catalog::getChangedUpdateFlags(ComponentType::ModelComponent, existing, &model);
            registry->getComponent<ModelComponent>(entity) = model;
            Catalog::updateEntity(registry, entity, flags);
        }
    }

    compName = Catalog::getComponentName(ComponentType::Body2DComponent, true);
    if (compNode[compName]) {
        Body2DComponent* existing = registry->findComponent<Body2DComponent>(entity);
        Body2DComponent body = decodeBody2DComponent(compNode[compName], existing);
        if (!signature.test(registry->getComponentId<Body2DComponent>())){
            registry->addComponent<Body2DComponent>(entity, body);
        }else{
            uint64_t flags = Catalog::getChangedUpdateFlags(ComponentType::Body2DComponent, existing, &body);
            registry->getComponent<Body2DComponent>(entity) = body;
            Catalog::updateEntity(registry, entity, flags);
        }
    }

    compName = Catalog::getComponentName(ComponentType::Body3DComponent, true);
    if (compNode[compName]) {
        Body3DComponent* existing = registry->findComponent<Body3DComponent>(entity);
        Transform* bodyTransform = registry->findComponent<Transform>(entity);
        const Vector3 bodyScale = bodyTransform ? bodyTransform->scale : Vector3::UNIT_SCALE;
        Body3DComponent body = decodeBody3DComponent(compNode[compName], existing, bodyScale);
        if (!signature.test(registry->getComponentId<Body3DComponent>())){
            registry->addComponent<Body3DComponent>(entity, body);
        }else{
            uint64_t flags = Catalog::getChangedUpdateFlags(ComponentType::Body3DComponent, existing, &body);
            registry->getComponent<Body3DComponent>(entity) = body;
            Catalog::updateEntity(registry, entity, flags);
        }
    }

    compName = Catalog::getComponentName(ComponentType::Joint2DComponent, true);
    if (compNode[compName]) {
        Joint2DComponent* existing = registry->findComponent<Joint2DComponent>(entity);
        Joint2DComponent joint = decodeJoint2DComponent(compNode[compName], existing);
        if (!signature.test(registry->getComponentId<Joint2DComponent>())){
            registry->addComponent<Joint2DComponent>(entity, joint);
        }else{
            uint64_t flags = Catalog::getChangedUpdateFlags(ComponentType::Joint2DComponent, existing, &joint);
            registry->getComponent<Joint2DComponent>(entity) = joint;
            Catalog::updateEntity(registry, entity, flags);
        }
    }

    compName = Catalog::getComponentName(ComponentType::Joint3DComponent, true);
    if (compNode[compName]) {
        Joint3DComponent* existing = registry->findComponent<Joint3DComponent>(entity);
        Joint3DComponent joint = decodeJoint3DComponent(compNode[compName], existing);
        if (!signature.test(registry->getComponentId<Joint3DComponent>())){
            registry->addComponent<Joint3DComponent>(entity, joint);
        }else{
            uint64_t flags = Catalog::getChangedUpdateFlags(ComponentType::Joint3DComponent, existing, &joint);
            registry->getComponent<Joint3DComponent>(entity) = joint;
            Catalog::updateEntity(registry, entity, flags);
        }
    }

    compName = Catalog::getComponentName(ComponentType::Character3DComponent, true);
    if (compNode[compName]) {
        Character3DComponent* existing = registry->findComponent<Character3DComponent>(entity);
        Character3DComponent character = decodeCharacter3DComponent(compNode[compName], existing);
        if (!signature.test(registry->getComponentId<Character3DComponent>())){
            registry->addComponent<Character3DComponent>(entity, character);
        }else{
            uint64_t flags = Catalog::getChangedUpdateFlags(ComponentType::Character3DComponent, existing, &character);
            registry->getComponent<Character3DComponent>(entity) = character;
            Catalog::updateEntity(registry, entity, flags);
        }
    }

    compName = Catalog::getComponentName(ComponentType::Character2DComponent, true);
    if (compNode[compName]) {
        Character2DComponent* existing = registry->findComponent<Character2DComponent>(entity);
        Character2DComponent character = decodeCharacter2DComponent(compNode[compName], existing);
        if (!signature.test(registry->getComponentId<Character2DComponent>())){
            registry->addComponent<Character2DComponent>(entity, character);
        }else{
            registry->getComponent<Character2DComponent>(entity) = character;
        }
    }

    compName = Catalog::getComponentName(ComponentType::SoftBody3DComponent, true);
    if (compNode[compName]) {
        SoftBody3DComponent* existing = registry->findComponent<SoftBody3DComponent>(entity);
        SoftBody3DComponent softBody = decodeSoftBody3DComponent(compNode[compName], existing);
        if (!signature.test(registry->getComponentId<SoftBody3DComponent>())){
            registry->addComponent<SoftBody3DComponent>(entity, softBody);
        }else{
            uint64_t flags = Catalog::getChangedUpdateFlags(ComponentType::SoftBody3DComponent, existing, &softBody);
            registry->getComponent<SoftBody3DComponent>(entity) = softBody;
            Catalog::updateEntity(registry, entity, flags);
        }
    }

    compName = Catalog::getComponentName(ComponentType::Ragdoll3DComponent, true);
    if (compNode[compName]) {
        Ragdoll3DComponent* existing = registry->findComponent<Ragdoll3DComponent>(entity);
        Ragdoll3DComponent ragdoll = decodeRagdoll3DComponent(compNode[compName], existing);
        if (!signature.test(registry->getComponentId<Ragdoll3DComponent>())){
            registry->addComponent<Ragdoll3DComponent>(entity, ragdoll);
        }else{
            uint64_t flags = Catalog::getChangedUpdateFlags(ComponentType::Ragdoll3DComponent, existing, &ragdoll);
            registry->getComponent<Ragdoll3DComponent>(entity) = ragdoll;
            Catalog::updateEntity(registry, entity, flags);
        }
    }

    compName = Catalog::getComponentName(ComponentType::Vehicle3DComponent, true);
    if (compNode[compName]) {
        Vehicle3DComponent* existing = registry->findComponent<Vehicle3DComponent>(entity);
        Vehicle3DComponent vehicle = decodeVehicle3DComponent(compNode[compName], existing);
        if (!signature.test(registry->getComponentId<Vehicle3DComponent>())){
            registry->addComponent<Vehicle3DComponent>(entity, vehicle);
        }else{
            registry->getComponent<Vehicle3DComponent>(entity) = vehicle;
        }
    }

    compName = Catalog::getComponentName(ComponentType::Bone2DComponent, true);
    if (compNode[compName]) {
        Bone2DComponent* existing = registry->findComponent<Bone2DComponent>(entity);
        Bone2DComponent bone2d = decodeBone2DComponent(compNode[compName], existing);
        if (!signature.test(registry->getComponentId<Bone2DComponent>())){
            registry->addComponent<Bone2DComponent>(entity, bone2d);
        }else{
            uint64_t flags = Catalog::getChangedUpdateFlags(ComponentType::Bone2DComponent, existing, &bone2d);
            registry->getComponent<Bone2DComponent>(entity) = bone2d;
            Catalog::updateEntity(registry, entity, flags);
        }
    }

    compName = Catalog::getComponentName(ComponentType::IK2DComponent, true);
    if (compNode[compName]) {
        IK2DComponent* existing = registry->findComponent<IK2DComponent>(entity);
        IK2DComponent ik2d = decodeIK2DComponent(compNode[compName], existing);
        if (!signature.test(registry->getComponentId<IK2DComponent>())){
            registry->addComponent<IK2DComponent>(entity, ik2d);
        }else{
            uint64_t flags = Catalog::getChangedUpdateFlags(ComponentType::IK2DComponent, existing, &ik2d);
            registry->getComponent<IK2DComponent>(entity) = ik2d;
            Catalog::updateEntity(registry, entity, flags);
        }
    }

    compName = Catalog::getComponentName(ComponentType::Ragdoll2DComponent, true);
    if (compNode[compName]) {
        Ragdoll2DComponent* existing = registry->findComponent<Ragdoll2DComponent>(entity);
        Ragdoll2DComponent ragdoll2d = decodeRagdoll2DComponent(compNode[compName], existing);
        if (!signature.test(registry->getComponentId<Ragdoll2DComponent>())){
            registry->addComponent<Ragdoll2DComponent>(entity, ragdoll2d);
        }else{
            uint64_t flags = Catalog::getChangedUpdateFlags(ComponentType::Ragdoll2DComponent, existing, &ragdoll2d);
            registry->getComponent<Ragdoll2DComponent>(entity) = ragdoll2d;
            Catalog::updateEntity(registry, entity, flags);
        }
    }

    compName = Catalog::getComponentName(ComponentType::Skin2DComponent, true);
    if (compNode[compName]) {
        Skin2DComponent* existing = registry->findComponent<Skin2DComponent>(entity);
        Skin2DComponent skin2d = decodeSkin2DComponent(compNode[compName], existing);
        if (!signature.test(registry->getComponentId<Skin2DComponent>())){
            registry->addComponent<Skin2DComponent>(entity, skin2d);
        }else{
            uint64_t flags = Catalog::getChangedUpdateFlags(ComponentType::Skin2DComponent, existing, &skin2d);
            registry->getComponent<Skin2DComponent>(entity) = skin2d;
            Catalog::updateEntity(registry, entity, flags);
        }
    }

    compName = Catalog::getComponentName(ComponentType::IK3DComponent, true);
    if (compNode[compName]) {
        IK3DComponent* existing = registry->findComponent<IK3DComponent>(entity);
        IK3DComponent ik3d = decodeIK3DComponent(compNode[compName], existing);
        if (!signature.test(registry->getComponentId<IK3DComponent>())){
            registry->addComponent<IK3DComponent>(entity, ik3d);
        }else{
            registry->getComponent<IK3DComponent>(entity) = ik3d;
        }
    }

    compName = Catalog::getComponentName(ComponentType::ActionComponent, true);
    if (compNode[compName]) {
        ActionComponent* existing = registry->findComponent<ActionComponent>(entity);
        ActionComponent action = decodeActionComponent(compNode[compName], existing);
        if (!signature.test(registry->getComponentId<ActionComponent>())){
            registry->addComponent<ActionComponent>(entity, action);
        }else{
            uint64_t flags = Catalog::getChangedUpdateFlags(ComponentType::ActionComponent, existing, &action);
            registry->getComponent<ActionComponent>(entity) = action;
            Catalog::updateEntity(registry, entity, flags);
        }
    }

    compName = Catalog::getComponentName(ComponentType::TimedActionComponent, true);
    if (compNode[compName]) {
        TimedActionComponent* existing = registry->findComponent<TimedActionComponent>(entity);
        TimedActionComponent timed = decodeTimedActionComponent(compNode[compName], existing);
        if (!signature.test(registry->getComponentId<TimedActionComponent>())){
            registry->addComponent<TimedActionComponent>(entity, timed);
        }else{
            uint64_t flags = Catalog::getChangedUpdateFlags(ComponentType::TimedActionComponent, existing, &timed);
            registry->getComponent<TimedActionComponent>(entity) = timed;
            Catalog::updateEntity(registry, entity, flags);
        }
    }

    compName = Catalog::getComponentName(ComponentType::PositionActionComponent, true);
    if (compNode[compName]) {
        PositionActionComponent* existing = registry->findComponent<PositionActionComponent>(entity);
        PositionActionComponent posAction = decodePositionActionComponent(compNode[compName], existing);
        if (!signature.test(registry->getComponentId<PositionActionComponent>())){
            registry->addComponent<PositionActionComponent>(entity, posAction);
        }else{
            uint64_t flags = Catalog::getChangedUpdateFlags(ComponentType::PositionActionComponent, existing, &posAction);
            registry->getComponent<PositionActionComponent>(entity) = posAction;
            Catalog::updateEntity(registry, entity, flags);
        }
    }

    compName = Catalog::getComponentName(ComponentType::RotationActionComponent, true);
    if (compNode[compName]) {
        RotationActionComponent* existing = registry->findComponent<RotationActionComponent>(entity);
        RotationActionComponent rotAction = decodeRotationActionComponent(compNode[compName], existing);
        if (!signature.test(registry->getComponentId<RotationActionComponent>())){
            registry->addComponent<RotationActionComponent>(entity, rotAction);
        }else{
            uint64_t flags = Catalog::getChangedUpdateFlags(ComponentType::RotationActionComponent, existing, &rotAction);
            registry->getComponent<RotationActionComponent>(entity) = rotAction;
            Catalog::updateEntity(registry, entity, flags);
        }
    }

    compName = Catalog::getComponentName(ComponentType::ScaleActionComponent, true);
    if (compNode[compName]) {
        ScaleActionComponent* existing = registry->findComponent<ScaleActionComponent>(entity);
        ScaleActionComponent scaleAction = decodeScaleActionComponent(compNode[compName], existing);
        if (!signature.test(registry->getComponentId<ScaleActionComponent>())){
            registry->addComponent<ScaleActionComponent>(entity, scaleAction);
        }else{
            uint64_t flags = Catalog::getChangedUpdateFlags(ComponentType::ScaleActionComponent, existing, &scaleAction);
            registry->getComponent<ScaleActionComponent>(entity) = scaleAction;
            Catalog::updateEntity(registry, entity, flags);
        }
    }

    compName = Catalog::getComponentName(ComponentType::ColorActionComponent, true);
    if (compNode[compName]) {
        ColorActionComponent* existing = registry->findComponent<ColorActionComponent>(entity);
        ColorActionComponent colorAction = decodeColorActionComponent(compNode[compName], existing);
        if (!signature.test(registry->getComponentId<ColorActionComponent>())){
            registry->addComponent<ColorActionComponent>(entity, colorAction);
        }else{
            uint64_t flags = Catalog::getChangedUpdateFlags(ComponentType::ColorActionComponent, existing, &colorAction);
            registry->getComponent<ColorActionComponent>(entity) = colorAction;
            Catalog::updateEntity(registry, entity, flags);
        }
    }

    compName = Catalog::getComponentName(ComponentType::AlphaActionComponent, true);
    if (compNode[compName]) {
        AlphaActionComponent* existing = registry->findComponent<AlphaActionComponent>(entity);
        AlphaActionComponent alphaAction = decodeAlphaActionComponent(compNode[compName], existing);
        if (!signature.test(registry->getComponentId<AlphaActionComponent>())){
            registry->addComponent<AlphaActionComponent>(entity, alphaAction);
        }else{
            uint64_t flags = Catalog::getChangedUpdateFlags(ComponentType::AlphaActionComponent, existing, &alphaAction);
            registry->getComponent<AlphaActionComponent>(entity) = alphaAction;
            Catalog::updateEntity(registry, entity, flags);
        }
    }

    compName = Catalog::getComponentName(ComponentType::SpriteAnimationComponent, true);
    if (compNode[compName]) {
        SpriteAnimationComponent* existing = registry->findComponent<SpriteAnimationComponent>(entity);
        SpriteAnimationComponent spriteanim = decodeSpriteAnimationComponent(compNode[compName], existing);
        if (!signature.test(registry->getComponentId<SpriteAnimationComponent>())){
            registry->addComponent<SpriteAnimationComponent>(entity, spriteanim);
        }else{
            uint64_t flags = Catalog::getChangedUpdateFlags(ComponentType::SpriteAnimationComponent, existing, &spriteanim);
            registry->getComponent<SpriteAnimationComponent>(entity) = spriteanim;
            Catalog::updateEntity(registry, entity, flags);
        }
    }

    compName = Catalog::getComponentName(ComponentType::AnimationComponent, true);
    if (compNode[compName]) {
        AnimationComponent* existing = registry->findComponent<AnimationComponent>(entity);
        AnimationComponent animation = decodeAnimationComponent(compNode[compName], existing);
        if (!signature.test(registry->getComponentId<AnimationComponent>())){
            registry->addComponent<AnimationComponent>(entity, animation);
        }else{
            uint64_t flags = Catalog::getChangedUpdateFlags(ComponentType::AnimationComponent, existing, &animation);
            registry->getComponent<AnimationComponent>(entity) = animation;
            Catalog::updateEntity(registry, entity, flags);
        }
    }

    compName = Catalog::getComponentName(ComponentType::BoneComponent, true);
    if (compNode[compName]) {
        BoneComponent* existing = registry->findComponent<BoneComponent>(entity);
        BoneComponent bone = decodeBoneComponent(compNode[compName], existing);
        if (!signature.test(registry->getComponentId<BoneComponent>())){
            registry->addComponent<BoneComponent>(entity, bone);
        }else{
            registry->getComponent<BoneComponent>(entity) = bone;
        }
    }

    compName = Catalog::getComponentName(ComponentType::SkinComponent, true);
    // Backward compatibility: the MeshComponent kept the palette before, remove it in a future release.
    // Meshes outside a model all saved one, so only a posed palette becomes a skin.
    const std::string meshName = Catalog::getComponentName(ComponentType::MeshComponent, true);
    bool legacySkin = false;
    if (!compNode[compName] && compNode[meshName] && compNode[meshName]["bonesMatrix"]) {
        for (const auto& bone : compNode[meshName]["bonesMatrix"]) {
            if (!(decodeMatrix4(bone) == Matrix4())) {
                legacySkin = true;
                break;
            }
        }
    }
    if (compNode[compName] || legacySkin) {
        SkinComponent* existing = registry->findComponent<SkinComponent>(entity);
        SkinComponent skin = decodeSkinComponent(legacySkin ? compNode[meshName] : compNode[compName], existing);
        if (!signature.test(registry->getComponentId<SkinComponent>())){
            registry->addComponent<SkinComponent>(entity, skin);
        }else{
            uint64_t flags = Catalog::getChangedUpdateFlags(ComponentType::SkinComponent, existing, &skin);
            registry->getComponent<SkinComponent>(entity) = skin;
            Catalog::updateEntity(registry, entity, flags);
        }
        // the palette poses the mesh, so its bounds follow, as after an animation step
        if (MeshComponent* mesh = registry->findComponent<MeshComponent>(entity)) {
            mesh->needUpdateAABB = true;
        }
    }

    compName = Catalog::getComponentName(ComponentType::KeyframeTracksComponent, true);
    if (compNode[compName]) {
        KeyframeTracksComponent* existing = registry->findComponent<KeyframeTracksComponent>(entity);
        KeyframeTracksComponent tracks = decodeKeyframeTracksComponent(compNode[compName], existing);
        if (!signature.test(registry->getComponentId<KeyframeTracksComponent>())){
            registry->addComponent<KeyframeTracksComponent>(entity, tracks);
        }else{
            registry->getComponent<KeyframeTracksComponent>(entity) = tracks;
        }
    }

    compName = Catalog::getComponentName(ComponentType::TranslateTracksComponent, true);
    if (compNode[compName]) {
        TranslateTracksComponent* existing = registry->findComponent<TranslateTracksComponent>(entity);
        TranslateTracksComponent tracks = decodeTranslateTracksComponent(compNode[compName], existing);
        if (!signature.test(registry->getComponentId<TranslateTracksComponent>())){
            registry->addComponent<TranslateTracksComponent>(entity, tracks);
        }else{
            registry->getComponent<TranslateTracksComponent>(entity) = tracks;
        }
    }

    compName = Catalog::getComponentName(ComponentType::RotateTracksComponent, true);
    if (compNode[compName]) {
        RotateTracksComponent* existing = registry->findComponent<RotateTracksComponent>(entity);
        RotateTracksComponent tracks = decodeRotateTracksComponent(compNode[compName], existing);
        if (!signature.test(registry->getComponentId<RotateTracksComponent>())){
            registry->addComponent<RotateTracksComponent>(entity, tracks);
        }else{
            registry->getComponent<RotateTracksComponent>(entity) = tracks;
        }
    }

    compName = Catalog::getComponentName(ComponentType::ScaleTracksComponent, true);
    if (compNode[compName]) {
        ScaleTracksComponent* existing = registry->findComponent<ScaleTracksComponent>(entity);
        ScaleTracksComponent tracks = decodeScaleTracksComponent(compNode[compName], existing);
        if (!signature.test(registry->getComponentId<ScaleTracksComponent>())){
            registry->addComponent<ScaleTracksComponent>(entity, tracks);
        }else{
            registry->getComponent<ScaleTracksComponent>(entity) = tracks;
        }
    }

    compName = Catalog::getComponentName(ComponentType::MorphTracksComponent, true);
    if (compNode[compName]) {
        MorphTracksComponent* existing = registry->findComponent<MorphTracksComponent>(entity);
        MorphTracksComponent tracks = decodeMorphTracksComponent(compNode[compName], existing);
        if (!signature.test(registry->getComponentId<MorphTracksComponent>())){
            registry->addComponent<MorphTracksComponent>(entity, tracks);
        }else{
            registry->getComponent<MorphTracksComponent>(entity) = tracks;
        }
    }

    compName = Catalog::getComponentName(ComponentType::ParticlesComponent, true);
    if (compNode[compName]) {
        ParticlesComponent* existing = registry->findComponent<ParticlesComponent>(entity);
        ParticlesComponent particles = decodeParticlesComponent(compNode[compName], existing);
        if (!signature.test(registry->getComponentId<ParticlesComponent>())){
            registry->addComponent<ParticlesComponent>(entity, particles);
        }else{
            registry->getComponent<ParticlesComponent>(entity) = particles;
        }
    }

    compName = Catalog::getComponentName(ComponentType::PointsComponent, true);
    if (compNode[compName]) {
        warnRetiredShaderKeys(compNode[compName], "points", registry->getEntityName(entity));
        PointsComponent* existing = registry->findComponent<PointsComponent>(entity);
        PointsComponent pts = decodePointsComponent(compNode[compName], existing);
        if (!signature.test(registry->getComponentId<PointsComponent>())) {
            registry->addComponent<PointsComponent>(entity, pts);
        } else {
            registry->getComponent<PointsComponent>(entity) = pts;
        }
    }

    compName = Catalog::getComponentName(ComponentType::LinesComponent, true);
    if (compNode[compName]) {
        warnRetiredShaderKeys(compNode[compName], "lines", registry->getEntityName(entity));
        LinesComponent* existing = registry->findComponent<LinesComponent>(entity);
        LinesComponent lines = decodeLinesComponent(compNode[compName], existing);
        if (!signature.test(registry->getComponentId<LinesComponent>())) {
            registry->addComponent<LinesComponent>(entity, lines);
        } else {
            registry->getComponent<LinesComponent>(entity) = lines;
        }
    }

    compName = Catalog::getComponentName(ComponentType::PolygonComponent, true);
    if (compNode[compName]) {
        PolygonComponent* existing = registry->findComponent<PolygonComponent>(entity);
        PolygonComponent polygon = decodePolygonComponent(compNode[compName], existing);
        if (!signature.test(registry->getComponentId<PolygonComponent>())) {
            registry->addComponent<PolygonComponent>(entity, polygon);
        } else {
            registry->getComponent<PolygonComponent>(entity) = polygon;
        }
    }

    compName = Catalog::getComponentName(ComponentType::MeshPolygonComponent, true);
    if (compNode[compName]) {
        MeshPolygonComponent* existing = registry->findComponent<MeshPolygonComponent>(entity);
        MeshPolygonComponent polygon = decodeMeshPolygonComponent(compNode[compName], existing);
        if (!signature.test(registry->getComponentId<MeshPolygonComponent>())) {
            registry->addComponent<MeshPolygonComponent>(entity, polygon);
        } else {
            registry->getComponent<MeshPolygonComponent>(entity) = polygon;
        }
    }

    compName = Catalog::getComponentName(ComponentType::InstancedMeshComponent, true);
    if (compNode[compName]) {
        InstancedMeshComponent* existing = registry->findComponent<InstancedMeshComponent>(entity);
        InstancedMeshComponent instmesh = decodeInstancedMeshComponent(compNode[compName], existing);
        if (!signature.test(registry->getComponentId<InstancedMeshComponent>())){
            registry->addComponent<InstancedMeshComponent>(entity, instmesh);
        }else{
            uint64_t flags = Catalog::getChangedUpdateFlags(ComponentType::InstancedMeshComponent, existing, &instmesh);
            registry->getComponent<InstancedMeshComponent>(entity) = instmesh;
            Catalog::updateEntity(registry, entity, flags);
        }
    }

    compName = Catalog::getComponentName(ComponentType::BundleComponent, true);
    if (compNode[compName]) {
        BundleComponent* existing = registry->findComponent<BundleComponent>(entity);
        BundleComponent bundle = decodeBundleComponent(compNode[compName], existing);
        if (!signature.test(registry->getComponentId<BundleComponent>())){
            registry->addComponent<BundleComponent>(entity, bundle);
        }else{
            registry->getComponent<BundleComponent>(entity) = bundle;
        }
    }

    // last, so every component it has is sorted along with the Transform
    if (joinsBranch){
        registry->addEntityChild(parent, entity, false);
    }
}

YAML::Node editor::Stream::encodeTransform(const Transform& transform) {
    YAML::Node transformNode;

    transformNode["position"] = encodeVector3(transform.position);
    transformNode["rotation"] = encodeQuaternion(transform.rotation);
    transformNode["scale"] = encodeVector3(transform.scale);
    transformNode["worldPosition"] = encodeVector3(transform.worldPosition);
    transformNode["worldRotation"] = encodeQuaternion(transform.worldRotation);
    transformNode["worldScale"] = encodeVector3(transform.worldScale);
    transformNode["localMatrix"] = encodeMatrix4(transform.localMatrix);
    transformNode["modelMatrix"] = encodeMatrix4(transform.modelMatrix);
    transformNode["normalMatrix"] = encodeMatrix4(transform.normalMatrix);
    //transformNode["modelViewProjectionMatrix"] = encodeMatrix4(transform.modelViewProjectionMatrix);
    transformNode["visible"] = transform.visible;
    if (transform.layers != 0)
        transformNode["layers"] = transform.layers;
    //transformNode["parent"] = transform.parent;
    //transformNode["distanceToCamera"] = transform.distanceToCamera;
    transformNode["billboardRotation"] = encodeQuaternion(transform.billboardRotation);
    transformNode["billboard"] = transform.billboard;
    transformNode["fakeBillboard"] = transform.fakeBillboard;
    transformNode["cylindricalBillboard"] = transform.cylindricalBillboard;
    //transformNode["needUpdate"] = transform.needUpdate;

    return transformNode;
}

Transform editor::Stream::decodeTransform(const YAML::Node& node, const Transform* oldTransform) {
    Transform transform;

    // Use old values as defaults if provided
    if (oldTransform) {
        transform = *oldTransform;
    }

    if (node["position"]) transform.position = decodeVector3(node["position"]);
    if (node["rotation"]) transform.rotation = decodeQuaternion(node["rotation"]);
    if (node["scale"]) transform.scale = decodeVector3(node["scale"]);
    if (node["worldPosition"]) transform.worldPosition = decodeVector3(node["worldPosition"]);
    if (node["worldRotation"]) transform.worldRotation = decodeQuaternion(node["worldRotation"]);
    if (node["worldScale"]) transform.worldScale = decodeVector3(node["worldScale"]);
    if (node["localMatrix"]) transform.localMatrix = decodeMatrix4(node["localMatrix"]);
    if (node["modelMatrix"]) transform.modelMatrix = decodeMatrix4(node["modelMatrix"]);
    if (node["normalMatrix"]) transform.normalMatrix = decodeMatrix4(node["normalMatrix"]);
    //if (node["modelViewProjectionMatrix"]) transform.modelViewProjectionMatrix = decodeMatrix4(node["modelViewProjectionMatrix"]);
    if (node["visible"]) transform.visible = node["visible"].as<bool>();
    transform.layers = node["layers"] ? node["layers"].as<uint32_t>() : 0;
    //transform.parent = node["parent"].as<Entity>();
    //if (node["distanceToCamera"]) transform.distanceToCamera = node["distanceToCamera"].as<float>();
    if (node["billboardRotation"]) transform.billboardRotation = decodeQuaternion(node["billboardRotation"]);
    if (node["billboard"]) transform.billboard = node["billboard"].as<bool>();
    if (node["fakeBillboard"]) transform.fakeBillboard = node["fakeBillboard"].as<bool>();
    if (node["cylindricalBillboard"]) transform.cylindricalBillboard = node["cylindricalBillboard"].as<bool>();
    // the saved matrices may be from another parent or place
    transform.needUpdate = true;

    return transform;
}

YAML::Node editor::Stream::encodeMeshComponent(const MeshComponent& mesh, bool encodeBuffers, bool embedTextureData) {
    YAML::Node node;

    //node["loaded"] = mesh.loaded;
    //node["loadCalled"] = mesh.loadCalled;

    if (encodeBuffers){
        node["buffer"] = encodeInterleavedBuffer(mesh.buffer);
        node["indices"] = encodeIndexBuffer(mesh.indices);
        // eBuffers are not saved: they point into model data that the model reloads
    }

    //node["vertexCount"] = mesh.vertexCount;

    // Encode submeshes
    YAML::Node submeshesNode;
    for(unsigned int i = 0; i < mesh.numSubmeshes; i++) {
        submeshesNode.push_back(encodeSubmesh(mesh.submeshes[i], embedTextureData));
    }
    node["submeshes"] = submeshesNode;
    //node["numSubmeshes"] = mesh.numSubmeshes;

    node["normAdjustJoint"] = mesh.normAdjustJoint;
    node["normAdjustWeight"] = mesh.normAdjustWeight;

    // Written only when set
    if (std::any_of(std::begin(mesh.morphWeights), std::end(mesh.morphWeights), [](float weight) { return weight != 0.0f; })) {
        YAML::Node morphWeightsNode;
        morphWeightsNode.SetStyle(YAML::EmitterStyle::Flow);
        for(int i = 0; i < MAX_MORPHTARGETS; i++) {
            morphWeightsNode.push_back(mesh.morphWeights[i]);
        }
        node["morphWeights"] = morphWeightsNode;
    }

    // Encode AABBs
    node["aabb"] = encodeAABB(mesh.aabb);
    node["verticesAABB"] = encodeAABB(mesh.verticesAABB);
    node["worldAABB"] = encodeAABB(mesh.worldAABB);

    node["receiveLights"] = mesh.receiveLights;
    node["receiveIBL"] = mesh.receiveIBL;
    node["castShadows"] = mesh.castShadows;
    node["receiveShadows"] = mesh.receiveShadows;
    node["lodEnabled"] = mesh.lodEnabled;
    node["lodBias"] = mesh.lodBias;
    node["renderInReflectionProbes"] = mesh.renderInReflectionProbes;
    node["shadowsBillboard"] = mesh.shadowsBillboard;
    node["transparent"] = mesh.transparent;

    node["cullingMode"] = cullingModeToString(mesh.cullingMode);
    node["windingOrder"] = windingOrderToString(mesh.windingOrder);

    if (mesh.vertexOffsetMax != 0.0f)
        node["vertexOffsetMax"] = mesh.vertexOffsetMax;
    if (mesh.sortOffset != 0.0f)
        node["sortOffset"] = mesh.sortOffset;
    if (!mesh.autoTransparency)
        node["autoTransparency"] = false;

    //node["needUpdateBuffer"] = mesh.needUpdateBuffer;
    //node["needReload"] = mesh.needReload;

    return node;
}

MeshComponent editor::Stream::decodeMeshComponent(const YAML::Node& node, const MeshComponent* oldMesh) {
    MeshComponent mesh;

    // Use old values as defaults if provided
    if (oldMesh) {
        mesh = *oldMesh;
    }

    //mesh.loaded = node["loaded"].as<bool>();
    //mesh.loadCalled = node["loadCalled"].as<bool>();

    // Decode buffers using generic methods
    if (node["buffer"]) {
        decodeInterleavedBuffer(mesh.buffer, node["buffer"]);
        // Counted from the new buffer when the mesh loads
        mesh.vertexCount = 0;
    }

    if (node["indices"]) {
        decodeIndexBuffer(mesh.indices, node["indices"]);
    }

    //mesh.vertexCount = node["vertexCount"].as<uint32_t>();

    // Decode submeshes
    if (node["submeshes"]) {
        auto submeshesNode = node["submeshes"];
        for(unsigned int i = 0; i < submeshesNode.size() && mesh.submeshes.validIndex(static_cast<int>(i)); i++) {
            mesh.submeshes[i] = decodeSubmesh(submeshesNode[i], &mesh.submeshes[i]);
        }
        mesh.numSubmeshes = submeshesNode.size();
    }

    if (node["normAdjustJoint"]) mesh.normAdjustJoint = node["normAdjustJoint"].as<float>();
    if (node["normAdjustWeight"]) mesh.normAdjustWeight = node["normAdjustWeight"].as<float>();

    // Written only when set
    for(int i = 0; i < MAX_MORPHTARGETS; i++) {
        mesh.morphWeights[i] = node["morphWeights"] ? node["morphWeights"][i].as<float>() : 0.0f;
    }

    if (node["aabb"]) mesh.aabb = decodeAABB(node["aabb"]);
    if (node["verticesAABB"]) mesh.verticesAABB = decodeAABB(node["verticesAABB"]);
    if (node["worldAABB"]) mesh.worldAABB = decodeAABB(node["worldAABB"]);

    if (node["receiveLights"]) mesh.receiveLights = node["receiveLights"].as<bool>();
    if (node["receiveIBL"]) mesh.receiveIBL = node["receiveIBL"].as<bool>();
    if (node["castShadows"]) mesh.castShadows = node["castShadows"].as<bool>();
    if (node["receiveShadows"]) mesh.receiveShadows = node["receiveShadows"].as<bool>();
    if (node["lodEnabled"]) mesh.lodEnabled = node["lodEnabled"].as<bool>();
    mesh.lodBias = decodeFinite(node["lodBias"], mesh.lodBias);
    if (node["renderInReflectionProbes"]) mesh.renderInReflectionProbes = node["renderInReflectionProbes"].as<bool>();
    if (node["shadowsBillboard"]) mesh.shadowsBillboard = node["shadowsBillboard"].as<bool>();
    if (node["transparent"]) mesh.transparent = node["transparent"].as<bool>();

    if (node["cullingMode"]) mesh.cullingMode = stringToCullingMode(node["cullingMode"].as<std::string>());
    if (node["windingOrder"]) mesh.windingOrder = stringToWindingOrder(node["windingOrder"].as<std::string>());

    // Written only when set
    mesh.vertexOffsetMax = decodeFinite(node["vertexOffsetMax"], 0.0f);
    mesh.sortOffset = decodeFinite(node["sortOffset"], 0.0f);
    mesh.autoTransparency = node["autoTransparency"] ? node["autoTransparency"].as<bool>() : true;
    mesh.needUpdateShaderUniforms = true;

    //mesh.needUpdateBuffer = node["needUpdateBuffer"].as<bool>();
    //mesh.needReload = node["needReload"].as<bool>();

    return mesh;
}

YAML::Node editor::Stream::encodeUIComponent(const UIComponent& ui, bool encodeBuffers, bool fontAtlas) {
    YAML::Node node;
    //node["loaded"] = ui.loaded;
    //node["loadCalled"] = ui.loadCalled;
    if (encodeBuffers){
        node["buffer"] = encodeBuffer(ui.buffer);
        node["indices"] = encodeBuffer(ui.indices);
        node["minBufferCount"] = ui.minBufferCount;
        node["minIndicesCount"] = ui.minIndicesCount;
    }

    //node["render"] = {}; // ObjectRender not serialized here
    //node["shader"] = {}; // shared_ptr<ShaderRender> not serialized
    //node["shaderProperties"] = ui.shaderProperties;
    //node["slotVSParams"] = ui.slotVSParams;
    //node["slotFSParams"] = ui.slotFSParams;

    node["primitiveType"] = primitiveTypeToString(ui.primitiveType);
    node["vertexCount"] = ui.vertexCount;

    node["aabb"] = encodeAABB(ui.aabb);
    node["worldAABB"] = encodeAABB(ui.worldAABB);

    // a text remakes its atlas from the font, keeping the sampler
    node["texture"] = fontAtlas ? encodeTextureSampler(ui.texture) : encodeTexture(ui.texture);
    node["color"] = encodeVector4(ui.color);
    // FunctionSubscribe fields are not serializable

    node["automaticFlipY"] = ui.automaticFlipY;
    node["flipY"] = ui.flipY;

    node["pointerMoved"] = ui.pointerMoved;
    node["focused"] = ui.focused;

    if (!ui.shader.empty())
        node["shader"] = ui.shader;
    encodeShaderTextures(node, "shaderTextures", ui.shaderTextures);
    if (!ui.shaderUniforms.empty())
        node["shaderUniforms"] = encodeShaderUniforms(ui.shaderUniforms);

    //node["needReload"] = ui.needReload;
    //node["needUpdateAABB"] = ui.needUpdateAABB;
    //node["needUpdateBuffer"] = ui.needUpdateBuffer;
    //node["needUpdateTexture"] = ui.needUpdateTexture;

    return node;
}

UIComponent editor::Stream::decodeUIComponent(const YAML::Node& node, const UIComponent* oldUI) {
    UIComponent ui;

    // Use old values as defaults if provided
    if (oldUI) {
        ui = *oldUI;
    }

    //ui.loaded = node["loaded"].as<bool>();
    //ui.loadCalled = node["loadCalled"].as<bool>();

    if (node["buffer"]) decodeInterleavedBuffer(ui.buffer, node["buffer"]);
    if (node["indices"]) decodeIndexBuffer(ui.indices, node["indices"]);
    if (node["minBufferCount"]) ui.minBufferCount = node["minBufferCount"].as<unsigned int>();
    if (node["minIndicesCount"]) ui.minIndicesCount = node["minIndicesCount"].as<unsigned int>();

    // ui.render and ui.shader can't be deserialized here
    // ui.shaderProperties = node["shaderProperties"].as<std::string>();
    //ui.slotVSParams = node["slotVSParams"].as<int>();
    //ui.slotFSParams = node["slotFSParams"].as<int>();

    if (node["primitiveType"]) ui.primitiveType = stringToPrimitiveType(node["primitiveType"].as<std::string>());
    if (node["vertexCount"]) ui.vertexCount = node["vertexCount"].as<unsigned int>();

    if (node["aabb"]) ui.aabb = decodeAABB(node["aabb"]);
    if (node["worldAABB"]) ui.worldAABB = decodeAABB(node["worldAABB"]);

    if (node["texture"]) ui.texture = decodeTexture(node["texture"]);
    if (node["color"]) ui.color = decodeVector4(node["color"]);

    if (node["automaticFlipY"]) ui.automaticFlipY = node["automaticFlipY"].as<bool>();
    if (node["flipY"]) ui.flipY = node["flipY"].as<bool>();

    if (node["pointerMoved"]) ui.pointerMoved = node["pointerMoved"].as<bool>();
    if (node["focused"]) ui.focused = node["focused"].as<bool>();

    // Written only when set
    ui.shader = node["shader"] ? node["shader"].as<std::string>() : "";
    ui.shaderTextures = decodeShaderTextures(node["shaderTextures"]);
    ui.shaderUniforms = decodeShaderUniforms(node["shaderUniforms"]);
    ui.needUpdateShaderUniforms = true;

    //ui.needReload = node["needReload"].as<bool>();
    //ui.needUpdateAABB = node["needUpdateAABB"].as<bool>();
    //ui.needUpdateBuffer = node["needUpdateBuffer"].as<bool>();
    //ui.needUpdateTexture = node["needUpdateTexture"].as<bool>();

    return ui;
}

YAML::Node editor::Stream::encodeButtonComponent(const ButtonComponent& button) {
    YAML::Node node;
    node["label"] = button.label;
    node["textureNormal"] = encodeTexture(button.textureNormal);
    node["textureHovered"] = encodeTexture(button.textureHovered);
    node["texturePressed"] = encodeTexture(button.texturePressed);
    node["textureDisabled"] = encodeTexture(button.textureDisabled);
    if (button.frameHovered != SpriteFrameData::none()) node["frameHovered"] = encodeSpriteFrameData(button.frameHovered);
    if (button.framePressed != SpriteFrameData::none()) node["framePressed"] = encodeSpriteFrameData(button.framePressed);
    if (button.frameDisabled != SpriteFrameData::none()) node["frameDisabled"] = encodeSpriteFrameData(button.frameDisabled);
    node["colorNormal"] = encodeVector4(button.colorNormal);
    node["colorHovered"] = encodeVector4(button.colorHovered);
    node["colorPressed"] = encodeVector4(button.colorPressed);
    node["colorDisabled"] = encodeVector4(button.colorDisabled);
    node["scaleHovered"] = button.scaleHovered;
    node["scalePressed"] = button.scalePressed;
    node["transitionTime"] = button.transitionTime;
    node["disabled"] = button.disabled;
    node["focusable"] = button.focusable;
    return node;
}

ButtonComponent editor::Stream::decodeButtonComponent(const YAML::Node& node, const ButtonComponent* oldButton) {
    ButtonComponent button;

    if (oldButton) {
        button = *oldButton;
    }

    // a decoded transform is at its rest scale
    button.scale = 1.0f;
    button.transitionLeft = 0.0f;

    if (node["label"]) button.label = node["label"].as<Entity>();
    if (node["textureNormal"]) button.textureNormal = decodeTexture(node["textureNormal"]);
    if (node["textureHovered"]) button.textureHovered = decodeTexture(node["textureHovered"]);
    if (node["texturePressed"]) button.texturePressed = decodeTexture(node["texturePressed"]);
    if (node["textureDisabled"]) button.textureDisabled = decodeTexture(node["textureDisabled"]);
    // written only when they are set
    button.frameHovered = node["frameHovered"] ? decodeSpriteFrameData(node["frameHovered"]) : SpriteFrameData::none();
    button.framePressed = node["framePressed"] ? decodeSpriteFrameData(node["framePressed"]) : SpriteFrameData::none();
    button.frameDisabled = node["frameDisabled"] ? decodeSpriteFrameData(node["frameDisabled"]) : SpriteFrameData::none();
    if (node["colorNormal"]) button.colorNormal = decodeVector4(node["colorNormal"]);
    if (node["colorHovered"]) button.colorHovered = decodeVector4(node["colorHovered"]);
    if (node["colorPressed"]) button.colorPressed = decodeVector4(node["colorPressed"]);
    if (node["colorDisabled"]) button.colorDisabled = decodeVector4(node["colorDisabled"]);
    if (node["scaleHovered"]) button.scaleHovered = node["scaleHovered"].as<float>();
    if (node["scalePressed"]) button.scalePressed = node["scalePressed"].as<float>();
    if (node["transitionTime"]) button.transitionTime = node["transitionTime"].as<float>();
    if (node["disabled"]) button.disabled = node["disabled"].as<bool>();
    if (node["focusable"]) button.focusable = node["focusable"].as<bool>();

    return button;
}

YAML::Node editor::Stream::encodeScrollbarComponent(const ScrollbarComponent& scrollbar) {
    YAML::Node node;
    node["bar"] = scrollbar.bar;
    node["type"] = scrollbarTypeToString(scrollbar.type);
    node["barSize"] = scrollbar.barSize;
    node["step"] = scrollbar.step;
    node["barMarginLeft"] = scrollbar.barMarginLeft;
    node["barMarginRight"] = scrollbar.barMarginRight;
    node["barMarginTop"] = scrollbar.barMarginTop;
    node["barMarginBottom"] = scrollbar.barMarginBottom;
    return node;
}

ScrollbarComponent editor::Stream::decodeScrollbarComponent(const YAML::Node& node, const ScrollbarComponent* oldScrollbar) {
    ScrollbarComponent scrollbar;

    if (oldScrollbar) {
        scrollbar = *oldScrollbar;
    }

    if (node["bar"]) scrollbar.bar = node["bar"].as<Entity>();
    if (node["type"]) scrollbar.type = stringToScrollbarType(node["type"].as<std::string>());
    if (node["barSize"]) scrollbar.barSize = node["barSize"].as<float>();
    if (node["step"]) scrollbar.step = node["step"].as<float>();
    if (node["barMarginLeft"]) scrollbar.barMarginLeft = decodePixelOffset(node["barMarginLeft"]);
    if (node["barMarginRight"]) scrollbar.barMarginRight = decodePixelOffset(node["barMarginRight"]);
    if (node["barMarginTop"]) scrollbar.barMarginTop = decodePixelOffset(node["barMarginTop"]);
    if (node["barMarginBottom"]) scrollbar.barMarginBottom = decodePixelOffset(node["barMarginBottom"]);

    scrollbar.needUpdateScrollbar = true;

    return scrollbar;
}

YAML::Node editor::Stream::encodeScrollViewComponent(const ScrollViewComponent& view) {
    YAML::Node node;
    node["verticalBar"] = view.verticalBar;
    node["horizontalBar"] = view.horizontalBar;
    node["scrollVertical"] = view.scrollVertical;
    node["scrollHorizontal"] = view.scrollHorizontal;
    node["scroll"] = encodeVector2(view.scroll);
    node["wheelStep"] = view.wheelStep;
    node["dragScroll"] = view.dragScroll;
    node["autoHideBars"] = view.autoHideBars;
    node["followEnd"] = view.followEnd;
    return node;
}

ScrollViewComponent editor::Stream::decodeScrollViewComponent(const YAML::Node& node, const ScrollViewComponent* oldView) {
    ScrollViewComponent view;

    if (oldView) {
        view = *oldView;
    }

    if (node["verticalBar"]) view.verticalBar = node["verticalBar"].as<Entity>();
    if (node["horizontalBar"]) view.horizontalBar = node["horizontalBar"].as<Entity>();
    if (node["scrollVertical"]) view.scrollVertical = node["scrollVertical"].as<bool>();
    if (node["scrollHorizontal"]) view.scrollHorizontal = node["scrollHorizontal"].as<bool>();
    if (node["scroll"]) view.scroll = decodeVector2(node["scroll"]);
    if (node["wheelStep"]) view.wheelStep = node["wheelStep"].as<float>();
    if (node["dragScroll"]) view.dragScroll = node["dragScroll"].as<bool>();
    if (node["autoHideBars"]) view.autoHideBars = node["autoHideBars"].as<bool>();
    if (node["followEnd"]) view.followEnd = node["followEnd"].as<bool>();

    return view;
}

YAML::Node editor::Stream::encodeProgressbarComponent(const ProgressbarComponent& progressbar) {
    YAML::Node node;
    node["fill"] = progressbar.fill;
    node["type"] = progressbarTypeToString(progressbar.type);
    if (progressbar.fillMode == ProgressbarFillMode::CROP)
        node["fillMode"] = "crop";
    node["value"] = progressbar.value;
    node["fillMarginLeft"] = progressbar.fillMarginLeft;
    node["fillMarginRight"] = progressbar.fillMarginRight;
    node["fillMarginTop"] = progressbar.fillMarginTop;
    node["fillMarginBottom"] = progressbar.fillMarginBottom;
    return node;
}

ProgressbarComponent editor::Stream::decodeProgressbarComponent(const YAML::Node& node, const ProgressbarComponent* oldProgressbar) {
    ProgressbarComponent progressbar;

    if (oldProgressbar) {
        progressbar = *oldProgressbar;
    }

    if (node["fill"]) progressbar.fill = node["fill"].as<Entity>();
    if (node["type"]) progressbar.type = stringToProgressbarType(node["type"].as<std::string>());
    progressbar.fillMode = node["fillMode"] && node["fillMode"].as<std::string>() == "crop" ? ProgressbarFillMode::CROP : ProgressbarFillMode::STRETCH;
    if (node["value"]) progressbar.value = node["value"].as<float>();
    if (node["fillMarginLeft"]) progressbar.fillMarginLeft = decodePixelOffset(node["fillMarginLeft"]);
    if (node["fillMarginRight"]) progressbar.fillMarginRight = decodePixelOffset(node["fillMarginRight"]);
    if (node["fillMarginTop"]) progressbar.fillMarginTop = decodePixelOffset(node["fillMarginTop"]);
    if (node["fillMarginBottom"]) progressbar.fillMarginBottom = decodePixelOffset(node["fillMarginBottom"]);

    progressbar.needUpdateProgressbar = true;

    return progressbar;
}

YAML::Node editor::Stream::encodeTextEditComponent(const TextEditComponent& textedit) {
    YAML::Node node;
    node["text"] = textedit.text;
    node["selection"] = textedit.selection;
    node["cursor"] = textedit.cursor;
    node["cursorBlink"] = textedit.cursorBlink;
    node["cursorWidth"] = textedit.cursorWidth;
    node["cursorColor"] = encodeVector4(textedit.cursorColor);
    node["selectionColor"] = encodeVector4(textedit.selectionColor);
    node["placeholderColor"] = encodeVector4(textedit.placeholderColor);
    node["placeholder"] = textedit.placeholder;
    node["passwordChar"] = std::string(1, textedit.passwordChar);
    node["cursorIndex"] = textedit.cursorIndex;
    node["selectionAnchor"] = textedit.selectionAnchor;
    node["disabled"] = textedit.disabled;
    node["password"] = textedit.password;
    return node;
}

TextEditComponent editor::Stream::decodeTextEditComponent(const YAML::Node& node, const TextEditComponent* oldTextEdit) {
    TextEditComponent textedit;

    if (oldTextEdit) {
        textedit = *oldTextEdit;
    }

    if (node["text"]) textedit.text = node["text"].as<Entity>();
    if (node["selection"]) textedit.selection = node["selection"].as<Entity>();
    if (node["cursor"]) textedit.cursor = node["cursor"].as<Entity>();
    if (node["cursorBlink"]) textedit.cursorBlink = node["cursorBlink"].as<float>();
    if (node["cursorWidth"]) textedit.cursorWidth = node["cursorWidth"].as<float>();
    if (node["cursorColor"]) textedit.cursorColor = decodeVector4(node["cursorColor"]);
    if (node["selectionColor"]) textedit.selectionColor = decodeVector4(node["selectionColor"]);
    if (node["placeholderColor"]) textedit.placeholderColor = decodeVector4(node["placeholderColor"]);
    if (node["placeholder"]) textedit.placeholder = node["placeholder"].as<std::string>();
    if (node["passwordChar"]) {
        std::string passwordChar = node["passwordChar"].as<std::string>();
        textedit.passwordChar = passwordChar.empty() ? '*' : passwordChar[0];
    }
    if (node["cursorIndex"]) textedit.cursorIndex = node["cursorIndex"].as<int>();
    if (node["selectionAnchor"]) textedit.selectionAnchor = node["selectionAnchor"].as<int>();
    if (node["disabled"]) textedit.disabled = node["disabled"].as<bool>();
    if (node["password"]) textedit.password = node["password"].as<bool>();

    textedit.needUpdateTextEdit = true;

    return textedit;
}

YAML::Node editor::Stream::encodePanelComponent(const PanelComponent& panel) {
    YAML::Node node;
    node["headerimage"] = panel.headerimage;
    node["headercontainer"] = panel.headercontainer;
    node["headertext"] = panel.headertext;
    node["titleAnchorPreset"] = anchorPresetToString(panel.titleAnchorPreset);
    node["minWidth"] = panel.minWidth;
    node["minHeight"] = panel.minHeight;
    node["headerMarginLeft"] = panel.headerMarginLeft;
    node["headerMarginTop"] = panel.headerMarginTop;
    node["headerMarginRight"] = panel.headerMarginRight;
    node["headerMarginBottom"] = panel.headerMarginBottom;
    node["defaultHeaderMargin"] = panel.defaultHeaderMargin;
    node["resizeMargin"] = panel.resizeMargin;
    node["canMove"] = panel.canMove;
    node["canResize"] = panel.canResize;
    node["canBringToFront"] = panel.canBringToFront;
    return node;
}

PanelComponent editor::Stream::decodePanelComponent(const YAML::Node& node, const PanelComponent* oldPanel) {
    PanelComponent panel;

    if (oldPanel) {
        panel = *oldPanel;
    }

    if (node["headerimage"]) panel.headerimage = node["headerimage"].as<Entity>();
    if (node["headercontainer"]) panel.headercontainer = node["headercontainer"].as<Entity>();
    if (node["headertext"]) panel.headertext = node["headertext"].as<Entity>();
    if (node["titleAnchorPreset"]) panel.titleAnchorPreset = stringToAnchorPreset(node["titleAnchorPreset"].as<std::string>());
    if (node["minWidth"]) panel.minWidth = decodePixelSize(node["minWidth"]);
    if (node["minHeight"]) panel.minHeight = decodePixelSize(node["minHeight"]);
    if (node["headerMarginLeft"]) panel.headerMarginLeft = decodePixelOffset(node["headerMarginLeft"]);
    if (node["headerMarginTop"]) panel.headerMarginTop = decodePixelOffset(node["headerMarginTop"]);
    if (node["headerMarginRight"]) panel.headerMarginRight = decodePixelOffset(node["headerMarginRight"]);
    if (node["headerMarginBottom"]) panel.headerMarginBottom = decodePixelOffset(node["headerMarginBottom"]);
    if (node["defaultHeaderMargin"]) panel.defaultHeaderMargin = node["defaultHeaderMargin"].as<bool>();
    if (node["resizeMargin"]) panel.resizeMargin = decodePixelOffset(node["resizeMargin"]);
    if (node["canMove"]) panel.canMove = node["canMove"].as<bool>();
    if (node["canResize"]) panel.canResize = node["canResize"].as<bool>();
    if (node["canBringToFront"]) panel.canBringToFront = node["canBringToFront"].as<bool>();

    panel.needUpdatePanel = true;

    return panel;
}

YAML::Node editor::Stream::encodeUILayoutComponent(const UILayoutComponent& layout) {
    YAML::Node node;
    node["width"] = layout.width;
    node["height"] = layout.height;
    node["anchorPointLeft"] = layout.anchorPointLeft;
    node["anchorPointTop"] = layout.anchorPointTop;
    node["anchorPointRight"] = layout.anchorPointRight;
    node["anchorPointBottom"] = layout.anchorPointBottom;
    node["anchorOffsetLeft"] = layout.anchorOffsetLeft;
    node["anchorOffsetTop"] = layout.anchorOffsetTop;
    node["anchorOffsetRight"] = layout.anchorOffsetRight;
    node["anchorOffsetBottom"] = layout.anchorOffsetBottom;
    node["positionOffset"] = encodeVector2(layout.positionOffset);
    node["pivot"] = encodeVector2(layout.pivot);
    node["anchorPreset"] = anchorPresetToString(layout.anchorPreset);
    node["usingAnchors"] = layout.usingAnchors;
    if (layout.safeArea) node["safeArea"] = true;
    node["panel"] = layout.panel;
    node["containerBoxIndex"] = layout.containerBoxIndex;
    node["expand"] = layout.expand;
    node["stretch"] = layout.stretch;
    //node["scissor"] = encodeRect(layout.scissor);
    node["ignoreScissor"] = layout.ignoreScissor;
    node["ignoreEvents"] = layout.ignoreEvents;
    //node["needUpdateSizes"] = layout.needUpdateSizes;
    //node["needUpdateAnchorOffsets"] = layout.needUpdateAnchorOffsets;

    return node;
}

UILayoutComponent editor::Stream::decodeUILayoutComponent(const YAML::Node& node, const UILayoutComponent* oldLayout) {
    UILayoutComponent layout;

    // Use old values as defaults if provided
    if (oldLayout) {
        layout = *oldLayout;
    }

    if (node["width"]) layout.width = decodePixelSize(node["width"]);
    if (node["height"]) layout.height = decodePixelSize(node["height"]);
    if (node["anchorPointLeft"]) layout.anchorPointLeft = node["anchorPointLeft"].as<float>();
    if (node["anchorPointTop"]) layout.anchorPointTop = node["anchorPointTop"].as<float>();
    if (node["anchorPointRight"]) layout.anchorPointRight = node["anchorPointRight"].as<float>();
    if (node["anchorPointBottom"]) layout.anchorPointBottom = node["anchorPointBottom"].as<float>();
    if (node["anchorOffsetLeft"]) layout.anchorOffsetLeft = decodePixelOffset(node["anchorOffsetLeft"]);
    if (node["anchorOffsetTop"]) layout.anchorOffsetTop = decodePixelOffset(node["anchorOffsetTop"]);
    if (node["anchorOffsetRight"]) layout.anchorOffsetRight = decodePixelOffset(node["anchorOffsetRight"]);
    if (node["anchorOffsetBottom"]) layout.anchorOffsetBottom = decodePixelOffset(node["anchorOffsetBottom"]);
    if (node["positionOffset"]) layout.positionOffset = decodeVector2(node["positionOffset"]);
    if (node["pivot"]) layout.pivot = decodeVector2(node["pivot"]);
    if (node["anchorPreset"]) layout.anchorPreset = stringToAnchorPreset(node["anchorPreset"].as<std::string>());
    if (node["usingAnchors"]) layout.usingAnchors = node["usingAnchors"].as<bool>();
    layout.safeArea = node["safeArea"].as<bool>(false);
    if (node["panel"]) layout.panel = node["panel"].as<Entity>();
    if (node["containerBoxIndex"]) layout.containerBoxIndex = node["containerBoxIndex"].as<int>();
    if (node["expand"]) layout.expand = node["expand"].as<bool>();
    if (node["stretch"]) layout.stretch = node["stretch"].as<float>();
    //layout.scissor = decodeRect(node["scissor"]);
    if (node["ignoreScissor"]) layout.ignoreScissor = node["ignoreScissor"].as<bool>();
    if (node["ignoreEvents"]) layout.ignoreEvents = node["ignoreEvents"].as<bool>();
    //layout.needUpdateSizes = node["needUpdateSizes"].as<bool>();
    //layout.needUpdateAnchorOffsets = node["needUpdateAnchorOffsets"].as<bool>();

    return layout;
}

YAML::Node editor::Stream::encodeUIContainerComponent(const UIContainerComponent& container) {
    YAML::Node node;
    node["type"] = containerTypeToString(container.type);
    node["useAllWrapSpace"] = container.useAllWrapSpace;
    node["wrapCellWidth"] = container.wrapCellWidth;
    node["wrapCellHeight"] = container.wrapCellHeight;
    node["fitChildren"] = container.fitChildren;
    node["spacing"] = container.spacing;
    node["lineSpacing"] = container.lineSpacing;
    node["paddingLeft"] = container.paddingLeft;
    node["paddingTop"] = container.paddingTop;
    node["paddingRight"] = container.paddingRight;
    node["paddingBottom"] = container.paddingBottom;
    return node;
}

UIContainerComponent editor::Stream::decodeUIContainerComponent(const YAML::Node& node, const UIContainerComponent* oldContainer) {
    UIContainerComponent container;

    if (oldContainer) {
        container = *oldContainer;
    }

    if (node["type"]) container.type = stringToContainerType(node["type"].as<std::string>());
    if (node["useAllWrapSpace"]) container.useAllWrapSpace = node["useAllWrapSpace"].as<bool>();
    if (node["fillAvailableSpace"]) container.useAllWrapSpace = node["fillAvailableSpace"].as<bool>();
    if (node["wrapCellWidth"]) container.wrapCellWidth = decodePixelSize(node["wrapCellWidth"]);
    if (node["wrapCellHeight"]) container.wrapCellHeight = decodePixelSize(node["wrapCellHeight"]);

    if (node["fitChildren"]) container.fitChildren = node["fitChildren"].as<bool>();
    if (node["spacing"]) container.spacing = decodePixelSize(node["spacing"]);
    if (node["lineSpacing"]) container.lineSpacing = decodePixelSize(node["lineSpacing"]);
    if (node["paddingLeft"]) container.paddingLeft = decodePixelSize(node["paddingLeft"]);
    if (node["paddingTop"]) container.paddingTop = decodePixelSize(node["paddingTop"]);
    if (node["paddingRight"]) container.paddingRight = decodePixelSize(node["paddingRight"]);
    if (node["paddingBottom"]) container.paddingBottom = decodePixelSize(node["paddingBottom"]);

    // set by scripts only, a stopped scene has none
    container.expandBoxes = true;
    for (size_t b = 0; b < container.boxes.size(); b++) container.boxes[b].expand = true;

    return container;
}

YAML::Node editor::Stream::encodeTextComponent(const TextComponent& text) {
    YAML::Node node;

    // cut after the last font in use, but always written so a merging decode sees a cleared chain
    size_t numFonts = 0;
    for (size_t i = 0; i < text.font.size(); i++){
        if (!text.font[i].empty()) numFonts = i + 1;
    }
    node["font"] = YAML::Node(YAML::NodeType::Sequence);
    node["font"].SetStyle(YAML::EmitterStyle::Flow);
    for (size_t i = 0; i < numFonts; i++){
        node["font"].push_back(text.font[i]);
    }
    node["text"] = text.text;
    node["fontSize"] = text.fontSize;
    node["multiline"] = text.multiline;
    node["maxTextSize"] = text.maxTextSize;
    node["fixedWidth"] = text.fixedWidth;
    node["fixedHeight"] = text.fixedHeight;
    node["pivotBaseline"] = text.pivotBaseline;
    node["pivotCentered"] = text.pivotCentered;

    // Written only when set
    const TextComponent defaults;
    if (text.align != defaults.align) node["align"] = textAlignToString(text.align);
    if (text.visibleCharacters >= 0) node["visibleCharacters"] = text.visibleCharacters;
    if (text.outlineSize != defaults.outlineSize) node["outlineSize"] = text.outlineSize;
    if (text.outlineColor != defaults.outlineColor) node["outlineColor"] = encodeVector4(text.outlineColor);
    if (text.shadowOffset != defaults.shadowOffset) node["shadowOffset"] = encodeVector2(text.shadowOffset);
    if (text.shadowColor != defaults.shadowColor) node["shadowColor"] = encodeVector4(text.shadowColor);
    if (text.selectable) node["selectable"] = true;
    if (text.selectionColor != defaults.selectionColor) node["selectionColor"] = encodeVector4(text.selectionColor);
    if (text.richText) node["richText"] = true;
    if (!text.rich->boldFont.empty()) node["boldFont"] = text.rich->boldFont;
    if (!text.rich->italicFont.empty()) node["italicFont"] = text.rich->italicFont;
    if (!text.rich->boldItalicFont.empty()) node["boldItalicFont"] = text.rich->boldItalicFont;
    if (!text.rich->iconTexture.empty()) node["iconTexture"] = encodeTexture(text.rich->iconTexture);
    for (const SpriteFrameData& icon : text.rich->icons) {
        node["icons"].push_back(encodeSpriteFrameData(icon));
    }

    return node;
}

TextComponent editor::Stream::decodeTextComponent(const YAML::Node& node, const TextComponent* oldText) {
    TextComponent text;

    if (oldText) {
        text = *oldText;
    }

    if (node["font"]){
        text.font = FontArray();
        if (node["font"].IsSequence()){
            for (size_t i = 0; i < node["font"].size() && i < text.font.size(); i++){
                text.font[i] = node["font"][i].as<std::string>();
            }
        }else{
            // before the array: a single font plus a ";" separated fontFallbacks
            text.font[0] = node["font"].as<std::string>();
        }
    }
    if (node["text"]) text.text = node["text"].as<std::string>();
    if (node["fontSize"]) text.fontSize = decodePixelSize(node["fontSize"]);
    if (node["multiline"]) text.multiline = node["multiline"].as<bool>();
    if (node["maxTextSize"]) text.maxTextSize = node["maxTextSize"].as<unsigned int>();
    // left by the pointer during play
    text.hoveredLink = -1;
    text.selectionAnchor = 0;
    text.selectionEnd = 0;
    if (node["fixedWidth"]) text.fixedWidth = node["fixedWidth"].as<bool>();
    if (node["fixedHeight"]) text.fixedHeight = node["fixedHeight"].as<bool>();
    if (node["pivotBaseline"]) text.pivotBaseline = node["pivotBaseline"].as<bool>();
    if (node["pivotCentered"]) text.pivotCentered = node["pivotCentered"].as<bool>();

    // Written only when set
    const TextComponent defaults;
    text.align = node["align"] ? stringToTextAlign(node["align"].as<std::string>()) : defaults.align;
    text.visibleCharacters = node["visibleCharacters"] ? node["visibleCharacters"].as<int>() : defaults.visibleCharacters;
    text.outlineSize = node["outlineSize"] ? node["outlineSize"].as<float>() : defaults.outlineSize;
    text.outlineColor = node["outlineColor"] ? decodeVector4(node["outlineColor"]) : defaults.outlineColor;
    text.shadowOffset = node["shadowOffset"] ? decodeVector2(node["shadowOffset"]) : defaults.shadowOffset;
    text.shadowColor = node["shadowColor"] ? decodeVector4(node["shadowColor"]) : defaults.shadowColor;
    text.selectable = node["selectable"] && node["selectable"].as<bool>();
    text.selectionColor = node["selectionColor"] ? decodeVector4(node["selectionColor"]) : defaults.selectionColor;
    text.richText = node["richText"] && node["richText"].as<bool>();
    // only a text with one of these keeps the rich part
    text.rich = TextRich();
    if (node["boldFont"]) text.rich.edit().boldFont = node["boldFont"].as<std::string>();
    if (node["italicFont"]) text.rich.edit().italicFont = node["italicFont"].as<std::string>();
    if (node["boldItalicFont"]) text.rich.edit().boldItalicFont = node["boldItalicFont"].as<std::string>();
    if (node["iconTexture"]) text.rich.edit().iconTexture = decodeTexture(node["iconTexture"]);
    if (node["icons"]) {
        for (const YAML::Node& icon : node["icons"]) {
            text.rich.edit().icons.push_back(decodeSpriteFrameData(icon));
        }
    }

    return text;
}

YAML::Node editor::Stream::encodeImageComponent(const ImageComponent& image) {
    YAML::Node node;
    node["patchMarginLeft"] = image.patchMarginLeft;
    node["patchMarginRight"] = image.patchMarginRight;
    node["patchMarginTop"] = image.patchMarginTop;
    node["patchMarginBottom"] = image.patchMarginBottom;
    if (image.patchScale != 1.0f) node["patchScale"] = image.patchScale;
    node["textureScaleFactor"] = image.textureScaleFactor;
    if (image.frame != ImageComponent().frame) node["frame"] = encodeSpriteFrameData(image.frame);
    for (const SpriteFrameData& frame : image.frames) {
        node["frames"].push_back(encodeSpriteFrameData(frame));
    }
    if (image.fillAmount != 1.0f || image.fillDirection != ImageFillDirection::LEFT_TO_RIGHT){
        node["fillAmount"] = image.fillAmount;
        node["fillDirection"] = imageFillDirectionToString(image.fillDirection);
    }
    //node["needUpdatePatches"] = image.needUpdatePatches;

    return node;
}

ImageComponent editor::Stream::decodeImageComponent(const YAML::Node& node, const ImageComponent* oldImage) {
    ImageComponent image;

    // Use old values as defaults if provided
    if (oldImage) {
        image = *oldImage;
    }

    if (node["patchMarginLeft"]) image.patchMarginLeft = decodePixelOffset(node["patchMarginLeft"]);
    if (node["patchMarginRight"]) image.patchMarginRight = decodePixelOffset(node["patchMarginRight"]);
    if (node["patchMarginTop"]) image.patchMarginTop = decodePixelOffset(node["patchMarginTop"]);
    if (node["patchMarginBottom"]) image.patchMarginBottom = decodePixelOffset(node["patchMarginBottom"]);
    if (node["textureScaleFactor"]) image.textureScaleFactor = node["textureScaleFactor"].as<float>();
    // written only when they differ from the defaults
    image.patchScale = node["patchScale"] ? node["patchScale"].as<float>() : 1.0f;
    image.frame = node["frame"] ? decodeSpriteFrameData(node["frame"]) : ImageComponent().frame;
    image.frames.clear();
    for (const YAML::Node& frame : node["frames"]) {
        image.frames.push_back(decodeSpriteFrameData(frame));
    }
    image.fillAmount = node["fillAmount"] ? node["fillAmount"].as<float>() : 1.0f;
    image.fillDirection = node["fillDirection"] ? stringToImageFillDirection(node["fillDirection"].as<std::string>()) : ImageFillDirection::LEFT_TO_RIGHT;
    //image.needUpdatePatches = node["needUpdatePatches"].as<bool>();

    return image;
}

YAML::Node editor::Stream::encodeSpriteComponent(const SpriteComponent& sprite) {
    YAML::Node node;
    node["width"] = sprite.width;
    node["height"] = sprite.height;
    node["automaticFlipY"] = sprite.automaticFlipY;
    node["flipY"] = sprite.flipY;
    node["textureScaleFactor"] = sprite.textureScaleFactor;
    node["pivotPreset"] = pivotPresetToString(sprite.pivotPreset);
    if (sprite.pivotPreset == PivotPreset::CUSTOM)
        node["pivot"] = encodeVector2(sprite.pivot);
    if (sprite.frameRegion != Rect())
        node["frameRegion"] = encodeRect(sprite.frameRegion);
    //node["needUpdateSprite"] = sprite.needUpdateSprite;

    YAML::Node framesNode;
    for (unsigned int i = 0; i < sprite.numFramesRect; i++) {
        framesNode.push_back(encodeSpriteFrameData(sprite.framesRect[i]));
    }
    if (framesNode.size() > 0) {
        node["framesRect"] = framesNode;
    }

    return node;
}

SpriteComponent editor::Stream::decodeSpriteComponent(const YAML::Node& node, const SpriteComponent* oldSprite) {
    SpriteComponent sprite;

    // Use old values as defaults if provided
    if (oldSprite) {
        sprite = *oldSprite;
    }

    // Pixel frames are runtime requests, not part of the serialized sprite.
    // In particular, Stop must not apply a play-time frame over the restored UVs.
    sprite.pixelFrameRect = Rect();
    sprite.needUpdateFrameRect = false;
    // only written when not empty
    sprite.framesRect = {};
    sprite.numFramesRect = 0;

    if (node["width"]) sprite.width = decodePixelSize(node["width"]);
    if (node["height"]) sprite.height = decodePixelSize(node["height"]);
    if (node["automaticFlipY"]) sprite.automaticFlipY = node["automaticFlipY"].as<bool>();
    if (node["flipY"]) sprite.flipY = node["flipY"].as<bool>();
    if (node["textureScaleFactor"]) sprite.textureScaleFactor = node["textureScaleFactor"].as<float>();
    if (node["pivotPreset"]) sprite.pivotPreset = stringToPivotPreset(node["pivotPreset"].as<std::string>());
    sprite.pivot = node["pivot"] ? decodeVector2(node["pivot"]) : Vector2(0.0f, 0.0f);
    sprite.frameRegion = node["frameRegion"] ? decodeRect(node["frameRegion"]) : Rect();
    //if (node["needUpdateSprite"]) sprite.needUpdateSprite = node["needUpdateSprite"].as<bool>();

    if (node["framesRect"]) {
        const YAML::Node& framesNode = node["framesRect"];

        if (framesNode.IsSequence()) {
            sprite.numFramesRect = 0;
            for (std::size_t i = 0; i < framesNode.size() && sprite.framesRect.validIndex(static_cast<int>(i)); i++) {
                if (!framesNode[i] || framesNode[i].IsNull()) {
                    continue;
                }

                sprite.framesRect[sprite.numFramesRect] = decodeSpriteFrameData(framesNode[i]);
                sprite.numFramesRect++;
            }
        }
    }

    return sprite;
}

YAML::Node editor::Stream::encodeTilemapComponent(const TilemapComponent& tilemap) {
    YAML::Node node;
    node["width"] = tilemap.width;
    node["height"] = tilemap.height;
    node["automaticFlipY"] = tilemap.automaticFlipY;
    node["flipY"] = tilemap.flipY;
    node["textureScaleFactor"] = tilemap.textureScaleFactor;
    node["reserveTiles"] = tilemap.reserveTiles;

    YAML::Node tilesRectNode;
    for (unsigned int i = 0; i < tilemap.numTilesRect; i++) {
        tilesRectNode.push_back(encodeTileRectData(tilemap.tilesRect[i]));
    }
    if (tilesRectNode.size() > 0) {
        node["tilesRect"] = tilesRectNode;
    }

    YAML::Node tilesNode;
    for (unsigned int i = 0; i < tilemap.numTiles; i++) {
        tilesNode.push_back(encodeTileData(tilemap.tiles[i]));
    }
    if (tilesNode.size() > 0) {
        node["tiles"] = tilesNode;
    }

    YAML::Node framesNode;
    for (unsigned int i = 0; i < tilemap.numFrames; i++) {
        YAML::Node frameNode;
        frameNode["rectId"] = tilemap.frames[i].rectId;
        frameNode["frameId"] = tilemap.frames[i].frameId;
        frameNode["time"] = tilemap.frames[i].time;
        framesNode.push_back(frameNode);
    }
    if (framesNode.size() > 0) {
        node["frames"] = framesNode;
    }

    return node;
}

TilemapComponent editor::Stream::decodeTilemapComponent(const YAML::Node& node, const TilemapComponent* oldTilemap) {
    TilemapComponent tilemap;

    if (oldTilemap) {
        tilemap = *oldTilemap;
    }

    // the lists are only written when they are not empty
    tilemap.tilesRect = {};
    tilemap.numTilesRect = 0;
    tilemap.tiles = {};
    tilemap.numTiles = 0;
    tilemap.frames = {};
    tilemap.numFrames = 0;

    if (node["width"]) tilemap.width = decodePixelSize(node["width"]);
    if (node["height"]) tilemap.height = decodePixelSize(node["height"]);
    if (node["automaticFlipY"]) tilemap.automaticFlipY = node["automaticFlipY"].as<bool>();
    if (node["flipY"]) tilemap.flipY = node["flipY"].as<bool>();
    if (node["textureScaleFactor"]) tilemap.textureScaleFactor = node["textureScaleFactor"].as<float>();
    if (node["reserveTiles"]) tilemap.reserveTiles = node["reserveTiles"].as<unsigned int>();

    if (node["tilesRect"]) {
        const YAML::Node& tilesRectNode = node["tilesRect"];
        if (tilesRectNode.IsSequence()) {
            tilemap.numTilesRect = 0;
            for (std::size_t i = 0; i < tilesRectNode.size() && tilemap.tilesRect.validIndex(static_cast<int>(i)); i++) {
                if (!tilesRectNode[i] || tilesRectNode[i].IsNull()) {
                    continue;
                }
                tilemap.tilesRect[tilemap.numTilesRect] = decodeTileRectData(tilesRectNode[i]);
                tilemap.numTilesRect++;
            }
        }
    }

    if (node["tiles"]) {
        const YAML::Node& tilesNode = node["tiles"];
        if (tilesNode.IsSequence()) {
            tilemap.numTiles = 0;
            for (std::size_t i = 0; i < tilesNode.size() && tilemap.tiles.validIndex(static_cast<int>(i)); i++) {
                if (!tilesNode[i] || tilesNode[i].IsNull()) {
                    continue;
                }
                tilemap.tiles[tilemap.numTiles] = decodeTileData(tilesNode[i]);
                tilemap.numTiles++;
            }
        }
    }

    if (node["frames"] && node["frames"].IsSequence()) {
        for (const YAML::Node& frameNode : node["frames"]) {
            if (!frameNode.IsMap()) {
                continue;
            }
            TileFrameData& frame = tilemap.frames[tilemap.numFrames++];
            if (frameNode["rectId"]) frame.rectId = frameNode["rectId"].as<int>();
            if (frameNode["frameId"]) frame.frameId = frameNode["frameId"].as<int>();
            if (frameNode["time"]) frame.time = frameNode["time"].as<int>();
        }
    }

    return tilemap;
}

YAML::Node editor::Stream::encodeTerrainSurfaceLayer(const TerrainSurfaceLayer& layer) {
    YAML::Node node;
    node["pbr"] = layer.pbr;
    // An unassigned map writes nothing, so a plain color layer stays a two-line entry
    auto texture = [&](const char* name, const Texture& value) {
        if (!value.empty()) node[name] = encodeTexture(value);
    };
    texture("colorTexture", layer.colorTexture);
    texture("normalTexture", layer.normalTexture);
    texture("roughnessTexture", layer.roughnessTexture);
    texture("metallicTexture", layer.metallicTexture);
    texture("occlusionTexture", layer.occlusionTexture);
    texture("heightTexture", layer.heightTexture);
    node["colorFactor"] = encodeVector4(layer.colorFactor);
    node["normalStrength"] = layer.normalStrength;
    node["roughnessFactor"] = layer.roughnessFactor;
    node["metallicFactor"] = layer.metallicFactor;
    node["occlusionStrength"] = layer.occlusionStrength;
    node["uvScale"] = encodeVector2(layer.uvScale);
    node["uvOffset"] = encodeVector2(layer.uvOffset);
    return node;
}

TerrainSurfaceLayer editor::Stream::decodeTerrainSurfaceLayer(const YAML::Node& node) {
    TerrainSurfaceLayer layer;
    if (node["pbr"]) layer.pbr = node["pbr"].as<bool>();
    if (node["colorTexture"]) layer.colorTexture = decodeTexture(node["colorTexture"]);
    if (node["normalTexture"]) layer.normalTexture = decodeTexture(node["normalTexture"]);
    if (node["roughnessTexture"]) layer.roughnessTexture = decodeTexture(node["roughnessTexture"]);
    if (node["metallicTexture"]) layer.metallicTexture = decodeTexture(node["metallicTexture"]);
    if (node["occlusionTexture"]) layer.occlusionTexture = decodeTexture(node["occlusionTexture"]);
    if (node["heightTexture"]) layer.heightTexture = decodeTexture(node["heightTexture"]);
    if (node["colorFactor"]) layer.colorFactor = decodeVector4(node["colorFactor"]);
    if (node["uvScale"]) layer.uvScale = decodeVector2(node["uvScale"]);
    if (node["uvOffset"]) layer.uvOffset = decodeVector2(node["uvOffset"]);
    layer.normalStrength = decodeFinite(node["normalStrength"], layer.normalStrength);
    layer.roughnessFactor = decodeFinite(node["roughnessFactor"], layer.roughnessFactor);
    layer.metallicFactor = decodeFinite(node["metallicFactor"], layer.metallicFactor);
    layer.occlusionStrength = decodeFinite(node["occlusionStrength"], layer.occlusionStrength);
    return layer;
}

YAML::Node editor::Stream::encodeTerrainFoliageLayer(const TerrainFoliageLayer& layer) {
    YAML::Node node;
    node["meshPath"] = layer.meshPath;
    node["densityMap"] = encodeTexture(layer.densityMap);
    node["density"] = layer.density;
    node["minScale"] = layer.minScale;
    node["maxScale"] = layer.maxScale;
    node["rotationJitter"] = layer.rotationJitter;
    node["alignToNormal"] = layer.alignToNormal;
    node["minSlope"] = layer.minSlope;
    node["maxSlope"] = layer.maxSlope;
    node["minHeight"] = layer.minHeight;
    node["maxHeight"] = layer.maxHeight;
    node["drawDistance"] = layer.drawDistance;
    node["minDrawDistance"] = layer.minDrawDistance;
    node["seed"] = layer.seed;
    node["castShadows"] = layer.castShadows;
    node["windSway"] = layer.windSway;
    node["collisionRadius"] = layer.collisionRadius;
    node["collisionHeight"] = layer.collisionHeight;
    node["lodBias"] = layer.lodBias;
    if (!layer.shader.empty()) node["shader"] = layer.shader;
    if (!layer.shaderUniforms.empty()) node["shaderUniforms"] = encodeShaderUniforms(layer.shaderUniforms);
    return node;
}

TerrainFoliageLayer editor::Stream::decodeTerrainFoliageLayer(const YAML::Node& node) {
    TerrainFoliageLayer layer;
    if (node["meshPath"]) layer.meshPath = node["meshPath"].as<std::string>();
    if (node["densityMap"]) layer.densityMap = decodeTexture(node["densityMap"]);
    if (node["seed"]) layer.seed = node["seed"].as<unsigned int>();
    if (node["castShadows"]) layer.castShadows = node["castShadows"].as<bool>();
    layer.density = decodeFinite(node["density"], layer.density);
    layer.minScale = decodeFinite(node["minScale"], layer.minScale);
    layer.maxScale = decodeFinite(node["maxScale"], layer.maxScale);
    layer.rotationJitter = decodeFinite(node["rotationJitter"], layer.rotationJitter);
    layer.alignToNormal = decodeFinite(node["alignToNormal"], layer.alignToNormal);
    layer.minSlope = decodeFinite(node["minSlope"], layer.minSlope);
    layer.maxSlope = decodeFinite(node["maxSlope"], layer.maxSlope);
    layer.minHeight = decodeFinite(node["minHeight"], layer.minHeight);
    layer.maxHeight = decodeFinite(node["maxHeight"], layer.maxHeight);
    layer.drawDistance = decodeFinite(node["drawDistance"], layer.drawDistance);
    layer.minDrawDistance = decodeFinite(node["minDrawDistance"], layer.minDrawDistance);
    layer.windSway = decodeFinite(node["windSway"], layer.windSway);
    layer.collisionRadius = decodeFinite(node["collisionRadius"], layer.collisionRadius);
    layer.collisionHeight = decodeFinite(node["collisionHeight"], layer.collisionHeight);
    layer.lodBias = decodeFinite(node["lodBias"], layer.lodBias);
    if (node["shader"]) layer.shader = node["shader"].as<std::string>();
    layer.shaderUniforms = decodeShaderUniforms(node["shaderUniforms"]);
    return layer;
}

YAML::Node editor::Stream::encodeTerrainComponent(const TerrainComponent& terrain) {
    YAML::Node node;
    node["heightMap"] = encodeTexture(terrain.heightMap);
    YAML::Node blendMapsNode;
    for (const Texture& blendMap : terrain.blendMaps) {
        blendMapsNode.push_back(encodeTexture(blendMap));
    }
    node["blendMaps"] = blendMapsNode;
    if (terrain.materialIndexMode) {
        node["materialIndexMode"] = true;
    }
    if (!terrain.materialMap.empty()) {
        node["materialMap"] = encodeTexture(terrain.materialMap);
    }

    YAML::Node layersNode;
    for (const TerrainSurfaceLayer& layer : terrain.surfaceLayers) {
        layersNode.push_back(encodeTerrainSurfaceLayer(layer));
    }
    node["surfaceLayers"] = layersNode;
    node["autoSetRanges"] = terrain.autoSetRanges;
    node["offset"] = encodeVector2(terrain.offset);
    node["terrainSize"] = terrain.terrainSize;
    node["maxHeight"] = terrain.maxHeight;
    node["resolution"] = terrain.resolution;
    node["textureBaseTiles"] = terrain.textureBaseTiles;
    node["textureDetailTiles"] = terrain.textureDetailTiles;
    if (terrain.baseBlendHeight != 1.0f) {
        node["baseBlendHeight"] = terrain.baseBlendHeight;
    }
    node["rootGridSize"] = terrain.rootGridSize;
    node["levels"] = terrain.levels;

    if (!terrain.ranges.empty()) {
        YAML::Node rangesNode;
        for (float range : terrain.ranges) {
            rangesNode.push_back(range);
        }
        node["ranges"] = rangesNode;
    }

    if (!terrain.foliageLayers.empty()) {
        YAML::Node layersNode;
        for (const TerrainFoliageLayer& layer : terrain.foliageLayers) {
            layersNode.push_back(encodeTerrainFoliageLayer(layer));
        }
        node["foliageLayers"] = layersNode;
    }

    return node;
}

TerrainComponent editor::Stream::decodeTerrainComponent(const YAML::Node& node, const TerrainComponent* oldTerrain) {
    TerrainComponent terrain;

    if (oldTerrain) {
        terrain = *oldTerrain;
    }

    if (node["heightMap"]) terrain.heightMap = decodeTexture(node["heightMap"]);
    // The slot determines the decode mode, including in scenes saved before RED16 imports.
    terrain.heightMap.setHeightMapMode(true);
    // Cleared like the other lists below: decoding over a loaded terrain (a stop, a bundle
    // reload) must replace what it has, not append to it.
    terrain.blendMaps.clear();
    if (node["blendMaps"] && node["blendMaps"].IsSequence()) {
        for (std::size_t i = 0; i < node["blendMaps"].size(); i++) {
            terrain.blendMaps.push_back(decodeTexture(node["blendMaps"][i]));
        }
    }

    terrain.surfaceLayers.clear();
    if (node["surfaceLayers"] && node["surfaceLayers"].IsSequence()) {
        for (std::size_t i = 0; i < node["surfaceLayers"].size(); i++) {
            terrain.surfaceLayers.push_back(decodeTerrainSurfaceLayer(node["surfaceLayers"][i]));
        }
    }

    terrain.materialIndexMode = false;
    terrain.materialMap = Texture();
    if (node["materialIndexMode"]) terrain.materialIndexMode = node["materialIndexMode"].as<bool>();
    if (node["materialMap"]) terrain.materialMap = decodeTexture(node["materialMap"]);

    // Backward compatibility: scenes saved before the terrain took lists named the single
    // blend map and the first three layers, and before a layer was more than its color.
    // Remove this block with support for them.
    if (node["blendMap"] && terrain.blendMaps.empty()) {
        terrain.blendMaps.push_back(decodeTexture(node["blendMap"]));
    }
    if (terrain.surfaceLayers.empty() && node["textureLayers"] && node["textureLayers"].IsSequence()) {
        for (std::size_t i = 0; i < node["textureLayers"].size(); i++) {
            TerrainSurfaceLayer layer;
            layer.colorTexture = decodeTexture(node["textureLayers"][i]);
            terrain.surfaceLayers.push_back(layer);
        }
    }
    if (terrain.surfaceLayers.empty()) {
        const char* legacyKeys[] = {"textureDetailRed", "textureDetailGreen", "textureDetailBlue"};
        int lastKey = -1;
        for (int i = 0; i < 3; i++) {
            if (node[legacyKeys[i]]) lastKey = i;
        }
        // A missing key still holds its slot, or the layers after it would shift down
        for (int i = 0; i <= lastKey; i++) {
            TerrainSurfaceLayer layer;
            if (node[legacyKeys[i]]) layer.colorTexture = decodeTexture(node[legacyKeys[i]]);
            terrain.surfaceLayers.push_back(layer);
        }
    }

    if (terrain.blendMaps.size() > MAX_TERRAIN_BLENDMAPS) {
        terrain.blendMaps.resize(MAX_TERRAIN_BLENDMAPS);
    }
    if (terrain.surfaceLayers.size() > MAX_TERRAIN_MATERIALS) {
        terrain.surfaceLayers.resize(MAX_TERRAIN_MATERIALS);
    }
    if (node["autoSetRanges"]) terrain.autoSetRanges = node["autoSetRanges"].as<bool>();
    if (node["offset"]) terrain.offset = decodeVector2(node["offset"]);
    if (node["terrainSize"]) terrain.terrainSize = node["terrainSize"].as<float>();
    if (node["maxHeight"]) terrain.maxHeight = node["maxHeight"].as<float>();
    if (node["resolution"]) terrain.resolution = node["resolution"].as<float>();
    if (node["textureBaseTiles"]) terrain.textureBaseTiles = node["textureBaseTiles"].as<float>();
    if (node["textureDetailTiles"]) terrain.textureDetailTiles = node["textureDetailTiles"].as<float>();
    terrain.baseBlendHeight = node["baseBlendHeight"] ? node["baseBlendHeight"].as<float>() : 1.0f;
    if (node["rootGridSize"]) terrain.rootGridSize = node["rootGridSize"].as<int>();
    if (node["levels"]) terrain.levels = node["levels"].as<int>();

    // The encoder omits empty ranges, so applying a full component must clear old values.
    terrain.ranges.clear();
    if (node["ranges"] && node["ranges"].IsSequence()) {
        for (std::size_t i = 0; i < node["ranges"].size(); i++) {
            if (!node["ranges"][i] || node["ranges"][i].IsNull()) {
                continue;
            }
            terrain.ranges.push_back(node["ranges"][i].as<float>());
        }
    }

    // Cleared unconditionally: an absent key means the terrain has no layers, and reloading a
    // scene over a loaded terrain must not resurrect layers that were removed.
    terrain.foliageLayers.clear();
    if (node["foliageLayers"] && node["foliageLayers"].IsSequence()) {
        for (std::size_t i = 0; i < node["foliageLayers"].size(); i++) {
            if (!node["foliageLayers"][i] || node["foliageLayers"][i].IsNull()) {
                continue;
            }
            terrain.foliageLayers.push_back(decodeTerrainFoliageLayer(node["foliageLayers"][i]));
        }
    }

    // Keep the live tree, CPU pixels and render handles on an unchanged round trip.
    // The catalog reads the properties through its mutable reflection API.
    if (oldTerrain && oldTerrain->heightMapLoaded &&
        !Catalog::getChangedUpdateFlags(ComponentType::TerrainComponent, const_cast<TerrainComponent*>(oldTerrain), &terrain)) {
        terrain.heightMap = oldTerrain->heightMap;
        terrain.materialMap = oldTerrain->materialMap;
        terrain.blendMaps = oldTerrain->blendMaps;
        terrain.surfaceLayers = oldTerrain->surfaceLayers;
        terrain.foliageLayers = oldTerrain->foliageLayers;
        return terrain;
    }

    terrain.needUpdateTerrain = true;
    terrain.needUpdateFoliage = true;
    terrain.needUpdateTexture = true;
    for (int v = 0; v < MAX_TERRAIN_VIEWS; v++){
        terrain.views[v].needUpdateNodesBuffer = false;
    }
    terrain.heightMapLoaded = false;
    terrain.nodes.clear();
    terrain.numNodes = 0;

    return terrain;
}

YAML::Node editor::Stream::encodeModelComponent(const ModelComponent& model, bool onlyFile, const std::unordered_set<Entity>* pendingTracks) {
    YAML::Node node;

    if (!model.filename.empty()) {
        node["filename"] = model.filename;
    }

    if (model.mergeStaticMeshes) {
        node["mergeStaticMeshes"] = true;
    }

    // Without the node mapping, for nodes each loaded copy builds itself
    if (onlyFile) {
        return node;
    }

    node["skeleton"] = static_cast<uint32_t>(model.skeleton);

    if (!model.animations.empty()) {
        YAML::Node animsNode;
        for (const auto& anim : model.animations) {
            animsNode.push_back(static_cast<uint32_t>(anim));
        }
        node["animations"] = animsNode;
    }

    if (!model.bonesIdMapping.empty()) {
        YAML::Node bonesNode;
        for (const auto& bone : model.bonesIdMapping) {
            YAML::Node boneNode;
            boneNode["id"] = bone.first;
            boneNode["entity"] = static_cast<uint32_t>(bone.second);
            bonesNode.push_back(boneNode);
        }
        node["bonesIdMapping"] = bonesNode;
    }

    if (!model.bonesNameMapping.empty()) {
        YAML::Node bonesNode;
        for (const auto& bone : model.bonesNameMapping) {
            YAML::Node boneNode;
            boneNode["name"] = bone.first;
            boneNode["entity"] = static_cast<uint32_t>(bone.second);
            bonesNode.push_back(boneNode);
        }
        node["bonesNameMapping"] = bonesNode;
    }

    if (!model.meshNodesMapping.empty()) {
        YAML::Node meshNodesNode;
        for (const auto& meshNode : model.meshNodesMapping) {
            YAML::Node n;
            n["node"] = meshNode.first;
            n["entity"] = static_cast<uint32_t>(meshNode.second);
            meshNodesNode.push_back(n);
        }
        node["meshNodesMapping"] = meshNodesNode;
    }

    if (!model.nodesIdMapping.empty()) {
        YAML::Node nodesNode;
        for (const auto& mappedNode : model.nodesIdMapping) {
            YAML::Node n;
            n["node"] = mappedNode.first;
            n["entity"] = static_cast<uint32_t>(mappedNode.second);
            nodesNode.push_back(n);
        }
        node["nodesIdMapping"] = nodesNode;
    }

    if (!model.emptyNodesMapping.empty()) {
        YAML::Node emptyNodesNode;
        for (const auto& emptyNode : model.emptyNodesMapping) {
            YAML::Node n;
            n["node"] = emptyNode.first;
            n["entity"] = static_cast<uint32_t>(emptyNode.second);
            emptyNodesNode.push_back(n);
        }
        node["emptyNodesMapping"] = emptyNodesNode;
    }

    YAML::Node tracksNode;
    for (const auto& [source, track] : model.animationTracksMapping) {
        YAML::Node n;
        n["animation"] = std::get<0>(source);
        n["node"] = std::get<1>(source);
        n["path"] = std::get<2>(source);
        n["entity"] = static_cast<uint32_t>(track.entity);
        if (pendingTracks ? pendingTracks->count(track.entity) > 0 : track.pending) {
            n["pending"] = true;
        }
        tracksNode.push_back(n);
    }
    if (tracksNode.size() > 0) {
        node["animationTracksMapping"] = tracksNode;
    }

    return node;
}

ModelComponent editor::Stream::decodeModelComponent(const YAML::Node& node, const ModelComponent* oldModel) {
    ModelComponent model;

    if (oldModel) {
        model = *oldModel;
    }

    // Written only when set
    model.filename = node["filename"] ? node["filename"].as<std::string>() : "";
    model.mergeStaticMeshes = node["mergeStaticMeshes"] && node["mergeStaticMeshes"].as<bool>();
    if (node["skeleton"]) model.skeleton = static_cast<Entity>(node["skeleton"].as<uint32_t>());

    if (node["animations"]) {
        model.animations.clear();
        for (const auto& animNode : node["animations"]) {
            model.animations.push_back(static_cast<Entity>(animNode.as<uint32_t>()));
        }
    }

    if (node["bonesIdMapping"]) {
        model.bonesIdMapping.clear();
        for (const auto& boneNode : node["bonesIdMapping"]) {
            int id = boneNode["id"].as<int>();
            Entity boneEntity = static_cast<Entity>(boneNode["entity"].as<uint32_t>());
            model.bonesIdMapping[id] = boneEntity;
        }
    }

    if (node["bonesNameMapping"]) {
        model.bonesNameMapping.clear();
        for (const auto& boneNode : node["bonesNameMapping"]) {
            std::string name = boneNode["name"].as<std::string>();
            Entity boneEntity = static_cast<Entity>(boneNode["entity"].as<uint32_t>());
            model.bonesNameMapping[name] = boneEntity;
        }
    }

    if (node["meshNodesMapping"]) {
        model.meshNodesMapping.clear();
        for (const auto& meshNode : node["meshNodesMapping"]) {
            int nodeIdx = meshNode["node"].as<int>();
            Entity nodeEntity = static_cast<Entity>(meshNode["entity"].as<uint32_t>());
            model.meshNodesMapping[nodeIdx] = nodeEntity;
        }
    }

    // A node written with onlyFile has no skeleton, and keeps the nodes already loaded
    if (node["skeleton"]) {
        model.nodesIdMapping.clear();
        model.emptyNodesMapping.clear();
        model.animationTracksMapping.clear();
    }
    if (node["nodesIdMapping"]) {
        for (const auto& mappedNode : node["nodesIdMapping"]) {
            int nodeIdx = mappedNode["node"].as<int>();
            Entity nodeEntity = static_cast<Entity>(mappedNode["entity"].as<uint32_t>());
            model.nodesIdMapping[nodeIdx] = nodeEntity;
        }
    }
    if (node["emptyNodesMapping"]) {
        for (const auto& emptyNode : node["emptyNodesMapping"]) {
            int nodeIdx = emptyNode["node"].as<int>();
            Entity nodeEntity = static_cast<Entity>(emptyNode["entity"].as<uint32_t>());
            model.emptyNodesMapping[nodeIdx] = nodeEntity;
        }
    }

    if (node["animationTracksMapping"]) {
        for (const auto& trackNode : node["animationTracksMapping"]) {
            std::tuple<std::string, std::string, std::string> source(trackNode["animation"].as<std::string>(), trackNode["node"].as<std::string>(), trackNode["path"].as<std::string>());
            model.animationTracksMapping[source] = {static_cast<Entity>(trackNode["entity"].as<uint32_t>()), trackNode["pending"] && trackNode["pending"].as<bool>()};
        }
    }

    if (!oldModel || model.filename != oldModel->filename ||
            model.mergeStaticMeshes != oldModel->mergeStaticMeshes ||
            model.bonesIdMapping != oldModel->bonesIdMapping ||
            model.meshNodesMapping != oldModel->meshNodesMapping ||
            model.nodesIdMapping != oldModel->nodesIdMapping ||
            model.emptyNodesMapping != oldModel->emptyNodesMapping) {
        model.skinBindings.clear();
        model.loadedFilename.clear();
        model.needUpdateModel = true;
    }

    return model;
}

YAML::Node editor::Stream::encodeLightComponent(const LightComponent& light) {
    YAML::Node node;

    node["type"] = lightTypeToString(light.type);
    node["direction"] = encodeVector3(light.direction);
    node["worldDirection"] = encodeVector3(light.worldDirection);
    node["color"] = encodeVector3(light.color);
    node["range"] = light.range;
    node["intensity"] = light.intensity;
    node["innerConeCos"] = light.innerConeCos;
    node["outerConeCos"] = light.outerConeCos;
    node["spotMask"] = encodeTexture(light.spotMask);
    node["shadows"] = light.shadows;
    node["automaticShadowCamera"] = light.automaticShadowCamera;
    node["shadowBias"] = light.shadowBias;
    node["shadowNormalBias"] = light.shadowNormalBias;
    node["mapResolution"] = light.mapResolution;
    node["shadowCameraNearFar"] = encodeVector2(light.shadowCameraNearFar);
    node["numShadowCascades"] = light.numShadowCascades;
    node["shadowCascadeBlend"] = light.shadowCascadeBlend;

    return node;
}

LightComponent editor::Stream::decodeLightComponent(const YAML::Node& node, const LightComponent* oldLight) {
    LightComponent light;

    // Use old values as defaults if provided
    if (oldLight) {
        light = *oldLight;
    }

    if (node["type"]) light.type = stringToLightType(node["type"].as<std::string>());
    if (node["direction"]) light.direction = decodeVector3(node["direction"]);
    if (node["worldDirection"]) light.worldDirection = decodeVector3(node["worldDirection"]);
    if (node["color"]) light.color = decodeVector3(node["color"]);
    if (node["range"]) light.range = node["range"].as<float>();
    if (node["intensity"]) light.intensity = node["intensity"].as<float>();
    if (node["innerConeCos"]) light.innerConeCos = node["innerConeCos"].as<float>();
    if (node["outerConeCos"]) light.outerConeCos = node["outerConeCos"].as<float>();
    if (node["spotMask"]) light.spotMask = decodeTexture(node["spotMask"]);
    if (node["shadows"]) light.shadows = node["shadows"].as<bool>();
    if (node["automaticShadowCamera"]) light.automaticShadowCamera = node["automaticShadowCamera"].as<bool>();
    if (node["shadowBias"]) light.shadowBias = node["shadowBias"].as<float>();
    if (node["shadowNormalBias"]) light.shadowNormalBias = node["shadowNormalBias"].as<float>();
    if (node["mapResolution"]) light.mapResolution = node["mapResolution"].as<unsigned int>();
    if (node["shadowCameraNearFar"]) light.shadowCameraNearFar = decodeVector2(node["shadowCameraNearFar"]);
    if (node["numShadowCascades"]) light.numShadowCascades = node["numShadowCascades"].as<unsigned int>();
    if (node["shadowCascadeBlend"]) light.shadowCascadeBlend = node["shadowCascadeBlend"].as<bool>();

    return light;
}

YAML::Node editor::Stream::encodeLight2DComponent(const Light2DComponent& light) {
    YAML::Node node;

    node["color"] = encodeVector3(light.color);
    node["intensity"] = light.intensity;
    node["range"] = light.range;
    node["falloff"] = light.falloff;
    node["height"] = light.height;
    node["shadows"] = light.shadows;
    node["shadowBias"] = light.shadowBias;
    node["shadowSoftness"] = light.shadowSoftness;
    node["mapResolution"] = light.mapResolution;

    return node;
}

Light2DComponent editor::Stream::decodeLight2DComponent(const YAML::Node& node, const Light2DComponent* oldLight) {
    Light2DComponent light;

    // Use old values as defaults if provided
    if (oldLight) {
        light = *oldLight;
    }

    if (node["color"]) light.color = decodeVector3(node["color"]);
    if (node["intensity"]) light.intensity = node["intensity"].as<float>();
    if (node["range"]) light.range = node["range"].as<float>();
    if (node["falloff"]) light.falloff = node["falloff"].as<float>();
    if (node["height"]) light.height = node["height"].as<float>();
    if (node["shadows"]) light.shadows = node["shadows"].as<bool>();
    if (node["shadowBias"]) light.shadowBias = node["shadowBias"].as<float>();
    if (node["shadowSoftness"]) light.shadowSoftness = node["shadowSoftness"].as<float>();
    if (node["mapResolution"]) light.mapResolution = node["mapResolution"].as<unsigned int>();

    return light;
}

static std::string occluder2DShapeToString(Occluder2DShape shape) {
    switch (shape) {
        case Occluder2DShape::AUTO_QUAD: return "autoquad";
        case Occluder2DShape::POLYGON: return "polygon";
    }
    return "autoquad";
}

static Occluder2DShape stringToOccluder2DShape(const std::string& str) {
    if (str == "polygon") return Occluder2DShape::POLYGON;
    return Occluder2DShape::AUTO_QUAD;
}

YAML::Node editor::Stream::encodeOccluder2DComponent(const Occluder2DComponent& occluder) {
    YAML::Node node;

    node["shape"] = occluder2DShapeToString(occluder.shape);
    node["closed"] = occluder.closed;
    node["enabled"] = occluder.enabled;

    YAML::Node pointsNode(YAML::NodeType::Sequence);
    for (const Vector2& point : occluder.points) {
        pointsNode.push_back(encodeVector2(point));
    }
    node["points"] = pointsNode;

    return node;
}

Occluder2DComponent editor::Stream::decodeOccluder2DComponent(const YAML::Node& node, const Occluder2DComponent* oldOccluder) {
    Occluder2DComponent occluder;

    if (oldOccluder) {
        occluder = *oldOccluder;
    }

    if (node["shape"]) occluder.shape = stringToOccluder2DShape(node["shape"].as<std::string>());
    if (node["closed"]) occluder.closed = node["closed"].as<bool>();
    if (node["enabled"]) occluder.enabled = node["enabled"].as<bool>();
    if (node["points"]) {
        occluder.points.clear();
        for (const auto& pointNode : node["points"]) {
            occluder.points.push_back(decodeVector2(pointNode));
        }
    }

    return occluder;
}

YAML::Node editor::Stream::encodeFogComponent(const FogComponent& fog) {
    YAML::Node node;

    node["type"] = fogTypeToString(fog.type);
    node["color"] = encodeVector3(fog.color);
    node["density"] = fog.density;
    node["linearStart"] = fog.linearStart;
    node["linearEnd"] = fog.linearEnd;
    node["skyBlend"] = fog.skyBlend;
    node["heightEnabled"] = fog.heightEnabled;
    node["baseHeight"] = fog.baseHeight;
    node["heightFalloff"] = fog.heightFalloff;
    node["volumetricEnabled"] = fog.volumetricEnabled;
    node["volumetricTemporal"] = fog.volumetricTemporal;
    node["volumetricDistance"] = fog.volumetricDistance;
    node["volumetricAnisotropy"] = fog.volumetricAnisotropy;
    node["volumetricQuality"] = fogQualityToString(fog.volumetricQuality);

    return node;
}

FogComponent editor::Stream::decodeFogComponent(const YAML::Node& node, const FogComponent* oldFog) {
    FogComponent fog;

    if (oldFog) {
        fog = *oldFog;
    }

    if (node["type"]) fog.type = stringToFogType(node["type"].as<std::string>());
    if (node["color"]) fog.color = decodeVector3(node["color"]);
    if (node["density"]) fog.density = node["density"].as<float>();
    if (node["linearStart"]) fog.linearStart = node["linearStart"].as<float>();
    if (node["linearEnd"]) fog.linearEnd = node["linearEnd"].as<float>();
    if (node["skyBlend"]) fog.skyBlend = node["skyBlend"].as<float>();
    if (node["heightEnabled"]) fog.heightEnabled = node["heightEnabled"].as<bool>();
    if (node["baseHeight"]) fog.baseHeight = node["baseHeight"].as<float>();
    if (node["heightFalloff"]) fog.heightFalloff = node["heightFalloff"].as<float>();
    if (node["volumetricEnabled"]) fog.volumetricEnabled = node["volumetricEnabled"].as<bool>();
    if (node["volumetricTemporal"]) fog.volumetricTemporal = node["volumetricTemporal"].as<bool>();
    if (node["volumetricDistance"]) fog.volumetricDistance = node["volumetricDistance"].as<float>();
    if (node["volumetricAnisotropy"]) fog.volumetricAnisotropy = node["volumetricAnisotropy"].as<float>();
    if (node["volumetricQuality"]) fog.volumetricQuality = stringToFogQuality(node["volumetricQuality"].as<std::string>());

    return fog;
}

YAML::Node editor::Stream::encodeMirrorComponent(const MirrorComponent& mirror) {
    YAML::Node node;

    node["normal"] = encodeVector3(mirror.normal);
    if (mirror.cullMask != DEFAULT_CULL_MASK)
        node["cullMask"] = mirror.cullMask;

    return node;
}

MirrorComponent editor::Stream::decodeMirrorComponent(const YAML::Node& node, const MirrorComponent* oldMirror) {
    MirrorComponent mirror;

    if (oldMirror) {
        mirror = *oldMirror;
    }

    if (node["normal"]) mirror.normal = decodeVector3(node["normal"]);
    mirror.cullMask = node["cullMask"] ? node["cullMask"].as<uint32_t>() : DEFAULT_CULL_MASK;

    return mirror;
}

YAML::Node editor::Stream::encodeNetworkComponent(const NetworkComponent& network) {
    YAML::Node node;

    node["syncPosition"] = network.syncPosition;
    node["syncRotation"] = network.syncRotation;
    node["syncScale"] = network.syncScale;

    return node;
}

NetworkComponent editor::Stream::decodeNetworkComponent(const YAML::Node& node, const NetworkComponent* oldNetwork) {
    NetworkComponent network;

    if (oldNetwork) {
        network = *oldNetwork;
    }

    if (node["syncPosition"]) network.syncPosition = node["syncPosition"].as<bool>();
    if (node["syncRotation"]) network.syncRotation = node["syncRotation"].as<bool>();
    if (node["syncScale"]) network.syncScale = node["syncScale"].as<bool>();

    return network;
}

YAML::Node editor::Stream::encodeReflectionProbeComponent(const ReflectionProbeComponent& probe) {
    YAML::Node node;

    node["mode"] = probe.mode == ReflectionProbeMode::DYNAMIC ? "dynamic" : "static";
    switch (probe.updateMode) {
        case ReflectionProbeUpdateMode::ON_MOVE: node["updateMode"] = "on_move"; break;
        case ReflectionProbeUpdateMode::INTERVAL: node["updateMode"] = "interval"; break;
        case ReflectionProbeUpdateMode::MANUAL: node["updateMode"] = "manual"; break;
        default: node["updateMode"] = "on_load"; break;
    }
    node["boxOffset"] = encodeVector3(probe.boxOffset);
    node["boxSize"] = encodeVector3(probe.boxSize);
    node["blendDistance"] = probe.blendDistance;
    node["intensity"] = probe.intensity;
    node["priority"] = probe.priority;
    node["resolution"] = probe.resolution;
    node["nearClip"] = probe.nearClip;
    node["farClip"] = probe.farClip;
    node["updateInterval"] = probe.updateInterval;
    node["includeSky"] = probe.includeSky;
    node["texture"] = encodeTexture(probe.texture);

    return node;
}

ReflectionProbeComponent editor::Stream::decodeReflectionProbeComponent(const YAML::Node& node, const ReflectionProbeComponent* oldProbe) {
    ReflectionProbeComponent probe;
    if (oldProbe) probe = *oldProbe;

    if (node["mode"]) {
        probe.mode = node["mode"].as<std::string>() == "dynamic" ? ReflectionProbeMode::DYNAMIC : ReflectionProbeMode::STATIC;
    }
    if (node["updateMode"]) {
        const std::string value = node["updateMode"].as<std::string>();
        if (value == "on_move") probe.updateMode = ReflectionProbeUpdateMode::ON_MOVE;
        else if (value == "interval") probe.updateMode = ReflectionProbeUpdateMode::INTERVAL;
        else if (value == "manual") probe.updateMode = ReflectionProbeUpdateMode::MANUAL;
        else probe.updateMode = ReflectionProbeUpdateMode::ON_LOAD;
    }
    if (node["boxOffset"]) probe.boxOffset = decodeVector3(node["boxOffset"]);
    if (node["boxSize"]) probe.boxSize = decodeVector3(node["boxSize"]);
    if (node["blendDistance"]) probe.blendDistance = node["blendDistance"].as<float>();
    if (node["intensity"]) probe.intensity = node["intensity"].as<float>();
    if (node["priority"]) probe.priority = node["priority"].as<int>();
    if (node["resolution"]) probe.resolution = node["resolution"].as<unsigned int>();
    if (node["nearClip"]) probe.nearClip = node["nearClip"].as<float>();
    if (node["farClip"]) probe.farClip = node["farClip"].as<float>();
    if (node["updateInterval"]) probe.updateInterval = node["updateInterval"].as<float>();
    if (node["includeSky"]) probe.includeSky = node["includeSky"].as<bool>();
    if (node["texture"]) probe.texture = decodeTexture(node["texture"]);
    probe.needUpdate = true;

    return probe;
}

YAML::Node editor::Stream::encodeCameraComponent(const CameraComponent& camera) {
    YAML::Node node;

    node["type"] = cameraTypeToString(camera.type);
    encodeFiniteVector3(node, "target", camera.target);
    encodeFiniteVector3(node, "up", camera.up);
    encodeFinite(node, "leftClip", camera.leftClip);
    encodeFinite(node, "rightClip", camera.rightClip);
    encodeFinite(node, "bottomClip", camera.bottomClip);
    encodeFinite(node, "topClip", camera.topClip);
    encodePositiveFinite(node, "yfov", camera.yfov);
    encodePositiveFinite(node, "aspect", camera.aspect);
    encodeFinite(node, "nearClip", camera.nearClip);
    encodeFinite(node, "farClip", camera.farClip);
    node["renderToTexture"] = camera.renderToTexture;
    node["transparentSort"] = camera.transparentSort;
    node["depthTest"] = camera.depthTest;
    if (camera.cullMask != DEFAULT_CULL_MASK)
        node["cullMask"] = camera.cullMask;
    if (camera.snapToPixel)
        node["snapToPixel"] = true;
    if (camera.snapTransformsToPixel)
        node["snapTransformsToPixel"] = true;
    if (camera.snapVerticesToPixel)
        node["snapVerticesToPixel"] = true;
    node["useTarget"] = camera.useTarget;
    node["autoResize"] = camera.autoResize;
    node["framebufferWidth"] = camera.framebufferWidth;
    node["framebufferHeight"] = camera.framebufferHeight;
    node["framebufferFilter"] = textureFilterToString(camera.framebufferFilter);
    if (!camera.shaderParameters.empty())
        node["shaderParameters"] = encodeShaderUniforms(camera.shaderParameters);

    return node;
}

CameraComponent editor::Stream::decodeCameraComponent(const YAML::Node& node, const CameraComponent* oldCamera) {
    // Copied from the old one, a default camera would allocate a framebuffer that is then lost
    CameraComponent camera = oldCamera ? *oldCamera : CameraComponent();

    if (node["type"]) camera.type = stringToCameraType(node["type"].as<std::string>());
    camera.target = decodeFiniteVector3(node["target"], camera.target);
    camera.up = decodeFiniteVector3(node["up"], camera.up);
    camera.leftClip = decodeFinite(node["leftClip"], camera.leftClip);
    camera.rightClip = decodeFinite(node["rightClip"], camera.rightClip);
    camera.bottomClip = decodeFinite(node["bottomClip"], camera.bottomClip);
    camera.topClip = decodeFinite(node["topClip"], camera.topClip);
    camera.yfov = decodePositiveFinite(node["yfov"], camera.yfov);
    camera.aspect = decodePositiveFinite(node["aspect"], camera.aspect);
    camera.nearClip = decodeFinite(node["nearClip"], camera.nearClip);
    camera.farClip = decodeFinite(node["farClip"], camera.farClip);
    if (node["renderToTexture"]) camera.renderToTexture = node["renderToTexture"].as<bool>();
    if (node["transparentSort"]) camera.transparentSort = node["transparentSort"].as<bool>();
    if (node["depthTest"]) camera.depthTest = node["depthTest"].as<bool>();
    camera.cullMask = node["cullMask"] ? node["cullMask"].as<uint32_t>() : DEFAULT_CULL_MASK;
    camera.snapToPixel = node["snapToPixel"] && node["snapToPixel"].as<bool>();
    camera.snapTransformsToPixel = node["snapTransformsToPixel"] && node["snapTransformsToPixel"].as<bool>();
    camera.snapVerticesToPixel = node["snapVerticesToPixel"] && node["snapVerticesToPixel"].as<bool>();
    if (node["useTarget"]) camera.useTarget = node["useTarget"].as<bool>();
    if (node["autoResize"]) camera.autoResize = node["autoResize"].as<bool>();
    if (node["framebufferWidth"]) camera.framebufferWidth = decodePixelSize(node["framebufferWidth"]);
    if (node["framebufferHeight"]) camera.framebufferHeight = decodePixelSize(node["framebufferHeight"]);
    if (node["framebufferFilter"]) camera.framebufferFilter = stringToTextureFilter(node["framebufferFilter"].as<std::string>());
    camera.shaderParameters = decodeShaderUniforms(node["shaderParameters"]);

    return camera;
}

YAML::Node editor::Stream::encodeSoundComponent(const SoundComponent& audio) {
    YAML::Node node;

    node["state"] = soundStateToString(audio.state);
    if (!audio.filename.empty()) node["filename"] = audio.filename;
    if (audio.streaming) node["streaming"] = true;
    node["enableClocked"] = audio.enableClocked;
    encodeFinite(node, "volume", audio.volume);
    encodeFinite(node, "speed", audio.speed);
    encodeFinite(node, "pan", audio.pan);
    node["looping"] = audio.looping;
    encodeFinite(node, "loopingPoint", audio.loopingPoint);
    node["protectVoice"] = audio.protectVoice;
    node["inaudibleBehaviorMustTick"] = audio.inaudibleBehaviorMustTick;
    node["inaudibleBehaviorKill"] = audio.inaudibleBehaviorKill;
    encodeFinite(node, "minDistance", audio.minDistance);
    encodeFinite(node, "maxDistance", audio.maxDistance);
    node["attenuationModel"] = soundAttenuationToString(audio.attenuationModel);
    encodeFinite(node, "attenuationRolloffFactor", audio.attenuationRolloffFactor);
    encodeFinite(node, "dopplerFactor", audio.dopplerFactor);

    return node;
}

SoundComponent editor::Stream::decodeSoundComponent(const YAML::Node& node, const SoundComponent* oldAudio) {
    SoundComponent audio;
    std::string oldFilename;

    if (oldAudio) {
        audio = *oldAudio;
        oldFilename = oldAudio->filename;
    }

    if (node["state"]) audio.state = stringToSoundState(node["state"].as<std::string>());
    // Written only when set
    audio.filename = node["filename"] ? node["filename"].as<std::string>() : "";
    audio.streaming = node["streaming"] ? node["streaming"].as<bool>() : false;
    if (node["enableClocked"]) audio.enableClocked = node["enableClocked"].as<bool>();
    if (node["volume"]) audio.volume = decodeFiniteDouble(node["volume"], audio.volume);
    if (node["speed"]) audio.speed = decodeFinite(node["speed"], audio.speed);
    if (node["pan"]) audio.pan = decodeFinite(node["pan"], audio.pan);
    if (node["looping"]) audio.looping = node["looping"].as<bool>();
    if (node["loopingPoint"]) audio.loopingPoint = decodeFiniteDouble(node["loopingPoint"], audio.loopingPoint);
    if (node["protectVoice"]) audio.protectVoice = node["protectVoice"].as<bool>();
    if (node["inaudibleBehaviorMustTick"]) audio.inaudibleBehaviorMustTick = node["inaudibleBehaviorMustTick"].as<bool>();
    if (node["inaudibleBehaviorKill"]) audio.inaudibleBehaviorKill = node["inaudibleBehaviorKill"].as<bool>();
    if (node["minDistance"]) audio.minDistance = decodeFinite(node["minDistance"], audio.minDistance);
    if (node["maxDistance"]) audio.maxDistance = decodeFinite(node["maxDistance"], audio.maxDistance);
    if (node["attenuationModel"]) audio.attenuationModel = stringToSoundAttenuation(node["attenuationModel"].as<std::string>());
    if (node["attenuationRolloffFactor"]) audio.attenuationRolloffFactor = decodeFinite(node["attenuationRolloffFactor"], audio.attenuationRolloffFactor);
    if (node["dopplerFactor"]) audio.dopplerFactor = decodeFinite(node["dopplerFactor"], audio.dopplerFactor);

    bool keepLoadedSample = oldAudio && oldFilename == audio.filename && oldAudio->sample && oldAudio->loaded;
    if (!keepLoadedSample && oldAudio && !oldFilename.empty()) {
        audio.sample.reset();
        SoundPool::remove(SoundPool::getId(oldFilename, oldAudio->loadedStreaming));
    }
    audio.loaded = keepLoadedSample;
    audio.loadFailed = false;
    audio.length = keepLoadedSample ? oldAudio->length : 0;
    audio.handle = 0;
    audio.playingTime = 0;
    audio.lastPosition = Vector3(0, 0, 0);
    audio.startTrigger = false;
    audio.pauseTrigger = false;
    audio.stopTrigger = false;
    audio.needUpdate = true;

    return audio;
}

YAML::Node editor::Stream::encodeScriptComponent(const ScriptComponent& script) {
    YAML::Node node;

    if (!script.scripts.empty()) {
        YAML::Node scriptsNode;
        for (const auto& scriptEntry : script.scripts) {
            YAML::Node scriptNode;

            scriptNode["type"] = scriptTypeToString(scriptEntry.type);

            if (!scriptEntry.path.empty())
                scriptNode["path"] = scriptEntry.path;

            if (!scriptEntry.headerPath.empty())
                scriptNode["headerPath"] = scriptEntry.headerPath;

            if (!scriptEntry.className.empty())
                scriptNode["className"] = scriptEntry.className;

            scriptNode["enabled"] = scriptEntry.enabled;

            if (!scriptEntry.properties.empty()) {
                YAML::Node propsNode;
                for (const auto& prop : scriptEntry.properties) {
                    propsNode.push_back(encodeScriptProperty(prop));
                }
                scriptNode["properties"] = propsNode;
            }

            scriptsNode.push_back(scriptNode);
        }
        node["scripts"] = scriptsNode;
    }

    return node;
}

ScriptComponent editor::Stream::decodeScriptComponent(const YAML::Node& node, const ScriptComponent* oldScript) {
    ScriptComponent script;

    // Use old values as defaults if provided
    if (oldScript) {
        script = *oldScript;
    }

    script.scripts.clear();

    if (!node["scripts"] || !node["scripts"].IsSequence())
        return script;

    for (const auto& scriptNode : node["scripts"]) {
        ScriptEntry entry;

        if (scriptNode["type"]) {
            std::string typeStr = scriptNode["type"].as<std::string>();
            entry.type = stringToScriptType(typeStr);
        }

        if (scriptNode["path"])
            entry.path = genericScriptPath(scriptNode["path"].as<std::string>());

        if (scriptNode["headerPath"])
            entry.headerPath = genericScriptPath(scriptNode["headerPath"].as<std::string>());

        if (scriptNode["className"])
            entry.className = scriptNode["className"].as<std::string>();

        if (scriptNode["enabled"])
            entry.enabled = scriptNode["enabled"].as<bool>();

        if (scriptNode["properties"] && scriptNode["properties"].IsSequence()) {
            for (const auto& propNode : scriptNode["properties"]) {
                entry.properties.push_back(decodeScriptProperty(propNode));
            }
        }

        script.scripts.push_back(std::move(entry));
    }

    return script;
}

YAML::Node editor::Stream::encodeSkyComponent(const SkyComponent& sky) {
    YAML::Node node;

    const bool useDefaultTexture = (sky.texture.getId() == "editor:resources:default_sky");
    node["useDefaultTexture"] = useDefaultTexture;
    node["texture"] = encodeTexture(sky.texture);
    node["color"] = encodeVector4(sky.color);
    node["intensity"] = sky.intensity;
    node["rotation"] = sky.rotation;
    node["visible"] = sky.visible;

    if (!sky.shader.empty())
        node["shader"] = sky.shader;
    encodeShaderTextures(node, "shaderTextures", sky.shaderTextures);
    if (!sky.shaderUniforms.empty())
        node["shaderUniforms"] = encodeShaderUniforms(sky.shaderUniforms);

    return node;
}

SkyComponent editor::Stream::decodeSkyComponent(const YAML::Node& node, const SkyComponent* oldSky) {
    SkyComponent sky;

    if (oldSky) {
        sky = *oldSky;
    }

    const bool useDefaultTexture = node["useDefaultTexture"] ? node["useDefaultTexture"].as<bool>() : false;
    if (useDefaultTexture) {
        ProjectUtils::setDefaultSkyTexture(sky.texture);
    }

    if (node["texture"]) {
        if (useDefaultTexture) {
            const YAML::Node& texNode = node["texture"];
            if (texNode["minFilter"]) sky.texture.setMinFilter(stringToTextureFilter(texNode["minFilter"].as<std::string>()));
            if (texNode["magFilter"]) sky.texture.setMagFilter(stringToTextureFilter(texNode["magFilter"].as<std::string>()));
            if (texNode["wrapU"]) sky.texture.setWrapU(stringToTextureWrap(texNode["wrapU"].as<std::string>()));
            if (texNode["wrapV"]) sky.texture.setWrapV(stringToTextureWrap(texNode["wrapV"].as<std::string>()));
            if (texNode["releaseDataAfterLoad"]) sky.texture.setReleaseDataAfterLoad(texNode["releaseDataAfterLoad"].as<bool>());
        } else {
            sky.texture = decodeTexture(node["texture"]);
        }
    }
    if (node["color"]) sky.color = decodeVector4(node["color"]);
    if (node["intensity"]) sky.intensity = node["intensity"].as<float>();
    if (node["rotation"]) sky.rotation = node["rotation"].as<float>();
    if (node["visible"]) sky.visible = node["visible"].as<bool>();

    // Written only when set
    sky.shader = node["shader"] ? node["shader"].as<std::string>() : "";
    sky.shaderTextures = decodeShaderTextures(node["shaderTextures"]);
    sky.shaderUniforms = decodeShaderUniforms(node["shaderUniforms"]);
    sky.needUpdateShaderUniforms = true;

    return sky;
}

YAML::Node editor::Stream::encodeWaterComponent(const WaterComponent& water) {
    YAML::Node node;

    node["size"] = encodeVector2(water.size);
    node["subdivisions"] = water.subdivisions;
    node["adaptiveGrid"] = water.adaptiveGrid;
    node["shallowColor"] = encodeVector3(water.shallowColor);
    node["deepColor"] = encodeVector3(water.deepColor);
    node["depthFade"] = water.depthFade;
    node["waveType"] = (water.waveType == WaterWaveType::OCEAN) ? "ocean" : "simple";
    node["waveHeight"] = water.waveHeight;
    node["waveLength"] = water.waveLength;
    node["maxWaveLength"] = water.maxWaveLength;
    node["waveSpeed"] = water.waveSpeed;
    node["waveDirection"] = water.waveDirection;
    node["waveSteepness"] = water.waveSteepness;
    node["waveSpread"] = water.waveSpread;
    node["waveResolution"] = water.waveResolution;
    node["surfHeight"] = water.surfHeight;
    node["surfPeriod"] = water.surfPeriod;
    node["groundMask"] = water.groundMask;
    node["normalTexture"] = encodeTexture(water.normalTexture);
    node["normalScale"] = water.normalScale;
    node["normalStrength"] = water.normalStrength;
    node["rippleSpeed"] = water.rippleSpeed;
    node["reflectivity"] = water.reflectivity;
    node["specularIntensity"] = water.specularIntensity;
    node["roughness"] = water.roughness;
    node["foamColor"] = encodeVector3(water.foamColor);
    node["foamTexture"] = encodeTexture(water.foamTexture);
    node["foamScale"] = water.foamScale;
    node["shoreFoam"] = water.shoreFoam;
    node["crestFoam"] = water.crestFoam;
    node["receiveShadows"] = water.receiveShadows;
    node["depthEffects"] = water.depthEffects;
    node["planarReflection"] = water.planarReflection;
    if (water.reflectionCullMask != DEFAULT_CULL_MASK)
        node["reflectionCullMask"] = water.reflectionCullMask;
    node["reflectionDistortion"] = water.reflectionDistortion;
    node["refraction"] = water.refraction;
    node["refractionDistortion"] = water.refractionDistortion;
    node["caustics"] = water.caustics;
    node["causticsScale"] = water.causticsScale;
    node["underwater"] = water.underwater;
    node["buoyancy"] = water.buoyancy;
    node["buoyancyDepth"] = water.buoyancyDepth;
    node["wakeArea"] = water.wakeArea;
    node["wakeFade"] = water.wakeFade;

    if (!water.shader.empty())
        node["shader"] = water.shader;
    encodeShaderTextures(node, "shaderTextures", water.shaderTextures);
    if (!water.shaderUniforms.empty())
        node["shaderUniforms"] = encodeShaderUniforms(water.shaderUniforms);

    return node;
}

WaterComponent editor::Stream::decodeWaterComponent(const YAML::Node& node, const WaterComponent* oldWater) {
    WaterComponent water;

    if (oldWater) {
        water = *oldWater;
    }

    if (node["size"]) water.size = decodeVector2(node["size"]);
    if (node["subdivisions"]) water.subdivisions = node["subdivisions"].as<unsigned int>();
    if (node["adaptiveGrid"]) water.adaptiveGrid = node["adaptiveGrid"].as<bool>();
    if (node["shallowColor"]) water.shallowColor = decodeVector3(node["shallowColor"]);
    if (node["deepColor"]) water.deepColor = decodeVector3(node["deepColor"]);
    if (node["depthFade"]) water.depthFade = node["depthFade"].as<float>();
    if (node["waveType"]) water.waveType = (node["waveType"].as<std::string>() == "ocean") ? WaterWaveType::OCEAN : WaterWaveType::SIMPLE;
    if (node["waveHeight"]) water.waveHeight = node["waveHeight"].as<float>();
    if (node["waveLength"]) water.waveLength = node["waveLength"].as<float>();
    if (node["maxWaveLength"]) water.maxWaveLength = node["maxWaveLength"].as<float>();
    if (node["waveSpeed"]) water.waveSpeed = node["waveSpeed"].as<float>();
    if (node["waveDirection"]) water.waveDirection = node["waveDirection"].as<float>();
    if (node["waveSteepness"]) water.waveSteepness = node["waveSteepness"].as<float>();
    if (node["waveSpread"]) water.waveSpread = node["waveSpread"].as<float>();
    if (node["waveResolution"]) water.waveResolution = node["waveResolution"].as<unsigned int>();
    if (node["surfHeight"]) water.surfHeight = node["surfHeight"].as<float>();
    if (node["surfPeriod"]) water.surfPeriod = node["surfPeriod"].as<float>();
    if (node["groundMask"]) water.groundMask = node["groundMask"].as<uint32_t>();
    if (node["normalTexture"]) water.normalTexture = decodeTexture(node["normalTexture"]);
    if (node["normalScale"]) water.normalScale = node["normalScale"].as<float>();
    if (node["normalStrength"]) water.normalStrength = node["normalStrength"].as<float>();
    if (node["rippleSpeed"]) water.rippleSpeed = node["rippleSpeed"].as<float>();
    if (node["reflectivity"]) water.reflectivity = node["reflectivity"].as<float>();
    if (node["specularIntensity"]) water.specularIntensity = node["specularIntensity"].as<float>();
    if (node["roughness"]) water.roughness = node["roughness"].as<float>();
    if (node["foamColor"]) water.foamColor = decodeVector3(node["foamColor"]);
    if (node["foamTexture"]) water.foamTexture = decodeTexture(node["foamTexture"]);
    if (node["foamScale"]) water.foamScale = node["foamScale"].as<float>();
    if (node["shoreFoam"]) water.shoreFoam = node["shoreFoam"].as<float>();
    if (node["crestFoam"]) water.crestFoam = node["crestFoam"].as<float>();
    if (node["receiveShadows"]) water.receiveShadows = node["receiveShadows"].as<bool>();
    if (node["depthEffects"]) water.depthEffects = node["depthEffects"].as<bool>();
    if (node["planarReflection"]) water.planarReflection = node["planarReflection"].as<bool>();
    water.reflectionCullMask = node["reflectionCullMask"] ? node["reflectionCullMask"].as<uint32_t>() : DEFAULT_CULL_MASK;
    if (node["reflectionDistortion"]) water.reflectionDistortion = node["reflectionDistortion"].as<float>();
    if (node["refraction"]) water.refraction = node["refraction"].as<bool>();
    if (node["refractionDistortion"]) water.refractionDistortion = node["refractionDistortion"].as<float>();
    if (node["caustics"]) water.caustics = node["caustics"].as<float>();
    if (node["causticsScale"]) water.causticsScale = node["causticsScale"].as<float>();
    if (node["underwater"]) water.underwater = node["underwater"].as<bool>();
    if (node["buoyancy"]) water.buoyancy = node["buoyancy"].as<bool>();
    if (node["buoyancyDepth"]) water.buoyancyDepth = node["buoyancyDepth"].as<float>();
    if (node["wakeArea"]) water.wakeArea = node["wakeArea"].as<float>();
    if (node["wakeFade"]) water.wakeFade = node["wakeFade"].as<float>();

    // Written only when set
    water.shader = node["shader"] ? node["shader"].as<std::string>() : "";
    water.shaderTextures = decodeShaderTextures(node["shaderTextures"]);
    water.shaderUniforms = decodeShaderUniforms(node["shaderUniforms"]);
    water.needUpdateShaderUniforms = true;
    water.needUpdateTexture = true;

    return water;
}

YAML::Node editor::Stream::encodeWaterExclusionComponent(const WaterExclusionComponent& exclusion) {
    YAML::Node node;

    switch (exclusion.shape) {
        case WaterExclusionShape::BOX: node["shape"] = "box"; break;
        case WaterExclusionShape::SPHERE: node["shape"] = "sphere"; break;
        default: node["shape"] = "hull"; break;
    }
    node["center"] = encodeVector3(exclusion.center);
    node["size"] = encodeVector3(exclusion.size);
    node["wakeFoam"] = exclusion.wakeFoam;
    node["wakeWaves"] = exclusion.wakeWaves;

    return node;
}

WaterExclusionComponent editor::Stream::decodeWaterExclusionComponent(const YAML::Node& node, const WaterExclusionComponent* oldExclusion) {
    WaterExclusionComponent exclusion;
    if (oldExclusion) exclusion = *oldExclusion;

    if (node["shape"]) {
        const std::string value = node["shape"].as<std::string>();
        if (value == "box") exclusion.shape = WaterExclusionShape::BOX;
        else if (value == "sphere") exclusion.shape = WaterExclusionShape::SPHERE;
        else exclusion.shape = WaterExclusionShape::HULL;
    }
    if (node["center"]) exclusion.center = decodeVector3(node["center"]);
    if (node["size"]) exclusion.size = decodeVector3(node["size"]);
    if (node["wakeFoam"]) exclusion.wakeFoam = node["wakeFoam"].as<float>();
    if (node["wakeWaves"]) exclusion.wakeWaves = node["wakeWaves"].as<float>();

    return exclusion;
}

// ==============================
// BundleComponent
// ==============================

YAML::Node editor::Stream::encodeBundleComponent(const BundleComponent& bundle) {
    YAML::Node node;
    node["name"] = bundle.name;
    node["path"] = bundle.path;
    if (bundle.onDemand) node["onDemand"] = true;
    return node;
}

BundleComponent editor::Stream::decodeBundleComponent(const YAML::Node& node, const BundleComponent* oldBundle) {
    BundleComponent bundle;

    if (oldBundle) {
        bundle = *oldBundle;
    }

    if (node["name"]) bundle.name = node["name"].as<std::string>();
    if (node["path"]) bundle.path = node["path"].as<std::string>();
    bundle.onDemand = node["onDemand"] && node["onDemand"].as<bool>();

    return bundle;
}

// ==============================
// Body/Joint type string converters
// ==============================

std::string editor::Stream::bodyTypeToString(BodyType type) {
    switch (type) {
        case BodyType::STATIC: return "static";
        case BodyType::KINEMATIC: return "kinematic";
        case BodyType::DYNAMIC: return "dynamic";
        default: return "static";
    }
}

BodyType editor::Stream::stringToBodyType(const std::string& str) {
    if (str == "kinematic") return BodyType::KINEMATIC;
    if (str == "dynamic") return BodyType::DYNAMIC;
    return BodyType::STATIC;
}

std::string editor::Stream::body3DMotionQualityToString(Body3DMotionQuality motionQuality) {
    switch (motionQuality) {
        case Body3DMotionQuality::LINEAR_CAST: return "linear_cast";
        case Body3DMotionQuality::DISCRETE:
        default: return "discrete";
    }
}

Body3DMotionQuality editor::Stream::stringToBody3DMotionQuality(const std::string& str) {
    if (str == "linear_cast") return Body3DMotionQuality::LINEAR_CAST;
    return Body3DMotionQuality::DISCRETE;
}

std::string editor::Stream::shape2DTypeToString(Shape2DType type) {
    switch (type) {
        case Shape2DType::POLYGON: return "polygon";
        case Shape2DType::CIRCLE: return "circle";
        case Shape2DType::CAPSULE: return "capsule";
        case Shape2DType::SEGMENT: return "segment";
        case Shape2DType::CHAIN: return "chain";
        default: return "polygon";
    }
}

Shape2DType editor::Stream::stringToShape2DType(const std::string& str) {
    if (str == "circle") return Shape2DType::CIRCLE;
    if (str == "capsule") return Shape2DType::CAPSULE;
    if (str == "segment") return Shape2DType::SEGMENT;
    if (str == "chain") return Shape2DType::CHAIN;
    return Shape2DType::POLYGON;
}

std::string editor::Stream::shape3DTypeToString(Shape3DType type) {
    switch (type) {
        case Shape3DType::SPHERE: return "sphere";
        case Shape3DType::BOX: return "box";
        case Shape3DType::CAPSULE: return "capsule";
        case Shape3DType::TAPERED_CAPSULE: return "tapered_capsule";
        case Shape3DType::CYLINDER: return "cylinder";
        case Shape3DType::CONVEX_HULL: return "convex_hull";
        case Shape3DType::MESH: return "mesh";
        case Shape3DType::HEIGHTFIELD: return "heightfield";
        default: return "sphere";
    }
}

Shape3DType editor::Stream::stringToShape3DType(const std::string& str) {
    if (str == "box") return Shape3DType::BOX;
    if (str == "capsule") return Shape3DType::CAPSULE;
    if (str == "tapered_capsule") return Shape3DType::TAPERED_CAPSULE;
    if (str == "cylinder") return Shape3DType::CYLINDER;
    if (str == "convex_hull") return Shape3DType::CONVEX_HULL;
    if (str == "mesh") return Shape3DType::MESH;
    if (str == "heightfield") return Shape3DType::HEIGHTFIELD;
    return Shape3DType::SPHERE;
}

std::string editor::Stream::joint2DTypeToString(Joint2DType type) {
    switch (type) {
        case Joint2DType::DISTANCE: return "distance";
        case Joint2DType::REVOLUTE: return "revolute";
        case Joint2DType::PRISMATIC: return "prismatic";
        case Joint2DType::MOUSE: return "mouse";
        case Joint2DType::WHEEL: return "wheel";
        case Joint2DType::WELD: return "weld";
        case Joint2DType::MOTOR: return "motor";
        default: return "distance";
    }
}

Joint2DType editor::Stream::stringToJoint2DType(const std::string& str) {
    if (str == "revolute") return Joint2DType::REVOLUTE;
    if (str == "prismatic") return Joint2DType::PRISMATIC;
    if (str == "mouse") return Joint2DType::MOUSE;
    if (str == "wheel") return Joint2DType::WHEEL;
    if (str == "weld") return Joint2DType::WELD;
    if (str == "motor") return Joint2DType::MOTOR;
    return Joint2DType::DISTANCE;
}

std::string editor::Stream::joint3DTypeToString(Joint3DType type) {
    switch (type) {
        case Joint3DType::FIXED: return "fixed";
        case Joint3DType::DISTANCE: return "distance";
        case Joint3DType::POINT: return "point";
        case Joint3DType::HINGE: return "hinge";
        case Joint3DType::CONE: return "cone";
        case Joint3DType::PRISMATIC: return "prismatic";
        case Joint3DType::SWINGTWIST: return "swingtwist";
        case Joint3DType::SIXDOF: return "sixdof";
        case Joint3DType::PATH: return "path";
        case Joint3DType::GEAR: return "gear";
        case Joint3DType::RACKANDPINON: return "rackandpinion";
        case Joint3DType::PULLEY: return "pulley";
        default: return "fixed";
    }
}

std::string editor::Stream::shape3DBuildQualityToString(Shape3DBuildQuality quality) {
    switch (quality) {
        case Shape3DBuildQuality::FAVOR_BUILD_SPEED: return "favor_build_speed";
        case Shape3DBuildQuality::FAVOR_RUNTIME_PERFORMANCE:
        default: return "favor_runtime_performance";
    }
}

Shape3DBuildQuality editor::Stream::stringToShape3DBuildQuality(const std::string& str) {
    if (str == "favor_build_speed") return Shape3DBuildQuality::FAVOR_BUILD_SPEED;
    return Shape3DBuildQuality::FAVOR_RUNTIME_PERFORMANCE;
}

std::string editor::Stream::joint3DMotorStateToString(Joint3DMotorState state) {
    switch (state) {
        case Joint3DMotorState::VELOCITY: return "velocity";
        case Joint3DMotorState::POSITION: return "position";
        case Joint3DMotorState::POSITION_AND_VELOCITY: return "position_and_velocity";
        case Joint3DMotorState::OFF:
        default: return "off";
    }
}

Joint3DMotorState editor::Stream::stringToJoint3DMotorState(const std::string& str) {
    if (str == "velocity") return Joint3DMotorState::VELOCITY;
    if (str == "position") return Joint3DMotorState::POSITION;
    if (str == "position_and_velocity") return Joint3DMotorState::POSITION_AND_VELOCITY;
    return Joint3DMotorState::OFF;
}

Joint3DType editor::Stream::stringToJoint3DType(const std::string& str) {
    if (str == "distance") return Joint3DType::DISTANCE;
    if (str == "point") return Joint3DType::POINT;
    if (str == "hinge") return Joint3DType::HINGE;
    if (str == "cone") return Joint3DType::CONE;
    if (str == "prismatic") return Joint3DType::PRISMATIC;
    if (str == "swingtwist") return Joint3DType::SWINGTWIST;
    if (str == "sixdof") return Joint3DType::SIXDOF;
    if (str == "path") return Joint3DType::PATH;
    if (str == "gear") return Joint3DType::GEAR;
    if (str == "rackandpinion") return Joint3DType::RACKANDPINON;
    if (str == "pulley") return Joint3DType::PULLEY;
    return Joint3DType::FIXED;
}

// ==============================
// Body2DComponent encode/decode
// ==============================

YAML::Node editor::Stream::encodeBody2DComponent(const Body2DComponent& body) {
    YAML::Node node;

    node["type"] = bodyTypeToString(body.type);
    node["linearDamping"] = body.linearDamping;
    node["angularDamping"] = body.angularDamping;
    node["gravityScale"] = body.gravityScale;
    node["fixedRotation"] = body.fixedRotation;
    node["bullet"] = body.bullet;
    node["affectedByWind"] = body.affectedByWind;
    node["windDrag"] = body.windDrag;
    node["windLift"] = body.windLift;
    node["windWake"] = body.windWake;
    node["numShapes"] = static_cast<unsigned int>(body.numShapes);

    YAML::Node shapesNode;
    for (size_t i = 0; i < body.numShapes; i++) {
        YAML::Node shapeNode;
        shapeNode["type"] = shape2DTypeToString(body.shapes[i].type);
        shapeNode["source"] = (body.shapes[i].source == Shape2DSource::ENTITY_TILEMAP) ? "entity_tilemap" : "none";
        shapeNode["pointA"] = encodeVector2(body.shapes[i].pointA);
        shapeNode["pointB"] = encodeVector2(body.shapes[i].pointB);
        shapeNode["radius"] = body.shapes[i].radius;
        shapeNode["loop"] = body.shapes[i].loop;

        shapeNode["density"] = body.shapes[i].density;
        shapeNode["friction"] = body.shapes[i].friction;
        shapeNode["restitution"] = body.shapes[i].restitution;
        shapeNode["rollingResistance"] = body.shapes[i].rollingResistance;
        shapeNode["tangentSpeed"] = body.shapes[i].tangentSpeed;
        shapeNode["sensor"] = body.shapes[i].sensor;
        shapeNode["enableHitEvents"] = body.shapes[i].enableHitEvents;
        shapeNode["contactEvents"] = body.shapes[i].contactEvents;
        shapeNode["preSolveEvents"] = body.shapes[i].preSolveEvents;
        shapeNode["sensorEvents"] = body.shapes[i].sensorEvents;
        shapeNode["categoryBits"] = body.shapes[i].categoryBits;
        shapeNode["maskBits"] = body.shapes[i].maskBits;
        shapeNode["groupIndex"] = body.shapes[i].groupIndex;

        YAML::Node verticesNode;
        for (size_t j = 0; j < body.shapes[i].numVertices; j++) {
            verticesNode.push_back(encodeVector2(body.shapes[i].vertices[j]));
        }
        shapeNode["vertices"] = verticesNode;

        shapesNode.push_back(shapeNode);
    }
    node["shapes"] = shapesNode;

    return node;
}

Body2DComponent editor::Stream::decodeBody2DComponent(const YAML::Node& node, const Body2DComponent* oldBody) {
    Body2DComponent body;

    if (oldBody) {
        body = *oldBody;
    }

    if (node["type"]) body.type = stringToBodyType(node["type"].as<std::string>());
    if (node["linearDamping"]) body.linearDamping = node["linearDamping"].as<float>();
    if (node["angularDamping"]) body.angularDamping = node["angularDamping"].as<float>();
    if (node["gravityScale"]) body.gravityScale = node["gravityScale"].as<float>();
    if (node["fixedRotation"]) body.fixedRotation = node["fixedRotation"].as<bool>();
    if (node["bullet"]) body.bullet = node["bullet"].as<bool>();
    if (node["affectedByWind"]) body.affectedByWind = node["affectedByWind"].as<bool>();
    if (node["windDrag"]) body.windDrag = node["windDrag"].as<float>();
    if (node["windLift"]) body.windLift = node["windLift"].as<float>();
    if (node["windWake"]) body.windWake = node["windWake"].as<bool>();
    if (node["numShapes"]) body.numShapes = node["numShapes"].as<unsigned int>();

    if (node["shapes"]) {
        size_t count = node["shapes"].size();
        for (size_t i = 0; i < count; i++) {
            if (node["shapes"][i]["type"]) {
                body.shapes[i].type = stringToShape2DType(node["shapes"][i]["type"].as<std::string>());
            }
            if (node["shapes"][i]["source"]) {
                std::string source = node["shapes"][i]["source"].as<std::string>();
                body.shapes[i].source = (source == "entity_tilemap") ? Shape2DSource::ENTITY_TILEMAP : Shape2DSource::NONE;
            }
            if (node["shapes"][i]["pointA"]) {
                body.shapes[i].pointA = decodeVector2(node["shapes"][i]["pointA"]);
            }
            if (node["shapes"][i]["pointB"]) {
                body.shapes[i].pointB = decodeVector2(node["shapes"][i]["pointB"]);
            }
            if (node["shapes"][i]["radius"]) body.shapes[i].radius = node["shapes"][i]["radius"].as<float>();
            if (node["shapes"][i]["loop"]) body.shapes[i].loop = node["shapes"][i]["loop"].as<bool>();

            if (node["shapes"][i]["density"]) body.shapes[i].density = node["shapes"][i]["density"].as<float>();
            if (node["shapes"][i]["friction"]) body.shapes[i].friction = node["shapes"][i]["friction"].as<float>();
            if (node["shapes"][i]["restitution"]) body.shapes[i].restitution = node["shapes"][i]["restitution"].as<float>();
            if (node["shapes"][i]["rollingResistance"]) body.shapes[i].rollingResistance = node["shapes"][i]["rollingResistance"].as<float>();
            if (node["shapes"][i]["tangentSpeed"]) body.shapes[i].tangentSpeed = node["shapes"][i]["tangentSpeed"].as<float>();
            if (node["shapes"][i]["sensor"]) body.shapes[i].sensor = node["shapes"][i]["sensor"].as<bool>();
            if (node["shapes"][i]["enableHitEvents"]) body.shapes[i].enableHitEvents = node["shapes"][i]["enableHitEvents"].as<bool>();
            if (node["shapes"][i]["contactEvents"]) body.shapes[i].contactEvents = node["shapes"][i]["contactEvents"].as<bool>();
            if (node["shapes"][i]["preSolveEvents"]) body.shapes[i].preSolveEvents = node["shapes"][i]["preSolveEvents"].as<bool>();
            if (node["shapes"][i]["sensorEvents"]) body.shapes[i].sensorEvents = node["shapes"][i]["sensorEvents"].as<bool>();
            if (node["shapes"][i]["categoryBits"]) body.shapes[i].categoryBits = node["shapes"][i]["categoryBits"].as<uint16_t>();
            if (node["shapes"][i]["maskBits"]) body.shapes[i].maskBits = node["shapes"][i]["maskBits"].as<uint16_t>();
            if (node["shapes"][i]["groupIndex"]) body.shapes[i].groupIndex = node["shapes"][i]["groupIndex"].as<int16_t>();

            if (node["shapes"][i]["vertices"]) {
                size_t vcount = node["shapes"][i]["vertices"].size();
                body.shapes[i].numVertices = (uint8_t)vcount;
                for (size_t j = 0; j < vcount; j++) {
                    body.shapes[i].vertices[j] = decodeVector2(node["shapes"][i]["vertices"][j]);
                }
            }

            body.shapes[i].shape = b2_nullShapeId;
            body.shapes[i].chain = b2_nullChainId;
        }
    }

    if (oldBody && b2Body_IsValid(oldBody->body)) {
        body.needReloadBody = true;
        body.needUpdateShapes = true;
    }

    return body;
}

// ==============================
// Body3DComponent encode/decode
// ==============================

YAML::Node editor::Stream::encodeBody3DComponent(const Body3DComponent& body) {
    YAML::Node node;

    node["type"] = bodyTypeToString(body.type);
    node["motionQuality"] = body3DMotionQualityToString(body.motionQuality);
    node["sensor"] = body.sensor;
    node["gravityFactor"] = body.gravityFactor;
    node["friction"] = body.friction;
    node["restitution"] = body.restitution;
    node["linearDamping"] = body.linearDamping;
    node["angularDamping"] = body.angularDamping;
    node["maxLinearVelocity"] = body.maxLinearVelocity;
    node["maxAngularVelocity"] = body.maxAngularVelocity;
    node["buoyancy"] = body.buoyancy;
    node["waterDrag"] = body.waterDrag;
    node["waterAngularDrag"] = body.waterAngularDrag;
    if (body.overrideMassProperties) {
        node["overrideMassProperties"] = true;
        node["solidBoxSize"] = encodeVector3(body.solidBoxSize);
        node["solidBoxDensity"] = body.solidBoxDensity;
    }
    if (body.overrideCenterOfMass) {
        node["overrideCenterOfMass"] = true;
        node["centerOfMass"] = encodeVector3(body.centerOfMass);
    }

    // Six booleans instead of the bit mask, so the file stays readable.
    YAML::Node dofsNode;
    auto dof = [&](const char* name, uint8_t bit) {
        dofsNode[name] = (body.allowedDOFs & bit) != 0;
    };
    dof("translationX", Body3DAllowedDOF_TranslationX);
    dof("translationY", Body3DAllowedDOF_TranslationY);
    dof("translationZ", Body3DAllowedDOF_TranslationZ);
    dof("rotationX", Body3DAllowedDOF_RotationX);
    dof("rotationY", Body3DAllowedDOF_RotationY);
    dof("rotationZ", Body3DAllowedDOF_RotationZ);
    node["allowedDOFs"] = dofsNode;

    if (body.categoryBits != 1)
        node["categoryBits"] = body.categoryBits;
    if (body.maskBits != 0xFFFF)
        node["maskBits"] = body.maskBits;

    node["numShapes"] = static_cast<unsigned int>(body.numShapes);

    YAML::Node shapesNode;
    for (size_t i = 0; i < body.numShapes; i++) {
        YAML::Node shapeNode;
        shapeNode["type"] = shape3DTypeToString(body.shapes[i].type);
        shapeNode["position"] = encodeVector3(body.shapes[i].position);
        shapeNode["rotation"] = encodeQuaternion(body.shapes[i].rotation);
        shapeNode["width"] = body.shapes[i].width;
        shapeNode["height"] = body.shapes[i].height;
        shapeNode["depth"] = body.shapes[i].depth;
        shapeNode["radius"] = body.shapes[i].radius;
        shapeNode["halfHeight"] = body.shapes[i].halfHeight;
        shapeNode["topRadius"] = body.shapes[i].topRadius;
        shapeNode["bottomRadius"] = body.shapes[i].bottomRadius;
        shapeNode["density"] = body.shapes[i].density;

        switch (body.shapes[i].source) {
            case Shape3DSource::RAW_VERTICES: shapeNode["source"] = "raw_vertices"; break;
            case Shape3DSource::RAW_MESH: shapeNode["source"] = "raw_mesh"; break;
            case Shape3DSource::ENTITY_MESH: shapeNode["source"] = "entity_mesh"; break;
            case Shape3DSource::ENTITY_HEIGHTFIELD: shapeNode["source"] = "entity_heightfield"; break;
            default: shapeNode["source"] = "none"; break;
        }

        shapeNode["sourceEntity"] = body.shapes[i].sourceEntity;
        shapeNode["samplesSize"] = body.shapes[i].samplesSize;
        shapeNode["bitsPerSample"] = body.shapes[i].bitsPerSample;
        shapeNode["buildQuality"] = shape3DBuildQualityToString(body.shapes[i].buildQuality);

        YAML::Node verticesNode;
        for (size_t j = 0; j < body.shapes[i].numVertices; j++) {
            verticesNode.push_back(encodeVector3(body.shapes[i].vertices[j]));
        }
        shapeNode["vertices"] = verticesNode;

        YAML::Node indicesNode;
        for (size_t j = 0; j < body.shapes[i].numIndices; j++) {
            indicesNode.push_back(body.shapes[i].indices[j]);
        }
        shapeNode["indices"] = indicesNode;

        shapesNode.push_back(shapeNode);
    }
    node["shapes"] = shapesNode;

    return node;
}

Body3DComponent editor::Stream::decodeBody3DComponent(const YAML::Node& node, const Body3DComponent* oldBody, const Vector3& bodyScale) {
    Body3DComponent body;

    if (oldBody) {
        body = *oldBody;
    }

    if (node["type"]) body.type = stringToBodyType(node["type"].as<std::string>());
    if (node["motionQuality"]) body.motionQuality = stringToBody3DMotionQuality(node["motionQuality"].as<std::string>());
    if (node["sensor"]) body.sensor = node["sensor"].as<bool>();
    if (node["gravityFactor"]) body.gravityFactor = node["gravityFactor"].as<float>();
    if (node["friction"]) body.friction = node["friction"].as<float>();
    if (node["restitution"]) body.restitution = node["restitution"].as<float>();
    if (node["linearDamping"]) body.linearDamping = node["linearDamping"].as<float>();
    if (node["angularDamping"]) body.angularDamping = node["angularDamping"].as<float>();
    if (node["maxLinearVelocity"]) body.maxLinearVelocity = node["maxLinearVelocity"].as<float>();
    if (node["maxAngularVelocity"]) body.maxAngularVelocity = node["maxAngularVelocity"].as<float>();
    if (node["buoyancy"]) body.buoyancy = node["buoyancy"].as<float>();
    if (node["waterDrag"]) body.waterDrag = node["waterDrag"].as<float>();
    if (node["waterAngularDrag"]) body.waterAngularDrag = node["waterAngularDrag"].as<float>();
    // Written only while overriding
    body.overrideMassProperties = node["overrideMassProperties"] && node["overrideMassProperties"].as<bool>();
    if (node["solidBoxSize"]) body.solidBoxSize = decodeVector3(node["solidBoxSize"]);
    if (node["solidBoxDensity"]) body.solidBoxDensity = node["solidBoxDensity"].as<float>();
    body.overrideCenterOfMass = node["overrideCenterOfMass"] && node["overrideCenterOfMass"].as<bool>();
    if (node["centerOfMass"]) body.centerOfMass = decodeVector3(node["centerOfMass"]);

    if (node["allowedDOFs"]) {
        const YAML::Node& dofsNode = node["allowedDOFs"];
        uint8_t dofs = 0;
        // A present map is authoritative, so a missing key means that axis is locked.
        auto dof = [&](const char* name, uint8_t bit) {
            if (dofsNode[name] && dofsNode[name].as<bool>()) dofs |= bit;
        };
        dof("translationX", Body3DAllowedDOF_TranslationX);
        dof("translationY", Body3DAllowedDOF_TranslationY);
        dof("translationZ", Body3DAllowedDOF_TranslationZ);
        dof("rotationX", Body3DAllowedDOF_RotationX);
        dof("rotationY", Body3DAllowedDOF_RotationY);
        dof("rotationZ", Body3DAllowedDOF_RotationZ);
        // None crashes Jolt on body creation, and a static body is how you freeze
        // everything, so an all-false map falls back to All.
        body.allowedDOFs = dofs == 0 ? Body3DAllowedDOF_All : dofs;
    }

    body.categoryBits = node["categoryBits"] ? node["categoryBits"].as<uint16_t>() : 1;
    body.maskBits = node["maskBits"] ? node["maskBits"].as<uint16_t>() : 0xFFFF;

    if (node["numShapes"]) body.numShapes = node["numShapes"].as<unsigned int>();

    if (node["shapes"]) {
        size_t count = node["shapes"].size();
        for (size_t i = 0; i < count; i++) {
            if (node["shapes"][i]["type"]) {
                body.shapes[i].type = stringToShape3DType(node["shapes"][i]["type"].as<std::string>());
            }
            if (node["shapes"][i]["position"]) {
                body.shapes[i].position = decodeVector3(node["shapes"][i]["position"]);

                const float physicsOffset = (body.shapes[i].position * bodyScale).length();
                if (body.numShapes == 1 && physicsOffset > MAX_SINGLE_SHAPE_PHYSICS_OFFSET) {
                    Out::warning("Body3D shape position after transform scale is too large (%.2f). Physics may be unstable.", physicsOffset);
                }
            }
            if (node["shapes"][i]["rotation"]) {
                body.shapes[i].rotation = decodeQuaternion(node["shapes"][i]["rotation"]);
            }
            if (node["shapes"][i]["width"]) body.shapes[i].width = node["shapes"][i]["width"].as<float>();
            if (node["shapes"][i]["height"]) body.shapes[i].height = node["shapes"][i]["height"].as<float>();
            if (node["shapes"][i]["depth"]) body.shapes[i].depth = node["shapes"][i]["depth"].as<float>();
            if (node["shapes"][i]["radius"]) body.shapes[i].radius = node["shapes"][i]["radius"].as<float>();
            if (node["shapes"][i]["halfHeight"]) body.shapes[i].halfHeight = node["shapes"][i]["halfHeight"].as<float>();
            if (node["shapes"][i]["topRadius"]) body.shapes[i].topRadius = node["shapes"][i]["topRadius"].as<float>();
            if (node["shapes"][i]["bottomRadius"]) body.shapes[i].bottomRadius = node["shapes"][i]["bottomRadius"].as<float>();
            if (node["shapes"][i]["density"]) body.shapes[i].density = node["shapes"][i]["density"].as<float>();

            if (node["shapes"][i]["source"]) {
                std::string source = node["shapes"][i]["source"].as<std::string>();
                if (source == "raw_vertices") body.shapes[i].source = Shape3DSource::RAW_VERTICES;
                else if (source == "raw_mesh") body.shapes[i].source = Shape3DSource::RAW_MESH;
                else if (source == "entity_mesh") body.shapes[i].source = Shape3DSource::ENTITY_MESH;
                else if (source == "entity_heightfield") body.shapes[i].source = Shape3DSource::ENTITY_HEIGHTFIELD;
                else body.shapes[i].source = Shape3DSource::NONE;
            }

            if (body.shapes[i].source == Shape3DSource::NONE) {
                if (body.shapes[i].type == Shape3DType::CONVEX_HULL) {
                    body.shapes[i].source = Shape3DSource::ENTITY_MESH;
                } else if (body.shapes[i].type == Shape3DType::MESH) {
                    body.shapes[i].source = Shape3DSource::ENTITY_MESH;
                } else if (body.shapes[i].type == Shape3DType::HEIGHTFIELD) {
                    body.shapes[i].source = Shape3DSource::ENTITY_HEIGHTFIELD;
                }
            }

            if (node["shapes"][i]["sourceEntity"]) body.shapes[i].sourceEntity = node["shapes"][i]["sourceEntity"].as<Entity>();

            if (node["shapes"][i]["samplesSize"]) body.shapes[i].samplesSize = node["shapes"][i]["samplesSize"].as<unsigned int>();
            if (node["shapes"][i]["bitsPerSample"]) body.shapes[i].bitsPerSample = node["shapes"][i]["bitsPerSample"].as<unsigned int>();
            if (node["shapes"][i]["buildQuality"]) body.shapes[i].buildQuality = stringToShape3DBuildQuality(node["shapes"][i]["buildQuality"].as<std::string>());

            if (node["shapes"][i]["vertices"]) {
                size_t vcount = node["shapes"][i]["vertices"].size();
                body.shapes[i].numVertices = (uint16_t)vcount;
                for (size_t j = 0; j < vcount; j++) {
                    body.shapes[i].vertices[j] = decodeVector3(node["shapes"][i]["vertices"][j]);
                }
            }

            if (node["shapes"][i]["indices"]) {
                size_t icount = node["shapes"][i]["indices"].size();
                body.shapes[i].numIndices = (uint16_t)icount;
                for (size_t j = 0; j < icount; j++) {
                    body.shapes[i].indices[j] = node["shapes"][i]["indices"][j].as<uint16_t>();
                }
            }

            body.shapes[i].shape = NULL;
        }
    }

    if (oldBody && !oldBody->body.IsInvalid()) {
        body.needReloadBody = true;
        body.needUpdateShapes = true;
    }

    return body;
}

// ==============================
// Joint2DComponent encode/decode
// ==============================

YAML::Node editor::Stream::encodeJoint2DComponent(const Joint2DComponent& joint) {
    YAML::Node node;

    node["type"] = joint2DTypeToString(joint.type);
    node["bodyA"] = joint.bodyA;
    node["bodyB"] = joint.bodyB;
    node["anchorA"] = encodeVector2(joint.anchorA);
    node["anchorB"] = encodeVector2(joint.anchorB);
    node["axis"] = encodeVector2(joint.axis);
    node["target"] = encodeVector2(joint.target);
    node["autoAnchors"] = joint.autoAnchors;
    node["rope"] = joint.rope;
    node["limitsEnabled"] = joint.limitsEnabled;
    node["limitsMin"] = joint.limitsMin;
    node["limitsMax"] = joint.limitsMax;
    node["motorEnabled"] = joint.motorEnabled;
    node["motorTargetVelocity"] = joint.motorTargetVelocity;
    node["motorMaxForce"] = joint.motorMaxForce;

    return node;
}

Joint2DComponent editor::Stream::decodeJoint2DComponent(const YAML::Node& node, const Joint2DComponent* oldJoint) {
    Joint2DComponent joint;

    if (oldJoint) {
        joint = *oldJoint;
    }

    if (node["type"]) joint.type = stringToJoint2DType(node["type"].as<std::string>());
    if (node["bodyA"]) joint.bodyA = node["bodyA"].as<Entity>();
    if (node["bodyB"]) joint.bodyB = node["bodyB"].as<Entity>();
    if (node["anchorA"]) joint.anchorA = decodeVector2(node["anchorA"]);
    if (node["anchorB"]) joint.anchorB = decodeVector2(node["anchorB"]);
    if (node["axis"]) joint.axis = decodeVector2(node["axis"]);
    if (node["target"]) joint.target = decodeVector2(node["target"]);
    if (node["autoAnchors"]) joint.autoAnchors = node["autoAnchors"].as<bool>();
    if (node["rope"]) joint.rope = node["rope"].as<bool>();
    if (node["limitsEnabled"]) joint.limitsEnabled = node["limitsEnabled"].as<bool>();
    if (node["limitsMin"]) joint.limitsMin = node["limitsMin"].as<float>();
    if (node["limitsMax"]) joint.limitsMax = node["limitsMax"].as<float>();
    if (node["motorEnabled"]) joint.motorEnabled = node["motorEnabled"].as<bool>();
    if (node["motorTargetVelocity"]) joint.motorTargetVelocity = node["motorTargetVelocity"].as<float>();
    if (node["motorMaxForce"]) joint.motorMaxForce = node["motorMaxForce"].as<float>();

    if (oldJoint && b2Joint_IsValid(oldJoint->joint)) {
        joint.needUpdateJoint = true;
    }

    return joint;
}

// ==============================
// Joint3DComponent encode/decode
// ==============================

YAML::Node editor::Stream::encodeJoint3DComponent(const Joint3DComponent& joint) {
    YAML::Node node;

    node["type"] = joint3DTypeToString(joint.type);
    node["bodyA"] = joint.bodyA;
    node["bodyB"] = joint.bodyB;
    node["anchorA"] = encodeVector3(joint.anchorA);
    node["anchorB"] = encodeVector3(joint.anchorB);
    node["anchor"] = encodeVector3(joint.anchor);
    node["axis"] = encodeVector3(joint.axis);
    node["normal"] = encodeVector3(joint.normal);
    node["twistAxis"] = encodeVector3(joint.twistAxis);
    node["planeAxis"] = encodeVector3(joint.planeAxis);
    node["axisX"] = encodeVector3(joint.axisX);
    node["axisY"] = encodeVector3(joint.axisY);
    node["limitsMin"] = joint.limitsMin;
    node["limitsMax"] = joint.limitsMax;
    node["normalHalfConeAngle"] = joint.normalHalfConeAngle;
    node["planeHalfConeAngle"] = joint.planeHalfConeAngle;
    node["twistMinAngle"] = joint.twistMinAngle;
    node["twistMaxAngle"] = joint.twistMaxAngle;
    node["fixedPointA"] = encodeVector3(joint.fixedPointA);
    node["fixedPointB"] = encodeVector3(joint.fixedPointB);
    node["hingeA"] = joint.hingeA;
    node["hingeB"] = joint.hingeB;
    node["hinge"] = joint.hinge;
    node["slider"] = joint.slider;
    node["numTeethGearA"] = joint.numTeethGearA;
    node["numTeethGearB"] = joint.numTeethGearB;
    node["numTeethRack"] = joint.numTeethRack;
    node["numTeethGear"] = joint.numTeethGear;
    node["rackLength"] = joint.rackLength;
    node["motorState"] = joint3DMotorStateToString(joint.motorState);
    node["motorTargetVelocity"] = joint.motorTargetVelocity;
    node["motorTargetPosition"] = joint.motorTargetPosition;
    node["motorFrequency"] = joint.motorFrequency;
    node["motorDamping"] = joint.motorDamping;
    node["motorMaxForce"] = joint.motorMaxForce;
    YAML::Node pathPointsNode;
    for (const Vector3& point : joint.pathPoints){
        pathPointsNode.push_back(encodeVector3(point));
    }
    node["pathPoints"] = pathPointsNode;
    node["pathPosition"] = encodeVector3(joint.pathPosition);
    node["isLooping"] = joint.isLooping;
    node["autoAnchors"] = joint.autoAnchors;

    return node;
}

Joint3DComponent editor::Stream::decodeJoint3DComponent(const YAML::Node& node, const Joint3DComponent* oldJoint) {
    Joint3DComponent joint;

    if (oldJoint) {
        joint = *oldJoint;
    }

    if (node["type"]) joint.type = stringToJoint3DType(node["type"].as<std::string>());
    if (node["bodyA"]) joint.bodyA = node["bodyA"].as<Entity>();
    if (node["bodyB"]) joint.bodyB = node["bodyB"].as<Entity>();
    if (node["anchorA"]) joint.anchorA = decodeVector3(node["anchorA"]);
    if (node["anchorB"]) joint.anchorB = decodeVector3(node["anchorB"]);
    if (node["anchor"]) joint.anchor = decodeVector3(node["anchor"]);
    if (node["axis"]) joint.axis = decodeVector3(node["axis"]);
    if (node["normal"]) joint.normal = decodeVector3(node["normal"]);
    if (node["twistAxis"]) joint.twistAxis = decodeVector3(node["twistAxis"]);
    if (node["planeAxis"]) joint.planeAxis = decodeVector3(node["planeAxis"]);
    if (node["axisX"]) joint.axisX = decodeVector3(node["axisX"]);
    if (node["axisY"]) joint.axisY = decodeVector3(node["axisY"]);
    if (node["limitsMin"]) joint.limitsMin = node["limitsMin"].as<float>();
    if (node["limitsMax"]) joint.limitsMax = node["limitsMax"].as<float>();
    if (node["normalHalfConeAngle"]) joint.normalHalfConeAngle = node["normalHalfConeAngle"].as<float>();
    if (node["planeHalfConeAngle"]) joint.planeHalfConeAngle = node["planeHalfConeAngle"].as<float>();
    if (node["twistMinAngle"]) joint.twistMinAngle = node["twistMinAngle"].as<float>();
    if (node["twistMaxAngle"]) joint.twistMaxAngle = node["twistMaxAngle"].as<float>();
    if (node["fixedPointA"]) joint.fixedPointA = decodeVector3(node["fixedPointA"]);
    if (node["fixedPointB"]) joint.fixedPointB = decodeVector3(node["fixedPointB"]);
    if (node["hingeA"]) joint.hingeA = node["hingeA"].as<Entity>();
    if (node["hingeB"]) joint.hingeB = node["hingeB"].as<Entity>();
    if (node["hinge"]) joint.hinge = node["hinge"].as<Entity>();
    if (node["slider"]) joint.slider = node["slider"].as<Entity>();
    if (node["numTeethGearA"]) joint.numTeethGearA = node["numTeethGearA"].as<int>();
    if (node["numTeethGearB"]) joint.numTeethGearB = node["numTeethGearB"].as<int>();
    if (node["numTeethRack"]) joint.numTeethRack = node["numTeethRack"].as<int>();
    if (node["numTeethGear"]) joint.numTeethGear = node["numTeethGear"].as<int>();
    if (node["rackLength"]) joint.rackLength = node["rackLength"].as<int>();
    if (node["motorState"]) joint.motorState = stringToJoint3DMotorState(node["motorState"].as<std::string>());
    if (node["motorTargetVelocity"]) joint.motorTargetVelocity = node["motorTargetVelocity"].as<float>();
    if (node["motorTargetPosition"]) joint.motorTargetPosition = node["motorTargetPosition"].as<float>();
    if (node["motorFrequency"]) joint.motorFrequency = node["motorFrequency"].as<float>();
    if (node["motorDamping"]) joint.motorDamping = node["motorDamping"].as<float>();
    if (node["motorMaxForce"]) joint.motorMaxForce = node["motorMaxForce"].as<float>();
    if (node["pathPoints"]){
        joint.pathPoints.clear();
        for (const YAML::Node& pointNode : node["pathPoints"]){
            joint.pathPoints.push_back(decodeVector3(pointNode));
        }
    }
    if (node["pathPosition"]) joint.pathPosition = decodeVector3(node["pathPosition"]);
    if (node["isLooping"]) joint.isLooping = node["isLooping"].as<bool>();
    if (node["autoAnchors"]) joint.autoAnchors = node["autoAnchors"].as<bool>();

    if (oldJoint && oldJoint->joint) {
        joint.needUpdateJoint = true;
    }

    return joint;
}

// ==============================
// Character3DComponent encode/decode
// ==============================

YAML::Node editor::Stream::encodeCharacter3DComponent(const Character3DComponent& character) {
    YAML::Node node;

    node["height"] = character.height;
    node["radius"] = character.radius;
    node["maxSlopeAngle"] = character.maxSlopeAngle;
    node["supportAngle"] = character.supportAngle;
    node["stepUp"] = character.stepUp;
    node["stepDown"] = character.stepDown;
    node["mass"] = character.mass;
    node["maxStrength"] = character.maxStrength;
    node["padding"] = character.padding;
    node["gravityFactor"] = character.gravityFactor;
    node["airControl"] = character.airControl;
    node["innerBody"] = character.innerBody;
    if (character.categoryBits != 1)
        node["categoryBits"] = character.categoryBits;
    if (character.maskBits != 0xFFFF)
        node["maskBits"] = character.maskBits;

    return node;
}

Character3DComponent editor::Stream::decodeCharacter3DComponent(const YAML::Node& node, const Character3DComponent* oldCharacter) {
    Character3DComponent character;

    if (oldCharacter) {
        character = *oldCharacter;
    }

    if (node["height"]) character.height = node["height"].as<float>();
    if (node["radius"]) character.radius = node["radius"].as<float>();
    if (node["maxSlopeAngle"]) character.maxSlopeAngle = node["maxSlopeAngle"].as<float>();
    if (node["supportAngle"]) character.supportAngle = node["supportAngle"].as<float>();
    if (node["stepUp"]) character.stepUp = node["stepUp"].as<float>();
    if (node["stepDown"]) character.stepDown = node["stepDown"].as<float>();
    if (node["mass"]) character.mass = node["mass"].as<float>();
    if (node["maxStrength"]) character.maxStrength = node["maxStrength"].as<float>();
    if (node["padding"]) character.padding = node["padding"].as<float>();
    if (node["gravityFactor"]) character.gravityFactor = node["gravityFactor"].as<float>();
    if (node["airControl"]) character.airControl = node["airControl"].as<float>();
    if (node["innerBody"]) character.innerBody = node["innerBody"].as<bool>();
    character.categoryBits = node["categoryBits"] ? node["categoryBits"].as<uint16_t>() : 1;
    character.maskBits = node["maskBits"] ? node["maskBits"].as<uint16_t>() : 0xFFFF;

    // a restored scene starts it again, standing still, even one that failed to build
    if (oldCharacter) {
        character.needReloadCharacter = true;
        // set at runtime only, by a script or the network
        character.kinematic = false;
        character.moveVelocity = Vector3::ZERO;
        character.needJump = false;
    }

    return character;
}

// ==============================
// Character2DComponent encode/decode
// ==============================

YAML::Node editor::Stream::encodeCharacter2DComponent(const Character2DComponent& character) {
    YAML::Node node;

    node["height"] = character.height;
    node["radius"] = character.radius;
    node["maxSlopeAngle"] = character.maxSlopeAngle;
    node["stepDown"] = character.stepDown;
    node["gravityFactor"] = character.gravityFactor;
    node["airControl"] = character.airControl;
    if (character.categoryBits != 1)
        node["categoryBits"] = character.categoryBits;
    if (character.maskBits != 0xFFFF)
        node["maskBits"] = character.maskBits;

    return node;
}

Character2DComponent editor::Stream::decodeCharacter2DComponent(const YAML::Node& node, const Character2DComponent* oldCharacter) {
    Character2DComponent character;

    if (oldCharacter) {
        character = *oldCharacter;
    }

    if (node["height"]) character.height = node["height"].as<float>();
    if (node["radius"]) character.radius = node["radius"].as<float>();
    if (node["maxSlopeAngle"]) character.maxSlopeAngle = node["maxSlopeAngle"].as<float>();
    if (node["stepDown"]) character.stepDown = node["stepDown"].as<float>();
    if (node["gravityFactor"]) character.gravityFactor = node["gravityFactor"].as<float>();
    if (node["airControl"]) character.airControl = node["airControl"].as<float>();
    character.categoryBits = node["categoryBits"] ? node["categoryBits"].as<uint16_t>() : 1;
    character.maskBits = node["maskBits"] ? node["maskBits"].as<uint16_t>() : 0xFFFF;

    // a restored scene starts it again from its Transform, standing still
    if (oldCharacter) {
        character.loaded = false;
        // set at runtime only, by a script or the network
        character.kinematic = false;
        character.moveVelocity = Vector2::ZERO;
        character.needJump = false;
        character.loggedInvalid = false;
    }

    return character;
}

// ==============================
// SoftBody3DComponent encode/decode
// ==============================

YAML::Node editor::Stream::encodeSoftBody3DComponent(const SoftBody3DComponent& softBody) {
    YAML::Node node;

    node["mass"] = softBody.mass;
    node["stiffness"] = softBody.stiffness;
    node["bendStiffness"] = softBody.bendStiffness;
    node["pressure"] = softBody.pressure;
    node["damping"] = softBody.damping;
    node["friction"] = softBody.friction;
    node["restitution"] = softBody.restitution;
    node["gravityFactor"] = softBody.gravityFactor;
    node["windFactor"] = softBody.windFactor;
    node["windVelocity"] = encodeVector3(softBody.windVelocity);
    node["windTurbulence"] = softBody.windTurbulence;
    node["categoryBits"] = softBody.categoryBits;
    node["maskBits"] = softBody.maskBits;
    node["vertexRadius"] = softBody.vertexRadius;
    node["iterations"] = softBody.iterations;
    node["tethers"] = softBody.tethers;
    node["maxDistance"] = softBody.maxDistance;
    node["backstopDistance"] = softBody.backstopDistance;

    YAML::Node pinnedNode = YAML::Node(YAML::NodeType::Sequence);
    pinnedNode.SetStyle(YAML::EmitterStyle::Flow);
    for (uint32_t vertex : softBody.pinnedVertices) {
        pinnedNode.push_back(vertex);
    }
    node["pinnedVertices"] = pinnedNode;

    return node;
}

SoftBody3DComponent editor::Stream::decodeSoftBody3DComponent(const YAML::Node& node, const SoftBody3DComponent* oldSoftBody) {
    SoftBody3DComponent softBody;

    if (oldSoftBody) {
        softBody = *oldSoftBody;
    }

    if (node["mass"]) softBody.mass = node["mass"].as<float>();
    if (node["stiffness"]) softBody.stiffness = node["stiffness"].as<float>();
    if (node["bendStiffness"]) softBody.bendStiffness = node["bendStiffness"].as<float>();
    if (node["pressure"]) softBody.pressure = node["pressure"].as<float>();
    if (node["damping"]) softBody.damping = node["damping"].as<float>();
    if (node["friction"]) softBody.friction = node["friction"].as<float>();
    if (node["restitution"]) softBody.restitution = node["restitution"].as<float>();
    if (node["gravityFactor"]) softBody.gravityFactor = node["gravityFactor"].as<float>();
    if (node["windFactor"]) softBody.windFactor = node["windFactor"].as<float>();
    if (node["windVelocity"]) softBody.windVelocity = decodeVector3(node["windVelocity"]);
    if (node["windTurbulence"]) softBody.windTurbulence = node["windTurbulence"].as<float>();
    if (node["categoryBits"]) softBody.categoryBits = node["categoryBits"].as<uint16_t>();
    if (node["maskBits"]) softBody.maskBits = node["maskBits"].as<uint16_t>();
    if (node["vertexRadius"]) softBody.vertexRadius = node["vertexRadius"].as<float>();
    if (node["iterations"]) softBody.iterations = node["iterations"].as<unsigned int>();
    if (node["tethers"]) softBody.tethers = node["tethers"].as<bool>();
    if (node["maxDistance"]) softBody.maxDistance = node["maxDistance"].as<float>();
    if (node["backstopDistance"]) softBody.backstopDistance = node["backstopDistance"].as<float>();
    if (node["pinnedVertices"]) {
        softBody.pinnedVertices.clear();
        for (const auto& vertex : node["pinnedVertices"]) {
            softBody.pinnedVertices.push_back(vertex.as<uint32_t>());
        }
    }

    // a restored scene starts it again from the rest shape
    if (oldSoftBody) {
        softBody.needReloadSoftBody = true;
        softBody.loggedLoose = false;
    }

    return softBody;
}

// ==============================
// Ragdoll3DComponent encode/decode
// ==============================

std::string editor::Stream::ragdoll3DModeToString(Ragdoll3DMode mode) {
    switch (mode) {
        case Ragdoll3DMode::KINEMATIC: return "kinematic";
        case Ragdoll3DMode::POWERED: return "powered";
        case Ragdoll3DMode::DYNAMIC:
        default: return "dynamic";
    }
}

Ragdoll3DMode editor::Stream::stringToRagdoll3DMode(const std::string& str) {
    if (str == "kinematic") return Ragdoll3DMode::KINEMATIC;
    if (str == "powered") return Ragdoll3DMode::POWERED;
    return Ragdoll3DMode::DYNAMIC;
}

std::string editor::Stream::ragdoll3DShapeToString(Ragdoll3DShape shape) {
    switch (shape) {
        case Ragdoll3DShape::BOX: return "box";
        case Ragdoll3DShape::SPHERE: return "sphere";
        case Ragdoll3DShape::CAPSULE:
        default: return "capsule";
    }
}

Ragdoll3DShape editor::Stream::stringToRagdoll3DShape(const std::string& str) {
    if (str == "box") return Ragdoll3DShape::BOX;
    if (str == "sphere") return Ragdoll3DShape::SPHERE;
    return Ragdoll3DShape::CAPSULE;
}

YAML::Node editor::Stream::encodeRagdoll3DComponent(const Ragdoll3DComponent& ragdoll) {
    YAML::Node node;

    node["mode"] = ragdoll3DModeToString(ragdoll.mode);
    node["mass"] = ragdoll.mass;
    node["friction"] = ragdoll.friction;
    node["restitution"] = ragdoll.restitution;
    node["linearDamping"] = ragdoll.linearDamping;
    node["angularDamping"] = ragdoll.angularDamping;
    node["gravityFactor"] = ragdoll.gravityFactor;
    node["categoryBits"] = ragdoll.categoryBits;
    node["maskBits"] = ragdoll.maskBits;
    node["motorFrequency"] = ragdoll.motorFrequency;
    node["motorDamping"] = ragdoll.motorDamping;
    node["motorMaxTorque"] = ragdoll.motorMaxTorque;
    node["influence"] = ragdoll.influence;

    YAML::Node partsNode = YAML::Node(YAML::NodeType::Sequence);
    for (const Ragdoll3DPart& part : ragdoll.parts) {
        YAML::Node partNode;
        partNode["bone"] = part.bone;
        partNode["shape"] = ragdoll3DShapeToString(part.shape);
        partNode["position"] = encodeVector3(part.position);
        partNode["rotation"] = encodeQuaternion(part.rotation);
        partNode["radius"] = part.radius;
        partNode["halfHeight"] = part.halfHeight;
        partNode["size"] = encodeVector3(part.size);
        partNode["twistAxis"] = encodeVector3(part.twistAxis);
        partNode["planeAxis"] = encodeVector3(part.planeAxis);
        partNode["normalHalfConeAngle"] = part.normalHalfConeAngle;
        partNode["planeHalfConeAngle"] = part.planeHalfConeAngle;
        partNode["twistMinAngle"] = part.twistMinAngle;
        partNode["twistMaxAngle"] = part.twistMaxAngle;
        partNode["kinematic"] = part.kinematic;
        partsNode.push_back(partNode);
    }
    node["parts"] = partsNode;

    return node;
}

Ragdoll3DComponent editor::Stream::decodeRagdoll3DComponent(const YAML::Node& node, const Ragdoll3DComponent* oldRagdoll) {
    Ragdoll3DComponent ragdoll;

    if (oldRagdoll) {
        ragdoll = *oldRagdoll;
    }

    if (node["mode"]) ragdoll.mode = stringToRagdoll3DMode(node["mode"].as<std::string>());
    if (node["mass"]) ragdoll.mass = node["mass"].as<float>();
    if (node["friction"]) ragdoll.friction = node["friction"].as<float>();
    if (node["restitution"]) ragdoll.restitution = node["restitution"].as<float>();
    if (node["linearDamping"]) ragdoll.linearDamping = node["linearDamping"].as<float>();
    if (node["angularDamping"]) ragdoll.angularDamping = node["angularDamping"].as<float>();
    if (node["gravityFactor"]) ragdoll.gravityFactor = node["gravityFactor"].as<float>();
    if (node["categoryBits"]) ragdoll.categoryBits = node["categoryBits"].as<uint16_t>();
    if (node["maskBits"]) ragdoll.maskBits = node["maskBits"].as<uint16_t>();
    if (node["motorFrequency"]) ragdoll.motorFrequency = node["motorFrequency"].as<float>();
    if (node["motorDamping"]) ragdoll.motorDamping = node["motorDamping"].as<float>();
    if (node["motorMaxTorque"]) ragdoll.motorMaxTorque = node["motorMaxTorque"].as<float>();
    if (node["influence"]) ragdoll.influence = node["influence"].as<float>();
    if (node["parts"]) {
        std::vector<Ragdoll3DPart> parts;
        for (const auto& partNode : node["parts"]) {
            // a live ragdoll keeps the runtime state of its parts
            Ragdoll3DPart part = parts.size() < ragdoll.parts.size() ? ragdoll.parts[parts.size()] : Ragdoll3DPart();
            if (partNode["bone"]) part.bone = partNode["bone"].as<std::string>();
            if (partNode["shape"]) part.shape = stringToRagdoll3DShape(partNode["shape"].as<std::string>());
            if (partNode["position"]) part.position = decodeVector3(partNode["position"]);
            if (partNode["rotation"]) part.rotation = decodeQuaternion(partNode["rotation"]);
            if (partNode["radius"]) part.radius = partNode["radius"].as<float>();
            if (partNode["halfHeight"]) part.halfHeight = partNode["halfHeight"].as<float>();
            if (partNode["size"]) part.size = decodeVector3(partNode["size"]);
            if (partNode["twistAxis"]) part.twistAxis = decodeVector3(partNode["twistAxis"]);
            if (partNode["planeAxis"]) part.planeAxis = decodeVector3(partNode["planeAxis"]);
            if (partNode["normalHalfConeAngle"]) part.normalHalfConeAngle = partNode["normalHalfConeAngle"].as<float>();
            if (partNode["planeHalfConeAngle"]) part.planeHalfConeAngle = partNode["planeHalfConeAngle"].as<float>();
            if (partNode["twistMinAngle"]) part.twistMinAngle = partNode["twistMinAngle"].as<float>();
            if (partNode["twistMaxAngle"]) part.twistMaxAngle = partNode["twistMaxAngle"].as<float>();
            if (partNode["kinematic"]) part.kinematic = partNode["kinematic"].as<bool>();
            parts.push_back(part);
        }
        ragdoll.parts = parts;
    }

    // a restored scene starts it again on its bones
    if (oldRagdoll) {
        ragdoll.needReloadRagdoll = true;
    }

    return ragdoll;
}

// ==============================
// Vehicle3DComponent encode/decode
// ==============================

YAML::Node editor::Stream::encodeVehicle3DComponent(const Vehicle3DComponent& vehicle) {
    YAML::Node node;

    node["topSpeed"] = vehicle.topSpeed;
    node["acceleration"] = vehicle.acceleration;
    node["braking"] = vehicle.braking;
    node["gears"] = vehicle.gears;
    node["grip"] = vehicle.grip;
    node["steerTime"] = vehicle.steerTime;
    node["bodyRoll"] = vehicle.bodyRoll;
    node["assist"] = vehicle.assist;

    YAML::Node axlesNode = YAML::Node(YAML::NodeType::Sequence);
    for (const Vehicle3DAxle& axle : vehicle.axles) {
        YAML::Node axleNode;
        axleNode["leftWheel"] = axle.leftWheel;
        axleNode["rightWheel"] = axle.rightWheel;
        axleNode["wheelRadius"] = axle.wheelRadius;
        axleNode["wheelWidth"] = axle.wheelWidth;
        axleNode["steerAngle"] = axle.steerAngle;
        axleNode["driven"] = axle.driven;
        axleNode["handbrake"] = axle.handbrake;
        axleNode["grip"] = axle.grip;
        axleNode["suspensionTravel"] = axle.suspensionTravel;
        axleNode["suspensionFrequency"] = axle.suspensionFrequency;
        axleNode["suspensionDamping"] = axle.suspensionDamping;
        axlesNode.push_back(axleNode);
    }
    node["axles"] = axlesNode;

    return node;
}

Vehicle3DComponent editor::Stream::decodeVehicle3DComponent(const YAML::Node& node, const Vehicle3DComponent* oldVehicle) {
    Vehicle3DComponent vehicle;

    if (oldVehicle) {
        vehicle = *oldVehicle;
        // a restored scene has its wheels back at their rest, and nobody driving
        vehicle.wheels.clear();
        vehicle.throttle = vehicle.steering = vehicle.brake = vehicle.handbrake = 0.0f;
        vehicle.speed = vehicle.steer = vehicle.rpm = vehicle.shiftTime = 0.0f;
        vehicle.gear = 0;
    }

    if (node["topSpeed"]) vehicle.topSpeed = node["topSpeed"].as<float>();
    if (node["acceleration"]) vehicle.acceleration = node["acceleration"].as<float>();
    if (node["braking"]) vehicle.braking = node["braking"].as<float>();
    if (node["gears"]) vehicle.gears = node["gears"].as<int>();
    if (node["grip"]) vehicle.grip = node["grip"].as<float>();
    if (node["steerTime"]) vehicle.steerTime = node["steerTime"].as<float>();
    if (node["bodyRoll"]) vehicle.bodyRoll = node["bodyRoll"].as<float>();
    if (node["assist"]) vehicle.assist = node["assist"].as<float>();
    if (node["axles"]) {
        vehicle.axles.clear();
        for (const auto& axleNode : node["axles"]) {
            Vehicle3DAxle axle;
            if (axleNode["leftWheel"]) axle.leftWheel = axleNode["leftWheel"].as<Entity>();
            if (axleNode["rightWheel"]) axle.rightWheel = axleNode["rightWheel"].as<Entity>();
            if (axleNode["wheelRadius"]) axle.wheelRadius = axleNode["wheelRadius"].as<float>();
            if (axleNode["wheelWidth"]) axle.wheelWidth = axleNode["wheelWidth"].as<float>();
            if (axleNode["steerAngle"]) axle.steerAngle = axleNode["steerAngle"].as<float>();
            if (axleNode["driven"]) axle.driven = axleNode["driven"].as<bool>();
            if (axleNode["handbrake"]) axle.handbrake = axleNode["handbrake"].as<bool>();
            if (axleNode["grip"]) axle.grip = axleNode["grip"].as<float>();
            if (axleNode["suspensionTravel"]) axle.suspensionTravel = axleNode["suspensionTravel"].as<float>();
            if (axleNode["suspensionFrequency"]) axle.suspensionFrequency = axleNode["suspensionFrequency"].as<float>();
            if (axleNode["suspensionDamping"]) axle.suspensionDamping = axleNode["suspensionDamping"].as<float>();
            vehicle.axles.push_back(axle);
        }
    }

    return vehicle;
}

// ==============================
// 2D skeleton components encode/decode
// ==============================

YAML::Node editor::Stream::encodeBone2DComponent(const Bone2DComponent& bone) {
    YAML::Node node;

    node["length"] = bone.length;
    node["hasRest"] = bone.hasRest;
    if (bone.hasRest) {
        node["restPosition"] = encodeVector3(bone.restPosition);
        node["restRotation"] = encodeQuaternion(bone.restRotation);
        node["restScale"] = encodeVector3(bone.restScale);
    }

    return node;
}

Bone2DComponent editor::Stream::decodeBone2DComponent(const YAML::Node& node, const Bone2DComponent* oldBone) {
    Bone2DComponent bone;

    if (oldBone) {
        bone = *oldBone;
    }

    if (node["length"]) bone.length = node["length"].as<float>();
    if (node["hasRest"]) bone.hasRest = node["hasRest"].as<bool>();
    if (node["restPosition"]) bone.restPosition = decodeVector3(node["restPosition"]);
    if (node["restRotation"]) bone.restRotation = decodeQuaternion(node["restRotation"]);
    if (node["restScale"]) bone.restScale = decodeVector3(node["restScale"]);

    return bone;
}

YAML::Node editor::Stream::encodeIK2DComponent(const IK2DComponent& ik) {
    YAML::Node node;

    node["target"] = ik.target;
    node["chainLength"] = ik.chainLength;
    node["flip"] = ik.flip;
    node["weight"] = ik.weight;
    node["iterations"] = ik.iterations;

    return node;
}

IK2DComponent editor::Stream::decodeIK2DComponent(const YAML::Node& node, const IK2DComponent* oldIK) {
    IK2DComponent ik;

    if (oldIK) {
        ik = *oldIK;
    }

    if (node["target"]) ik.target = node["target"].as<Entity>();
    if (node["chainLength"]) ik.chainLength = node["chainLength"].as<unsigned int>();
    if (node["flip"]) ik.flip = node["flip"].as<bool>();
    if (node["weight"]) ik.weight = node["weight"].as<float>();
    if (node["iterations"]) ik.iterations = node["iterations"].as<unsigned int>();

    return ik;
}

std::string editor::Stream::ragdoll2DModeToString(Ragdoll2DMode mode) {
    switch (mode) {
        case Ragdoll2DMode::KINEMATIC: return "kinematic";
        case Ragdoll2DMode::POWERED: return "powered";
        case Ragdoll2DMode::DYNAMIC:
        default: return "dynamic";
    }
}

Ragdoll2DMode editor::Stream::stringToRagdoll2DMode(const std::string& str) {
    if (str == "kinematic") return Ragdoll2DMode::KINEMATIC;
    if (str == "powered") return Ragdoll2DMode::POWERED;
    return Ragdoll2DMode::DYNAMIC;
}

std::string editor::Stream::ragdoll2DShapeToString(Ragdoll2DShape shape) {
    switch (shape) {
        case Ragdoll2DShape::BOX: return "box";
        case Ragdoll2DShape::CIRCLE: return "circle";
        case Ragdoll2DShape::CAPSULE:
        default: return "capsule";
    }
}

Ragdoll2DShape editor::Stream::stringToRagdoll2DShape(const std::string& str) {
    if (str == "box") return Ragdoll2DShape::BOX;
    if (str == "circle") return Ragdoll2DShape::CIRCLE;
    return Ragdoll2DShape::CAPSULE;
}

YAML::Node editor::Stream::encodeRagdoll2DComponent(const Ragdoll2DComponent& ragdoll) {
    YAML::Node node;

    node["mode"] = ragdoll2DModeToString(ragdoll.mode);
    node["mass"] = ragdoll.mass;
    node["friction"] = ragdoll.friction;
    node["restitution"] = ragdoll.restitution;
    node["linearDamping"] = ragdoll.linearDamping;
    node["angularDamping"] = ragdoll.angularDamping;
    node["gravityScale"] = ragdoll.gravityScale;
    node["categoryBits"] = ragdoll.categoryBits;
    node["maskBits"] = ragdoll.maskBits;
    node["motorFrequency"] = ragdoll.motorFrequency;
    node["motorDamping"] = ragdoll.motorDamping;
    node["jointFriction"] = ragdoll.jointFriction;

    YAML::Node partsNode = YAML::Node(YAML::NodeType::Sequence);
    for (const Ragdoll2DPart& part : ragdoll.parts) {
        YAML::Node partNode;
        partNode["bone"] = part.bone;
        partNode["shape"] = ragdoll2DShapeToString(part.shape);
        partNode["position"] = encodeVector2(part.position);
        partNode["rotation"] = part.rotation;
        partNode["radius"] = part.radius;
        partNode["halfLength"] = part.halfLength;
        partNode["size"] = encodeVector2(part.size);
        partNode["lowerAngle"] = part.lowerAngle;
        partNode["upperAngle"] = part.upperAngle;
        partNode["kinematic"] = part.kinematic;
        partsNode.push_back(partNode);
    }
    node["parts"] = partsNode;

    return node;
}

Ragdoll2DComponent editor::Stream::decodeRagdoll2DComponent(const YAML::Node& node, const Ragdoll2DComponent* oldRagdoll) {
    Ragdoll2DComponent ragdoll;

    if (oldRagdoll) {
        ragdoll = *oldRagdoll;
    }

    if (node["mode"]) ragdoll.mode = stringToRagdoll2DMode(node["mode"].as<std::string>());
    if (node["mass"]) ragdoll.mass = node["mass"].as<float>();
    if (node["friction"]) ragdoll.friction = node["friction"].as<float>();
    if (node["restitution"]) ragdoll.restitution = node["restitution"].as<float>();
    if (node["linearDamping"]) ragdoll.linearDamping = node["linearDamping"].as<float>();
    if (node["angularDamping"]) ragdoll.angularDamping = node["angularDamping"].as<float>();
    if (node["gravityScale"]) ragdoll.gravityScale = node["gravityScale"].as<float>();
    if (node["categoryBits"]) ragdoll.categoryBits = node["categoryBits"].as<uint16_t>();
    if (node["maskBits"]) ragdoll.maskBits = node["maskBits"].as<uint16_t>();
    if (node["motorFrequency"]) ragdoll.motorFrequency = node["motorFrequency"].as<float>();
    if (node["motorDamping"]) ragdoll.motorDamping = node["motorDamping"].as<float>();
    if (node["jointFriction"]) ragdoll.jointFriction = node["jointFriction"].as<float>();
    if (node["parts"]) {
        std::vector<Ragdoll2DPart> parts;
        for (const auto& partNode : node["parts"]) {
            // a partial part only changes the fields it names
            Ragdoll2DPart part = parts.size() < ragdoll.parts.size() ? ragdoll.parts[parts.size()] : Ragdoll2DPart();
            if (partNode["bone"]) part.bone = partNode["bone"].as<std::string>();
            if (partNode["shape"]) part.shape = stringToRagdoll2DShape(partNode["shape"].as<std::string>());
            if (partNode["position"]) part.position = decodeVector2(partNode["position"]);
            if (partNode["rotation"]) part.rotation = partNode["rotation"].as<float>();
            if (partNode["radius"]) part.radius = partNode["radius"].as<float>();
            if (partNode["halfLength"]) part.halfLength = partNode["halfLength"].as<float>();
            if (partNode["size"]) part.size = decodeVector2(partNode["size"]);
            if (partNode["lowerAngle"]) part.lowerAngle = partNode["lowerAngle"].as<float>();
            if (partNode["upperAngle"]) part.upperAngle = partNode["upperAngle"].as<float>();
            if (partNode["kinematic"]) part.kinematic = partNode["kinematic"].as<bool>();
            parts.push_back(part);
        }
        ragdoll.parts = parts;
    }

    // a restored scene starts it again on its bones
    if (oldRagdoll) {
        ragdoll.needReloadRagdoll = true;
    }

    return ragdoll;
}

YAML::Node editor::Stream::encodeSkin2DComponent(const Skin2DComponent& skin) {
    YAML::Node node;

    node["skeleton"] = skin.skeleton;

    YAML::Node bonesNode = YAML::Node(YAML::NodeType::Sequence);
    for (const Skin2DBone& bone : skin.bones) {
        YAML::Node boneNode;
        boneNode["bone"] = bone.bone;
        YAML::Node weightsNode = YAML::Node(YAML::NodeType::Sequence);
        weightsNode.SetStyle(YAML::EmitterStyle::Flow);
        for (float weight : bone.weights) {
            weightsNode.push_back(weight);
        }
        boneNode["weights"] = weightsNode;
        bonesNode.push_back(boneNode);
    }
    node["bones"] = bonesNode;

    return node;
}

Skin2DComponent editor::Stream::decodeSkin2DComponent(const YAML::Node& node, const Skin2DComponent* oldSkin) {
    Skin2DComponent skin;

    if (oldSkin) {
        skin = *oldSkin;
    }

    if (node["skeleton"]) skin.skeleton = node["skeleton"].as<Entity>();
    if (node["bones"]) {
        skin.bones.clear();
        for (const auto& boneNode : node["bones"]) {
            Skin2DBone bone;
            if (boneNode["bone"]) bone.bone = boneNode["bone"].as<std::string>();
            if (boneNode["weights"]) {
                for (const auto& weightNode : boneNode["weights"]) {
                    bone.weights.push_back(weightNode.as<float>());
                }
            }
            skin.bones.push_back(bone);
        }
    }
    skin.needUpdateSkin = true;

    return skin;
}

std::string editor::Stream::ik3DTypeToString(IK3DType type) {
    switch (type) {
        case IK3DType::LOOK_AT: return "look_at";
        case IK3DType::REACH:
        default: return "reach";
    }
}

IK3DType editor::Stream::stringToIK3DType(const std::string& str) {
    if (str == "look_at") return IK3DType::LOOK_AT;
    return IK3DType::REACH;
}

YAML::Node editor::Stream::encodeIK3DComponent(const IK3DComponent& ik) {
    YAML::Node node;

    YAML::Node chainsNode = YAML::Node(YAML::NodeType::Sequence);
    for (const IK3DChain& chain : ik.chains) {
        YAML::Node chainNode;
        chainNode["bone"] = chain.bone;
        chainNode["type"] = ik3DTypeToString(chain.type);
        chainNode["target"] = chain.target;
        chainNode["pole"] = chain.pole;
        chainNode["chainLength"] = chain.chainLength;
        chainNode["weight"] = chain.weight;
        chainNode["matchRotation"] = chain.matchRotation;
        chainNode["axis"] = encodeVector3(chain.axis);
        chainNode["iterations"] = chain.iterations;
        chainsNode.push_back(chainNode);
    }
    node["chains"] = chainsNode;

    return node;
}

IK3DComponent editor::Stream::decodeIK3DComponent(const YAML::Node& node, const IK3DComponent* oldIK) {
    IK3DComponent ik;

    if (oldIK) {
        ik = *oldIK;
    }

    if (node["chains"]) {
        ik.chains.clear();
        for (const auto& chainNode : node["chains"]) {
            IK3DChain chain;
            if (chainNode["bone"]) chain.bone = chainNode["bone"].as<std::string>();
            if (chainNode["type"]) chain.type = stringToIK3DType(chainNode["type"].as<std::string>());
            if (chainNode["target"]) chain.target = chainNode["target"].as<Entity>();
            if (chainNode["pole"]) chain.pole = chainNode["pole"].as<Entity>();
            if (chainNode["chainLength"]) chain.chainLength = chainNode["chainLength"].as<unsigned int>();
            if (chainNode["weight"]) chain.weight = chainNode["weight"].as<float>();
            if (chainNode["matchRotation"]) chain.matchRotation = chainNode["matchRotation"].as<bool>();
            if (chainNode["axis"]) chain.axis = decodeVector3(chainNode["axis"]);
            if (chainNode["iterations"]) chain.iterations = chainNode["iterations"].as<unsigned int>();
            ik.chains.push_back(chain);
        }
    }

    return ik;
}

// ── ActionComponent ──

std::string editor::Stream::actionStateToString(ActionState state) {
    switch (state) {
        case ActionState::Running: return "Running";
        case ActionState::Paused: return "Paused";
        case ActionState::Stopped: return "Stopped";
        default: return "Stopped";
    }
}

ActionState editor::Stream::stringToActionState(const std::string& str) {
    if (str == "Running") return ActionState::Running;
    if (str == "Paused") return ActionState::Paused;
    return ActionState::Stopped;
}

YAML::Node editor::Stream::encodeActionComponent(const ActionComponent& action) {
    YAML::Node node;

    node["state"] = actionStateToString(action.state);
    node["speed"] = action.speed;
    node["startOffset"] = action.startOffset;
    node["randomStart"] = action.randomStart;
    node["target"] = action.target;
    node["ownedTarget"] = action.ownedTarget;

    return node;
}

ActionComponent editor::Stream::decodeActionComponent(const YAML::Node& node, const ActionComponent* oldAction) {
    ActionComponent action;

    if (oldAction) {
        action = *oldAction;
    }

    action.timecount = 0;
    action.startTrigger = false;
    action.stopTrigger = false;
    action.pauseTrigger = false;

    if (node["state"]) action.state = stringToActionState(node["state"].as<std::string>());
    if (node["speed"]) action.speed = node["speed"].as<float>();
    if (node["startOffset"]) action.startOffset = node["startOffset"].as<float>();
    if (node["randomStart"]) action.randomStart = node["randomStart"].as<bool>();
    if (node["target"]) action.target = node["target"].as<Entity>();
    if (node["ownedTarget"]) action.ownedTarget = node["ownedTarget"].as<bool>();

    return action;
}

// ── TimedActionComponent ──

YAML::Node editor::Stream::encodeTimedActionComponent(const TimedActionComponent& timed) {
    YAML::Node node;

    node["duration"] = timed.duration;
    node["loop"] = timed.loop;
    node["pingPong"] = timed.pingPong;
    node["function"] = encodeEase(timed.function);

    return node;
}

TimedActionComponent editor::Stream::decodeTimedActionComponent(const YAML::Node& node, const TimedActionComponent* oldTimed) {
    TimedActionComponent timed;

    if (oldTimed) {
        timed = *oldTimed;
    }

    timed.time = 0;
    timed.value = 0;

    if (node["duration"]) timed.duration = node["duration"].as<float>();
    if (node["loop"]) timed.loop = node["loop"].as<bool>();
    if (node["pingPong"]) timed.pingPong = node["pingPong"].as<bool>();
    if (node["function"]) timed.function = decodeEase(node["function"], oldTimed ? &oldTimed->function : nullptr);

    return timed;
}

// ── PositionActionComponent ──

YAML::Node editor::Stream::encodePositionActionComponent(const PositionActionComponent& posAction) {
    YAML::Node node;

    node["endPosition"] = encodeVector3(posAction.endPosition);
    node["startPosition"] = encodeVector3(posAction.startPosition);

    return node;
}

PositionActionComponent editor::Stream::decodePositionActionComponent(const YAML::Node& node, const PositionActionComponent* oldPosAction) {
    PositionActionComponent posAction;

    if (oldPosAction) {
        posAction = *oldPosAction;
    }

    if (node["endPosition"]) posAction.endPosition = decodeVector3(node["endPosition"]);
    if (node["startPosition"]) posAction.startPosition = decodeVector3(node["startPosition"]);

    return posAction;
}

// ── RotationActionComponent ──

YAML::Node editor::Stream::encodeRotationActionComponent(const RotationActionComponent& rotAction) {
    YAML::Node node;

    node["endRotation"] = encodeQuaternion(rotAction.endRotation);
    node["startRotation"] = encodeQuaternion(rotAction.startRotation);
    node["shortestPath"] = rotAction.shortestPath;
    node["spin"] = rotAction.spin;
    node["axis"] = encodeVector3(rotAction.axis);
    node["angle"] = rotAction.angle;

    return node;
}

RotationActionComponent editor::Stream::decodeRotationActionComponent(const YAML::Node& node, const RotationActionComponent* oldRotAction) {
    RotationActionComponent rotAction;

    if (oldRotAction) {
        rotAction = *oldRotAction;
    }

    if (node["endRotation"]) rotAction.endRotation = decodeQuaternion(node["endRotation"]);
    if (node["startRotation"]) rotAction.startRotation = decodeQuaternion(node["startRotation"]);
    if (node["shortestPath"]) rotAction.shortestPath = node["shortestPath"].as<bool>();
    if (node["spin"]) rotAction.spin = node["spin"].as<bool>();
    if (node["axis"]) rotAction.axis = decodeVector3(node["axis"]);
    if (node["angle"]) rotAction.angle = node["angle"].as<float>();

    return rotAction;
}

// ── ScaleActionComponent ──

YAML::Node editor::Stream::encodeScaleActionComponent(const ScaleActionComponent& scaleAction) {
    YAML::Node node;

    node["endScale"] = encodeVector3(scaleAction.endScale);
    node["startScale"] = encodeVector3(scaleAction.startScale);

    return node;
}

ScaleActionComponent editor::Stream::decodeScaleActionComponent(const YAML::Node& node, const ScaleActionComponent* oldScaleAction) {
    ScaleActionComponent scaleAction;

    if (oldScaleAction) {
        scaleAction = *oldScaleAction;
    }

    if (node["endScale"]) scaleAction.endScale = decodeVector3(node["endScale"]);
    if (node["startScale"]) scaleAction.startScale = decodeVector3(node["startScale"]);

    return scaleAction;
}

// ── ColorActionComponent ──

YAML::Node editor::Stream::encodeColorActionComponent(const ColorActionComponent& colorAction) {
    YAML::Node node;

    node["endColor"] = encodeVector3(colorAction.endColor);
    node["startColor"] = encodeVector3(colorAction.startColor);
    node["useSRGB"] = colorAction.useSRGB;

    return node;
}

ColorActionComponent editor::Stream::decodeColorActionComponent(const YAML::Node& node, const ColorActionComponent* oldColorAction) {
    ColorActionComponent colorAction;

    if (oldColorAction) {
        colorAction = *oldColorAction;
    }

    if (node["endColor"]) colorAction.endColor = decodeVector3(node["endColor"]);
    if (node["startColor"]) colorAction.startColor = decodeVector3(node["startColor"]);
    if (node["useSRGB"]) colorAction.useSRGB = node["useSRGB"].as<bool>();

    return colorAction;
}

// ── AlphaActionComponent ──

YAML::Node editor::Stream::encodeAlphaActionComponent(const AlphaActionComponent& alphaAction) {
    YAML::Node node;

    node["endAlpha"] = alphaAction.endAlpha;
    node["startAlpha"] = alphaAction.startAlpha;

    return node;
}

AlphaActionComponent editor::Stream::decodeAlphaActionComponent(const YAML::Node& node, const AlphaActionComponent* oldAlphaAction) {
    AlphaActionComponent alphaAction;

    if (oldAlphaAction) {
        alphaAction = *oldAlphaAction;
    }

    if (node["endAlpha"]) alphaAction.endAlpha = node["endAlpha"].as<float>();
    if (node["startAlpha"]) alphaAction.startAlpha = node["startAlpha"].as<float>();

    return alphaAction;
}

// ── SpriteAnimationComponent ──

YAML::Node editor::Stream::encodeSpriteAnimationComponent(const SpriteAnimationComponent& spriteanim) {
    YAML::Node node;

    node["loop"] = spriteanim.loop;

    YAML::Node framesNode;
    for (unsigned int i = 0; i < spriteanim.framesSize; i++) {
        framesNode.push_back(spriteanim.frames[i]);
    }
    node["frames"] = framesNode;

    YAML::Node framesTimeNode;
    for (unsigned int i = 0; i < spriteanim.framesTimeSize; i++) {
        framesTimeNode.push_back(spriteanim.framesTime[i]);
    }
    node["framesTime"] = framesTimeNode;

    return node;
}

SpriteAnimationComponent editor::Stream::decodeSpriteAnimationComponent(const YAML::Node& node, const SpriteAnimationComponent* oldSpriteanim) {
    SpriteAnimationComponent spriteanim;

    if (oldSpriteanim) {
        spriteanim = *oldSpriteanim;
    }

    spriteanim.frameIndex = 0;
    spriteanim.frameTimeIndex = 0;
    spriteanim.spriteFrameCount = 0;

    if (node["loop"]) spriteanim.loop = node["loop"].as<bool>();

    if (node["frames"]) {
        spriteanim.framesSize = 0;
        for (const YAML::Node& frameNode : node["frames"]) {
            if (!spriteanim.frames.validIndex(spriteanim.framesSize)) break;
            spriteanim.frames[spriteanim.framesSize] = frameNode.as<int>();
            spriteanim.framesSize++;
        }
    }

    if (node["framesTime"]) {
        spriteanim.framesTimeSize = 0;
        for (const YAML::Node& timeNode : node["framesTime"]) {
            if (!spriteanim.framesTime.validIndex(spriteanim.framesTimeSize)) break;
            spriteanim.framesTime[spriteanim.framesTimeSize] = timeNode.as<int>();
            spriteanim.framesTimeSize++;
        }
    }

    return spriteanim;
}

// ── AnimationComponent ──

YAML::Node editor::Stream::encodeAnimationComponent(const AnimationComponent& animation) {
    YAML::Node node;

    node["loop"] = animation.loop;
    node["duration"] = animation.duration;
    node["ownedActions"] = animation.ownedActions;
    node["defaultFadeTime"] = animation.defaultFadeTime;

    YAML::Node actionsNode;
    for (const auto& frame : animation.actions) {
        YAML::Node frameNode;
        frameNode["track"] = frame.track;
        frameNode["startTime"] = frame.startTime;
        frameNode["duration"] = frame.duration;
        frameNode["action"] = frame.action;
        actionsNode.push_back(frameNode);
    }
    node["actions"] = actionsNode;

    return node;
}

AnimationComponent editor::Stream::decodeAnimationComponent(const YAML::Node& node, const AnimationComponent* oldAnimation) {
    AnimationComponent animation;

    if (oldAnimation) {
        animation = *oldAnimation;
        // the runtime blend state starts over
        animation.weight = 1.0f;
        animation.fadeTarget = 1.0f;
        animation.fadeSpeed = 0.0f;
        animation.stopOnFadeOut = false;
        animation.keepWeight = false;
    }

    if (node["loop"]) animation.loop = node["loop"].as<bool>();
    if (node["duration"]) animation.duration = node["duration"].as<float>();
    if (node["ownedActions"]) animation.ownedActions = node["ownedActions"].as<bool>();
    if (node["defaultFadeTime"]) animation.defaultFadeTime = node["defaultFadeTime"].as<float>();

    if (node["actions"]) {
        animation.actions.clear();
        for (const YAML::Node& frameNode : node["actions"]) {
            ActionFrame frame;
            if (frameNode["track"]) frame.track = frameNode["track"].as<uint32_t>();
            if (frameNode["startTime"]) frame.startTime = frameNode["startTime"].as<float>();
            if (frameNode["duration"]) frame.duration = frameNode["duration"].as<float>();
            if (frameNode["action"]) frame.action = frameNode["action"].as<Entity>();
            animation.actions.push_back(frame);
        }
    }

    return animation;
}

YAML::Node editor::Stream::encodeBoneComponent(const BoneComponent& bone) {
    YAML::Node node;

    node["model"] = static_cast<uint32_t>(bone.model);
    node["index"] = bone.index;
    node["bindPosition"] = encodeVector3(bone.bindPosition);
    node["bindRotation"] = encodeQuaternion(bone.bindRotation);
    node["bindScale"] = encodeVector3(bone.bindScale);
    node["offsetMatrix"] = encodeMatrix4(bone.offsetMatrix);

    return node;
}

BoneComponent editor::Stream::decodeBoneComponent(const YAML::Node& node, const BoneComponent* oldBone) {
    BoneComponent bone;

    if (oldBone) {
        bone = *oldBone;
    }

    if (node["model"]) bone.model = static_cast<Entity>(node["model"].as<uint32_t>());
    if (node["index"]) bone.index = node["index"].as<int>();
    if (node["bindPosition"]) bone.bindPosition = decodeVector3(node["bindPosition"]);
    if (node["bindRotation"]) bone.bindRotation = decodeQuaternion(node["bindRotation"]);
    if (node["bindScale"]) bone.bindScale = decodeVector3(node["bindScale"]);
    if (node["offsetMatrix"]) bone.offsetMatrix = decodeMatrix4(node["offsetMatrix"]);

    return bone;
}

YAML::Node editor::Stream::encodeSkinComponent(const SkinComponent& skin) {
    YAML::Node node;

    YAML::Node bonesNode;
    for (size_t i = 0; i < skin.numBones && i < skin.bonesMatrix.size(); i++)
        bonesNode.push_back(encodeMatrix4(skin.bonesMatrix[i]));
    node["bonesMatrix"] = bonesNode;

    return node;
}

SkinComponent editor::Stream::decodeSkinComponent(const YAML::Node& node, const SkinComponent* oldSkin) {
    SkinComponent skin;

    if (oldSkin) {
        skin = *oldSkin;
    }

    if (node["bonesMatrix"]) {
        auto bonesNode = node["bonesMatrix"];
        skin.bonesMatrix = HybridArray<Matrix4, MAX_BONES>();
        skin.numBones = 0;
        for (size_t i = 0; i < bonesNode.size() && skin.bonesMatrix.validIndex(static_cast<int>(i)); i++){
            skin.bonesMatrix[i] = decodeMatrix4(bonesNode[i]);
            skin.numBones++;
        }
        skin.needUpdateBones = bonesNode.size() > 0;
    }

    return skin;
}

YAML::Node editor::Stream::encodeKeyframeTracksComponent(const KeyframeTracksComponent& tracks) {
    YAML::Node node;

    node["index"] = tracks.index;
    node["interpolation"] = tracks.interpolation;
    node["loop"] = tracks.loop;
    node["relative"] = tracks.relative;

    YAML::Node timesNode;
    for (float t : tracks.times) {
        timesNode.push_back(t);
    }
    node["times"] = timesNode;

    // Imported linear tracks keep this list empty, while explicit entries from
    // the Properties editor must survive a save even when they are linear.
    if (!tracks.easings.empty()) {
        YAML::Node easingsNode;
        for (EaseType e : tracks.easings) {
            easingsNode.push_back(easeTypeToString(e));
        }
        node["easings"] = easingsNode;
    }

    return node;
}

KeyframeTracksComponent editor::Stream::decodeKeyframeTracksComponent(const YAML::Node& node, const KeyframeTracksComponent* oldTracks) {
    KeyframeTracksComponent tracks;

    if (oldTracks) {
        tracks = *oldTracks;
    }

    // a decoded track takes its base again when it starts
    tracks.hasBase = false;

    if (node["index"]) tracks.index = node["index"].as<int>();
    if (node["interpolation"]) tracks.interpolation = node["interpolation"].as<float>();
    if (node["loop"]) tracks.loop = node["loop"].as<bool>();
    if (node["relative"]) tracks.relative = node["relative"].as<bool>();

    if (node["times"]) {
        tracks.times.clear();
        for (const YAML::Node& t : node["times"]) {
            tracks.times.push_back(t.as<float>());
        }
    }

    tracks.easings.clear();
    if (node["easings"]) {
        for (const YAML::Node& e : node["easings"]) {
            tracks.easings.push_back(stringToEaseType(e.as<std::string>()));
        }
    }

    return tracks;
}

// Value/tangent list plumbing shared by the keyframe track components below
template<typename T, typename EncodeFn>
static YAML::Node encodeList(const std::vector<T>& values, EncodeFn encodeValue) {
    YAML::Node node;
    for (const auto& v : values) {
        node.push_back(encodeValue(v));
    }
    return node;
}

template<typename T, typename DecodeFn>
static void decodeListInto(const YAML::Node& node, std::vector<T>& values, DecodeFn decodeValue) {
    values.clear();
    for (const YAML::Node& v : node) {
        values.push_back(decodeValue(v));
    }
}

static YAML::Node encodeFloatList(const std::vector<float>& values) {
    YAML::Node node;
    for (float f : values) {
        node.push_back(f);
    }
    return node;
}

static std::vector<float> decodeFloatList(const YAML::Node& node) {
    std::vector<float> values;
    for (const YAML::Node& f : node) {
        values.push_back(f.as<float>());
    }
    return values;
}

// Encodes values plus the optional Hermite tangents (GLTF CUBICSPLINE clips);
// decode clears tangents that are absent from the file
template<typename Tracks, typename EncodeFn>
static YAML::Node encodeTrackLists(const Tracks& tracks, EncodeFn encodeValue) {
    YAML::Node node;
    node["values"] = encodeList(tracks.values, encodeValue);
    if (!tracks.inTangents.empty()) {
        node["inTangents"] = encodeList(tracks.inTangents, encodeValue);
    }
    if (!tracks.outTangents.empty()) {
        node["outTangents"] = encodeList(tracks.outTangents, encodeValue);
    }
    return node;
}

template<typename Tracks, typename DecodeFn>
static void decodeTrackLists(const YAML::Node& node, Tracks& tracks, DecodeFn decodeValue) {
    if (node["values"]) {
        decodeListInto(node["values"], tracks.values, decodeValue);
    }
    tracks.inTangents.clear();
    if (node["inTangents"]) {
        decodeListInto(node["inTangents"], tracks.inTangents, decodeValue);
    }
    tracks.outTangents.clear();
    if (node["outTangents"]) {
        decodeListInto(node["outTangents"], tracks.outTangents, decodeValue);
    }
}

YAML::Node editor::Stream::encodeTranslateTracksComponent(const TranslateTracksComponent& tracks) {
    return encodeTrackLists(tracks, encodeVector3);
}

TranslateTracksComponent editor::Stream::decodeTranslateTracksComponent(const YAML::Node& node, const TranslateTracksComponent* oldTracks) {
    TranslateTracksComponent tracks;

    if (oldTracks) {
        tracks = *oldTracks;
    }

    decodeTrackLists(node, tracks, decodeVector3);

    return tracks;
}

YAML::Node editor::Stream::encodeRotateTracksComponent(const RotateTracksComponent& tracks) {
    return encodeTrackLists(tracks, encodeQuaternion);
}

RotateTracksComponent editor::Stream::decodeRotateTracksComponent(const YAML::Node& node, const RotateTracksComponent* oldTracks) {
    RotateTracksComponent tracks;

    if (oldTracks) {
        tracks = *oldTracks;
    }

    decodeTrackLists(node, tracks, decodeQuaternion);

    return tracks;
}

YAML::Node editor::Stream::encodeScaleTracksComponent(const ScaleTracksComponent& tracks) {
    return encodeTrackLists(tracks, encodeVector3);
}

ScaleTracksComponent editor::Stream::decodeScaleTracksComponent(const YAML::Node& node, const ScaleTracksComponent* oldTracks) {
    ScaleTracksComponent tracks;

    if (oldTracks) {
        tracks = *oldTracks;
    }

    decodeTrackLists(node, tracks, decodeVector3);

    return tracks;
}

YAML::Node editor::Stream::encodeMorphTracksComponent(const MorphTracksComponent& tracks) {
    return encodeTrackLists(tracks, encodeFloatList);
}

MorphTracksComponent editor::Stream::decodeMorphTracksComponent(const YAML::Node& node, const MorphTracksComponent* oldTracks) {
    MorphTracksComponent tracks;

    if (oldTracks) {
        tracks = *oldTracks;
    }

    decodeTrackLists(node, tracks, decodeFloatList);

    return tracks;
}

YAML::Node editor::Stream::encodeParticlesComponent(const ParticlesComponent& particles) {
    YAML::Node node;

    node["maxParticles"] = particles.maxParticles;
    node["emitter"] = particles.emitter;
    node["loop"] = particles.loop;
    node["localSpace"] = particles.localSpace;
    node["rate"] = particles.rate;
    node["maxPerUpdate"] = particles.maxPerUpdate;

    YAML::Node bursts;
    for (const auto& b : particles.bursts) {
        YAML::Node bn;
        bn["time"] = b.time;
        bn["minCount"] = b.minCount;
        bn["maxCount"] = b.maxCount;
        bursts.push_back(bn);
    }
    node["bursts"] = bursts;

    YAML::Node lifeInit;
    lifeInit["minLife"] = particles.lifeInitializer.minLife;
    lifeInit["maxLife"] = particles.lifeInitializer.maxLife;
    node["lifeInitializer"] = lifeInit;

    YAML::Node posInit;
    posInit["shape"] = particleEmitterShapeToString(particles.positionInitializer.shape);
    posInit["minPosition"] = encodeVector3(particles.positionInitializer.minPosition);
    posInit["maxPosition"] = encodeVector3(particles.positionInitializer.maxPosition);
    posInit["radius"] = particles.positionInitializer.radius;
    posInit["innerRadius"] = particles.positionInitializer.innerRadius;
    posInit["coneAngle"] = particles.positionInitializer.coneAngle;
    posInit["coneHeight"] = particles.positionInitializer.coneHeight;
    node["positionInitializer"] = posInit;

    YAML::Node posMod;
    posMod["fromTime"] = particles.positionModifier.fromTime;
    posMod["toTime"] = particles.positionModifier.toTime;
    posMod["fromPosition"] = encodeVector3(particles.positionModifier.fromPosition);
    posMod["toPosition"] = encodeVector3(particles.positionModifier.toPosition);
    posMod["function"] = encodeEase(particles.positionModifier.function);
    node["positionModifier"] = posMod;

    YAML::Node velInit;
    velInit["minVelocity"] = encodeVector3(particles.velocityInitializer.minVelocity);
    velInit["maxVelocity"] = encodeVector3(particles.velocityInitializer.maxVelocity);
    node["velocityInitializer"] = velInit;

    YAML::Node velMod;
    velMod["fromTime"] = particles.velocityModifier.fromTime;
    velMod["toTime"] = particles.velocityModifier.toTime;
    velMod["fromVelocity"] = encodeVector3(particles.velocityModifier.fromVelocity);
    velMod["toVelocity"] = encodeVector3(particles.velocityModifier.toVelocity);
    velMod["function"] = encodeEase(particles.velocityModifier.function);
    node["velocityModifier"] = velMod;

    YAML::Node accelInit;
    accelInit["minAcceleration"] = encodeVector3(particles.accelerationInitializer.minAcceleration);
    accelInit["maxAcceleration"] = encodeVector3(particles.accelerationInitializer.maxAcceleration);
    node["accelerationInitializer"] = accelInit;

    YAML::Node accelMod;
    accelMod["fromTime"] = particles.accelerationModifier.fromTime;
    accelMod["toTime"] = particles.accelerationModifier.toTime;
    accelMod["fromAcceleration"] = encodeVector3(particles.accelerationModifier.fromAcceleration);
    accelMod["toAcceleration"] = encodeVector3(particles.accelerationModifier.toAcceleration);
    accelMod["function"] = encodeEase(particles.accelerationModifier.function);
    node["accelerationModifier"] = accelMod;

    YAML::Node colorInit;
    colorInit["minColor"] = encodeVector3(particles.colorInitializer.minColor);
    colorInit["maxColor"] = encodeVector3(particles.colorInitializer.maxColor);
    colorInit["useSRGB"] = particles.colorInitializer.useSRGB;
    node["colorInitializer"] = colorInit;

    YAML::Node colorMod;
    colorMod["fromTime"] = particles.colorModifier.fromTime;
    colorMod["toTime"] = particles.colorModifier.toTime;
    colorMod["fromColor"] = encodeVector3(particles.colorModifier.fromColor);
    colorMod["toColor"] = encodeVector3(particles.colorModifier.toColor);
    colorMod["function"] = encodeEase(particles.colorModifier.function);
    colorMod["useSRGB"] = particles.colorModifier.useSRGB;
    node["colorModifier"] = colorMod;

    YAML::Node colorGrad;
    colorGrad["useSRGB"] = particles.colorGradient.useSRGB;
    YAML::Node colorGradStops;
    for (const auto& s : particles.colorGradient.stops) {
        YAML::Node sn;
        sn["time"] = s.time;
        sn["color"] = encodeVector3(s.color);
        colorGradStops.push_back(sn);
    }
    colorGrad["stops"] = colorGradStops;
    node["colorGradient"] = colorGrad;

    YAML::Node alphaInit;
    alphaInit["minAlpha"] = particles.alphaInitializer.minAlpha;
    alphaInit["maxAlpha"] = particles.alphaInitializer.maxAlpha;
    node["alphaInitializer"] = alphaInit;

    YAML::Node alphaMod;
    alphaMod["fromTime"] = particles.alphaModifier.fromTime;
    alphaMod["toTime"] = particles.alphaModifier.toTime;
    alphaMod["fromAlpha"] = particles.alphaModifier.fromAlpha;
    alphaMod["toAlpha"] = particles.alphaModifier.toAlpha;
    alphaMod["function"] = encodeEase(particles.alphaModifier.function);
    node["alphaModifier"] = alphaMod;

    YAML::Node sizeInit;
    sizeInit["minSize"] = particles.sizeInitializer.minSize;
    sizeInit["maxSize"] = particles.sizeInitializer.maxSize;
    node["sizeInitializer"] = sizeInit;

    YAML::Node sizeMod;
    sizeMod["fromTime"] = particles.sizeModifier.fromTime;
    sizeMod["toTime"] = particles.sizeModifier.toTime;
    sizeMod["fromSize"] = particles.sizeModifier.fromSize;
    sizeMod["toSize"] = particles.sizeModifier.toSize;
    sizeMod["function"] = encodeEase(particles.sizeModifier.function);
    node["sizeModifier"] = sizeMod;

    YAML::Node spriteInit;
    YAML::Node spriteInitFrames;
    for (int f : particles.spriteInitializer.frames) spriteInitFrames.push_back(f);
    spriteInit["frames"] = spriteInitFrames;
    node["spriteInitializer"] = spriteInit;

    YAML::Node spriteMod;
    spriteMod["fromTime"] = particles.spriteModifier.fromTime;
    spriteMod["toTime"] = particles.spriteModifier.toTime;
    spriteMod["function"] = encodeEase(particles.spriteModifier.function);
    YAML::Node spriteModFrames;
    for (int f : particles.spriteModifier.frames) spriteModFrames.push_back(f);
    spriteMod["frames"] = spriteModFrames;
    node["spriteModifier"] = spriteMod;

    YAML::Node rotInit;
    rotInit["minRotation"] = encodeQuaternion(particles.rotationInitializer.minRotation);
    rotInit["maxRotation"] = encodeQuaternion(particles.rotationInitializer.maxRotation);
    rotInit["shortestPath"] = particles.rotationInitializer.shortestPath;
    node["rotationInitializer"] = rotInit;

    YAML::Node rotMod;
    rotMod["fromTime"] = particles.rotationModifier.fromTime;
    rotMod["toTime"] = particles.rotationModifier.toTime;
    rotMod["fromRotation"] = encodeQuaternion(particles.rotationModifier.fromRotation);
    rotMod["toRotation"] = encodeQuaternion(particles.rotationModifier.toRotation);
    rotMod["function"] = encodeEase(particles.rotationModifier.function);
    rotMod["shortestPath"] = particles.rotationModifier.shortestPath;
    if (particles.rotationModifier.pointAngles)
        rotMod["pointAngles"] = encodeVector2(*particles.rotationModifier.pointAngles);
    node["rotationModifier"] = rotMod;

    YAML::Node scaleInit;
    scaleInit["minScale"] = encodeVector3(particles.scaleInitializer.minScale);
    scaleInit["maxScale"] = encodeVector3(particles.scaleInitializer.maxScale);
    scaleInit["linearSort"] = particles.scaleInitializer.linearSort;
    node["scaleInitializer"] = scaleInit;

    YAML::Node scaleMod;
    scaleMod["fromTime"] = particles.scaleModifier.fromTime;
    scaleMod["toTime"] = particles.scaleModifier.toTime;
    scaleMod["fromScale"] = encodeVector3(particles.scaleModifier.fromScale);
    scaleMod["toScale"] = encodeVector3(particles.scaleModifier.toScale);
    scaleMod["function"] = encodeEase(particles.scaleModifier.function);
    node["scaleModifier"] = scaleMod;

    return node;
}

ParticlesComponent editor::Stream::decodeParticlesComponent(const YAML::Node& node, const ParticlesComponent* oldParticles) {
    ParticlesComponent particles;
    if (oldParticles) { particles = *oldParticles; }

    if (node["maxParticles"]) particles.maxParticles = node["maxParticles"].as<unsigned int>();
    if (node["emitter"]) particles.emitter = node["emitter"].as<bool>();
    if (node["loop"]) particles.loop = node["loop"].as<bool>();
    if (node["localSpace"]) particles.localSpace = node["localSpace"].as<bool>();
    if (node["rate"]) particles.rate = node["rate"].as<int>();
    if (node["maxPerUpdate"]) particles.maxPerUpdate = node["maxPerUpdate"].as<int>();

    if (node["bursts"] && node["bursts"].IsSequence()) {
        particles.bursts.clear();
        for (const auto& bn : node["bursts"]) {
            ParticleBurst b;
            if (bn["time"]) b.time = bn["time"].as<float>();
            if (bn["minCount"]) b.minCount = bn["minCount"].as<int>();
            if (bn["maxCount"]) b.maxCount = bn["maxCount"].as<int>();
            particles.bursts.push_back(b);
        }
    }

    if (node["lifeInitializer"]) {
        const YAML::Node& n = node["lifeInitializer"];
        if (n["minLife"]) particles.lifeInitializer.minLife = n["minLife"].as<float>();
        if (n["maxLife"]) particles.lifeInitializer.maxLife = n["maxLife"].as<float>();
    }
    if (node["positionInitializer"]) {
        const YAML::Node& n = node["positionInitializer"];
        if (n["shape"]) particles.positionInitializer.shape = stringToParticleEmitterShape(n["shape"].as<std::string>());
        if (n["minPosition"]) particles.positionInitializer.minPosition = decodeVector3(n["minPosition"]);
        if (n["maxPosition"]) particles.positionInitializer.maxPosition = decodeVector3(n["maxPosition"]);
        if (n["radius"]) particles.positionInitializer.radius = n["radius"].as<float>();
        if (n["innerRadius"]) particles.positionInitializer.innerRadius = n["innerRadius"].as<float>();
        if (n["coneAngle"]) particles.positionInitializer.coneAngle = n["coneAngle"].as<float>();
        if (n["coneHeight"]) particles.positionInitializer.coneHeight = n["coneHeight"].as<float>();
    }
    if (node["positionModifier"]) {
        const YAML::Node& n = node["positionModifier"];
        if (n["fromTime"]) particles.positionModifier.fromTime = n["fromTime"].as<float>();
        if (n["toTime"]) particles.positionModifier.toTime = n["toTime"].as<float>();
        if (n["fromPosition"]) particles.positionModifier.fromPosition = decodeVector3(n["fromPosition"]);
        if (n["toPosition"]) particles.positionModifier.toPosition = decodeVector3(n["toPosition"]);
        if (n["function"]) particles.positionModifier.function = decodeEase(n["function"], oldParticles ? &oldParticles->positionModifier.function : nullptr);
    }
    if (node["velocityInitializer"]) {
        const YAML::Node& n = node["velocityInitializer"];
        if (n["minVelocity"]) particles.velocityInitializer.minVelocity = decodeVector3(n["minVelocity"]);
        if (n["maxVelocity"]) particles.velocityInitializer.maxVelocity = decodeVector3(n["maxVelocity"]);
    }
    if (node["velocityModifier"]) {
        const YAML::Node& n = node["velocityModifier"];
        if (n["fromTime"]) particles.velocityModifier.fromTime = n["fromTime"].as<float>();
        if (n["toTime"]) particles.velocityModifier.toTime = n["toTime"].as<float>();
        if (n["fromVelocity"]) particles.velocityModifier.fromVelocity = decodeVector3(n["fromVelocity"]);
        if (n["toVelocity"]) particles.velocityModifier.toVelocity = decodeVector3(n["toVelocity"]);
        if (n["function"]) particles.velocityModifier.function = decodeEase(n["function"], oldParticles ? &oldParticles->velocityModifier.function : nullptr);
    }
    if (node["accelerationInitializer"]) {
        const YAML::Node& n = node["accelerationInitializer"];
        if (n["minAcceleration"]) particles.accelerationInitializer.minAcceleration = decodeVector3(n["minAcceleration"]);
        if (n["maxAcceleration"]) particles.accelerationInitializer.maxAcceleration = decodeVector3(n["maxAcceleration"]);
    }
    if (node["accelerationModifier"]) {
        const YAML::Node& n = node["accelerationModifier"];
        if (n["fromTime"]) particles.accelerationModifier.fromTime = n["fromTime"].as<float>();
        if (n["toTime"]) particles.accelerationModifier.toTime = n["toTime"].as<float>();
        if (n["fromAcceleration"]) particles.accelerationModifier.fromAcceleration = decodeVector3(n["fromAcceleration"]);
        if (n["toAcceleration"]) particles.accelerationModifier.toAcceleration = decodeVector3(n["toAcceleration"]);
        if (n["function"]) particles.accelerationModifier.function = decodeEase(n["function"], oldParticles ? &oldParticles->accelerationModifier.function : nullptr);
    }
    if (node["colorInitializer"]) {
        const YAML::Node& n = node["colorInitializer"];
        if (n["minColor"]) particles.colorInitializer.minColor = decodeVector3(n["minColor"]);
        if (n["maxColor"]) particles.colorInitializer.maxColor = decodeVector3(n["maxColor"]);
        if (n["useSRGB"]) particles.colorInitializer.useSRGB = n["useSRGB"].as<bool>();
    }
    if (node["colorModifier"]) {
        const YAML::Node& n = node["colorModifier"];
        if (n["fromTime"]) particles.colorModifier.fromTime = n["fromTime"].as<float>();
        if (n["toTime"]) particles.colorModifier.toTime = n["toTime"].as<float>();
        if (n["fromColor"]) particles.colorModifier.fromColor = decodeVector3(n["fromColor"]);
        if (n["toColor"]) particles.colorModifier.toColor = decodeVector3(n["toColor"]);
        if (n["function"]) particles.colorModifier.function = decodeEase(n["function"], oldParticles ? &oldParticles->colorModifier.function : nullptr);
        if (n["useSRGB"]) particles.colorModifier.useSRGB = n["useSRGB"].as<bool>();
    }
    if (node["colorGradient"]) {
        const YAML::Node& n = node["colorGradient"];
        if (n["useSRGB"]) particles.colorGradient.useSRGB = n["useSRGB"].as<bool>();
        if (n["stops"] && n["stops"].IsSequence()) {
            particles.colorGradient.stops.clear();
            for (const auto& sn : n["stops"]) {
                ParticleColorGradientStop s;
                if (sn["time"]) s.time = sn["time"].as<float>();
                if (sn["color"]) s.color = decodeVector3(sn["color"]);
                particles.colorGradient.stops.push_back(s);
            }
            particles.colorGradient.normalize();
        }
    }
    if (node["alphaInitializer"]) {
        const YAML::Node& n = node["alphaInitializer"];
        if (n["minAlpha"]) particles.alphaInitializer.minAlpha = n["minAlpha"].as<float>();
        if (n["maxAlpha"]) particles.alphaInitializer.maxAlpha = n["maxAlpha"].as<float>();
    }
    if (node["alphaModifier"]) {
        const YAML::Node& n = node["alphaModifier"];
        if (n["fromTime"]) particles.alphaModifier.fromTime = n["fromTime"].as<float>();
        if (n["toTime"]) particles.alphaModifier.toTime = n["toTime"].as<float>();
        if (n["fromAlpha"]) particles.alphaModifier.fromAlpha = n["fromAlpha"].as<float>();
        if (n["toAlpha"]) particles.alphaModifier.toAlpha = n["toAlpha"].as<float>();
        if (n["function"]) particles.alphaModifier.function = decodeEase(n["function"], oldParticles ? &oldParticles->alphaModifier.function : nullptr);
    }
    if (node["sizeInitializer"]) {
        const YAML::Node& n = node["sizeInitializer"];
        if (n["minSize"]) particles.sizeInitializer.minSize = n["minSize"].as<float>();
        if (n["maxSize"]) particles.sizeInitializer.maxSize = n["maxSize"].as<float>();
    }
    if (node["sizeModifier"]) {
        const YAML::Node& n = node["sizeModifier"];
        if (n["fromTime"]) particles.sizeModifier.fromTime = n["fromTime"].as<float>();
        if (n["toTime"]) particles.sizeModifier.toTime = n["toTime"].as<float>();
        if (n["fromSize"]) particles.sizeModifier.fromSize = n["fromSize"].as<float>();
        if (n["toSize"]) particles.sizeModifier.toSize = n["toSize"].as<float>();
        if (n["function"]) particles.sizeModifier.function = decodeEase(n["function"], oldParticles ? &oldParticles->sizeModifier.function : nullptr);
    }
    if (node["spriteInitializer"]) {
        const YAML::Node& n = node["spriteInitializer"];
        if (n["frames"]) {
            particles.spriteInitializer.frames.clear();
            for (const YAML::Node& f : n["frames"]) particles.spriteInitializer.frames.push_back(f.as<int>());
        }
    }
    if (node["spriteModifier"]) {
        const YAML::Node& n = node["spriteModifier"];
        if (n["fromTime"]) particles.spriteModifier.fromTime = n["fromTime"].as<float>();
        if (n["toTime"]) particles.spriteModifier.toTime = n["toTime"].as<float>();
        if (n["function"]) particles.spriteModifier.function = decodeEase(n["function"], oldParticles ? &oldParticles->spriteModifier.function : nullptr);
        if (n["frames"]) {
            particles.spriteModifier.frames.clear();
            for (const YAML::Node& f : n["frames"]) particles.spriteModifier.frames.push_back(f.as<int>());
        }
    }
    if (node["rotationInitializer"]) {
        const YAML::Node& n = node["rotationInitializer"];
        if (n["minRotation"]) particles.rotationInitializer.minRotation = decodeQuaternion(n["minRotation"]);
        if (n["maxRotation"]) particles.rotationInitializer.maxRotation = decodeQuaternion(n["maxRotation"]);
        if (n["shortestPath"]) particles.rotationInitializer.shortestPath = n["shortestPath"].as<bool>();
    }
    if (node["rotationModifier"]) {
        const YAML::Node& n = node["rotationModifier"];
        if (n["fromTime"]) particles.rotationModifier.fromTime = n["fromTime"].as<float>();
        if (n["toTime"]) particles.rotationModifier.toTime = n["toTime"].as<float>();
        if (n["fromRotation"]) particles.rotationModifier.fromRotation = decodeQuaternion(n["fromRotation"]);
        if (n["toRotation"]) particles.rotationModifier.toRotation = decodeQuaternion(n["toRotation"]);
        if (n["function"]) particles.rotationModifier.function = decodeEase(n["function"], oldParticles ? &oldParticles->rotationModifier.function : nullptr);
        if (n["shortestPath"]) particles.rotationModifier.shortestPath = n["shortestPath"].as<bool>();
        if (n["pointAngles"]) particles.rotationModifier.pointAngles = decodeVector2(n["pointAngles"]);
        else if (n["fromRotation"] || n["toRotation"]) particles.rotationModifier.pointAngles.reset();
    }
    if (node["scaleInitializer"]) {
        const YAML::Node& n = node["scaleInitializer"];
        if (n["minScale"]) particles.scaleInitializer.minScale = decodeVector3(n["minScale"]);
        if (n["maxScale"]) particles.scaleInitializer.maxScale = decodeVector3(n["maxScale"]);
        if (n["linearSort"]) particles.scaleInitializer.linearSort = n["linearSort"].as<bool>();
    }
    if (node["scaleModifier"]) {
        const YAML::Node& n = node["scaleModifier"];
        if (n["fromTime"]) particles.scaleModifier.fromTime = n["fromTime"].as<float>();
        if (n["toTime"]) particles.scaleModifier.toTime = n["toTime"].as<float>();
        if (n["fromScale"]) particles.scaleModifier.fromScale = decodeVector3(n["fromScale"]);
        if (n["toScale"]) particles.scaleModifier.toScale = decodeVector3(n["toScale"]);
        if (n["function"]) particles.scaleModifier.function = decodeEase(n["function"], oldParticles ? &oldParticles->scaleModifier.function : nullptr);
    }

    // Reset runtime fields
    particles.particles.clear();
    particles.newParticlesCount = 0;
    particles.lastUsedParticle = 0;

    return particles;
}

YAML::Node editor::Stream::encodeInstancedMeshComponent(const InstancedMeshComponent& instmesh) {
    YAML::Node node;

    node["maxInstances"] = instmesh.maxInstances;
    node["gpuCulling"] = instmesh.gpuCulling;
    node["occlusionCulling"] = instmesh.occlusionCulling;
    node["cullInstances"] = instmesh.cullInstances;
    node["distanceFade"] = instmesh.distanceFade;
    node["cullDistance"] = instmesh.cullDistance;
    node["fadeStart"] = instmesh.fadeStart;
    node["fadeEnd"] = instmesh.fadeEnd;
    node["instancedBillboard"] = instmesh.instancedBillboard;
    node["instancedCylindricalBillboard"] = instmesh.instancedCylindricalBillboard;

    YAML::Node instancesNode;
    for (const InstanceData& inst : instmesh.instances) {
        YAML::Node instNode;
        instNode["position"] = encodeVector3(inst.position);
        instNode["rotation"] = encodeQuaternion(inst.rotation);
        instNode["scale"] = encodeVector3(inst.scale);
        instNode["color"] = encodeVector4(inst.color);
        instNode["textureRect"] = encodeRect(inst.textureRect);
        if (inst.custom != Vector4(0.0f, 0.0f, 0.0f, 0.0f))
            instNode["custom"] = encodeVector4(inst.custom);
        instNode["visible"] = inst.visible;
        instancesNode.push_back(instNode);
    }
    node["instances"] = instancesNode;

    return node;
}

InstancedMeshComponent editor::Stream::decodeInstancedMeshComponent(const YAML::Node& node, const InstancedMeshComponent* oldInstmesh) {
    InstancedMeshComponent instmesh;
    if (oldInstmesh) { instmesh = *oldInstmesh; }

    if (node["maxInstances"]) instmesh.maxInstances = node["maxInstances"].as<unsigned int>();
    if (node["gpuCulling"]) instmesh.gpuCulling = node["gpuCulling"].as<bool>();
    if (node["occlusionCulling"]) instmesh.occlusionCulling = node["occlusionCulling"].as<bool>();
    if (node["cullInstances"]) instmesh.cullInstances = node["cullInstances"].as<bool>();
    if (node["distanceFade"]) instmesh.distanceFade = node["distanceFade"].as<bool>();
    instmesh.cullDistance = std::max(0.0f, decodeFinite(node["cullDistance"], instmesh.cullDistance));
    instmesh.fadeStart = decodeFinite(node["fadeStart"], instmesh.fadeStart);
    instmesh.fadeEnd = decodeFinite(node["fadeEnd"], instmesh.fadeEnd);
    if (node["instancedBillboard"]) instmesh.instancedBillboard = node["instancedBillboard"].as<bool>();
    if (node["instancedCylindricalBillboard"]) instmesh.instancedCylindricalBillboard = node["instancedCylindricalBillboard"].as<bool>();

    if (node["instances"]) {
        instmesh.instances.clear();
        for (const YAML::Node& instNode : node["instances"]) {
            InstanceData inst;
            if (instNode["position"]) inst.position = decodeVector3(instNode["position"]);
            if (instNode["rotation"]) inst.rotation = decodeQuaternion(instNode["rotation"]);
            if (instNode["scale"]) inst.scale = decodeVector3(instNode["scale"]);
            if (instNode["color"]) inst.color = decodeVector4(instNode["color"]);
            if (instNode["textureRect"]) inst.textureRect = decodeRect(instNode["textureRect"]);
            if (instNode["custom"]) inst.custom = decodeVector4(instNode["custom"]);
            if (instNode["visible"]) inst.visible = instNode["visible"].as<bool>();
            instmesh.instances.push_back(inst);
        }
    }

    // Reset runtime fields
    instmesh.renderInstances.clear();
    instmesh.numVisible = 0;
    instmesh.needUpdateBuffer = false;
    instmesh.needUpdateInstances = true;

    return instmesh;
}

YAML::Node editor::Stream::encodePointsComponent(const PointsComponent& points) {
    YAML::Node node;

    node["maxPoints"] = points.maxPoints;
    node["transparent"] = points.transparent;
    node["autoTransparency"] = points.autoTransparency;
    node["texture"] = encodeTexture(points.texture);

    YAML::Node framesNode;
    for (unsigned int i = 0; i < points.numFramesRect; i++) {
        framesNode.push_back(encodeSpriteFrameData(points.framesRect[i]));
    }
    if (framesNode.size() > 0) {
        node["framesRect"] = framesNode;
    }

    YAML::Node pointsNode;
    for (const PointData& pt : points.points) {
        YAML::Node ptNode;
        ptNode["position"] = encodeVector3(pt.position);
        ptNode["color"] = encodeVector4(pt.color);
        ptNode["size"] = pt.size;
        ptNode["rotation"] = pt.rotation;
        ptNode["textureRect"] = encodeRect(pt.textureRect);
        ptNode["visible"] = pt.visible;
        pointsNode.push_back(ptNode);
    }
    node["points"] = pointsNode;

    if (!points.shader.empty())
        node["shader"] = points.shader;
    encodeShaderTextures(node, "shaderTextures", points.shaderTextures);
    if (!points.shaderUniforms.empty())
        node["shaderUniforms"] = encodeShaderUniforms(points.shaderUniforms);

    return node;
}

PointsComponent editor::Stream::decodePointsComponent(const YAML::Node& node, const PointsComponent* oldPoints) {
    PointsComponent points;
    if (oldPoints) { points = *oldPoints; }

    if (node["maxPoints"]) points.maxPoints = node["maxPoints"].as<unsigned int>();
    if (node["transparent"]) points.transparent = node["transparent"].as<bool>();
    if (node["autoTransparency"]) points.autoTransparency = node["autoTransparency"].as<bool>();
    if (node["texture"]) points.texture = decodeTexture(node["texture"]);

    // Frames and the custom shader are written only when set
    points.framesRect = {};
    points.numFramesRect = 0;
    if (node["framesRect"]) {
        for (const YAML::Node& frameNode : node["framesRect"]) {
            if (points.framesRect.validIndex(static_cast<int>(points.numFramesRect))) {
                points.framesRect[points.numFramesRect] = decodeSpriteFrameData(frameNode);
                points.numFramesRect++;
            }
        }
    }

    if (node["points"]) {
        points.points.clear();
        for (const YAML::Node& ptNode : node["points"]) {
            PointData pt;
            if (ptNode["position"]) pt.position = decodeVector3(ptNode["position"]);
            if (ptNode["color"]) pt.color = decodeVector4(ptNode["color"]);
            if (ptNode["size"]) pt.size = ptNode["size"].as<float>();
            if (ptNode["rotation"]) pt.rotation = ptNode["rotation"].as<float>();
            if (ptNode["textureRect"]) pt.textureRect = decodeRect(ptNode["textureRect"]);
            if (ptNode["visible"]) pt.visible = ptNode["visible"].as<bool>();
            points.points.push_back(pt);
        }
    }

    points.shader = node["shader"] ? node["shader"].as<std::string>() : "";
    points.shaderTextures = decodeShaderTextures(node["shaderTextures"]);
    points.shaderUniforms = decodeShaderUniforms(node["shaderUniforms"]);
    points.needUpdateShaderUniforms = true;

    // Reset runtime fields, a loaded component reloads so its render resources are released
    points.renderPoints.clear();
    points.numVisible = 0;
    points.needUpdate = true;
    points.needUpdateBuffer = false;
    points.needUpdateTexture = true;
    points.needReload = points.loadCalled;

    return points;
}

YAML::Node editor::Stream::encodeLinesComponent(const LinesComponent& lines) {
    YAML::Node node;

    node["maxLines"] = lines.maxLines;

    YAML::Node linesNode;
    for (const LineData& line : lines.lines) {
        YAML::Node lineNode;
        lineNode["pointA"] = encodeVector3(line.pointA);
        lineNode["colorA"] = encodeVector4(line.colorA);
        lineNode["pointB"] = encodeVector3(line.pointB);
        lineNode["colorB"] = encodeVector4(line.colorB);
        linesNode.push_back(lineNode);
    }
    node["lines"] = linesNode;

    if (!lines.shader.empty())
        node["shader"] = lines.shader;
    encodeShaderTextures(node, "shaderTextures", lines.shaderTextures);
    if (!lines.shaderUniforms.empty())
        node["shaderUniforms"] = encodeShaderUniforms(lines.shaderUniforms);

    return node;
}

LinesComponent editor::Stream::decodeLinesComponent(const YAML::Node& node, const LinesComponent* oldLines) {
    LinesComponent lines;
    if (oldLines) { lines = *oldLines; }

    if (node["maxLines"]) lines.maxLines = node["maxLines"].as<unsigned int>();

    if (node["lines"]) {
        lines.lines.clear();
        for (const YAML::Node& lineNode : node["lines"]) {
            LineData line;
            if (lineNode["pointA"]) line.pointA = decodeVector3(lineNode["pointA"]);
            if (lineNode["colorA"]) line.colorA = decodeVector4(lineNode["colorA"]);
            if (lineNode["pointB"]) line.pointB = decodeVector3(lineNode["pointB"]);
            if (lineNode["colorB"]) line.colorB = decodeVector4(lineNode["colorB"]);
            lines.lines.push_back(line);
        }
    }

    if (lines.lines.size() > lines.maxLines) {
        lines.maxLines = static_cast<unsigned int>(lines.lines.size());
    }

    // Written only when set
    lines.shader = node["shader"] ? node["shader"].as<std::string>() : "";
    lines.shaderTextures = decodeShaderTextures(node["shaderTextures"]);
    lines.shaderUniforms = decodeShaderUniforms(node["shaderUniforms"]);
    lines.needUpdateShaderUniforms = true;

    // A loaded component reloads so its render resources are released
    lines.needUpdateBuffer = false;
    lines.needReload = lines.loadCalled;

    return lines;
}

YAML::Node editor::Stream::encodePolygonComponent(const PolygonComponent& polygon) {
    YAML::Node node;

    YAML::Node pointsNode;
    for (const PolygonPoint& point : polygon.points) {
        YAML::Node pointNode;
        pointNode["position"] = encodeVector3(point.position);
        pointNode["color"] = encodeVector4(point.color);
        pointsNode.push_back(pointNode);
    }
    node["points"] = pointsNode;

    return node;
}

PolygonComponent editor::Stream::decodePolygonComponent(const YAML::Node& node, const PolygonComponent* oldPolygon) {
    PolygonComponent polygon;
    if (oldPolygon) { polygon = *oldPolygon; }

    if (node["points"]) {
        polygon.points.clear();
        for (const YAML::Node& pointNode : node["points"]) {
            PolygonPoint point;
            if (pointNode["position"]) point.position = decodeVector3(pointNode["position"]);
            if (pointNode["color"]) point.color = decodeVector4(pointNode["color"]);
            polygon.points.push_back(point);
        }
    }

    polygon.needUpdatePolygon = true;

    return polygon;
}

YAML::Node editor::Stream::encodeMeshPolygonComponent(const MeshPolygonComponent& polygon) {
    YAML::Node node;

    node["width"] = polygon.width;
    node["height"] = polygon.height;
    node["automaticFlipY"] = polygon.automaticFlipY;
    node["flipY"] = polygon.flipY;

    YAML::Node pointsNode;
    for (const PolygonPoint& point : polygon.points) {
        YAML::Node pointNode;
        pointNode["position"] = encodeVector3(point.position);
        pointNode["color"] = encodeVector4(point.color);
        pointsNode.push_back(pointNode);
    }
    node["points"] = pointsNode;

    return node;
}

MeshPolygonComponent editor::Stream::decodeMeshPolygonComponent(const YAML::Node& node, const MeshPolygonComponent* oldPolygon) {
    MeshPolygonComponent polygon;
    if (oldPolygon) { polygon = *oldPolygon; }

    if (node["width"]) polygon.width = decodePixelSize(node["width"]);
    if (node["height"]) polygon.height = decodePixelSize(node["height"]);
    if (node["automaticFlipY"]) polygon.automaticFlipY = node["automaticFlipY"].as<bool>();
    if (node["flipY"]) polygon.flipY = node["flipY"].as<bool>();

    if (node["points"]) {
        polygon.points.clear();
        for (const YAML::Node& pointNode : node["points"]) {
            PolygonPoint point;
            if (pointNode["position"]) point.position = decodeVector3(pointNode["position"]);
            if (pointNode["color"]) point.color = decodeVector4(pointNode["color"]);
            polygon.points.push_back(point);
        }
    }

    polygon.needUpdatePolygon = true;

    return polygon;
}
