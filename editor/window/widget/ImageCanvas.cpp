// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#include "ImageCanvas.h"

#include "Backend.h"
#include "Theme.h"
#include "external/IconsFontAwesome6.h"

#include <algorithm>
#include <cmath>

using namespace doriax;

void editor::ImageCanvas::reset() {
    fitToWindow = true;
    zoom = 1.0f;
    lastDisplayScale = 1.0f;
    pan = ImVec2(0.0f, 0.0f);
}

void editor::ImageCanvas::drawToolbar(float imageWidth, float imageHeight, const char* info) {
    const float currentScale = fitToWindow ? lastDisplayScale : zoom;

    // Match SceneWindow's compact toolbar row.
    const float toolbarRowY = ImGui::GetCursorPosY();
    ImGui::SetCursorPosY(
        toolbarRowY - (ImGui::GetFrameHeight() - ImGui::GetTextLineHeight()) * 0.5f
    );

    if (ImGui::Button(ICON_FA_MAGNIFYING_GLASS_MINUS "##ImageCanvasZoomOut")) {
        zoom = std::clamp(currentScale / 1.25f, MIN_ZOOM, MAX_ZOOM);
        fitToWindow = false;
    }
    ImGui::SetItemTooltip("Zoom out");

    ImGui::SameLine();
    if (ImGui::Button(ICON_FA_MAGNIFYING_GLASS_PLUS "##ImageCanvasZoomIn")) {
        zoom = std::clamp(currentScale * 1.25f, MIN_ZOOM, MAX_ZOOM);
        fitToWindow = false;
    }
    ImGui::SetItemTooltip("Zoom in");

    ImGui::SameLine();
    if (ImGui::Button(ICON_FA_DOWN_LEFT_AND_UP_RIGHT_TO_CENTER "##ImageCanvasFit")) {
        fitToWindow = true;
        pan = ImVec2(0.0f, 0.0f);
    }
    ImGui::SetItemTooltip("Fit image in window");

    ImGui::SameLine();
    if (ImGui::Button(ICON_FA_MAXIMIZE "##ImageCanvasActualSize")) {
        fitToWindow = false;
        zoom = 1.0f;
        pan = ImVec2(0.0f, 0.0f);
    }
    ImGui::SetItemTooltip("Actual size (1:1)");

    ImGui::SameLine();
    ImGui::Text("%.0f%%", lastDisplayScale * 100.0f);
    ImGui::SameLine();
    ImGui::TextDisabled("%.0f x %.0f", imageWidth, imageHeight);
    if (info && info[0] != '\0') {
        ImGui::SameLine();
        ImGui::TextDisabled("%s", info);
    }

    ImGui::SetCursorPosY(toolbarRowY + ImGui::GetTextLineHeightWithSpacing());
}

