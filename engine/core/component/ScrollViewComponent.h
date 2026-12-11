// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#ifndef SCROLLVIEW_COMPONENT_H
#define SCROLLVIEW_COMPONENT_H

#include "util/FunctionSubscribe.h"
#include "ecs/Entity.h"
#include "math/Rect.h"
#include "math/Vector2.h"

namespace doriax{

    // scrolls its first child that is not one of the bars
    struct DORIAX_API ScrollViewComponent{
        Entity verticalBar = NULL_ENTITY;
        Entity horizontalBar = NULL_ENTITY;

        bool scrollVertical = true;
        bool scrollHorizontal = false;

        Vector2 scroll = Vector2(0, 0); // how far the content moved, in pixels

        float wheelStep = 40; // pixels for each notch of the mouse wheel
        bool dragScroll = true; // the content follows a pointer that holds it
        bool autoHideBars = true; // when the content fits
        bool followEnd = false; // stays at the end while the content grows

        FunctionSubscribe<void(float, float)> onScroll;

        // kept by UISystem
        Entity content = NULL_ENTITY;
        Vector2 maxScroll = Vector2(0, 0);
        Vector2 appliedScroll = Vector2(0, 0); // in the position of the content
        Vector2 lastScroll = Vector2(0, 0); // of the last onScroll
        Vector2 velocity = Vector2(0, 0);
        Rect scissor = Rect(0, 0, 0, 0); // of the content, without the bars
    };

}

#endif //SCROLLVIEW_COMPONENT_H
