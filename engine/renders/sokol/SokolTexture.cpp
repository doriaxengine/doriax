// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#include "SokolTexture.h"
#include "SokolBuffer.h"

static constexpr int maxMipLevels = 16;
#include "Log.h"
#include "SokolCmdQueue.h"
#include "SokolObject.h"
#include "render/SystemRender.h"
#include "thread/ResourceLoadingBudget.h"
#include "texture/TextureData.h"
#include "Engine.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstring>
#include <cstdlib>
#include <map>

#include "meshoptimizer.h"

// the graphics headers include windows.h
#ifndef NOMINMAX
#define NOMINMAX
#endif
#if defined(SOKOL_D3D11)
#include <d3d11.h>
#elif defined(SOKOL_GLCORE) && !defined(__APPLE__)
#if defined(_WIN32)
#include <windows.h>
#include <GL/gl.h>
// The Windows SDK ships OpenGL 1.1 headers.
using BindImageTexture = void (APIENTRY *)(GLuint, GLuint, GLint, GLboolean, GLint, GLenum, GLenum);
static thread_local BindImageTexture bindImageTexture = nullptr;
#ifndef GL_WRITE_ONLY
#define GL_WRITE_ONLY 0x88B9
#define GL_READ_WRITE 0x88BA
#endif
#ifndef GL_RGBA16F
#define GL_RGBA16F 0x881A
#endif
#ifndef GL_R32F
#define GL_R32F 0x822E
#endif
#else
#define GL_GLEXT_PROTOTYPES
#include <GL/gl.h>
#endif
#elif defined(SOKOL_GLES3) && !defined(__EMSCRIPTEN__) && !defined(__APPLE__)
#include <GLES3/gl31.h>
#endif

// Keep the Vulkan adaptations here so the upstream Sokol files stay unchanged.
#if defined(SOKOL_VULKAN)
#include <vulkan/vulkan.h>

namespace {
// Sokol uses a 2D attachment view for storage images. A storage volume
// needs a 3D view of its single Vulkan array layer, just like a sampled volume.
thread_local bool creatingStorageVolume = false;
VkResult createSokolImageView(VkDevice device, const VkImageViewCreateInfo* createInfo,
                              const VkAllocationCallbacks* allocator, VkImageView* view){
    VkImageViewCreateInfo info = *createInfo;
    if (creatingStorageVolume) info.viewType = VK_IMAGE_VIEW_TYPE_3D;
    return vkCreateImageView(device, &info, allocator, view);
}
#define vkCreateImageView createSokolImageView
#if defined(DORIAX_EDITOR)
VkResult createSokolImage(VkDevice device, const VkImageCreateInfo* createInfo,
                          const VkAllocationCallbacks* allocator, VkImage* image);
void destroySokolImageView(VkDevice device, VkImageView view,
                           const VkAllocationCallbacks* allocator);
void (*viewDestroyHook)(const void* view) = nullptr;
#define vkCreateImage createSokolImage
#define vkDestroyImageView destroySokolImageView
#endif
}

#include "../../libs/sokol/sokol.cpp"

#undef vkCreateImageView
#if defined(DORIAX_EDITOR)
#undef vkCreateImage
#undef vkDestroyImageView

namespace {
VkResult createSokolImage(VkDevice device, const VkImageCreateInfo* createInfo,
                          const VkAllocationCallbacks* allocator, VkImage* image){
    // Editor thumbnails copy render targets out of the image.
    VkImageCreateInfo info = *createInfo;
    if (info.usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT)
        info.usage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    return vkCreateImage(device, &info, allocator, image);
}

// The editor hands views to ImGui, whose frames sokol's fences do not cover
void destroySokolImageView(VkDevice device, VkImageView view,
                           const VkAllocationCallbacks* allocator){
    if (viewDestroyHook) viewDestroyHook(reinterpret_cast<const void*>(view));
    vkDestroyImageView(device, view, allocator);
}
}
#endif
#endif

using namespace doriax;

namespace {
    using SamplerKey = std::array<uint32_t, 11>;

    // Vulkan promises only 4000, so textures sampled alike share one.
    // Kept until the context ends, as textures are copied with their handles.
    std::map<SamplerKey, sg_sampler>& getSharedSamplers(){
        static auto* shared = new std::map<SamplerKey, sg_sampler>();
        return *shared;
    }

    // every field sokol reads, one after the other
    SamplerKey getSamplerKey(const sg_sampler_desc& desc){
        SamplerKey key;
        static_assert(offsetof(sg_sampler_desc, min_filter) + sizeof(key) ==
                      offsetof(sg_sampler_desc, max_anisotropy) + sizeof(desc.max_anisotropy), "sg_sampler_desc changed");
        std::memcpy(key.data(), reinterpret_cast<const char*>(&desc) + offsetof(sg_sampler_desc, min_filter), sizeof(key));
        return key;
    }
}

void SokolTexture::clearSharedSamplers(){
    getSharedSamplers().clear();
}