editor::ImageCanvas::View editor::ImageCanvas::draw(TextureRender* render, float imageWidth, float imageHeight) {
    ImVec2 canvasSize = ImGui::GetContentRegionAvail();
    canvasSize.x = std::max(canvasSize.x, 1.0f);
    canvasSize.y = std::max(canvasSize.y, 1.0f);

    ImGui::InvisibleButton("##ImageCanvas", canvasSize);
    const bool canvasHovered = ImGui::IsItemHovered();
    const ImVec2 canvasMin = ImGui::GetItemRectMin();
    const ImVec2 canvasMax = ImGui::GetItemRectMax();
    const ImVec2 canvasCenter(
        (canvasMin.x + canvasMax.x) * 0.5f,
        (canvasMin.y + canvasMax.y) * 0.5f
    );

    const float fitScale = std::max(
        MIN_ZOOM,
        std::min({canvasSize.x / imageWidth, canvasSize.y / imageHeight, maxFitScale})
    );
    float displayScale = fitToWindow
        ? fitScale
        : std::clamp(zoom, MIN_ZOOM, MAX_ZOOM);

    ImGuiIO& io = ImGui::GetIO();
    if (canvasHovered && io.MouseWheel != 0.0f) {
        const ImVec2 oldImageSize(imageWidth * displayScale, imageHeight * displayScale);
        const ImVec2 oldImageMin(
            canvasCenter.x - oldImageSize.x * 0.5f + pan.x,
            canvasCenter.y - oldImageSize.y * 0.5f + pan.y
        );
        const ImVec2 mousePosition = io.MousePos;
        const ImVec2 imagePoint(
            (mousePosition.x - oldImageMin.x) / displayScale,
            (mousePosition.y - oldImageMin.y) / displayScale
        );

        zoom = std::clamp(
            displayScale * std::pow(1.15f, io.MouseWheel),
            MIN_ZOOM,
            MAX_ZOOM
        );
        fitToWindow = false;
        displayScale = zoom;

        const ImVec2 newImageSize(imageWidth * displayScale, imageHeight * displayScale);
        const ImVec2 centeredNewImageMin(
            canvasCenter.x - newImageSize.x * 0.5f + pan.x,
            canvasCenter.y - newImageSize.y * 0.5f + pan.y
        );
        const ImVec2 anchoredNewImageMin(
            mousePosition.x - imagePoint.x * displayScale,
            mousePosition.y - imagePoint.y * displayScale
        );
        pan.x += anchoredNewImageMin.x - centeredNewImageMin.x;
        pan.y += anchoredNewImageMin.y - centeredNewImageMin.y;
    }

    if (canvasHovered && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) {
        fitToWindow = true;
        pan = ImVec2(0.0f, 0.0f);
        displayScale = fitScale;
    } else {
        const bool leftPanning = ImGui::IsItemActive() &&
                                 ImGui::IsMouseDragging(ImGuiMouseButton_Left, 0.0f);
        const bool middlePanning = canvasHovered &&
                                   ImGui::IsMouseDragging(ImGuiMouseButton_Middle, 0.0f);
        if (leftPanning || middlePanning) {
            if (fitToWindow) {
                zoom = displayScale;
                fitToWindow = false;
            }
            pan.x += io.MouseDelta.x;
            pan.y += io.MouseDelta.y;
        }
    }

    if (canvasHovered) {
        ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeAll);
    }

    lastDisplayScale = displayScale;
    const ImVec2 displaySize(imageWidth * displayScale, imageHeight * displayScale);
    const ImVec2 imageMin(
        canvasCenter.x - displaySize.x * 0.5f + pan.x,
        canvasCenter.y - displaySize.y * 0.5f + pan.y
    );
    const ImVec2 imageMax(imageMin.x + displaySize.x, imageMin.y + displaySize.y);

    ImDrawList* drawList = ImGui::GetWindowDrawList();
    drawList->AddRectFilled(canvasMin, canvasMax, ImGui::GetColorU32(ImGuiCol_FrameBg));
    drawList->PushClipRect(canvasMin, canvasMax, true);

    const ImVec2 visibleImageMin(
        std::max(imageMin.x, canvasMin.x),
        std::max(imageMin.y, canvasMin.y)
    );
    const ImVec2 visibleImageMax(
        std::min(imageMax.x, canvasMax.x),
        std::min(imageMax.y, canvasMax.y)
    );

    if (visibleImageMin.x < visibleImageMax.x && visibleImageMin.y < visibleImageMax.y) {
        const float checkerSize = Theme::dpi(16.0f);
        const int startX = std::max(0, static_cast<int>(std::floor((visibleImageMin.x - imageMin.x) / checkerSize)));
        const int startY = std::max(0, static_cast<int>(std::floor((visibleImageMin.y - imageMin.y) / checkerSize)));
        const int endX = static_cast<int>(std::ceil((visibleImageMax.x - imageMin.x) / checkerSize));
        const int endY = static_cast<int>(std::ceil((visibleImageMax.y - imageMin.y) / checkerSize));

        drawList->AddRectFilled(imageMin, imageMax, IM_COL32(105, 105, 105, 255));
        for (int y = startY; y < endY; ++y) {
            for (int x = startX; x < endX; ++x) {
                if ((x + y) % 2 == 0) {
                    const ImVec2 tileMin(imageMin.x + x * checkerSize, imageMin.y + y * checkerSize);
                    const ImVec2 tileMax(
                        std::min(tileMin.x + checkerSize, imageMax.x),
                        std::min(tileMin.y + checkerSize, imageMax.y)
                    );
                    drawList->AddRectFilled(tileMin, tileMax, IM_COL32(135, 135, 135, 255));
                }
            }
        }

        drawList->AddImage(
            Backend::getImGuiTexture(render),
            imageMin,
            imageMax
        );
        drawList->AddRect(imageMin, imageMax, ImGui::GetColorU32(ImGuiCol_Border));
    }

    drawList->PopClipRect();

    View view;
    view.canvasMin = canvasMin;
    view.canvasMax = canvasMax;
    view.imageMin = imageMin;
    view.imageMax = imageMax;
    view.scale = displayScale;
    view.hovered = canvasHovered;
    return view;
}
