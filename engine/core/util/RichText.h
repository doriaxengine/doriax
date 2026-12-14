// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#ifndef RichText_h
#define RichText_h

#include "Export.h"
#include "math/Vector4.h"

#include <array>
#include <cstdint>
#include <string>
#include <vector>

namespace doriax {

    enum class TextAlign{
        LEFT,
        CENTER,
        RIGHT,
        JUSTIFY
    };

    enum class TextImageAlign{
        TOP,
        CENTER,
        BASELINE,
        BOTTOM
    };

    enum class TextUnderline{
        NEVER,
        ALWAYS,
        HOVER
    };

    //same order as text_effects.glsl
    enum class TextEffectType{
        WAVE,
        SHAKE,
        TORNADO,
        RAINBOW,
        PULSE,
        CUSTOM
    };

    struct TextEffect{
        TextEffectType type = TextEffectType::WAVE;
        std::array<float, 7> values = {};

        bool operator==(const TextEffect& effect) const { return type == effect.type && values == effect.values; }
    };

    //a color with negative red is the text's own
    struct TextStyle{
        bool bold = false;
        bool italic = false;
        bool underline = false;
        bool strikethrough = false;

        //empty or zero is the text's own
        std::string font;
        float size = 0.0f;

        Vector4 color = Vector4(-1.0f, -1.0f, -1.0f, 1.0f);
        Vector4 underlineColor = Vector4(-1.0f, -1.0f, -1.0f, 1.0f);
        Vector4 strikethroughColor = Vector4(-1.0f, -1.0f, -1.0f, 1.0f);
        Vector4 background = Vector4(0.0f, 0.0f, 0.0f, 0.0f);
        Vector4 foreground = Vector4(0.0f, 0.0f, 0.0f, 0.0f);

        //negative is the text's own
        float outlineSize = -1.0f;
        Vector4 outlineColor = Vector4(-1.0f, -1.0f, -1.0f, 1.0f);

        int link = -1;
        int hint = -1;

        //a bit for each of RichText::effects
        uint32_t effects = 0;
        //letters of a joined script move together
        bool connected = true;

        //first character that fades, and how many take it to zero
        int fadeStart = 0;
        int fadeLength = 0;
    };

    struct TextImage{
        //character that holds its place
        size_t character = 0;
        std::string name;
        //zero keeps the proportion
        float width = 0.0f;
        float height = 0.0f;
        TextImageAlign align = TextImageAlign::CENTER;
        Vector4 color = Vector4(1.0f, 1.0f, 1.0f, 1.0f);
    };

    struct TextLink{
        std::string value;
        TextUnderline underline = TextUnderline::ALWAYS;
    };

    struct TextCell;

    //a paragraph, or a table when it has columns
    struct TextBlock{
        size_t start = 0;
        size_t end = 0;
        //style of an empty paragraph and of the marker
        uint16_t style = 0;

        TextAlign align = TextAlign::LEFT;
        int indent = 0;
        //of a list item
        std::string marker;

        unsigned int columns = 0;
        std::vector<TextCell> cells;
    };

    struct TextCell{
        std::vector<TextBlock> blocks;

        //share of the free width, zero takes none
        int expand = 0;
        Vector4 background = Vector4(0.0f, 0.0f, 0.0f, 0.0f);
        Vector4 border = Vector4(0.0f, 0.0f, 0.0f, 0.0f);
        //left, top, right and bottom
        Vector4 padding = Vector4(0.0f, 0.0f, 0.0f, 0.0f);
    };

    //characters, styles and paragraphs of a text
    class DORIAX_API RichText{

    public:
        //the shader keeps the values of each one
        static constexpr unsigned int MAX_EFFECTS = 8;

        //holds the place of an image
        static constexpr uint32_t IMAGE_CODEPOINT = 0xFFFC;

        //without tags and line breaks
        std::vector<uint32_t> codepoints;
        std::vector<uint16_t> styleIndices;

        std::vector<TextStyle> styles;
        std::vector<TextImage> images;
        std::vector<TextLink> links;
        std::vector<std::string> hints;
        std::vector<TextEffect> effects;
        std::vector<TextBlock> blocks;

        //left in the text as they were written
        std::vector<std::string> unknownTags;

        void setPlain(const std::string& text, TextAlign align);
        void parse(const std::string& text, TextAlign align, float fontSize);

        std::string getPlainText() const;
        std::string getPlainText(size_t start, size_t end) const;

        static std::string escape(const std::string& text);
        static bool parseColor(const std::string& text, Vector4& color);
        //for [tag=value], quoted when it has a space or bracket;
        //empty for a value with a quote, which no tag holds
        static std::string quoteTagValue(const std::string& value);
        //whether [img=value] reads the value as a size, not a name
        static bool isImageSize(const std::string& value);
        //the tag of an image by name: [img=name], or [img]name[/img]
        //for a name that would read as a size or has a quote
        static std::string getImageTag(const std::string& name);
    };

}

#endif /* RichText_h */
