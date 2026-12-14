// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#pragma once

#include "Doriax.h"

#include <cstdint>
#include <string>

// Lines, texts and handles of editor extensions over a scene view, for
// any language. Positions are in the scene's world space, colors RGBA
namespace doriax::editor::ExtensionGizmo {

    struct View {
        uint32_t sceneId = 0;
        Camera* camera = nullptr;
        float originX = 0;
        float originY = 0;
        float scaleX = 1;
        float scaleY = 1;
        float width = 0; // of its canvas
        float height = 0;
        bool hovered = false;
    };

    enum class Plane { View, XY, XZ, YZ };

    struct Drag {
        bool changed = false;  // moved in this frame
        bool released = false; // the drag ended in this frame
    };

    void begin(const View& view);
    void setOwner(const std::string& plugin);
    bool end();
    bool isDrawing();
    void abandon();
    // Ends a drag whose plugin goes, with its undo step
    void cancel();
    bool hasView();
    bool isDragging();
    void update();

    void line(const Vector3& from, const Vector3& to, const Vector4& color, float width);
    void text(const Vector3& position, const std::string& text, const Vector4& color);
    Drag point(const std::string& id, Vector3& position, const Vector4& color, float size, Plane plane);

    Vector4 getDefaultColor();

}
