// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#include "AnchorGizmo.h"

using namespace doriax;

const float editor::AnchorGizmo::hitSize = 0.34f;
const float editor::AnchorGizmo::centerHitSize = 0.09f;
const float editor::AnchorGizmo::hoverScale = 1.4f;

// outward diagonal of each handle: left-bottom, left-top, right-top, right-bottom
static const float handleDirX[] = { -1, -1, 1, 1 };
static const float handleDirY[] = { 1, -1, -1, 1 };

static const editor::AnchorSideSelected handleSides[] = {
    editor::AnchorSideSelected::LEFT_BOTTOM,
    editor::AnchorSideSelected::LEFT_TOP,
    editor::AnchorSideSelected::RIGHT_TOP,
    editor::AnchorSideSelected::RIGHT_BOTTOM
};

editor::AnchorGizmo::AnchorGizmo(Scene* scene): Object(scene){
    area = Rect(0.0f, 0.0f, 0.0f, 0.0f);

    anchorLeft = 0.0f;
    anchorTop = 1.0f;
    anchorRight = 1.0f;
    anchorBottom = 0.0f;

    hovered = AnchorSideSelected::NONE;

    center = new Object(scene);

    Vector4 color(0.2f, 0.85f, 1.0f, 1.0f);

    // Arrowhead (kite shape) along each corner diagonal
    constexpr float S = 0.70710678f; // 1/sqrt(2)
    constexpr float arrowLen = 0.38f;   // tip-to-barbs distance along diagonal
    constexpr float wingWidth = 0.12f;  // barb spread perpendicular to diagonal
    constexpr float notchLen = 0.30f;   // tip-to-notch distance (concave base)

    for (int i = 0; i < 4; i++){
        // Diagonal unit vector
        float ddx = handleDirX[i] * S;
        float ddy = handleDirY[i] * S;
        // Perpendicular (90° CCW)
        float pdx = -ddy;
        float pdy =  ddx;

        float lbX = arrowLen * ddx + wingWidth * pdx;
        float lbY = arrowLen * ddy + wingWidth * pdy;
        float rbX = arrowLen * ddx - wingWidth * pdx;
        float rbY = arrowLen * ddy - wingWidth * pdy;
        float nX  = notchLen * ddx;
        float nY  = notchLen * ddy;

        points[i] = new Polygon(scene);
        // Triangle-strip order: leftBarb, tip, notch, rightBarb
        points[i]->addVertex(lbX, lbY);
        points[i]->addVertex(0.0f, 0.0f); // tip at origin
        points[i]->addVertex(nX, nY);
        points[i]->addVertex(rbX, rbY);

        points[i]->setColor(color);
        center->addChild(points[i]);
    }

    this->addChild(center);
}

editor::AnchorGizmo::~AnchorGizmo(){
    for (int i = 0; i < 4; i++){
        delete points[i];
    }
}

void editor::AnchorGizmo::updateVisual(){
    float clampedLeft = std::fmax(0.0f, std::fmin(1.0f, anchorLeft));
    float clampedTop = std::fmax(0.0f, std::fmin(1.0f, anchorTop));
    float clampedRight = std::fmax(0.0f, std::fmin(1.0f, anchorRight));
    float clampedBottom = std::fmax(0.0f, std::fmin(1.0f, anchorBottom));

    float areaX = area.getX();
    float areaY = area.getY();
    float areaWidth = area.getWidth();
    float areaHeight = area.getHeight();

    float xLeft = areaX + (clampedLeft * areaWidth);
    float xRight = areaX + (clampedRight * areaWidth);
    float yBottom = areaY + (clampedBottom * areaHeight);
    float yTop = areaY + (clampedTop * areaHeight);

    Vector3 p0(xLeft, yBottom, 0);
    Vector3 p1(xLeft, yTop, 0);
    Vector3 p2(xRight, yTop, 0);
    Vector3 p3(xRight, yBottom, 0);

    points[0]->setPosition(p0);
    points[1]->setPosition(p1);
    points[2]->setPosition(p2);
    points[3]->setPosition(p3);
}

void editor::AnchorGizmo::setArea(Rect area){
    if (this->area != area){
        this->area = area;
        updateVisual();
    }
}

void editor::AnchorGizmo::setAnchors(float left, float top, float right, float bottom){
    if (anchorLeft != left || anchorTop != top || anchorRight != right || anchorBottom != bottom){
        anchorLeft = left;
        anchorTop = top;
        anchorRight = right;
        anchorBottom = bottom;

        updateVisual();
    }
}

void editor::AnchorGizmo::setHovered(AnchorSideSelected side){
    if (hovered == side){
        return;
    }
    hovered = side;

    for (int i = 0; i < 4; i++){
        bool highlight = (side == AnchorSideSelected::ALL) || (side == handleSides[i]);
        // a size cue shows on any background color
        points[i]->setScale(highlight ? hoverScale : 1.0f);
    }
}

editor::AnchorSideSelected editor::AnchorGizmo::checkHover(const Ray& ray){
    // the gizmo sits at the origin, so a handle position only needs the scale
    float scale = getScale().x;

    if (anchorLeft == anchorRight && anchorTop == anchorBottom){
        Vector3 point = points[0]->getPosition() * scale;
        Vector3 half(centerHitSize * scale, centerHitSize * scale, 0);
        if (ray.intersects(AABB(point - half, point + half))){
            return AnchorSideSelected::ALL;
        }
    }

    for (int i = 0; i < 4; i++){
        Vector3 tip = points[i]->getPosition() * scale;
        Vector3 end = tip + Vector3(handleDirX[i], handleDirY[i], 0) * (hitSize * scale);
        AABB box(Vector3(std::fmin(tip.x, end.x), std::fmin(tip.y, end.y), 0), Vector3(std::fmax(tip.x, end.x), std::fmax(tip.y, end.y), 0));
        if (ray.intersects(box)){
            return handleSides[i];
        }
    }

    return AnchorSideSelected::NONE;
}
