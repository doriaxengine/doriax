// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#include "render/ComputeRender.h"
#include "Engine.h"
#include "render/TextureRender.h"
#include "SokolBuffer.h"
#include "SokolCmdQueue.h"
#include "SokolShader.h"
#include "shader/ShaderDataSerializer.h"
#include <algorithm>

using namespace doriax;

struct ComputeRender::Impl {
    SokolShader shader;
    sg_pipeline pipeline = {};
    std::vector<ShaderStorageBuffer> buffers;
    std::vector<ShaderUniformBlock> uniforms;
    std::vector<ShaderStorageImage> images;
    struct Sample {
        ShaderTexture texture;
        ShaderSampler sampler;
    };
    std::vector<Sample> samples;

    ~Impl(){
        if (pipeline.id && sg_isvalid()){
            if (Engine::isAsyncThread())
                SokolCmdQueue::add_command_destroy_pipeline(pipeline);
            else
                sg_destroy_pipeline(pipeline);
        }
        shader.destroyShader();
    }
};

ComputeRender::ComputeRender() = default;
ComputeRender::~ComputeRender() = default;

bool ComputeRender::isSupported(){
    return !Engine::isAsyncThread() && sg_isvalid() && sg_query_features().compute;
}

bool ComputeRender::load(const std::string& path){
    ShaderData data;
    return isSupported() && ShaderDataSerializer::readFromFile(path, 0, data) && create(data);
}

bool ComputeRender::create(const ShaderData& data){
    if (!isSupported() || data.stages.size() != 1 || !ShaderDataSerializer::validate(data))
        return false;
    const auto& stage = data.stages.front();
    if (stage.type != ShaderStageType::COMPUTE || (!stage.bytecode.data && stage.source.empty()) ||
        int(stage.textures.size()) > sg_query_limits().max_texture_bindings_per_stage ||
        int(stage.storageImages.size()) > sg_query_limits().max_storage_image_bindings_per_stage ||
        int(stage.storagebuffers.size()) > sg_query_limits().max_storage_buffer_bindings_per_stage)
        return false;

    // Reject duplicate or out-of-range slots before submitting descriptors to Sokol.
    bool storageSlots[SG_MAX_VIEW_BINDSLOTS - SOKOL_STORAGEBUFFER_VIEW_SLOT_OFFSET] = {};
    bool uniformSlots[SG_MAX_UNIFORMBLOCK_BINDSLOTS] = {};
    for (const auto& block : stage.storagebuffers){
        if (block.slot >= SG_MAX_VIEW_BINDSLOTS - SOKOL_STORAGEBUFFER_VIEW_SLOT_OFFSET || storageSlots[block.slot])
            return false;
        storageSlots[block.slot] = true;
    }
    for (const auto& block : stage.uniformblocks){
        if (block.slot >= SG_MAX_UNIFORMBLOCK_BINDSLOTS || uniformSlots[block.slot])
            return false;
        uniformSlots[block.slot] = true;
    }
    switch (sg_query_backend()){
        case SG_BACKEND_GLCORE:
        case SG_BACKEND_GLES3:
            if (data.lang != ShaderLang::GLSL || data.es != (sg_query_backend() == SG_BACKEND_GLES3)) return false;
            break;
        case SG_BACKEND_D3D11:
            if (data.lang != ShaderLang::HLSL) return false;
            break;
        case SG_BACKEND_METAL_IOS:
        case SG_BACKEND_METAL_MACOS:
        case SG_BACKEND_METAL_SIMULATOR:
            if (data.lang != ShaderLang::MSL) return false;
            break;
        case SG_BACKEND_VULKAN:
            if (data.lang != ShaderLang::SPIRV || !stage.bytecode.data) return false;
            break;
        default: return false;
    }

    // Keep the previous pipeline alive if a reload fails.
    auto next = std::make_unique<Impl>();
    ShaderData source(data);
    if (!next->shader.createShader(source)) return false;
    sg_pipeline_desc desc = {};
    desc.shader = next->shader.get();
    desc.compute = true;
    next->pipeline = sg_make_pipeline(desc);
    if (sg_query_pipeline_state(next->pipeline) != SG_RESOURCESTATE_VALID) return false;
    // Reflection lists can have different orders. The validated pairs connect them by name.
    for (const auto& pair : stage.textureSamplerPairs){
        auto texture = std::find_if(stage.textures.begin(), stage.textures.end(),
            [&](const ShaderTexture& t){ return t.name == pair.textureName; });
        auto sampler = std::find_if(stage.samplers.begin(), stage.samplers.end(),
            [&](const ShaderSampler& s){ return s.name == pair.samplerName; });
        next->samples.push_back({*texture, *sampler});
    }
    next->images = stage.storageImages;
    next->buffers = stage.storagebuffers;
    next->uniforms = stage.uniformblocks;
    impl = std::move(next);
    return true;
}

