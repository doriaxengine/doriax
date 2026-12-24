// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#include "SpriteFromImagesDialog.h"

#include "Backend.h"
#include "Project.h"
#include "Theme.h"
#include "external/IconsFontAwesome6.h"
#include "util/FileUtils.h"
#include "util/SpriteSheet.h"
#include "util/UIUtils.h"
#include "window/ResourcesWindow.h"
#include "window/Widgets.h"

#include <algorithm>
#include <cmath>
#include <cstdio>

namespace doriax {
namespace editor {

void SpriteFromImagesDialog::open(Project* project, const std::vector<std::string>& images, const std::string& sheetPath,
                                  std::function<void(const Result&)> onCreate) {
    m_isOpen = true;
    m_project = project;
    m_onCreate = onCreate;
    m_animation = true;
    m_interval = 100;
    m_loop = true;
    m_previewStart = ImGui::GetTime();

    m_frames.clear();
    m_frameWidth = 1;
    m_frameHeight = 1;
    for (const std::string& image : images) {
        Frame frame;
        frame.image = image;
        SpriteSheet::getImageSize(project->resolveAssetPath(FileUtils::pathFromUtf8(image)), frame.width, frame.height);
        m_frameWidth = std::max(m_frameWidth, frame.width);
        m_frameHeight = std::max(m_frameHeight, frame.height);
        m_frames.push_back(frame);
    }

    std::snprintf(m_sheetPath, sizeof(m_sheetPath), "%s", sheetPath.c_str());
}

std::string SpriteFromImagesDialog::getPathProblem(std::string& sheetPath) const {
    sheetPath = m_sheetPath;
    if (sheetPath.empty()) {
        return "Give the sprite sheet a name.";
    }
    if (!SpriteSheet::isSheetFile(sheetPath)) {
        sheetPath += ".sheet";
    }

    const fs::path sheetFile = m_project->resolveAssetPath(FileUtils::pathFromUtf8(sheetPath)).lexically_normal();
    if (!FileUtils::isNarrowPath(sheetFile)) {
        return "The name has characters the editor cannot save on this system.";
    }
    if (!SpriteSheet::isSheetFile(sheetFile)) {
        return "Give the sprite sheet a name.";
    }
    if (!m_project->isInsideAssetsPath(sheetFile)) {
        return "Sprite sheets must be inside the assets directory.";
    }
    std::error_code ec;
    if (fs::exists(sheetFile, ec)) {
        return "A file with this name already exists. Choose another name.";
    }
    sheetPath = FileUtils::pathToGenericUtf8(m_project->normalizeToAssetsRelative(sheetFile));
    return "";
}

// the frame of the moment, as the sprite will place it
void SpriteFromImagesDialog::drawPreview(float size) {
    const ImVec2 canvasMin = ImGui::GetCursorScreenPos();
    const ImVec2 canvasMax(canvasMin.x + size, canvasMin.y + size);
    ImGui::Dummy(ImVec2(size, size));

    ImDrawList* drawList = ImGui::GetWindowDrawList();
    drawList->AddRectFilled(canvasMin, canvasMax, IM_COL32(40, 40, 40, 255));

    size_t index = 0;
    if (m_animation && m_frames.size() > 1) {
        const double elapsed = (ImGui::GetTime() - m_previewStart) * 1000.0;
        index = static_cast<size_t>(elapsed / std::max(m_interval, 1)) % m_frames.size();
        // the loop may be idling
        Backend::getApp().requestRedraw();
    }

    if (!m_frames.empty()) {
        const Frame& frame = m_frames[index];
        int thumbWidth = 0;
        int thumbHeight = 0;
        ResourcesWindow* resources = Backend::getApp().getResourcesWindow();
        const ImTextureID thumbnail = resources
            ? resources->getAssetThumbnail(FileUtils::pathFromUtf8(frame.image), thumbWidth, thumbHeight) : ImTextureID{};

        // every image in the box of the largest, on its bottom center
        const float margin = Theme::dpi(6.0f);
        const float scale = (size - margin * 2.0f) / static_cast<float>(std::max(m_frameWidth, m_frameHeight));
        const float boxBottom = canvasMin.y + (size + m_frameHeight * scale) * 0.5f;
        const float centerX = canvasMin.x + size * 0.5f;
        const float width = std::max(frame.width, 1) * scale;
        const float height = std::max(frame.height, 1) * scale;
        if (thumbnail != ImTextureID{}) {
            Widgets::addImage(drawList, thumbnail, ImVec2(centerX - width * 0.5f, boxBottom - height), ImVec2(centerX + width * 0.5f, boxBottom));
        } else {
            const ImVec2 iconSize = ImGui::CalcTextSize(ICON_FA_IMAGE);
            drawList->AddText(ImVec2(centerX - iconSize.x * 0.5f, canvasMin.y + (size - iconSize.y) * 0.5f),
                ImGui::GetColorU32(ImGuiCol_TextDisabled), ICON_FA_IMAGE);
        }
    }

    drawList->AddRect(canvasMin, canvasMax, IM_COL32(80, 80, 80, 255));
}

void SpriteFromImagesDialog::show() {
    if (!m_isOpen || Backend::getApp().isAlertOpen()) return;

    const char* popupName = ICON_FA_IMAGES " Create Sprite from Images##SpriteFromImagesModal";
    ImGui::OpenPopup(popupName);

    ImGuiViewport* viewport = ImGui::GetMainViewport();
    const float dialogWidth = std::min(Theme::dpi(440.0f), viewport->WorkSize.x * 0.9f);
    ImGui::SetNextWindowPos(viewport->GetWorkCenter(), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(dialogWidth, 0.0f), ImGuiCond_Always);

    ImGuiWindowFlags flags = ImGuiWindowFlags_AlwaysAutoResize |
                             ImGuiWindowFlags_NoSavedSettings |
                             ImGuiWindowFlags_Modal;

    if (!ImGui::BeginPopupModal(popupName, nullptr, flags)) {
        m_isOpen = false;
        return;
    }

    auto beginInputTable = [](const char* id) {
        if (ImGui::BeginTable(id, 2, ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_SizingStretchProp)) {
            ImGui::TableSetupColumn("Name", ImGuiTableColumnFlags_WidthFixed, Theme::dpi(110.0f));
            ImGui::TableSetupColumn("Value", ImGuiTableColumnFlags_WidthStretch);
            return true;
        }
        return false;
    };

    auto beginInputRow = [](const char* label, const char* tooltip) {
        ImGui::TableNextRow();
        ImGui::TableNextColumn();
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted(label);
        ImGui::SetItemTooltip("%s", tooltip);
        ImGui::TableNextColumn();
    };

    ImGui::Separator();
    ImGui::Spacing();

    // --- the images ---
    drawPreview(Theme::dpi(96.0f));
    ImGui::SameLine(0.0f, ImGui::GetStyle().ItemSpacing.x * 2.0f);
    ImGui::BeginGroup();
    ImGui::Text("%zu images", m_frames.size());
    if (!m_frames.empty()) {
        const std::string first = SpriteSheet::getDefaultName(m_frames.front().image);
        const std::string last = SpriteSheet::getDefaultName(m_frames.back().image);
        ImGui::TextDisabled("%s to %s", first.c_str(), last.c_str());
    }
    ImGui::TextDisabled("Frame size: %d x %d", m_frameWidth, m_frameHeight);
    ImGui::Spacing();
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
    ImGui::TextWrapped("Packed into one texture, with a frame for each image.");
    ImGui::PopStyleColor();
    ImGui::EndGroup();

    // --- the sheet ---
    ImGui::Spacing();
    ImGui::SeparatorText("Sprite Sheet");
    bool enterPressed = false;
    if (beginInputTable("SpriteFromImagesSheetTable")) {
        beginInputRow("File", "Where the sprite sheet is saved, in the assets directory");
        ImGui::SetNextItemWidth(-1.0f);
        enterPressed = ImGui::InputText("##SheetPath", m_sheetPath, sizeof(m_sheetPath), ImGuiInputTextFlags_EnterReturnsTrue);
        ImGui::EndTable();
    }

    // --- the animation ---
    ImGui::Spacing();
    ImGui::SeparatorText("Sprite Animation");
    if (beginInputTable("SpriteFromImagesAnimationTable")) {
        beginInputRow("Create", "Adds a Sprite Animation with every frame, playing when the scene starts");
        if (ImGui::Checkbox("##Animation", &m_animation)) {
            m_previewStart = ImGui::GetTime();
        }

        ImGui::BeginDisabled(!m_animation);
        beginInputRow("Interval", "How long each frame shows");
        int fps = static_cast<int>(std::lround(1000.0f / std::max(m_interval, 1)));
        ImGui::SetNextItemWidth(8.0f * ImGui::GetFontSize());
        UIUtils::dragInt("##Interval", &m_interval, 1.0f, 1, 60000, "%d ms");
        ImGui::SameLine();
        ImGui::SetNextItemWidth(8.0f * ImGui::GetFontSize());
        if (UIUtils::dragInt("##Fps", &fps, 0.2f, 1, 240, "%d FPS")) {
            m_interval = static_cast<int>(std::lround(1000.0f / std::max(fps, 1)));
        }

        beginInputRow("Loop", "Starts again after the last frame");
        ImGui::Checkbox("##Loop", &m_loop);
        ImGui::EndDisabled();
        ImGui::EndTable();
    }

    ImGui::Spacing();
    std::string sheetPath;
    const std::string problem = getPathProblem(sheetPath);
    if (!problem.empty()) {
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.5f, 0.0f, 1.0f));
        ImGui::TextWrapped("%s", problem.c_str());
        ImGui::PopStyleColor();
    } else {
        ImGui::TextWrapped("Will create:\n  %s", sheetPath.c_str());
    }

    ImGui::Separator();

    const float buttonWidth = Theme::dpi(120.0f);
    const float buttonsWidth = buttonWidth * 2.0f + ImGui::GetStyle().ItemSpacing.x;
    ImGui::SetCursorPosX((ImGui::GetWindowSize().x - buttonsWidth) * 0.5f);

    ImGui::BeginDisabled(!problem.empty());
    if (ImGui::Button("Create", ImVec2(buttonWidth, 0)) || (enterPressed && problem.empty())) {
        Result result;
        result.sheetPath = sheetPath;
        for (const Frame& frame : m_frames) {
            result.images.push_back(frame.image);
        }
        result.animation = m_animation;
        result.interval = m_interval;
        result.loop = m_loop;

        m_isOpen = false;
        ImGui::CloseCurrentPopup();
        if (m_onCreate) m_onCreate(result);
    }
    ImGui::EndDisabled();

    ImGui::SameLine();
    if (UIUtils::cancelButton("Cancel", ImVec2(buttonWidth, 0))) {
        m_isOpen = false;
        ImGui::CloseCurrentPopup();
    }

    ImGui::EndPopup();
}

} // namespace editor
} // namespace doriax
