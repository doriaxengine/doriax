// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#pragma once

#include "imgui.h"
#include "texture/Texture.h"

namespace doriax::editor {

    // an image with zoom and pan, and the toolbar that drives them
    class ImageCanvas {
    public:
        static constexpr float MIN_ZOOM = 0.01f;
        static constexpr float MAX_ZOOM = 32.0f;

        // where the image is on the screen, for what is drawn over it
        struct View {
            ImVec2 canvasMin;
            ImVec2 canvasMax;
            ImVec2 imageMin;
            ImVec2 imageMax;
            float scale = 1.0f;
            bool hovered = false;
        };

    private:
        bool fitToWindow = true;
        float zoom = 1.0f;
        float lastDisplayScale = 1.0f;
        ImVec2 pan = ImVec2(0.0f, 0.0f);
        float maxFitScale = 1.0f;

    public:
        // how far the fit may enlarge a small image
        void setMaxFitScale(float scale) { maxFitScale = scale; }

        // the first view of another image
        void reset();

        // zoom buttons, the scale and the size, then info, disabled
        void drawToolbar(float imageWidth, float imageHeight, const char* info = nullptr);
        // fills what is left of the window
        View draw(TextureRender* render, float imageWidth, float imageHeight);
    };

}