bool ComputeRender::dispatch(int x, int y, int z, const std::vector<Storage>& buffers,
                             const std::vector<Uniforms>& uniforms, const std::vector<Image>& images,
                             const std::vector<Image>& textures){
    if (!impl || !isSupported() || x <= 0 || y <= 0 || z <= 0 || x > 65535 || y > 65535 || z > 65535 ||
        textures.size() != impl->samples.size() || images.size() != impl->images.size() ||
        buffers.size() != impl->buffers.size() || uniforms.size() != impl->uniforms.size() ||
        sg_query_pipeline_state(impl->pipeline) != SG_RESOURCESTATE_VALID)
        return false;

    // Validate everything before opening a pass. Reflection order can vary by backend.
    sg_bindings bindings = {};
    for (const auto& sample : impl->samples){
        auto it = std::find_if(textures.begin(), textures.end(),
            [&](const Image& input){ return input.name == sample.texture.name; });
        if (it == textures.end() || !it->texture || !it->texture->isCreated()) return false;
        auto& texture = it->texture->backend;
        const auto type = sample.texture.type == TextureType::TEXTURE_3D ? SG_IMAGETYPE_3D : SG_IMAGETYPE_2D;
        if (sg_query_image_type(texture.get()) != type || sg_query_image_sample_count(texture.get()) != 1 ||
            sg_query_view_state(texture.getView()) != SG_RESOURCESTATE_VALID ||
            sg_query_sampler_state(texture.getSampler()) != SG_RESOURCESTATE_VALID) return false;
        const auto format = sg_query_pixelformat(sg_query_image_pixelformat(texture.get()));
        const auto sampler = sg_query_sampler_desc(texture.getSampler());
        if ((sampler.compare != SG_COMPAREFUNC_NEVER) != (sample.sampler.type == SamplerType::COMPARISON) ||
            (sample.texture.samplerType == TextureSamplerType::DEPTH && !format.depth) ||
            (sample.texture.samplerType == TextureSamplerType::FLOAT && !format.filter) ||
            (sample.sampler.type == SamplerType::NONFILTERING &&
             (sampler.min_filter == SG_FILTER_LINEAR || sampler.mag_filter == SG_FILTER_LINEAR ||
              sampler.mipmap_filter == SG_FILTER_LINEAR))) return false;
        bindings.views[sample.texture.slot] = texture.getView();
        bindings.samplers[sample.sampler.slot] = texture.getSampler();
    }
    const SokolTexture* volumes[SOKOL_STORAGEBUFFER_VIEW_SLOT_OFFSET - SOKOL_STORAGEIMAGE_VIEW_SLOT_OFFSET] = {};
    for (const auto& block : impl->buffers){
        auto it = std::find_if(buffers.begin(), buffers.end(), [&](const Storage& b){ return b.name == block.name; });
        if (it == buffers.end() || !it->buffer || !it->buffer->isCreated()) return false;
        if (!block.readonly && it->buffer->getCreatedUsage() != BufferUsage::IMMUTABLE) return false;
        const auto view = it->buffer->backend.getView();
        if (!view.id || sg_query_view_state(view) != SG_RESOURCESTATE_VALID ||
            sg_query_buffer_size(it->buffer->backend.get()) < block.sizeBytes)
            return false;
        // A writable buffer cannot also be bound as another input or output.
        for (const auto& other : impl->buffers){
            if ((!other.readonly || !block.readonly) &&
                bindings.views[SOKOL_STORAGEBUFFER_VIEW_SLOT_OFFSET + other.slot].id == view.id)
                return false;
        }
        bindings.views[SOKOL_STORAGEBUFFER_VIEW_SLOT_OFFSET + block.slot] = view;
    }
    for (const auto& image : impl->images){
        auto it = std::find_if(images.begin(), images.end(), [&](const Image& i){ return i.name == image.name; });
        if (it == images.end() || !it->texture || !it->texture->isCreated() ||
            it->texture->getColorFormat() != image.format)
            return false;
        for (const auto& input : textures){
            if (input.texture->backend.get().id == it->texture->backend.get().id) return false;
        }
        const auto type = image.type == TextureType::TEXTURE_3D ? SG_IMAGETYPE_3D : SG_IMAGETYPE_2D;
        if (sg_query_image_type(it->texture->backend.get()) != type) return false;
        const sg_view view = it->texture->backend.getStorageView();
        if (!view.id || sg_query_view_state(view) != SG_RESOURCESTATE_VALID) return false;
        for (const auto& other : impl->images){
            if (bindings.views[SOKOL_STORAGEIMAGE_VIEW_SLOT_OFFSET + other.slot].id == view.id)
                return false;
        }
        bindings.views[SOKOL_STORAGEIMAGE_VIEW_SLOT_OFFSET + image.slot] = view;
        if (type == SG_IMAGETYPE_3D) volumes[image.slot] = &it->texture->backend;
    }
    sg_range params[SG_MAX_UNIFORMBLOCK_BINDSLOTS] = {};
    for (const auto& block : impl->uniforms){
        auto it = std::find_if(uniforms.begin(), uniforms.end(), [&](const Uniforms& u){ return u.name == block.name; });
        if (it == uniforms.end() || !it->data || it->size != ((block.sizeBytes + 15u) & ~15u)) return false;
        params[block.slot] = {it->data, it->size};
    }

    sg_pass pass = {};
    pass.compute = true;
    SokolBuffer::copyStaged();
    sg_begin_pass(pass);
    sg_apply_pipeline(impl->pipeline);
    if (!impl->buffers.empty() || !impl->images.empty() || !textures.empty())
        sg_apply_bindings(bindings);
    for (const auto& image : impl->images){
        if (volumes[image.slot]) volumes[image.slot]->bindStorageVolume(image.binding, image.writeonly);
    }
    for (const auto& block : impl->uniforms)
        sg_apply_uniforms(block.slot, params[block.slot]);
    sg_dispatch(x, y, z);
    sg_end_pass();
    return true;
}

void ComputeRender::destroy(){
    impl.reset();
}
