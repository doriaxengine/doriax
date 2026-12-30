// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#ifndef SPRITE_H
#define SPRITE_H

#include "buffer/InterleavedBuffer.h"
#include "buffer/IndexBuffer.h"
#include "action/SpriteAnimation.h"

#include "Mesh.h"
#include "Occluder2D.h"

namespace doriax{
    class DORIAX_API Sprite: public Mesh{

    private:
        SpriteAnimation* animation;

        void applyFrame(const SpriteFrameData& frame);

    public:
        Sprite(Scene* scene);
        Sprite(Scene* scene, Entity entity);
        virtual ~Sprite();

        Sprite(const Sprite& rhs);
        Sprite& operator=(const Sprite& rhs);

        bool createSprite();

        Occluder2D getOccluder2D();
        void removeOccluder2D();

        void setSize(unsigned int width, unsigned int height);
        void setWidth(unsigned int width);
        void setHeight(unsigned int height);

        unsigned int getWidth() const;
        unsigned int getHeight() const;

        void setFlipY(bool flipY);
        bool isFlipY() const;

        void setTextureScaleFactor(float textureScaleFactor);
        float getTextureScaleFactor() const;

        void setTextureRect(float x, float y, float width, float height);
        void setTextureRect(Rect textureRect);
        Rect getTextureRect() const;

        void setPivotPreset(PivotPreset pivotPreset);
        PivotPreset getPivotPreset() const;

        // share of the size from the bottom left, sets CUSTOM
        void setPivot(Vector2 pivot);
        void setPivot(float x, float y);
        Vector2 getPivot() const;

        void addFrame(int id, const std::string& name, Rect rect);
        // region: the part of the sprite it fills, 0-1 from the top left
        void addFrame(int id, const std::string& name, Rect rect, Rect region);
        void addFrame(const std::string& name, Rect rect, Rect region);
        void addFrame(const std::string& name, float x, float y, float width, float height);
        void addFrame(float x, float y, float width, float height);
        void addFrame(Rect rect);
        void removeFrame(int id);
        void removeFrame(const std::string& name);

        void setFrame(int id);
        void setFrame(const std::string& name);

        void startAnimation(std::vector<int> frames, std::vector<int> framesTime, bool loop);
        // {0, 1}, {100} would be a name
        void startAnimation(std::initializer_list<int> frames, std::initializer_list<int> framesTime, bool loop);
        void startAnimation(int startFrame, int endFrame, int interval, bool loop);
        void startAnimation(const std::string& name, int interval, bool loop);
        void pauseAnimation();
        void resumeAnimation();
        void stopAnimation();

    };
}

#endif //SPRITE_H
