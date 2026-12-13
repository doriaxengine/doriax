// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#pragma once

#include "Doriax.h"

#include <cstdint>
#include <string>

// Lines, texts and handles of editor extensions over a scene view, for
// any language. Positions are in the scene's world space, colors RGBA
namespace doriax::editor::ExtensionGizmo {

    // A scene view in this frame
    struct View {
        uint32_t sceneId = 0;
        Camera* camera = nullptr;
        // window position of the canvas, and canvas pixels per window pixel
        float originX = 0;
        float originY = 0;
        float scaleX = 1;
        float scaleY = 1;
        // the mouse is over it
        bool hovered = false;
    };

    // Where a handle moves as it is dragged
    enum class Plane { View, XY, XZ, YZ };

    struct Drag {
        bool changed = false;  // moved in this frame
        bool released = false; // the drag ended in this frame
    };

    // By the manager, around the extensions' functions of one view
    void begin(const View& view);
    // Keeps the handles of plugins apart
    void setOwner(const std::string& plugin);
    // True when a handle has the mouse, so the view leaves it alone
    bool end();
    bool isDrawing();
    // A scene changed: the view's camera may be gone, so nothing
    // more is drawn or picked in it this frame
    void abandon();
    bool hasView();
    bool isDragging();
    // Once a frame: ends a drag whose view is not drawn any more
    void update();

    void line(const Vector3& from, const Vector3& to, const Vector4& color, float width);
    void text(const Vector3& position, const std::string& text, const Vector4& color);
    // A handle the user drags, which moves position. While it is dragged,
    // what the plugin changes in the scene is one step of its undo history
    Drag point(const std::string& id, Vector3& position, const Vector4& color, float size, Plane plane);

    // The default color of lines and handles
    Vector4 getDefaultColor();

}
