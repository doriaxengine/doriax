// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#ifndef IMAGE_COMPONENT_H
#define IMAGE_COMPONENT_H

#include "util/SpriteFrameData.h"
#include <algorithm>
#include <vector>

namespace doriax{

    enum class ImageFillDirection{
        LEFT_TO_RIGHT,
        RIGHT_TO_LEFT,
        TOP_TO_BOTTOM,
        BOTTOM_TO_TOP
    };

    // the margins of the nine patches, on the canvas
    struct PatchBorder{
        float left = 0.0;
        float right = 0.0;
        float top = 0.0;
        float bottom = 0.0;
    };

    struct DORIAX_API ImageComponent{
        //Nine patch rect
        unsigned int patchMarginLeft = 0;
        unsigned int patchMarginRight = 0;
        unsigned int patchMarginTop = 0;
        unsigned int patchMarginBottom = 0;
        // size on the canvas of a pixel of the margins
        float patchScale = 1.0;

        float textureScaleFactor = 0.0;

        // part of the texture that is drawn, in pixels or in shares of it
        SpriteFrameData frame = {"", Rect(0, 0, 1, 1), Rect()};
        // the ones Image::setFrame() finds by name
        std::vector<SpriteFrameData> frames;

        // share of the image that is drawn, cut and not squeezed
        float fillAmount = 1.0;
        ImageFillDirection fillDirection = ImageFillDirection::LEFT_TO_RIGHT;

        bool needUpdatePatches = true;

        PatchBorder getPatchBorder() const{
            const float scale = std::max(patchScale, 0.0f);
            return {patchMarginLeft * scale, patchMarginRight * scale, patchMarginTop * scale, patchMarginBottom * scale};
        }
    };

}

#endif //IMAGE_COMPONENT_H