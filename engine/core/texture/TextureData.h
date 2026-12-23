// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#ifndef texturedata_h
#define texturedata_h

#include "render/Render.h"
#include "io/Data.h"

#include <array>
#include <string>

namespace doriax {

    class DORIAX_API TextureData {
    private:

        int width;
        int height;

        int originalWidth;
        int originalHeight;

        unsigned int size; //in bytes
        ColorFormat color_format;
        int channels;
        void* data;

        bool transparent;

        bool dataOwned;

        bool mipmaps; // smaller levels follow the image in data

        // Rasterization scale applied to vector (.svg) sources only. Default 1.0.
        float svgScale;

        int getNearestPowerOfTwo(int size);
        static bool looksLikeSvg(Data* filedata);
        bool loadSvgTexture(Data* filedata);
        bool loadFile(const char* filename, bool heightMap);
        static bool loadPanoramaFaces(TextureData& panorama, std::array<TextureData, 6>& data);

    public:

        TextureData();
        TextureData(int width, int height, unsigned int size, ColorFormat color_format, int channels, void* data);
        TextureData(const char* filename);
        TextureData(unsigned char* data, unsigned int dataLength);
        TextureData(const TextureData& v);
        TextureData& operator = ( const TextureData& v );
        bool operator == ( const TextureData& v ) const;
        bool operator != ( const TextureData& v ) const;
        virtual ~TextureData();
        void copy(const TextureData& v);
        
        bool loadTexture(Data* filedata, bool heightMap = false);
        bool loadHeightMapFromFile(const char* filename);
        bool loadTextureFromFile(const char* filename);
        bool loadTextureFromMemory(unsigned char* data, unsigned int dataLength);

        static bool hasSvgExtension(const char* filename);

        // SVG rasterization scale can be carried in a texture path/id as
        // "<path>?svgScale=<value>" so it survives serialization on a Texture reference.
        // parseSvgScalePath returns the clean filesystem path and, when outScale is given,
        // writes the parsed scale into it (left untouched when no suffix is present).
        static std::string parseSvgScalePath(const std::string& path, float* outScale = nullptr);
        // buildSvgScalePath appends the suffix when scale meaningfully differs from 1.0,
        // otherwise returns cleanPath unchanged.
        static std::string buildSvgScalePath(const std::string& cleanPath, float scale);

        // a 2:1 panorama or a 4:3 or 3:4 cross
        static bool loadCubeMapFromSingleFile(const char* filename, std::array<TextureData, 6>& data);

        void releaseImageData();
        
        bool hasAlpha();

        void resizePowerOfTwo();
        void resizeToSquare();
        void fitPowerOfTwo();

        void resize(int newWidth, int newHeight);
        void crop(int xOffset, int yOffset, int newWidth, int newHeight);
        void fitSize(int xOffset, int yOffset, int newWidth, int newHeight);

        void flipVertical();

        // to 8 bits a channel, what is above white becomes white
        void convertHDRToRGBA();

        // Gives fully transparent pixels next to visible ones the color of their neighbors,
        // which linear filtering would otherwise blend in as a dark outline
        void fixAlphaBorder();

        // Smaller levels after the image, made by the loading threads so the upload does not.
        // Only of owned 8-bit or .hdr pixels, which drop them when they change.
        void generateMipmaps();
        bool hasMipmaps() const;

        // bytes of an image with its smaller levels, the slices of each one together
        static size_t getMipmapsSize(int width, int height, ColorFormat format, int numSlices, int& numLevels);
        static void fillMipmaps(unsigned char* image, int width, int height, ColorFormat format, int numSlices);

        unsigned char getColorComponent(int x, int y, int color);
        
        void setDataOwned(bool dataOwned);
        bool getDataOwned() const;

        // Rasterization scale for vector (.svg) sources: 2.0 = twice the intrinsic
        // resolution. Set before loading. No effect on raster images. Default 1.0.
        void setSVGScale(float svgScale);
        float getSVGScale() const;

        int getWidth();
        int getHeight();
        int getOriginalWidth();
        int getOriginalHeight();
        unsigned int getSize();
        ColorFormat getColorFormat();
        int getChannels();
        void* getData();

        bool isTransparent();

        int getMinNearestPowerOfTwo();

        // number of bytes per channel for a given color format (2 for RED16, 1 otherwise)
        static int getBytesPerChannel(ColorFormat format);

        // render callback clean function
        static void cleanupTexture(void* data);
    };
    
}


#endif /* texturedata_h */