void SokolTexture::makeSampler(const sg_sampler_desc& desc){
    ownSampler = Engine::isAsyncThread();
    if (ownSampler){
        sampler = SokolCmdQueue::add_command_make_sampler(desc);
        return;
    }

    sg_sampler& shared = getSharedSamplers()[getSamplerKey(desc)];
    if (sg_query_sampler_state(shared) != SG_RESOURCESTATE_VALID)
        shared = sg_make_sampler(desc);
    sampler = shared;
}

const void* SokolTexture::getVulkanView(sg_view view) {
#if defined(DORIAX_EDITOR) && defined(SOKOL_VULKAN)
    const _sg_view_t* resource = _sg_lookup_view(view.id);
    return resource ? reinterpret_cast<const void*>(resource->vk.img_view) : nullptr;
#else
    (void)view;
    return nullptr;
#endif
}

const void* SokolTexture::getVulkanImage(sg_image image) {
#if defined(DORIAX_EDITOR) && defined(SOKOL_VULKAN)
    const _sg_image_t* resource = _sg_lookup_image(image.id);
    return resource ? reinterpret_cast<const void*>(resource->vk.img) : nullptr;
#else
    (void)image;
    return nullptr;
#endif
}

SokolTexture::SokolTexture(){
    image.id = SG_INVALID_ID;
    sampler.id = SG_INVALID_ID;
    view.id = SG_INVALID_ID;
    colorFormat = ColorFormat::RGBA;
    mipmaps = false;
}

SokolTexture::SokolTexture(const SokolTexture& rhs) noexcept = default;
SokolTexture& SokolTexture::operator=(const SokolTexture& rhs) noexcept = default;

sg_image_type SokolTexture::getTextureType(TextureType textureType){
    if (textureType == TextureType::TEXTURE_2D){
        return SG_IMAGETYPE_2D;
    }else if (textureType == TextureType::TEXTURE_CUBE){
        return SG_IMAGETYPE_CUBE;
    }else if (textureType == TextureType::TEXTURE_ARRAY){
        return SG_IMAGETYPE_ARRAY;
    }

    return _SG_IMAGETYPE_DEFAULT;
}

sg_filter SokolTexture::getFilter(TextureFilter textureFilter){
    if (textureFilter == TextureFilter::LINEAR){
        return SG_FILTER_LINEAR;
    }else if (textureFilter == TextureFilter::NEAREST){
        return SG_FILTER_NEAREST;
    }else if (textureFilter == TextureFilter::LINEAR_MIPMAP_LINEAR){
        return SG_FILTER_LINEAR;
    }else if (textureFilter == TextureFilter::LINEAR_MIPMAP_NEAREST){
        return SG_FILTER_LINEAR;
    }else if (textureFilter == TextureFilter::NEAREST_MIPMAP_NEAREST){
        return SG_FILTER_NEAREST;
    }else if (textureFilter == TextureFilter::NEAREST_MIPMAP_LINEAR){
        return SG_FILTER_NEAREST;
    }else if (textureFilter == TextureFilter::LINEAR_MIPMAP_ANISOTROPIC){
        return SG_FILTER_LINEAR;
    }

    return _SG_FILTER_DEFAULT;
}

sg_filter SokolTexture::getFilterMipmap(TextureFilter textureFilter){
    if (textureFilter == TextureFilter::LINEAR_MIPMAP_LINEAR || textureFilter == TextureFilter::LINEAR_MIPMAP_ANISOTROPIC){
        return SG_FILTER_LINEAR;
    }else if (textureFilter == TextureFilter::LINEAR_MIPMAP_NEAREST){
        return SG_FILTER_NEAREST;
    }else if (textureFilter == TextureFilter::NEAREST_MIPMAP_NEAREST){
        return SG_FILTER_NEAREST;
    }else if (textureFilter == TextureFilter::NEAREST_MIPMAP_LINEAR){
        return SG_FILTER_LINEAR;
    }

    return _SG_FILTER_DEFAULT;
}

// sokol takes more than one sample only with every filter linear
uint32_t SokolTexture::getMaxAnisotropy(TextureFilter minFilter, TextureFilter magFilter){
    if (minFilter == TextureFilter::LINEAR_MIPMAP_ANISOTROPIC && getFilter(magFilter) == SG_FILTER_LINEAR){
        return (uint32_t)Engine::getMaxAnisotropy();
    }

    return 1;
}

sg_wrap SokolTexture::getWrap(TextureWrap textureWrap){
    if (textureWrap == TextureWrap::REPEAT){
        return SG_WRAP_REPEAT;
    }else if (textureWrap == TextureWrap::MIRRORED_REPEAT){
        return SG_WRAP_MIRRORED_REPEAT;
    }else if (textureWrap == TextureWrap::CLAMP_TO_EDGE){
        return SG_WRAP_CLAMP_TO_EDGE;
    }else if (textureWrap == TextureWrap::CLAMP_TO_BORDER){
        return SG_WRAP_CLAMP_TO_BORDER;
    }

    return _SG_WRAP_DEFAULT;
}

