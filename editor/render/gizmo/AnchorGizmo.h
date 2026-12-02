// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#pragma once

#include "object/Object.h"
#include "object/ui/Polygon.h"
#include "math/Rect.h"
#include "math/Ray.h"

#include "render/RenderUtil.h"

namespace doriax::editor{

    class AnchorGizmo: public Object{
    private:
        Object* center;
        Polygon* points[4];

        Rect area;

        float anchorLeft;
        float anchorTop;
        float anchorRight;
        float anchorBottom;

        AnchorSideSelected hovered;

        static const float hitSize;
        static const float centerHitSize;
        static const float hoverScale;

        void updateVisual();

    public:
        AnchorGizmo(Scene* scene);
        virtual ~AnchorGizmo();

        void setArea(Rect area);
        void setAnchors(float left, float top, float right, float bottom);
        void setHovered(AnchorSideSelected side);

        AnchorSideSelected checkHover(const Ray& ray);
    };

}
