// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#ifndef TEXT_H
#define TEXT_H

#include "UILayout.h"

namespace doriax{
    class DORIAX_API STBText;

    class DORIAX_API Text: public UILayout{

    public:
        Text(Scene* scene);
        Text(Scene* scene, Entity entity);
        virtual ~Text();

        bool createText();
        bool load();

        void setFixedSize(bool fixedSize);

        void setFixedWidth(bool fixedWidth);
        bool isFixedWidth() const;

        void setFixedHeight(bool fixedHeight);
        bool isFixedHeight() const;

        void setMaxTextSize(unsigned int maxTextSize);
        unsigned int getMaxTextSize() const;

        void setText(const std::string& text);
        std::string getText() const;
        // only the new paragraphs are shaped
        void appendText(const std::string& text);

        // BBCode tags, as [b]bold[/b]
        void setRichText(bool richText);
        bool isRichText() const;

        // without its tags
        std::string getPlainText() const;
        // shows the tags of a text that is not yours, as a player's name
        static std::string escapeTags(const std::string& text);

        // index 0 is the main font, the next ones are fallbacks for what it misses
        void setFont(const std::string& font);
        void setFont(unsigned int index, const std::string& font);
        std::string getFont() const;
        std::string getFont(unsigned int index) const;

        // of the [b] and [i] tags, made from the main font when not set
        void setBoldFont(const std::string& font);
        std::string getBoldFont() const;

        void setItalicFont(const std::string& font);
        std::string getItalicFont() const;

        void setBoldItalicFont(const std::string& font);
        std::string getBoldItalicFont() const;

        // images [img=name] shows, each a rect of the texture in pixels
        void setIconTexture(const std::string& path);
        std::string getIconTexture() const;
        void addIcon(const std::string& name, const Rect& rect);
        void clearIcons();

        void setFontSize(unsigned int fontSize);
        unsigned int getFontSize() const;

        void setMultiline(bool multiline);
        bool getMultiline() const;

        void setAlign(TextAlign align);
        TextAlign getAlign() const;

        // characters that show, negative for all
        void setVisibleCharacters(int visibleCharacters);
        int getVisibleCharacters() const;

        void setOutlineSize(float outlineSize);
        float getOutlineSize() const;

        void setOutlineColor(Vector4 color);
        void setOutlineColor(const float red, const float green, const float blue, const float alpha);
        void setOutlineColor(const float red, const float green, const float blue);
        Vector4 getOutlineColor() const;

        void setShadowOffset(Vector2 offset);
        void setShadowOffset(const float x, const float y);
        Vector2 getShadowOffset() const;

        // a transparent one draws no shadow
        void setShadowColor(Vector4 color);
        void setShadowColor(const float red, const float green, const float blue, const float alpha);
        void setShadowColor(const float red, const float green, const float blue);
        Vector4 getShadowColor() const;

        // the mouse selects a part, Ctrl+C copies it
        void setSelectable(bool selectable);
        bool isSelectable() const;

        void setSelectionColor(Vector4 color);
        void setSelectionColor(const float red, const float green, const float blue, const float alpha);
        void setSelectionColor(const float red, const float green, const float blue);
        Vector4 getSelectionColor() const;

        // characters, counted without tags and line breaks
        void select(int start, int end);
        void selectAll();
        void deselect();
        int getSelectionStart() const;
        int getSelectionEnd() const;
        std::string getSelectedText() const;

        void setColor(Vector4 color);
        void setColor(const float red, const float green, const float blue, const float alpha);
        void setColor(const float red, const float green, const float blue);
        void setAlpha(const float alpha);
        Vector4 getColor() const;
        float getAlpha() const;

        float getAscent() const;
        float getDescent() const;
        float getLineGap() const;
        int getLineHeight() const;
        unsigned int getNumChars() const;
        Vector2 getCharPosition(unsigned int index) const;
        float getCharWidth(uint32_t codepoint) const;

        void setFlipY(bool flipY);
        bool isFlipY() const;

        void setPivotBaseline(bool pivotBaseline);
        bool isPivotBaseline() const;

        void setPivotCentered(bool pivotCentered);
        bool isPivotCentered() const;

        AABB getAABB() const;
        AABB getWorldAABB() const;

        // .glsl file with the shader hooks
        void setShader(const std::string& path);
        std::string getShader() const;

        void setShaderUniform(const std::string& name, const Vector4& value);
        void setShaderUniform(const std::string& name, const Vector3& value);
        void setShaderUniform(const std::string& name, const Vector2& value);
        void setShaderUniform(const std::string& name, float value);
        Vector4 getShaderUniform(const std::string& name) const;
        bool removeShaderUniform(const std::string& name);

        void setShaderTexture(const std::string& name, const Texture& texture);
        Texture getShaderTexture(const std::string& name) const;
    };
}

#endif //TEXT_H
