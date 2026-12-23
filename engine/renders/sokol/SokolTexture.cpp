// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#include "SokolTexture.h"
#include "SokolBuffer.h"

static constexpr int maxMipLevels = 16;
#include "Log.h"
#include "SokolCmdQueue.h"
#include "SokolObject.h"
#include "render/SystemRender.h"
#include "texture/HDRImage.h"
#include "Engine.h"

#include <cstring>
#include <cstdlib>

#include "meshoptimizer.h"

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

// each pixel is the average of two by two of the source
template<int channels>
static void halveImage(const unsigned char* source, int source_width, int source_height, unsigned char* target, int width, int height){
    const size_t right = source_width > 1 ? channels : 0;
    const size_t below = source_height > 1 ? size_t(source_width) * channels : 0;
    for (int y = 0; y < height; ++y){
        const unsigned char* pixel = source + size_t(y) * 2 * source_width * channels;
        for (int x = 0; x < width; ++x){
            for (int c = 0; c < channels; ++c)
                target[c] = (pixel[c] + pixel[c + right] + pixel[c + below] + pixel[c + right + below]) / 4;
            pixel += 2 * channels;
            target += channels;
        }
    }
}

// of RGB9E5 pixels, in linear color
static void halveHDRImage(const uint32_t* source, int source_width, int source_height, uint32_t* target, int width, int height){
    const size_t right = source_width > 1 ? 1 : 0;
    const size_t below = source_height > 1 ? source_width : 0;
    for (int y = 0; y < height; ++y){
        const uint32_t* pixel = source + size_t(y) * 2 * source_width;
        for (int x = 0; x < width; ++x){
            float sum[3] = {0.0f, 0.0f, 0.0f};
            for (uint32_t each : {pixel[0], pixel[right], pixel[below], pixel[right + below]}){
                float color[3];
                HDRImage::unpack(each, color);
                for (int c = 0; c < 3; ++c)
                    sum[c] += color[c] * 0.25f;
            }
            *target++ = HDRImage::pack(sum);
            pixel += 2;
        }
    }
}

// https://github.com/floooh/sokol/issues/102
// mip-level data layout: all slices (cube faces) of a level in one contiguous block
// returns the block to free once the image is made
void* SokolTexture::generateMipmaps(sg_image_desc& desc){
    unsigned pixel_size = 0;

    if (desc.pixel_format == SG_PIXELFORMAT_RGBA8){
        pixel_size = 4;
    }else if (desc.pixel_format == SG_PIXELFORMAT_BGRA8){
        pixel_size = 4;
    }else if (desc.pixel_format == SG_PIXELFORMAT_RGB9E5){
        pixel_size = 4;
    }else if (desc.pixel_format == SG_PIXELFORMAT_R8){
        pixel_size = 1;
    }else{
        Log::error("Undefined pixel format to generate mipmaps of %s", desc.label);
        return NULL;
    }

    int num_slices = (desc.num_slices > 0)? desc.num_slices : 1;

    int total_size = 0;
    {
        int w = desc.width;
        int h = desc.height;
        for (int level = 1; level < maxMipLevels; ++level) {
            if (w == 1 && h == 1)
                break;

            w /= 2;
            h /= 2;

            if (w < 1)
                w = 1;

            if (h < 1)
                h = 1;

            total_size += (w * h * num_slices * pixel_size);
        }
    }

    unsigned char *big_target = (unsigned char *)malloc(desc.data.size + total_size);
    if (!big_target) return nullptr;
    memcpy(big_target, desc.data.ptr, desc.data.size);
    unsigned char *target = big_target + desc.data.size;

    const unsigned char* source = (const unsigned char*)desc.data.ptr;
    int source_width = desc.width;
    int source_height = desc.height;

    for (int level = 1; level < maxMipLevels; ++level) {
        if (!source)
            break;

        if (source_width == 1 && source_height == 1)
            break;

        int target_width = source_width / 2;
        int target_height = source_height / 2;

        if (target_width < 1)
            target_width = 1;

        if (target_height < 1)
            target_height = 1;

        unsigned level_size = target_width * target_height * num_slices * pixel_size;

        for (int slice = 0; slice < num_slices; ++slice) {
            const unsigned char* srcslice = source + (slice * source_width * source_height * pixel_size);
            unsigned char* miptarget = target + (slice * target_width * target_height * pixel_size);

            if (desc.pixel_format == SG_PIXELFORMAT_RGB9E5)
                halveHDRImage((const uint32_t*)srcslice, source_width, source_height, (uint32_t*)miptarget, target_width, target_height);
            else if (pixel_size == 4)
                halveImage<4>(srcslice, source_width, source_height, miptarget, target_width, target_height);
            else
                halveImage<1>(srcslice, source_width, source_height, miptarget, target_width, target_height);
        }

        source = target;
        target += level_size;
        source_width = target_width;
        source_height = target_height;

        if (desc.num_mipmaps <= level)
            desc.num_mipmaps = level + 1;
    }

    desc.data = {big_target, size_t(target - big_target)};
    return big_target;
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
            TextureFilter minFilter, TextureFilter magFilter, TextureWrap wrapU, TextureWrap wrapV){

    sg_sampler_desc sampler_desc = {0};
    sampler_desc.min_filter = getFilter(minFilter);
    sampler_desc.mag_filter = getFilter(magFilter);
    sampler_desc.mipmap_filter = getFilterMipmap(minFilter);
    sampler_desc.max_anisotropy = getMaxAnisotropy(minFilter, magFilter);
    sampler_desc.wrap_u = getWrap(wrapU);
    sampler_desc.wrap_v = getWrap(wrapV);

    mipmaps = sampler_desc.mipmap_filter == SG_FILTER_LINEAR || sampler_desc.mipmap_filter == SG_FILTER_NEAREST;
    makeTexture(label, width, height, colorFormat, type, numFaces, data, size);

    // a failed texture made again keeps its sampler
    if (sampler.id == SG_INVALID_ID){
        if (Engine::isAsyncThread()){
            sampler = SokolCmdQueue::add_command_make_sampler(sampler_desc);
        }else{
            sampler = sg_make_sampler(sampler_desc);
        }
    }

    if (image.id != SG_INVALID_ID && sampler.id != SG_INVALID_ID && view.id != SG_INVALID_ID)
        return true;

    return false;
}

