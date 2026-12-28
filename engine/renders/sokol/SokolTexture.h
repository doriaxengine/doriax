// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#ifndef SokolTexture_h
#define SokolTexture_h

#include "render/Render.h"
#include "sokol_gfx.h"
#include <string>
#include <memory>

namespace doriax{
    class TextureData;

    class SokolTexture{

    private:
        sg_image image;
        sg_sampler sampler;
        sg_view view;
        sg_view storageView = {};
        bool ownSampler = false; // made on another thread, not shared
#if defined(_WIN32)
        std::shared_ptr<void> volumeUav;
#endif
        ColorFormat colorFormat; // of a render target
        bool mipmaps;
        bool uploading = false; // in parts, not created until the last one
        size_t uploaded = 0;

        sg_image_type getTextureType(TextureType textureType);
        sg_filter getFilter(TextureFilter textureFilter);
        sg_filter getFilterMipmap(TextureFilter textureFilter);
        uint32_t getMaxAnisotropy(TextureFilter minFilter, TextureFilter magFilter);
        sg_wrap getWrap(TextureWrap textureWrap);

        void* generateMipmaps(sg_image_desc& desc);
        void makeTexture(
                    const std::string& label, int width, int height,
                    ColorFormat colorFormat, TextureType type, int numFaces, void* data[], size_t size[], bool hasMipmaps, bool inParts);
        void makeImage(const sg_image_desc& desc);
        bool canRemake();
        void destroyImage();
        void createTextureView(const char* label);
        void makeSampler(const sg_sampler_desc& desc);
        bool createStreamTexture(const std::string& label, sg_image_desc imageDesc, sg_sampler_desc samplerDesc);

        static const void* getVulkanView(sg_view view);
        static const void* getVulkanImage(sg_image image);
        static void cleanupMipmapTexture(void* data);

    public:
        static sg_pixel_format getRenderTargetFormat(ColorFormat format);
        static void clearSharedSamplers();

        SokolTexture();
        SokolTexture(const SokolTexture& rhs) noexcept;
        SokolTexture& operator=(const SokolTexture& rhs) noexcept;

        // with hasMipmaps the smaller levels already follow the image in its data
        // with inParts a large one is left for uploadPart()
        bool createTexture(
                    const std::string& label, int width, int height,
                    ColorFormat colorFormat, TextureType type, int numFaces, void* data[], size_t size[],
                    TextureFilter minFilter, TextureFilter magFilter, TextureWrap wrapU, TextureWrap wrapV, bool hasMipmaps = false, bool inParts = false);
        // pixels read again go on with it when they have the same shape
        bool isUploading(TextureData& data) const;
        // false when the frame takes no more
        bool uploadPart(TextureData& data);
        // new pixels under the same handles and sampler
        bool replaceTexture(
                    const std::string& label, int width, int height,
                    ColorFormat colorFormat, TextureType type, int numFaces, void* data[], size_t size[], bool hasMipmaps);

        // creates a cubemap with custom (pre-filtered) mipmap data,
        // data[level] must contain all 6 faces in one contiguous block
        bool createTextureCubeWithMips(
                    const std::string& label, int width,
                    ColorFormat colorFormat, int numMipmaps, void* data[], size_t size[],
                    TextureFilter minFilter, TextureFilter magFilter, TextureWrap wrapU, TextureWrap wrapV);

        bool createFramebufferTexture(
                    TextureType type, bool depth, bool shadowMap, int width, int height,
                    TextureFilter minFilter, TextureFilter magFilter, TextureWrap wrapU, TextureWrap wrapV,
                    ColorFormat colorFormat = ColorFormat::RGBA, int numMipmaps = 1);

        // A single-mip 2D or 3D image, writable in compute and sampleable in later passes.
        static bool supportsStorageImage(ColorFormat format, bool readWrite = false);
        bool createStorageImage(const std::string& label, int width, int height, ColorFormat format,
                                TextureType type = TextureType::TEXTURE_2D, int depth = 1);
        void bindStorageVolume(unsigned int binding, bool writeonly) const;

        bool createDynamicTexture(const std::string& label, int width, int height);
        bool createDynamicTexture(const std::string& label, int width, int height, ColorFormat colorFormat,
                    TextureFilter filter, TextureWrap wrap);
        // RGBA16F, updated level by level
        bool createDynamicTextureArray(const std::string& label, int width, int height, int layers, int numMipmaps,
                    TextureFilter minFilter, TextureWrap wrap);
        void updateTexture(const void* data, size_t size);

        void destroyTexture();

        uint32_t getGLHandler() const;
        const void* getMetalHandler() const;
        const void* getD3D11Handler() const;
        const void* getVulkanHandler() const;
        const void* getVulkanImageHandler() const;

        uint32_t getViewId() const;
        static bool isViewValid(uint32_t viewId);
        // Editor on Vulkan: called right before sokol destroys an image view
        static void setVulkanViewDestroyHook(void (*hook)(const void* view));

        bool isCreated();
        ColorFormat getColorFormat() const;

        sg_image get();
        sg_sampler getSampler();
        sg_view getView();
        sg_view getStorageView() const { return storageView; }
    };
}

#endif /* SokolTexture_h */
