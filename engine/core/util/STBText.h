// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#ifndef STBText_h
#define STBText_h

#include <array>
#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>
#include "math/Vector2.h"
#include "math/Vector3.h"
#include "texture/Texture.h"

namespace doriax {

    //glyph atlas of a font and its fallbacks, in all sizes and styles
    class DORIAX_API STBText {

    public:

        //face of a glyph that only takes space, for an image
        static constexpr unsigned int NO_FACE = 0xFFFFFFFF;

        struct FontGlyph {
            //quad corners relative to the pen position, y-down from the baseline
            float xoff;
            float yoff;
            float xoff2;
            float yoff2;

            float s0;
            float t0;
            float s1;
            float t1;

            float xadvance;
        };

        //a glyph the shaper picked, already in visual order inside its line
        struct ShapedGlyph {
            unsigned int face;
            bool rtl;
            //letters of this script are drawn joined
            bool joined;
            uint32_t glyphIndex;
            float xOffset;
            float yOffset;
            float xAdvance;
            //codepoint it came from, shared when a ligature covers several
            size_t cluster;
        };

        struct LineMetrics {
            float ascent = 0.0f;
            float descent = 0.0f;
            float lineGap = 0.0f;
            int lineHeight = 0;

            //y-down from the baseline
            float underlineY = 0.0f;
            float underlineSize = 0.0f;
            float strikethroughY = 0.0f;
            float strikethroughSize = 0.0f;
        };

        //fonts of a chain for bold, italic and both
        typedef std::array<std::string, 3> StyleFonts;

    private:

        //a row of the atlas, shared by glyphs of similar height
        struct Shelf {
            int x;
            int y;
            int h;
        };

        //stb_truetype and HarfBuzz stay out of the engine API
        struct FontFile;

        //a font file in one size, with the styles it has no file for
        struct FontFace {
            unsigned int file;
            //own scale, files of different unitsPerEm still render the same size
            float scale;
            //pixels added around the glyph, by a generated bold or an outline
            float grow;
            //pixels added to the advance of a generated bold
            float spacing;
            bool slanted;
        };

        //faces tried in order, the first one gives the line metrics
        struct FontChain {
            std::vector<unsigned int> faces;
            LineMetrics metrics;
        };

        struct GlyphBitmap {
            std::vector<unsigned char> pixels;
            int width = 0;
            int height = 0;
            int xoff = 0;
            int yoff = 0;
        };

        //max texture size guaranteed by GLES3 and WebGL2
        const unsigned int atlasLimit = 4096;
        const int atlasPadding = 1;
        //opaque square at the atlas origin, for lines and backgrounds
        const int solidSize = 4;

        std::vector<std::unique_ptr<FontFile>> files;
        //index by path, negative when it did not load
        std::map<std::string, int> filePaths;
        //the main font, its fallbacks and the built-in fonts
        std::vector<unsigned int> baseFiles;
        StyleFonts styleFonts;

        std::vector<FontFace> faces;
        std::vector<FontChain> chains;
        std::map<std::string, unsigned int> chainIds;
        bool fontLoaded;

        //key is the face index and the glyph index of that face packed together
        std::unordered_map<uint64_t, FontGlyph> glyphMap;
        std::unordered_map<uint32_t, uint64_t> codepointMap;

        std::vector<unsigned char> atlasPixels;
        std::vector<Shelf> shelves;
        unsigned int atlasWidth;
        unsigned int atlasHeight;

        //buffers of previous atlas sizes, TextureData points to them without owning
        std::vector<std::vector<unsigned char>> retiredAtlases;

        //bumped on every atlas change, texts built with an older one are outdated
        unsigned long atlasVersion;

        TextureData* textureData;
        unsigned long textureVersion;

        static uint64_t glyphKey(unsigned int face, uint32_t glyphIndex);

        int addFile(FontFile* file, const std::string& label);
        //loads a file once, returns its index or a negative one
        int getFile(const std::string& fontpath);
        //the fonts compiled into the engine, Latin then Arabic
        void addBuiltInFiles();

        unsigned int getFace(const FontFace& face);
        LineMetrics getFaceMetrics(const FontFace& face) const;
        //first face with the codepoint, or the one in use
        unsigned int selectFace(uint32_t codepoint, const FontChain& chain, unsigned int current) const;

        //cuts: where no optional ligature crosses, kerning stays
        void shapeRun(const std::vector<uint32_t>& codepoints, size_t offset, size_t length, bool rtl, unsigned int face, uint32_t script, const std::vector<size_t>& cuts, std::vector<ShapedGlyph>& shaped);
        //splits the bidi run again, one piece per face and per script
        void shapeRunItems(const std::vector<uint32_t>& codepoints, const std::vector<unsigned int>& chainIndices, const std::vector<float>& boxes, const std::vector<unsigned char>& breaks, size_t offset, size_t length, bool rtl, std::vector<ShapedGlyph>& shaped);

        void resetAtlas(unsigned int width, unsigned int height);
        bool packRect(int width, int height, int& outX, int& outY);
        bool growAtlas();
        GlyphBitmap drawGlyph(const FontFace& face, uint32_t glyphIndex) const;
        const FontGlyph* getGlyphForCodepoint(uint32_t codepoint);

    public:
        STBText();
        virtual ~STBText();

        //unique_ptr files are not copyable; MSVC instantiates the copy path unless these are deleted
        STBText(const STBText&) = delete;
        STBText& operator=(const STBText&) = delete;

        float getAscent();
        float getDescent();
        float getLineGap();
        int getLineHeight();
        float getCharWidth(uint32_t codepoint);

        unsigned long getAtlasVersion() const;

        TextureData* load(const std::string& fontpath, const std::vector<std::string>& fallbackPaths, unsigned int fontSize, const StyleFonts& styleFonts = StyleFonts());

        //chain of a style, zero is the main font in its own size
        unsigned int getChain(const std::string& fontpath, float fontSize, bool bold, bool italic);
        const LineMetrics& getMetrics(unsigned int chain) const;
        //the face with its glyphs grown by the outline
        unsigned int getOutlineFace(unsigned int face, float outlineSize);

        //in visual order, boxes are the widths of images
        //breaks: where a style starts, which no ligature crosses
        void shape(const std::vector<uint32_t>& codepoints, const std::vector<unsigned int>& chainIndices, const std::vector<float>& boxes, const std::vector<unsigned char>& breaks, size_t offset, size_t length, std::vector<ShapedGlyph>& shaped);

        const FontGlyph* getGlyph(unsigned int face, uint32_t glyphIndex);
        Vector2 getSolidTexcoord() const;

        //up to date with every glyph asked for
        TextureData* getTextureData();
        
    };
    
}

#endif /* STBText_h */