void SokolTexture::cleanupMipmapTexture(void* data){
    free(data);
}

static bool getImageFormat(ColorFormat colorFormat, sg_pixel_format& pixelFormat){
    switch (colorFormat){
        case ColorFormat::RGBA: pixelFormat = SG_PIXELFORMAT_RGBA8; return true;
        case ColorFormat::RED: pixelFormat = SG_PIXELFORMAT_R8; return true;
        case ColorFormat::RED16: pixelFormat = SG_PIXELFORMAT_R16; return true;
        case ColorFormat::RGB9E5: pixelFormat = SG_PIXELFORMAT_RGB9E5; return true;
        default: return false;
    }
}

// https://github.com/floooh/sokol/issues/102
// returns the block to free once the image is made
void* SokolTexture::generateMipmaps(sg_image_desc& desc){
    ColorFormat format = ColorFormat::RGBA;

    if (desc.pixel_format == SG_PIXELFORMAT_RGB9E5){
        format = ColorFormat::RGB9E5;
    }else if (desc.pixel_format == SG_PIXELFORMAT_R8){
        format = ColorFormat::RED;
    }else if (desc.pixel_format != SG_PIXELFORMAT_RGBA8 && desc.pixel_format != SG_PIXELFORMAT_BGRA8){
        Log::error("Undefined pixel format to generate mipmaps of %s", desc.label);
        return NULL;
    }

    const int num_slices = (desc.num_slices > 0)? desc.num_slices : 1;
    int num_levels;
    const size_t size = TextureData::getMipmapsSize(desc.width, desc.height, format, num_slices, num_levels);

    unsigned char* levels = (unsigned char*)malloc(size);
    if (!levels) return nullptr;
    memcpy(levels, desc.data.ptr, std::min(desc.data.size, size));
    TextureData::fillMipmaps(levels, desc.width, desc.height, format, num_slices);

    desc.num_mipmaps = num_levels;
    desc.data = {levels, size};
    return levels;
}

// R32F where float textures filter, else R16F, which always does
static void* unorm16ToFloat(sg_image_desc* desc){
    const uint16_t* source = (const uint16_t*)desc->data.ptr;
    const size_t count = desc->data.size / sizeof(uint16_t);

    if (sg_query_pixelformat(SG_PIXELFORMAT_R32F).filter){
        float* target = (float*)malloc(count * sizeof(float));
        for (size_t i = 0; i < count; i++){
            target[i] = source[i] / 65535.0f;
        }
        desc->pixel_format = SG_PIXELFORMAT_R32F;
        desc->data = {target, count * sizeof(float)};
        return target;
    }

    uint16_t* target = (uint16_t*)malloc(count * sizeof(uint16_t));
    for (size_t i = 0; i < count; i++){
        target[i] = meshopt_quantizeHalf(source[i] / 65535.0f);
    }
    desc->pixel_format = SG_PIXELFORMAT_R16F;
    desc->data = {target, count * sizeof(uint16_t)};
    return target;
}

bool SokolTexture::createTexture(
            const std::string& label, int width, int height,
            ColorFormat colorFormat, TextureType type, int numFaces, void* data[], size_t size[], 
            TextureFilter minFilter, TextureFilter magFilter, TextureWrap wrapU, TextureWrap wrapV, bool hasMipmaps, bool inParts){

    sg_sampler_desc sampler_desc = {0};
    sampler_desc.min_filter = getFilter(minFilter);
    sampler_desc.mag_filter = getFilter(magFilter);
    sampler_desc.mipmap_filter = getFilterMipmap(minFilter);
    sampler_desc.max_anisotropy = getMaxAnisotropy(minFilter, magFilter);
    sampler_desc.wrap_u = getWrap(wrapU);
    sampler_desc.wrap_v = getWrap(wrapV);

    mipmaps = sampler_desc.mipmap_filter == SG_FILTER_LINEAR || sampler_desc.mipmap_filter == SG_FILTER_NEAREST;
    makeTexture(label, width, height, colorFormat, type, numFaces, data, size, hasMipmaps, inParts);

    // a failed texture made again keeps its sampler
    if (sampler.id == SG_INVALID_ID)
        makeSampler(sampler_desc);

    if (image.id != SG_INVALID_ID && sampler.id != SG_INVALID_ID && view.id != SG_INVALID_ID)
        return true;

    return false;
}

bool SokolTexture::replaceTexture(
            const std::string& label, int width, int height,
            ColorFormat colorFormat, TextureType type, int numFaces, void* data[], size_t size[], bool hasMipmaps){
    if (!canRemake())
        return false;

    makeTexture(label, width, height, colorFormat, type, numFaces, data, size, hasMipmaps, false);

    return sg_query_view_state(view) == SG_RESOURCESTATE_VALID;
}