bool SokolTexture::replaceTexture(
            const std::string& label, int width, int height,
            ColorFormat colorFormat, TextureType type, int numFaces, void* data[], size_t size[]){
    if (!canRemake())
        return false;

    makeTexture(label, width, height, colorFormat, type, numFaces, data, size);

    return sg_query_view_state(view) == SG_RESOURCESTATE_VALID;
}

void SokolTexture::makeTexture(
            const std::string& label, int width, int height,
            ColorFormat colorFormat, TextureType type, int numFaces, void* data[], size_t size[]){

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

    // all faces of a mip level must be in one contiguous memory block, and a
    // queued upload reads it later, when the source can be gone
    unsigned char* combined = NULL;
    if (numFaces > 1 || Engine::isAsyncThread()){
        size_t total_size = 0;
        for (int f = 0; f < numFaces; f++){
            total_size += size[f];
        }
        combined = (unsigned char*)malloc(total_size);
        size_t offset = 0;
        for (int f = 0; f < numFaces; f++){
            memcpy(combined + offset, data[f], size[f]);
            offset += size[f];
        }
        image_desc.data.ptr = combined;
        image_desc.data.size = total_size;
    }else{
        image_desc.data.ptr = data[0];
        image_desc.data.size = size[0];
    }

    // sokol has no unorm16 textures on GLES3 and WebGL
    void* converted = NULL;
    if (pixelFormat == SG_PIXELFORMAT_R16 && !sg_query_pixelformat(SG_PIXELFORMAT_R16).filter){
        converted = unorm16ToFloat(&image_desc);
    }

    void* levels = mipmaps ? generateMipmaps(image_desc) : NULL;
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
        sampler = SokolCmdQueue::add_command_make_sampler(samplerDesc);
    }else{
        image = sg_make_image(imageDesc);
        sampler = sg_make_sampler(samplerDesc);
    }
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
        sampler = SokolCmdQueue::add_command_make_sampler(sampler_desc);
    }else{
        image = sg_alloc_image();
        SokolBuffer::initImage(image, image_desc);
        sampler = sg_make_sampler(sampler_desc);
    }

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
    sampler = sg_make_sampler(sampling);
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
        sampler = SokolCmdQueue::add_command_make_sampler(sampler_desc);
    }else{
        image = sg_make_image(img_desc);
        sampler = sg_make_sampler(sampler_desc);
    }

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
}

void SokolTexture::destroyTexture(){
    destroyImage();
    if (sampler.id != SG_INVALID_ID && sg_isvalid()){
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
    if (image.id != SG_INVALID_ID && sg_isvalid()) {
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
