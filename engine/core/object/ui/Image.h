// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#ifndef IMAGE_H
#define IMAGE_H

#include "UILayout.h"
#include "action/SpriteAnimation.h"

#include <memory>

namespace doriax{
    class DORIAX_API Image: public UILayout{
    private:
        std::shared_ptr<SpriteAnimation> animation;

        void applyFrame(const SpriteFrameData& frame);

    public:
        Image(Scene* scene);
        Image(Scene* scene, Entity entity);
        virtual ~Image();

        bool createImage();
        bool load();

        void setPatchMargin(unsigned int margin);
        void setPatchMargin(unsigned int marginLeft, unsigned int marginRight, unsigned int marginTop, unsigned int marginBottom);

        void setPatchMarginBottom(unsigned int marginBottom);
        void setPatchMarginLeft(unsigned int marginLeft);
        void setPatchMarginRight(unsigned int marginRight);
        void setPatchMarginTop(unsigned int marginTop);

        unsigned int getPatchMarginBottom() const;
        unsigned int getPatchMarginLeft() const;
        unsigned int getPatchMarginRight() const;
        unsigned int getPatchMarginTop() const;

        // size on the canvas of a pixel of the margins
        void setPatchScale(float patchScale);
        float getPatchScale() const;

        // share of the image that is drawn, cut and not squeezed
        void setFillAmount(float fillAmount);
        float getFillAmount() const;

        void setFillDirection(ImageFillDirection fillDirection);
        ImageFillDirection getFillDirection() const;

        void setTexture(const std::string& path);
        void setTexture(const std::string& id, TextureData data);
        void setTexture(Framebuffer* framebuffer);

        void setTextureScaleFactor(float textureScaleFactor);
        float getTextureScaleFactor() const;

        // part of the texture that is drawn, in pixels or in shares of it
        void setTextureRect(float x, float y, float width, float height);
        void setTextureRect(Rect textureRect);
        Rect getTextureRect() const;

        // a name it has already takes the new rect
        void addFrame(const std::string& name, Rect rect);
        // region is the part of the image a trimmed frame fills
        void addFrame(const std::string& name, Rect rect, Rect region);
        void addFrame(const std::string& name, float x, float y, float width, float height);
        void removeFrame(const std::string& name);

        void setFrame(int id);
        void setFrame(const std::string& name);

        // the frames in the order they were added, the times in ms
        void startAnimation(std::vector<int> frames, std::vector<int> framesTime, bool loop);
        // {0, 1}, {100} would be a name
        void startAnimation(std::initializer_list<int> frames, std::initializer_list<int> framesTime, bool loop);
        void startAnimation(int startFrame, int endFrame, int interval, bool loop);
        // the frames with the text in their names
        void startAnimation(const std::string& name, int interval, bool loop);
        void pauseAnimation();
        void resumeAnimation();
        void stopAnimation();

        void setColor(Vector4 color);
        void setColor(const float red, const float green, const float blue, const float alpha);
        void setColor(const float red, const float green, const float blue);
        void setAlpha(const float alpha);
        Vector4 getColor() const;
        float getAlpha() const;

        void setFlipY(bool flipY);
        bool isFlipY() const;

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

#endif //IMAGE_H