void SokolTexture::makeTexture(
            const std::string& label, int width, int height,
            ColorFormat colorFormat, TextureType type, int numFaces, void* data[], size_t size[], bool hasMipmaps, bool inParts){

    // data of another shape came before its last part
    if (uploading){
        destroyImage();
    }

    sg_pixel_format pixelFormat = SG_PIXELFORMAT_RGBA8;
    if (!getImageFormat(colorFormat, pixelFormat)){
        Log::error("Renders only support 8bpp, 16bpp and 32bpp textures");
    }

    sg_image_desc image_desc = {0};
    image_desc.type = getTextureType(type);
    image_desc.width = width;
    image_desc.height = height;
    image_desc.pixel_format = pixelFormat;
    image_desc.num_slices = (type == TextureType::TEXTURE_CUBE)? 6 : ((type == TextureType::TEXTURE_ARRAY)? numFaces : 1);
    image_desc.label = label.c_str();

    // a loading thread made the levels, which follow the only face
    hasMipmaps = hasMipmaps && mipmaps && numFaces == 1;
    size_t firstSize = size[0];
    if (hasMipmaps){
        firstSize = TextureData::getMipmapsSize(width, height, colorFormat, 1, image_desc.num_mipmaps);
    }

    // all faces of a mip level must be in one contiguous memory block, and a
    // queued upload reads it later, when the source can be gone
    unsigned char* combined = NULL;
    if (numFaces > 1 || Engine::isAsyncThread()){
        size_t total_size = firstSize;
        for (int f = 1; f < numFaces; f++){
            total_size += size[f];
        }
        combined = (unsigned char*)malloc(total_size);
        memcpy(combined, data[0], firstSize);
        size_t offset = firstSize;
        for (int f = 1; f < numFaces; f++){
            memcpy(combined + offset, data[f], size[f]);
            offset += size[f];
        }
        image_desc.data.ptr = combined;
        image_desc.data.size = total_size;
    }else{
        image_desc.data.ptr = data[0];
        image_desc.data.size = firstSize;
    }

    // sokol has no unorm16 textures on GLES3 and WebGL
    void* converted = NULL;
    if (pixelFormat == SG_PIXELFORMAT_R16 && !sg_query_pixelformat(SG_PIXELFORMAT_R16).filter){
        converted = unorm16ToFloat(&image_desc);
    }

    // only of data that is sent as it came
    uploading = inParts && !combined && !converted && (!mipmaps || hasMipmaps) && image.id == SG_INVALID_ID &&
                image_desc.data.size > ResourceLoadingBudget::UPLOAD_PART;
    if (uploading){
        uploaded = 0;
        image = sg_alloc_image();
        SokolBuffer::initEmptyImage(image, image_desc);
        createTextureView(image_desc.label);
        uploading = sg_query_image_state(image) != SG_RESOURCESTATE_FAILED;
        return;
    }

    void* levels = (mipmaps && !hasMipmaps) ? generateMipmaps(image_desc) : NULL;
    makeImage(image_desc);
    // must come after image creation: in the synchronous path scheduleCleanup
    // frees immediately, and the data is only consumed inside sg_make_image
    if (levels){
        SystemRender::scheduleCleanup(cleanupMipmapTexture, levels);
    }
    if (combined){
        SystemRender::scheduleCleanup(cleanupMipmapTexture, combined);
    }
    if (converted){
        SystemRender::scheduleCleanup(cleanupMipmapTexture, converted);
    }
}

bool SokolTexture::isUploading(TextureData& data) const{
    return uploading && data.getWidth() == sg_query_image_width(image) && data.getHeight() == sg_query_image_height(image) &&
           int(data.getSize()) == sg_query_surface_pitch(sg_query_image_pixelformat(image), data.getWidth(), data.getHeight(), 1) &&
           (data.hasMipmaps() || !mipmaps);
}

bool SokolTexture::uploadPart(TextureData& data){
    const sg_pixel_format format = sg_query_image_pixelformat(image);
    const int numMipmaps = sg_query_image_num_mipmaps(image);
    size_t room = ResourceLoadingBudget::UPLOAD_PART;
    size_t start = 0; // of the level
    bool sent = false;
    for (int level = 0; level < numMipmaps; level++){
        const int width = std::max(sg_query_image_width(image) >> level, 1);
        const int height = std::max(sg_query_image_height(image) >> level, 1);
        const size_t pitch = sg_query_row_pitch(format, width, 1);
        const size_t end = start + pitch * height;
        if (uploaded < end){
            const int y = int((uploaded - start) / pitch);
            const int rows = int(std::min(size_t(height - y), room / pitch));
            const sg_range bytes = {static_cast<const char*>(data.getData()) + uploaded, rows * pitch};
            if (rows == 0 || !SokolBuffer::writeRows(image, level, y, width, rows, bytes)) return sent;
            uploaded += bytes.size;
            room -= bytes.size;
            sent = true;
            if (uploaded < end) return true;
        }
        start = end;
    }

    uploading = !SokolBuffer::finishImage(image);
    return sent;
}

