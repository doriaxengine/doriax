// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#ifndef TextureRender_h
#define TextureRender_h

#include "Render.h"
#include "sokol/SokolTexture.h"
#include <atomic>

namespace doriax {

    class DORIAX_API TextureRender{

    public:
        //***Backend***
        SokolTexture backend;
        //***

        // textures that only keep it on screen while they load another
        std::atomic<int> showing{0};

        TextureRender();
        TextureRender(const TextureRender& rhs) noexcept;
        TextureRender& operator=(const TextureRender& rhs) noexcept;

        virtual ~TextureRender();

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
                ColorFormat colorFormat, TextureType type, int numFaces, void* data[], size_t size[], bool hasMipmaps = false);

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
        bool createStorageImage(const std::string& label, int width, int height, ColorFormat format);
        bool createStorageImage3D(const std::string& label, int width, int height, int depth, ColorFormat format);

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
        static void setVulkanViewDestroyHook(void (*hook)(const void* view));

        bool isCreated();
        ColorFormat getColorFormat();

        // of the data it was created from, which can be released by now
        void setTransparent(bool transparent);
        bool isTransparent() const;

    private:
        bool transparent = false;
    };
}


#endif /* TextureRender_h */
