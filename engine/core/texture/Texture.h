// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#ifndef TEXTURE_H
#define TEXTURE_H

#include "render/TextureRender.h"
#include "texture/Framebuffer.h"
#include "texture/TextureData.h"
#include "pool/TexturePool.h"
#include "pool/TextureDataPool.h"
#include <string>
#include <memory>
#include <vector>

namespace doriax{

    class DORIAX_API Texture{
        private:
            static bool hasTexturePixels(const std::shared_ptr<std::array<TextureData,6>>& data, size_t numFaces);
            // a 2D texture from a file, its pixels only on the GPU
            static bool canReloadFile(const std::string& id, const TextureFiles& files);
            static std::string buildCubeTextureId(const std::string paths[6]);

            std::string buildPathTextureId() const;

            std::shared_ptr<TextureRender> render = NULL;
            std::shared_ptr<TextureRender> shown; // of the last source, while a new one loads
            Framebuffer* framebuffer;
            unsigned long lastFramebufferVersion = 0;

            TextureType type;
            std::string id;

            std::string paths[6];
            std::shared_ptr<std::array<TextureData,6>> data = NULL;

            size_t numFaces;

            bool loadFromPath;
            bool releaseDataAfterLoad;
            bool needLoad;

            //render properties
            TextureFilter minFilter;
            TextureFilter magFilter;
            TextureWrap wrapU;
            TextureWrap wrapV;

            // rasterization scale for SVG sources (1.0 = natural size); ignored for rasters
            float svgScale;

            // see TextureData::fixAlphaBorder, only for files
            TextureAlphaBorder alphaBorder;
            // what AUTO means here, set by the system that draws the texture
            bool alphaBorderAuto;
            bool heightMap = false;

            void reloadAlphaBorder(bool wasFixed);
            void takePooledRender();
            void changeSource();
            void takeRender();

        public:
            Texture();
            Texture(const std::string& path);
            Texture(const std::string& id, TextureData data);
            Texture(Framebuffer* framebuffer);
            Texture(TextureWrap wrapU, TextureWrap wrapV);

            // Keep the red channel of 16-bit terrain sources at full precision.
            void setHeightMapMode(bool enabled);
            bool isHeightMapMode() const { return heightMap; }
            void setPath(const std::string& path);
            void setData(const std::string& id, TextureData data);
            void setId(const std::string& id);
            void setCubeMap(const std::string& path);
            void setCubePath(size_t index, const std::string& path);

            void setCubePaths(const std::string& front, const std::string& back,
                            const std::string& left, const std::string& right,
                            const std::string& up, const std::string& down);

            void setCubeDatas(const std::string& id, TextureData front, TextureData back, TextureData left, TextureData right, TextureData up, TextureData down);
            void setFramebuffer(Framebuffer* framebuffer);

            Texture(const Texture& rhs);
            Texture& operator=(const Texture& rhs);
            Texture(Texture&& rhs) noexcept;
            Texture& operator=(Texture&& rhs) noexcept;

            bool operator == ( const Texture& rhs ) const;
            bool operator != ( const Texture& rhs ) const;

            virtual ~Texture();

            // the files of 2D textures on the GPU, which reloadFile takes
            static std::vector<std::string> getLoadedFiles();
            // in place, true if a texture took it
            // reshaped: its size or transparency changed
            static bool reloadFile(const std::string& path, bool& reshaped);

            TextureLoadResult load();
            // Re-arm a file-backed texture after an asynchronous or synchronous
            // load failure. The next load() call starts a fresh attempt.
            void retryLoad();
            void destroy();
            void invalidateRender();

            TextureRender* getRender(TextureRender* fallBackTexture = NULL);
            // loads it too, but the last source stays on screen until getRender()
            bool isReady();
            // for one that no draw asks for
            void releaseShown();
            std::string getPath(size_t index = 0) const;
            TextureData& getData(size_t index = 0) const;
            // True when the backing data array exists, so getData() can be dereferenced.
            // A present-but-unloaded or load-failed texture (empty file, missing path)
            // keeps a null data pointer even though it is not empty().
            bool hasData() const;
            std::string getId() const;
            // the TexturePool key: the id plus a non-default sampler state
            std::string getRenderId() const;

            size_t getNumFaces() const;
            TextureType getType() const;
            bool isCubeMap() const;

            unsigned int getWidth() const;
            unsigned int getHeight() const;
            bool isTransparent() const;

            void setReleaseDataAfterLoad(bool releaseDataAfterLoad);
            bool isReleaseDataAfterLoad() const;

            void releaseData();

            bool empty() const;
            Framebuffer* getFramebuffer() const;
            bool isFramebuffer() const;
            bool isFramebufferOutdated() const { return framebuffer && lastFramebufferVersion != framebuffer->getVersion(); }

            static bool usesMipmaps(TextureFilter filter);
            void setMinFilter(TextureFilter filter);
            TextureFilter getMinFilter() const;

            void setMagFilter(TextureFilter filter);
            TextureFilter getMagFilter() const;

            void setWrapU(TextureWrap wrapU);
            TextureWrap getWrapU() const;

            void setWrapV(TextureWrap wrapV);
            TextureWrap getWrapV() const;

            void setSvgScale(float scale);
            float getSvgScale() const;

            void setAlphaBorder(TextureAlphaBorder alphaBorder);
            TextureAlphaBorder getAlphaBorder() const;

            void setAlphaBorderAuto(bool fix);
            bool isAlphaBorderFixed() const;
    };
}

#endif //TEXTURE_H