// remade under the same handles, so bindings see it
void SokolTexture::makeImage(const sg_image_desc& desc){
    if (!canRemake()){
        if (Engine::isAsyncThread()){
            // a failed one is not remade from here, it goes
            destroyImage();
            image = SokolCmdQueue::add_command_make_image(desc);
        }else{
            image = sg_alloc_image();
            SokolBuffer::initImage(image, desc);
        }
        createTextureView(desc.label);
        return;
    }

    sg_view_desc view_desc = {0};
    view_desc.texture.image = image;
    view_desc.label = desc.label;

    sg_uninit_view(view);
    sg_uninit_image(image);
    SokolBuffer::initImage(image, desc);
    sg_init_view(view, &view_desc);
    SokolObject::resetAppliedState();
}

// made on this thread, valid or failed: not one still queued
bool SokolTexture::canRemake(){
    if (storageView.id || Engine::isAsyncThread() || image.id == SG_INVALID_ID || view.id == SG_INVALID_ID || !sg_isvalid())
        return false;

    const sg_resource_state imageState = sg_query_image_state(image);
    const sg_resource_state viewState = sg_query_view_state(view);

    return (imageState == SG_RESOURCESTATE_VALID || imageState == SG_RESOURCESTATE_FAILED) &&
           (viewState == SG_RESOURCESTATE_VALID || viewState == SG_RESOURCESTATE_FAILED);
}

bool SokolTexture::createStreamTexture(const std::string& label, sg_image_desc imageDesc, sg_sampler_desc samplerDesc){
    imageDesc.usage.copy_dst = true;
    imageDesc.label = label.c_str();

    if (Engine::isAsyncThread()){
        image = SokolCmdQueue::add_command_make_image(imageDesc);
    }else{
        image = sg_make_image(imageDesc);
    }
    makeSampler(samplerDesc);
    createTextureView(label.c_str());
    return image.id != SG_INVALID_ID && sampler.id != SG_INVALID_ID && view.id != SG_INVALID_ID;
}

bool SokolTexture::createDynamicTexture(const std::string& label, int width, int height){
    sg_image_desc imageDesc = {};
    imageDesc.width = width;
    imageDesc.height = height;
    imageDesc.pixel_format = SG_PIXELFORMAT_RGBA32F;

    sg_sampler_desc samplerDesc = {};
    samplerDesc.min_filter = samplerDesc.mag_filter = SG_FILTER_NEAREST;
    samplerDesc.wrap_u = samplerDesc.wrap_v = SG_WRAP_CLAMP_TO_EDGE;

    return createStreamTexture(label, imageDesc, samplerDesc);
}

bool SokolTexture::createDynamicTexture(const std::string& label, int width, int height, ColorFormat colorFormat,
            TextureFilter filter, TextureWrap wrap){
    sg_pixel_format pixelFormat;
    if (colorFormat == ColorFormat::RGBA){
        pixelFormat = SG_PIXELFORMAT_RGBA8;
    }else if (colorFormat == ColorFormat::RED){
        pixelFormat = SG_PIXELFORMAT_R8;
    }else{
        Log::error("Dynamic textures only support 8bpp and 32bpp formats");
        return false;
    }

    sg_image_desc imageDesc = {};
    imageDesc.width = width;
    imageDesc.height = height;
    imageDesc.pixel_format = pixelFormat;

    sg_sampler_desc samplerDesc = {};
    samplerDesc.min_filter = samplerDesc.mag_filter = getFilter(filter);
    samplerDesc.wrap_u = samplerDesc.wrap_v = getWrap(wrap);

    return createStreamTexture(label, imageDesc, samplerDesc);
}

bool SokolTexture::createDynamicTextureArray(const std::string& label, int width, int height, int layers, int numMipmaps,
            TextureFilter minFilter, TextureWrap wrap){
    sg_image_desc imageDesc = {};
    imageDesc.type = SG_IMAGETYPE_ARRAY;
    imageDesc.width = width;
    imageDesc.height = height;
    imageDesc.num_slices = layers;
    imageDesc.num_mipmaps = numMipmaps;
    imageDesc.pixel_format = SG_PIXELFORMAT_RGBA16F;

    sg_sampler_desc samplerDesc = {};
    samplerDesc.min_filter = getFilter(minFilter);
    samplerDesc.mag_filter = SG_FILTER_LINEAR;
    samplerDesc.mipmap_filter = getFilterMipmap(minFilter);
    samplerDesc.max_anisotropy = getMaxAnisotropy(minFilter, TextureFilter::LINEAR);
    samplerDesc.wrap_u = samplerDesc.wrap_v = getWrap(wrap);

    return createStreamTexture(label, imageDesc, samplerDesc);
}

void SokolTexture::updateTexture(const void* data, size_t size){
    if (storageView.id || image.id == SG_INVALID_ID || !data || size == 0)
        return;

    sg_range imageData = {data, size};
    if (Engine::isAsyncThread()){
        SokolCmdQueue::add_command_update_image(image, imageData);
    }else{
        SokolBuffer::upload(image, imageData);
        SokolObject::resetAppliedState();
    }
}

