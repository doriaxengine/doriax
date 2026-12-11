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

namespace doriax{

    class STBText;
    class TextLayout;

    //like a CSS font-family list: the main font first, then the fallbacks tried in order
    //for what it misses. Empty slots are skipped, the built-in fonts close the chain
    typedef std::array<std::string, MAX_TEXT_FONTS> FontArray;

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
        // of [b], [i] and both, made from the main font when empty
        std::string boldFont;
        std::string italicFont;
        std::string boldItalicFont;

        bool selectable = false; // by the mouse, Ctrl+C copies it
        Vector4 selectionColor = Vector4(0.25f, 0.45f, 0.85f, 0.6f); //linear
        // characters selected, the end follows the mouse
        int selectionAnchor = 0;
        int selectionEnd = 0;

        // images [img] finds by name, in pixels of the texture
        Texture iconTexture = Texture(TextureWrap::CLAMP_TO_EDGE, TextureWrap::CLAMP_TO_EDGE);
        std::vector<SpriteFrameData> icons;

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
        // of the images named by their file
        std::vector<Texture> imageTextures;
        int slotVSTextParams = -1;

        int hoveredLink = -1;

        bool needReloadAtlas = false;
        bool needUpdateText = true;
    };

}

#endif //TEXT_COMPONENT_H
