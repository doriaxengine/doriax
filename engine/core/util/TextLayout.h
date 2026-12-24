// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#ifndef TextLayout_h
#define TextLayout_h

#include "Export.h"
#include "math/Rect.h"
#include "math/Vector2.h"
#include "math/Vector4.h"
#include "util/CharExtent.h"
#include "util/RichText.h"
#include "util/STBText.h"

#include <cstdint>
#include <memory>
#include <optional>
#include <unordered_map>
#include <vector>

namespace doriax {

    //drawn in this order
    enum class TextLayer{
        BACKGROUND,
        SHADOW,
        OUTLINE,
        GLYPHS,
        FOREGROUND
    };

    //positions of a layout are y-down from the first baseline
    struct TextQuad{
        TextLayer layer = TextLayer::GLYPHS;
        //of an image, negative is the font atlas
        int texture = -1;
        //it shows with this character
        unsigned int character = 0;

        float x0 = 0.0f;
        float y0 = 0.0f;
        float x1 = 0.0f;
        float y1 = 0.0f;

        float s0 = 0.0f;
        float t0 = 0.0f;
        float s1 = 0.0f;
        float t1 = 0.0f;

        //see TextStyle
        Vector4 color = Vector4(-1.0f, -1.0f, -1.0f, 1.0f);
        uint32_t effects = 0;
        //joined letters have the ones of the first
        float effectX = 0.0f;
        unsigned int effectCharacter = 0;
    };

    //where a link or a hint is, one for each line
    struct TextArea{
        int index;
        size_t character;
        Rect rect;
    };

    struct TextLine{
        size_t start;
        size_t end;
        Rect rect;
    };

    //quads of one layer and texture, in reading order
    struct TextRange{
        TextLayer layer;
        int texture;
        unsigned int first;
        //character each quad shows with
        std::vector<unsigned int> characters;
    };

    class DORIAX_API TextLayout{

    public:
        //what an image of the text draws
        struct Image{
            int texture = 0;
            //part of the texture, from 0 to 1
            Rect rect = Rect(0, 0, 1, 1);
            //part of the image the rect fills
            Rect region = Rect(0, 0, 1, 1);
            float width = 0.0f;
            float height = 0.0f;
        };

        struct Options{
            float fontSize = 0.0f;
            float width = 0.0f;
            bool fixedWidth = false;
            bool multiline = true;

            float outlineSize = 0.0f;
            bool shadow = false;
            Vector2 shadowOffset = Vector2(0.0f, 0.0f);

            //one for each of RichText::images
            std::vector<Image> images;

            int hoveredLink = -1;

            size_t selectionStart = 0;
            size_t selectionEnd = 0;
            Vector4 selectionColor = Vector4(0.0f, 0.0f, 0.0f, 0.0f);
        };

    private:
        struct ShapedLine{
            //codepoints of the paragraph
            size_t start;
            size_t end;
            std::vector<STBText::ShapedGlyph> glyphs;
            float width;
            //goes on in the next line
            bool wrapped;
        };

        struct ShapedParagraph{
            std::vector<uint32_t> codepoints;
            std::vector<unsigned int> chains;
            std::vector<float> boxes;
            //1 where another style starts, empty for one style
            std::vector<unsigned char> breaks;
            //negative does not wrap
            float width;

            std::vector<ShapedLine> lines;
        };

        struct LineBox{
            const ShapedLine* shaped;
            //from the baseline
            double above;
            double below;
            double top;
        };

        struct BlockBox;

        struct FlowBox{
            std::vector<BlockBox> blocks;
            float width = 0.0f;
            double height = 0.0;
        };

        struct BlockBox{
            const TextBlock* block;
            float indent;
            float width;
            double top;

            std::shared_ptr<ShapedParagraph> paragraph;
            std::vector<LineBox> lines;
            std::vector<STBText::ShapedGlyph> marker;

            std::vector<float> columnWidths;
            std::vector<double> rowHeights;
            std::vector<FlowBox> cells;
        };

        //of the last build, so a text that grows shapes only what is new
        std::unordered_multimap<uint64_t, std::shared_ptr<ShapedParagraph>> paragraphs;
        std::unordered_multimap<uint64_t, std::shared_ptr<ShapedParagraph>> lastParagraphs;

        //only while it builds
        STBText* font = NULL;
        const Options* options = NULL;
        std::vector<TextQuad>* quads = NULL;

        std::vector<unsigned int> styleChains;

        int minX;
        int maxX;

        static void shapeLine(STBText& font, const ShapedParagraph& paragraph, size_t start, size_t end, ShapedLine& line);
        static void shapeParagraph(STBText& font, ShapedParagraph& paragraph);
        std::shared_ptr<ShapedParagraph> getParagraph(const TextBlock& block, float width);

        //index of the first image from a character on
        size_t getFirstImage(size_t character) const;
        Vector2 getImageSize(size_t image) const;
        //top of an image in its line, from the baseline
        float getImageTop(size_t image, float height, const STBText::LineMetrics& metrics) const;

        LineBox arrangeLine(const TextBlock& block, const ShapedLine& shaped) const;
        BlockBox arrangeTable(const TextBlock& block, float width);
        FlowBox arrangeFlow(const std::vector<TextBlock>& blocks, float width);
        float getMinWidth(const FlowBox& flow) const;

        float getOutlineSize(const TextStyle& style) const;
        void drawGlyphs(const FlowBox& flow);
        void addQuad(TextLayer layer, size_t character, float x0, double y0, float x1, double y1, const Vector4& color);
        //quad has the character and its effects
        bool addGlyph(const STBText::ShapedGlyph& shapedGlyph, const TextStyle& style, float pen, double baseline, float alpha, TextQuad quad);
        void addImage(size_t image, float pen, double baseline, float alpha, TextQuad quad);
        void addLine(const BlockBox& box, const LineBox& line, float x, double top, float width);
        //areas, backgrounds and strokes, after the glyphs gave the extents
        void addDecorations(size_t start, size_t end, double top, double baseline, double bottom);
        void addTable(const BlockBox& box, float x, double top);
        void addFlow(const FlowBox& flow, float x, double top, float width);

        const TextLine* getLineAt(Vector2 point) const;
        size_t getCharacterAt(const TextLine& line, float x, bool& after, const std::vector<CharExtent>& extents) const;

    public:
        RichText text;

        //of each character, the trailing pen position and the span; a
        //build fills them and the text component takes them after
        std::vector<Vector2> charPositions;
        std::vector<CharExtent> charExtents;

        std::vector<TextRange> ranges;
        std::vector<TextLine> lines;
        std::vector<TextArea> links;
        std::vector<TextArea> hints;

        unsigned int width = 0;
        unsigned int height = 0;
        //from the top to the first baseline
        float ascent = 0.0f;

        //of the letters while a text edit shows its placeholder
        std::optional<Vector4> placeholderColor;

        void build(STBText& font, const Options& options, std::vector<TextQuad>& quads);

        //extents: the ones this layout built, kept by the component
        //where a caret goes for a point, from the first baseline
        size_t getCaretAt(Vector2 point, const std::vector<CharExtent>& extents) const;
        //word at a point, or the spaces
        void getWordAt(Vector2 point, const std::vector<CharExtent>& extents, size_t& start, size_t& end) const;
        //the character drawn at a point, -1 for none
        int getCharacterAt(Vector2 point, const std::vector<CharExtent>& extents) const;
    };

}

#endif /* TextLayout_h */