bool SokolTexture::createTextureCubeWithMips(
            const std::string& label, int width,
            ColorFormat colorFormat, int numMipmaps, void* data[], size_t size[],
            TextureFilter minFilter, TextureFilter magFilter, TextureWrap wrapU, TextureWrap wrapV){

    sg_pixel_format pixelFormat;
    if (!getImageFormat(colorFormat, pixelFormat) || pixelFormat == SG_PIXELFORMAT_R16){
        Log::error("Renders only support 8bpp and 32bpp textures");
        return false;
    }

    if (numMipmaps > maxMipLevels){
        Log::error("Cubemap %s has more mipmaps than supported", label.c_str());
        return false;
    }

    sg_image_desc image_desc = {0};
    image_desc.type = SG_IMAGETYPE_CUBE;
    image_desc.width = width;
    image_desc.height = width;
    image_desc.pixel_format = pixelFormat;
    image_desc.num_slices = 6;
    image_desc.num_mipmaps = numMipmaps;
    image_desc.label = label.c_str();

    size_t bytes = 0;
    for (int level = 0; level < numMipmaps; level++) bytes += size[level];
    auto* levels = static_cast<unsigned char*>(malloc(bytes));
    if (!levels) return false;
    image_desc.data = {levels, bytes};
    size_t offset = 0;
    for (int level = 0; level < numMipmaps; level++){
        memcpy(levels + offset, data[level], size[level]);
        offset += size[level];
    }

    sg_sampler_desc sampler_desc = {0};
    sampler_desc.min_filter = getFilter(minFilter);
    sampler_desc.mag_filter = getFilter(magFilter);
    sampler_desc.mipmap_filter = getFilterMipmap(minFilter);
    sampler_desc.max_anisotropy = getMaxAnisotropy(minFilter, magFilter);
    sampler_desc.wrap_u = getWrap(wrapU);
    sampler_desc.wrap_v = getWrap(wrapV);

    if (Engine::isAsyncThread()){
        image = SokolCmdQueue::add_command_make_image(image_desc);
    }else{
        image = sg_alloc_image();
        SokolBuffer::initImage(image, image_desc);
    }
    makeSampler(sampler_desc);

    SystemRender::scheduleCleanup(cleanupMipmapTexture, levels);
    createTextureView(label.c_str());

    if (image.id != SG_INVALID_ID && sampler.id != SG_INVALID_ID && view.id != SG_INVALID_ID)
        return true;

    return false;
}

void SokolTexture::createTextureView(const char* label){
    if (image.id == SG_INVALID_ID){
        view.id = SG_INVALID_ID;
        return;
    }

    sg_view_desc view_desc = {0};
    view_desc.texture.image = image;
    view_desc.label = label;

    if (Engine::isAsyncThread()){
        view = SokolCmdQueue::add_command_make_view(view_desc);
    }else{
        view = sg_make_view(view_desc);
    }
}

sg_pixel_format SokolTexture::getRenderTargetFormat(ColorFormat format){
    switch (format){
        case ColorFormat::R32F: return SG_PIXELFORMAT_R32F;
        case ColorFormat::RED: return SG_PIXELFORMAT_R8;
        case ColorFormat::RGBA16F: return SG_PIXELFORMAT_RGBA16F;
        default: return SG_PIXELFORMAT_RGBA8;
    }
}

bool SokolTexture::supportsStorageImage(ColorFormat format, bool readWrite){
    if (Engine::isAsyncThread() || !sg_isvalid() || !sg_query_features().compute ||
        (format != ColorFormat::RGBA && format != ColorFormat::RGBA16F && format != ColorFormat::R32F))
        return false;
    const auto info = sg_query_pixelformat(getRenderTargetFormat(format));
    return info.sample && info.write && (!readWrite || info.read);
}

