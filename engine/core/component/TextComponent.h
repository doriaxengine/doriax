// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#ifndef TEXT_COMPONENT_H
#define TEXT_COMPONENT_H

#include "Engine.h"
#include "math/Vector2.h"
#include "math/Vector4.h"
#include "texture/Texture.h"
#include "util/CharExtent.h"
#include "util/FunctionSubscribe.h"
#include "util/RichText.h"
#include "util/SpriteFrameData.h"

#include <array>
#include <memory>

namespace doriax{

    class STBText;
    class TextLayout;

    //like a CSS font-family list: the main font first, then the fallbacks tried in order
    //for what it misses. Empty slots are skipped, the built-in fonts close the chain
    typedef std::array<std::string, MAX_TEXT_FONTS> FontArray;

    // what only a rich text has, so other texts stay small
    struct DORIAX_API TextRichData{
        // of [b], [i] and both, made from the main font when empty
        std::string boldFont;
        std::string italicFont;
        std::string boldItalicFont;

        // images [img] finds by name, in pixels of the texture
        Texture iconTexture = Texture(TextureWrap::CLAMP_TO_EDGE, TextureWrap::CLAMP_TO_EDGE);
        std::vector<SpriteFrameData> icons;

        // of the images named by their file, as last built
        std::vector<Texture> imageTextures;
    };

    // made at the first edit and copied with its text; reads of
    // a text without one see the defaults
    class DORIAX_API TextRich{
    private:
        std::unique_ptr<TextRichData> data;

        static const TextRichData& getDefaults();

    public:
        TextRich() = default;
        TextRich(const TextRich& other): data(other.data ? std::make_unique<TextRichData>(*other.data) : nullptr) {}
        TextRich(TextRich&&) noexcept = default;
        TextRich& operator=(const TextRich& other){
            if (this != &other)
                data = other.data ? std::make_unique<TextRichData>(*other.data) : nullptr;
            return *this;
        }
        TextRich& operator=(TextRich&&) noexcept = default;

        bool has() const { return data != nullptr; }
        const TextRichData* operator->() const { return data ? data.get() : &getDefaults(); }
        TextRichData& edit(){
            if (!data)
                data = std::make_unique<TextRichData>();
            return *data;
        }
    };

    struct DORIAX_API TextComponent{
        bool loaded = false;

        FontArray font;
        std::string text = "";
        unsigned int fontSize = 20;
        bool multiline = true;
        unsigned int maxTextSize = 100;

        TextAlign align = TextAlign::LEFT;
        int visibleCharacters = -1; // negative shows all

        float outlineSize = 0;
        Vector4 outlineColor = Vector4(0.0f, 0.0f, 0.0f, 1.0f); //linear
        Vector2 shadowOffset = Vector2(2.0f, 2.0f);
        Vector4 shadowColor = Vector4(0.0f, 0.0f, 0.0f, 0.0f); //linear, transparent draws none

        bool richText = false; // reads BBCode tags
        // variant fonts and icons: rich->icons, rich.edit().icons
        TextRich rich;

        bool selectable = false; // by the mouse, Ctrl+C copies it
        Vector4 selectionColor = Vector4(0.25f, 0.45f, 0.85f, 0.6f); //linear
        // characters selected, the end follows the mouse
        int selectionAnchor = 0;
        int selectionEnd = 0;

        FunctionSubscribe<void(std::string)> onLinkClick;
        FunctionSubscribe<void(std::string)> onLinkEnter;
        FunctionSubscribe<void(std::string)> onLinkLeave;
        // without a handler the engine shows the hint in a box
        FunctionSubscribe<void(std::string)> onHintEnter;
        FunctionSubscribe<void(std::string)> onHintLeave;

        std::vector<Vector2> charPositions;
        //visual span of each codepoint, for a bidi aware caret and selection
        std::vector<CharExtent> charExtents;

        bool fixedWidth = false;
        bool fixedHeight = false;

        bool pivotBaseline = false;
        bool pivotCentered = false;

        std::shared_ptr<STBText> stbtext = NULL;

        //atlas state this text was built with, see STBText
        unsigned long atlasVersion = 0;
        unsigned int stylesVersion = 0; // see TextStyles

        // what was built, not shared by copies of the component
        std::shared_ptr<TextLayout> layout = NULL;
        int slotVSTextParams = -1;

        int hoveredLink = -1;

        bool needReloadAtlas = false;
        bool needUpdateText = true;
    };

}

#endif //TEXT_COMPONENT_H