bool SokolTexture::createStorageImage(const std::string& label, int width, int height, ColorFormat format, TextureType type, int depth){
    if (image.id != SG_INVALID_ID || !supportsStorageImage(format, false) ||
        (type != TextureType::TEXTURE_2D && type != TextureType::TEXTURE_3D) || (type == TextureType::TEXTURE_2D && depth != 1))
        return false;
    const auto limits = sg_query_limits();
    const bool volume = type == TextureType::TEXTURE_3D;
    const int limit = volume ? limits.max_image_size_3d : limits.max_image_size_2d;
    if (width <= 0 || height <= 0 || depth <= 0 || width > limit || height > limit || depth > limit)
        return false;

#if defined(SOKOL_GLCORE) && defined(_WIN32)
    if (volume){
        PROC proc = wglGetProcAddress("glBindImageTexture");
        if (!proc || proc == reinterpret_cast<PROC>(1) || proc == reinterpret_cast<PROC>(2) ||
            proc == reinterpret_cast<PROC>(3) || proc == reinterpret_cast<PROC>(-1))
            return false;
        bindImageTexture = reinterpret_cast<BindImageTexture>(proc);
    }
#endif
    sg_image_desc desc = {};
    desc.type = volume ? SG_IMAGETYPE_3D : SG_IMAGETYPE_2D;
    desc.num_slices = depth;
    desc.usage.storage_image = true;
    desc.width = width;
    desc.height = height;
    desc.pixel_format = getRenderTargetFormat(format);
    desc.label = label.c_str();
    image = sg_make_image(desc);
    if (!isCreated()){
        destroyTexture();
        return false;
    }

    // A texture view is sampled by drawing passes. Compute uses a separate writable view.
    createTextureView(label.c_str());
    sg_view_desc writable = {};
    writable.storage_image.image = image;
    writable.label = label.c_str();
#if defined(SOKOL_VULKAN)
    creatingStorageVolume = volume;
#endif
    storageView = sg_make_view(writable);
#if defined(SOKOL_VULKAN)
    creatingStorageVolume = false;
#elif defined(SOKOL_D3D11)
    // Sokol's storage UAV covers one depth slice. A default UAV spans the entire mip.
    if (volume){
        auto* device = (ID3D11Device*)sg_d3d11_device();
        auto* resource = (ID3D11Resource*)sg_d3d11_query_image_info(image).res;
        ID3D11UnorderedAccessView* uav = nullptr;
        if (FAILED(device->CreateUnorderedAccessView(resource, nullptr, &uav))){
            destroyTexture();
            return false;
        }
        volumeUav.reset(uav, [](ID3D11UnorderedAccessView* v){ v->Release(); });
    }
#endif
    sg_sampler_desc sampling = {};
    // Portable R32F shaders use a nonfiltering sampler even on devices that support linear filtering.
    const bool linear = format != ColorFormat::R32F && sg_query_pixelformat(desc.pixel_format).filter;
    sampling.min_filter = sampling.mag_filter = linear ? SG_FILTER_LINEAR : SG_FILTER_NEAREST;
    sampling.wrap_u = sampling.wrap_v = sampling.wrap_w = SG_WRAP_CLAMP_TO_EDGE;
    makeSampler(sampling);
    if (sg_query_view_state(view) != SG_RESOURCESTATE_VALID || sg_query_view_state(storageView) != SG_RESOURCESTATE_VALID ||
        sg_query_sampler_state(sampler) != SG_RESOURCESTATE_VALID){
        destroyTexture();
        return false;
    }
    colorFormat = format;
    mipmaps = false;
    return true;
}

// Sokol binds a single slice on GL and D3D11. Override that binding after
// sg_apply_bindings so image3D can address every depth slice in the dispatch.
void SokolTexture::bindStorageVolume(unsigned int binding, bool writeonly) const{
#if (defined(SOKOL_GLCORE) && !defined(__APPLE__)) || (defined(SOKOL_GLES3) && !defined(__EMSCRIPTEN__) && !defined(__APPLE__))
#if defined(_WIN32)
    if (!bindImageTexture) return;
#else
    auto bindImageTexture = glBindImageTexture;
#endif
    const GLenum format = colorFormat == ColorFormat::RGBA16F ? GL_RGBA16F :
                          colorFormat == ColorFormat::R32F ? GL_R32F : GL_RGBA8;
    bindImageTexture(binding, getGLHandler(), 0, GL_TRUE, 0, writeonly ? GL_WRITE_ONLY : GL_READ_WRITE, format);
#elif defined(SOKOL_D3D11)
    (void)writeonly;
    auto* context = (ID3D11DeviceContext*)sg_d3d11_device_context();
    auto* uav = static_cast<ID3D11UnorderedAccessView*>(volumeUav.get());
    if (context && uav) context->CSSetUnorderedAccessViews(binding, 1, &uav, nullptr);
#else
    (void)binding;
    (void)writeonly;
#endif
}

bool SokolTexture::createFramebufferTexture(
            TextureType type, bool depth, bool shadowMap, int width, int height,
            TextureFilter minFilter, TextureFilter magFilter, TextureWrap wrapU, TextureWrap wrapV,
            ColorFormat colorFormat, int numMipmaps){
    sg_image_desc img_desc = {0};
    if (depth){
        img_desc.usage.depth_stencil_attachment = true;
    }else{
        img_desc.usage.color_attachment = true;
    }
    img_desc.type = getTextureType(type);
    img_desc.width = width;
    img_desc.height = height;
    img_desc.num_slices = (type == TextureType::TEXTURE_CUBE)? 6 : 1;
    img_desc.num_mipmaps = numMipmaps;

    sg_sampler_desc sampler_desc = {0};
    sampler_desc.min_filter = getFilter(minFilter);
    sampler_desc.mag_filter = getFilter(magFilter);
    sampler_desc.mipmap_filter = getFilterMipmap(minFilter);
    sampler_desc.max_anisotropy = getMaxAnisotropy(minFilter, magFilter);
    sampler_desc.wrap_u = getWrap(wrapU);
    sampler_desc.wrap_v = getWrap(wrapV);
    if (shadowMap){
        // Over sampling - https://learnopengl.com/Advanced-Lighting/Shadows/Shadow-Mapping
        sampler_desc.border_color = SG_BORDERCOLOR_OPAQUE_WHITE;
        if (depth){
            sampler_desc.compare = SG_COMPAREFUNC_LESS_EQUAL;
        }
    }

    //if not set Sokol gets default from sg_desc.context.sample_count
    img_desc.sample_count = 1;

    if (depth){
        img_desc.pixel_format = SG_PIXELFORMAT_DEPTH;
        img_desc.label = "framebuffer-depth-image";
    } else {
        img_desc.pixel_format = getRenderTargetFormat(colorFormat);
        img_desc.label = "framebuffer-color-image";
        this->colorFormat = colorFormat;
    }

    if (Engine::isAsyncThread()){
        image = SokolCmdQueue::add_command_make_image(img_desc);
    }else{
        image = sg_make_image(img_desc);
    }

    makeSampler(sampler_desc);
    createTextureView(img_desc.label);

    if (image.id != SG_INVALID_ID && sampler.id != SG_INVALID_ID && view.id != SG_INVALID_ID)
        return true;

    return false;
}

// the view and the image, the sampler stays
void SokolTexture::destroyImage(){
#if defined(_WIN32)
    volumeUav.reset();
#endif
    if (storageView.id && sg_isvalid()){
        if (Engine::isAsyncThread())
            SokolCmdQueue::add_command_destroy_view(storageView);
        else
            sg_destroy_view(storageView);
    }
    storageView.id = SG_INVALID_ID;
    if (view.id != SG_INVALID_ID && sg_isvalid()){
        if (Engine::isAsyncThread()){
            SokolCmdQueue::add_command_destroy_view(view);
        }else{
            sg_destroy_view(view);
        }
    }
    if (image.id != SG_INVALID_ID && sg_isvalid()){
        if (Engine::isAsyncThread()){
            SokolCmdQueue::add_command_destroy_image(image);
        }else{
            sg_destroy_image(image);
        }
    }

    image.id = SG_INVALID_ID;
    view.id = SG_INVALID_ID;
    uploading = false;
}

void SokolTexture::destroyTexture(){
    destroyImage();
    if (ownSampler && sampler.id != SG_INVALID_ID && sg_isvalid()){
        if (Engine::isAsyncThread()){
            SokolCmdQueue::add_command_destroy_sampler(sampler);
        }else{
            sg_destroy_sampler(sampler);
        }
    }

    sampler.id = SG_INVALID_ID;
    colorFormat = ColorFormat::RGBA;
}

uint32_t SokolTexture::getGLHandler() const{
    if (image.id != SG_INVALID_ID && sg_isvalid()){
        sg_gl_image_info info = sg_gl_query_image_info(image);

        return info.tex[info.active_slot];
    }

    return 0;
}

const void* SokolTexture::getMetalHandler() const{
    if (image.id != SG_INVALID_ID && sg_isvalid()){
        sg_mtl_image_info info = sg_mtl_query_image_info(image);

        return info.tex[info.active_slot];
    }

    return nullptr;
}

const void* SokolTexture::getD3D11Handler() const{
    if (image.id != SG_INVALID_ID && sg_isvalid()){
        sg_d3d11_image_info info = sg_d3d11_query_image_info(image);

        return info.res;
    }

    return nullptr;
}

const void* SokolTexture::getVulkanHandler() const{
    if (view.id != SG_INVALID_ID && sg_isvalid()){
        return getVulkanView(view);
    }

    return nullptr;
}

const void* SokolTexture::getVulkanImageHandler() const{
    if (image.id != SG_INVALID_ID && sg_isvalid()){
        return getVulkanImage(image);
    }

    return nullptr;
}

uint32_t SokolTexture::getViewId() const{
    return view.id;
}

void SokolTexture::setVulkanViewDestroyHook(void (*hook)(const void* view)){
#if defined(DORIAX_EDITOR) && defined(SOKOL_VULKAN)
    viewDestroyHook = hook;
#else
    (void)hook;
#endif
}

bool SokolTexture::isViewValid(uint32_t viewId){
    if (viewId == SG_INVALID_ID || !sg_isvalid()) return false;
    return sg_query_view_state({viewId}) == SG_RESOURCESTATE_VALID;
}

ColorFormat SokolTexture::getColorFormat() const{
    return colorFormat;
}

bool SokolTexture::isCreated(){
    if (image.id != SG_INVALID_ID && !uploading && sg_isvalid()) {
        return sg_query_image_state(image) == SG_RESOURCESTATE_VALID;
    }

    return false;
}

sg_image SokolTexture::get(){
    return image;
}

sg_sampler SokolTexture::getSampler(){
    return sampler;
}

sg_view SokolTexture::getView(){
    return view;
}
