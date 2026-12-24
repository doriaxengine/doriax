// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#include "SpriteSheetWindow.h"

#include "App.h"
#include "Backend.h"
#include "Out.h"
#include "Project.h"
#include "Theme.h"
#include "command/type/SheetEditCmd.h"
#include "external/IconsFontAwesome6.h"
#include "util/FileDialogs.h"
#include "util/FileUtils.h"
#include "util/UIUtils.h"
#include "util/Util.h"

#include <algorithm>
#include <cstring>

using namespace doriax;

namespace fs = std::filesystem;

namespace {

struct AnchorEntry {
    PivotPreset anchor;
    const char* label;
};

const AnchorEntry anchorEntries[] = {
    {PivotPreset::CENTER, "Center"},
    {PivotPreset::TOP_CENTER, "Top Center"},
    {PivotPreset::BOTTOM_CENTER, "Bottom Center"},
    {PivotPreset::LEFT_CENTER, "Left Center"},
    {PivotPreset::RIGHT_CENTER, "Right Center"},
    {PivotPreset::TOP_LEFT, "Top Left"},
    {PivotPreset::BOTTOM_LEFT, "Bottom Left"},
    {PivotPreset::TOP_RIGHT, "Top Right"},
    {PivotPreset::BOTTOM_RIGHT, "Bottom Right"},
};

const unsigned int maxSizes[] = {256, 512, 1024, 2048, 4096, 8192};

bool beginSettings(const char* id){
    if (!ImGui::BeginTable(id, 2, ImGuiTableFlags_Resizable | ImGuiTableFlags_BordersInnerV)){
        return false;
    }
    ImGui::TableSetupColumn("Name", ImGuiTableColumnFlags_WidthFixed, ImGui::GetFontSize() * 9.0f);
    ImGui::TableSetupColumn("Value", ImGuiTableColumnFlags_WidthStretch);
    return true;
}

void settingRow(const char* label, const char* tooltip){
    ImGui::TableNextRow();
    ImGui::TableSetColumnIndex(0);
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(label);
    ImGui::SetItemTooltip("%s", tooltip);
    ImGui::TableSetColumnIndex(1);
}

const char* anchorLabel(PivotPreset anchor){
    for (const AnchorEntry& entry : anchorEntries){
        if (entry.anchor == anchor){
            return entry.label;
        }
    }
    return anchorEntries[0].label;
}

// a frame fitted in a square
void drawFrameImage(TextureRender* render, const editor::PackedSheet& packed, const editor::SheetFrame& frame, float size){
    const float scale = size / std::max(frame.rect.getWidth(), frame.rect.getHeight());
    const ImVec2 imageSize(frame.rect.getWidth() * scale, frame.rect.getHeight() * scale);
    const ImVec2 cursor = ImGui::GetCursorScreenPos();
    const ImVec2 imageMin(cursor.x + (size - imageSize.x) * 0.5f, cursor.y + (size - imageSize.y) * 0.5f);

    ImGui::Dummy(ImVec2(size, size));
    ImGui::GetWindowDrawList()->AddImage(editor::Backend::getImGuiTexture(render), imageMin,
        ImVec2(imageMin.x + imageSize.x, imageMin.y + imageSize.y),
        ImVec2(frame.rect.getX() / packed.width, frame.rect.getY() / packed.height),
        ImVec2((frame.rect.getX() + frame.rect.getWidth()) / packed.width, (frame.rect.getY() + frame.rect.getHeight()) / packed.height));
}

// the image and the size it has in the sprite
void frameTooltip(const editor::SheetFrame& frame){
    if (ImGui::BeginItemTooltip()){
        ImGui::TextUnformatted(frame.name.c_str());
        ImGui::TextDisabled("%s", frame.image.c_str());
        ImGui::TextDisabled("%u x %u", frame.width, frame.height);
        ImGui::EndTooltip();
    }
}

// the row of the frame the pointer is on in the packed image
void highlightRow(float height){
    const ImVec2 rowMin = ImGui::GetCursorScreenPos();
    ImGui::GetWindowDrawList()->AddRectFilled(rowMin, ImVec2(rowMin.x + ImGui::GetContentRegionAvail().x, rowMin.y + height),
        ImGui::GetColorU32(ImGuiCol_HeaderHovered));
}

}

editor::SpriteSheetWindow::SpriteSheetWindow(Project* project) : project(project) {
    // sheets of small frames are looked at enlarged
    canvas.setMaxFitScale(8.0f);
}

void editor::SpriteSheetWindow::resetProjectState() {
    windowOpen = false;
    focused = false;
    sheetPath.clear();
    sheet = SpriteSheet();
    edited = SpriteSheet();
    loadError.clear();
    preview = Texture();
}

void editor::SpriteSheetWindow::open(const fs::path& path) {
    if (!project->isInsideAssetsPath(path)) {
        Backend::getApp().registerOutsideAssetsAlert(FileUtils::pathToUtf8(path));
        return;
    }
    sheetPath = FileUtils::pathToGenericUtf8(project->normalizeToAssetsRelative(path));
    load();
    canvas.reset();
    // a tab of the centre, as the other file windows
    if (!windowOpen) {
        Backend::getApp().addSpriteSheetWindowToDock(true);
    }
    windowOpen = true;
    focusRequested = true;
}

void editor::SpriteSheetWindow::handleFileRename(const fs::path& oldPath, const fs::path& newPath) {
    // the sheet itself, or one in a folder that was renamed
    if (Project::remapRelativeString(project->normalizeToAssetsRelative(oldPath), project->normalizeToAssetsRelative(newPath), sheetPath, sheetPath)) {
        load();
    }
}

// the sheet and its packed image as they are now
void editor::SpriteSheetWindow::load() {
    project->getPackedSheet(sheetPath);
    generation = project->getSheetGeneration(sheetPath);
    preview = Texture(SpriteSheet::getImagePath(sheetPath));
    try {
        sheet = SpriteSheet::load(project->resolveAssetPath(FileUtils::pathFromUtf8(sheetPath)));
        loadError.clear();
    } catch (const std::exception& e) {
        sheet = SpriteSheet();
        loadError = e.what();
    }
    edited = sheet;
}

void editor::SpriteSheetWindow::applyEdit() {
    project->getProjectCommandHistory()->addCommandNoMerge(new SheetEditCmd(project, sheetPath, sheet, edited));
    load();
}

void editor::SpriteSheetWindow::addPaths(const std::vector<std::string>& paths) {
    std::vector<std::string> images;
    for (const std::string& dropped : paths) {
        const fs::path path = FileUtils::pathFromUtf8(dropped);
        if (!project->isInsideAssetsPath(path)) {
            Backend::getApp().registerOutsideAssetsAlert(dropped);
            continue;
        }

        const std::string relative = FileUtils::pathToGenericUtf8(project->normalizeToAssetsRelative(path));
        std::error_code ec;
        if (fs::is_directory(path, ec)) {
            const bool listed = std::any_of(edited.entries.begin(), edited.entries.end(), [&](const SpriteSheet::Entry& entry) {
                return entry.folder && entry.path == relative;
            });
            if (!listed) {
                edited.entries.push_back({relative, "", true});
            }
        } else if (SpriteSheet::isSourceImage(path) && !edited.hasImage(relative)) {
            images.push_back(relative);
        }
    }

    std::sort(images.begin(), images.end(), naturalLess);
    for (const std::string& image : images) {
        edited.entries.push_back({image, "", false});
    }

    if (edited.entries.size() != sheet.entries.size()) {
        applyEdit();
    }
}

void editor::SpriteSheetWindow::drawSettings() {
    if (!beginSettings("##sheet_settings")) {
        return;
    }

    settingRow("Max Size", "Largest width and height of the packed image, in pixels");
    ImGui::SetNextItemWidth(-1.0f);
    if (ImGui::BeginCombo("##max_size", std::to_string(edited.maxSize).c_str())) {
        for (unsigned int maxSize : maxSizes) {
            if (ImGui::Selectable(std::to_string(maxSize).c_str(), maxSize == edited.maxSize) && maxSize != edited.maxSize) {
                edited.maxSize = maxSize;
                applyEdit();
            }
        }
        ImGui::EndCombo();
    }

    int padding = static_cast<int>(edited.padding);
    settingRow("Padding", "Empty pixels between frames, so one never shows in another");
    ImGui::SetNextItemWidth(-1.0f);
    if (UIUtils::dragInt("##padding", &padding, 0.1f, 0, 64)) {
        edited.padding = static_cast<unsigned int>(std::clamp(padding, 0, 64));
    }
    if (ImGui::IsItemDeactivatedAfterEdit()) {
        applyEdit();
    }

    int extrude = static_cast<int>(edited.extrude);
    settingRow("Extrude", "Border pixels repeated around each frame, against lines at its edges");
    ImGui::SetNextItemWidth(-1.0f);
    if (UIUtils::dragInt("##extrude", &extrude, 0.1f, 0, 16)) {
        edited.extrude = static_cast<unsigned int>(std::clamp(extrude, 0, 16));
    }
    if (ImGui::IsItemDeactivatedAfterEdit()) {
        applyEdit();
    }

    settingRow("Trim", "Leaves the transparent borders of each image out of the packed image");
    if (ImGui::Checkbox("##trim", &edited.trim)) {
        applyEdit();
    }

    settingRow("Same Frame Size", "Every frame takes the size of the largest image, so frames of different sizes are not stretched");
    if (ImGui::Checkbox("##same_frame_size", &edited.sameFrameSize)) {
        applyEdit();
    }

    ImGui::BeginDisabled(!edited.sameFrameSize);
    settingRow("Anchor", "Where a smaller image is placed in the frame");
    ImGui::SetNextItemWidth(-1.0f);
    if (ImGui::BeginCombo("##anchor", anchorLabel(edited.anchor))) {
        for (const AnchorEntry& entry : anchorEntries) {
            if (ImGui::Selectable(entry.label, entry.anchor == edited.anchor) && entry.anchor != edited.anchor) {
                edited.anchor = entry.anchor;
                applyEdit();
            }
        }
        ImGui::EndCombo();
    }
    ImGui::EndDisabled();

    // the project's Texture Strategy may need it
    const bool forced = project->packsPowerOfTwo();
    settingRow("Power of Two", forced ? "Always on: the Resize Texture Strategy of the project would scale other sizes"
                                      : "Packed image with a power of two width and height");
    bool powerOfTwo = edited.powerOfTwo || forced;
    ImGui::BeginDisabled(forced);
    if (ImGui::Checkbox("##power_of_two", &powerOfTwo)) {
        edited.powerOfTwo = powerOfTwo;
        applyEdit();
    }
    ImGui::EndDisabled();

    settingRow("Export Images", "Ships the listed images with an export, for scripts that load them by path");
    if (ImGui::Checkbox("##export_images", &edited.exportImages)) {
        applyEdit();
    }

    ImGui::EndTable();
}

void editor::SpriteSheetWindow::drawEntries(const PackedSheet* packed) {
    TextureRender* render = packed ? preview.getRender() : nullptr;
    if (render && !render->isCreated()) {
        render = nullptr;
    }

    const float thumbSize = ImGui::GetFrameHeight() * 1.6f;
    const ImGuiStyle& style = ImGui::GetStyle();
    const float buttonsWidth = ImGui::GetFrameHeight() * 2.0f + ImGui::CalcTextSize(ICON_FA_TRASH_CAN).x +
        style.FramePadding.x * 2.0f + style.ItemSpacing.x * 2.0f;
    int moveFrom = -1;
    int moveTo = -1;
    int removeIndex = -1;
    bool renamed = false;
    listHoverEntry = -1;
    listHoverFrame.clear();

    // move up, move down and remove, at the right edge of a row;
    // down by offsetY, as what they follow in a taller row
    const auto rowButtons = [&](int i, float offsetY) {
        // every item of a line starts at its top
        const auto nextButton = [&]() {
            ImGui::SameLine();
            ImGui::SetCursorPosY(ImGui::GetCursorPosY() + offsetY);
        };
        ImGui::SameLine();
        ImGui::SetCursorPosX(ImGui::GetCursorPosX() + std::max(0.0f, ImGui::GetContentRegionAvail().x - buttonsWidth));
        ImGui::SetCursorPosY(ImGui::GetCursorPosY() + offsetY);
        ImGui::BeginDisabled(i == 0);
        if (ImGui::ArrowButton("##up", ImGuiDir_Up)) {
            moveFrom = i;
            moveTo = i - 1;
        }
        ImGui::SetItemTooltip("Move up");
        ImGui::EndDisabled();
        nextButton();
        ImGui::BeginDisabled(i + 1 == static_cast<int>(edited.entries.size()));
        if (ImGui::ArrowButton("##down", ImGuiDir_Down)) {
            moveFrom = i;
            moveTo = i + 1;
        }
        ImGui::SetItemTooltip("Move down");
        ImGui::EndDisabled();
        nextButton();
        if (ImGui::Button(ICON_FA_TRASH_CAN "##remove")) {
            removeIndex = i;
        }
        ImGui::SetItemTooltip("Remove from the sheet");
    };

    for (int i = 0; i < static_cast<int>(edited.entries.size()); i++) {
        SpriteSheet::Entry& entry = edited.entries[i];
        ImGui::PushID(i);

        if (entry.folder) {
            ImGui::BeginGroup();
            ImGui::AlignTextToFramePadding();
            ImGui::TextColored(ImVec4(1.0f, 0.8f, 0.0f, 1.0f), "%s", ICON_FA_FOLDER_OPEN);
            ImGui::SameLine();
            ImGui::TextUnformatted(entry.path.c_str());
            rowButtons(i, 0.0f);
            ImGui::EndGroup();
            ImGui::SetItemTooltip("Every image in this folder is a frame, by file name");
            if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenBlockedByActiveItem)) {
                listHoverEntry = i;
            }

            // its frames, which follow the files
            ImGui::Indent();
            const fs::path folder = FileUtils::pathFromUtf8(entry.path);
            for (size_t f = 0; packed && f < packed->frames.size(); f++) {
                const SheetFrame& frame = packed->frames[f];
                if (FileUtils::pathFromUtf8(frame.image).parent_path() != folder) {
                    continue;
                }
                ImGui::PushID(static_cast<int>(f));
                if (frame.name == previewHoverFrame) {
                    highlightRow(thumbSize);
                }
                ImGui::BeginGroup();
                if (render) {
                    drawFrameImage(render, *packed, frame, thumbSize);
                } else {
                    ImGui::Dummy(ImVec2(thumbSize, thumbSize));
                }
                ImGui::SameLine();
                ImGui::SetCursorPosY(ImGui::GetCursorPosY() + (thumbSize - ImGui::GetTextLineHeight()) * 0.5f);
                ImGui::TextUnformatted(frame.name.c_str());
                ImGui::EndGroup();
                frameTooltip(frame);
                if (ImGui::IsItemHovered()) {
                    listHoverFrame = frame.name;
                }
                ImGui::PopID();
            }
            ImGui::Unindent();
        } else {
            const std::string name = entry.name.empty() ? SpriteSheet::getDefaultName(entry.path) : entry.name;
            const SheetFrame* frame = packed ? packed->findFrame(name) : nullptr;
            // an image listed before has the name, so this one is not packed
            const bool shadowed = frame && frame->image != entry.path;
            if (shadowed) {
                frame = nullptr;
            }
            if (frame && name == previewHoverFrame) {
                highlightRow(thumbSize);
            }
            ImGui::BeginGroup();
            if (render && frame) {
                drawFrameImage(render, *packed, *frame, thumbSize);
                frameTooltip(*frame);
            } else if (shadowed) {
                const ImVec2 slot = ImGui::GetCursorScreenPos();
                const ImVec2 iconSize = ImGui::CalcTextSize(ICON_FA_TRIANGLE_EXCLAMATION);
                ImGui::Dummy(ImVec2(thumbSize, thumbSize));
                ImGui::GetWindowDrawList()->AddText(ImVec2(slot.x + (thumbSize - iconSize.x) * 0.5f, slot.y + (thumbSize - iconSize.y) * 0.5f),
                    IM_COL32(255, 128, 0, 255), ICON_FA_TRIANGLE_EXCLAMATION);
                ImGui::SetItemTooltip("%s is not packed: an image listed before has this frame name. Rename one of them.", entry.path.c_str());
            } else {
                ImGui::Dummy(ImVec2(thumbSize, thumbSize));
                ImGui::SetItemTooltip("%s", entry.path.c_str());
            }
            ImGui::SameLine();
            ImGui::SetCursorPosY(ImGui::GetCursorPosY() + (thumbSize - ImGui::GetFrameHeight()) * 0.5f);

            char buffer[128];
            std::snprintf(buffer, sizeof(buffer), "%s", name.c_str());
            ImGui::SetNextItemWidth(std::max(ImGui::GetFontSize() * 4.0f, ImGui::GetContentRegionAvail().x - buttonsWidth - style.ItemSpacing.x));
            ImGui::InputText("##name", buffer, sizeof(buffer));
            ImGui::SetItemTooltip("Frame name, which sprites and scripts use");
            if (ImGui::IsItemDeactivatedAfterEdit() && name != buffer && buffer[0] != '\0') {
                // frames of folders too
                const bool taken = (packed && packed->findFrame(buffer)) ||
                    std::any_of(sheet.entries.begin(), sheet.entries.end(), [&](const SpriteSheet::Entry& other) {
                        return !other.folder && (other.name.empty() ? SpriteSheet::getDefaultName(other.path) : other.name) == buffer;
                    });
                if (taken) {
                    Out::warning("Sprite sheet already has a frame named \"%s\"", buffer);
                } else {
                    entry.name = buffer == SpriteSheet::getDefaultName(entry.path) ? "" : buffer;
                    renamed = true;
                }
            }

            rowButtons(i, (thumbSize - ImGui::GetFrameHeight()) * 0.5f);
            ImGui::EndGroup();
            if (frame && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenBlockedByActiveItem)) {
                listHoverFrame = name;
            }
        }

        ImGui::PopID();
    }

    if (moveFrom >= 0) {
        std::swap(edited.entries[moveFrom], edited.entries[moveTo]);
    } else if (removeIndex >= 0) {
        edited.entries.erase(edited.entries.begin() + removeIndex);
    }
    if (renamed || moveFrom >= 0 || removeIndex >= 0) {
        applyEdit();
    }
}

void editor::SpriteSheetWindow::drawPreview(const PackedSheet* packed) {
    previewHoverFrame.clear();
    if (!packed) {
        ImGui::TextColored(ImVec4(1.0f, 0.5f, 0.0f, 1.0f), "The sheet could not be packed, see the Output window.");
        return;
    }

    TextureRender* render = preview.getRender();
    if (!render || !render->isCreated()) {
        ImGui::TextDisabled("The packed image is unavailable.");
        return;
    }

    // how much of the image the frames take
    float used = 0.0f;
    for (const SheetFrame& frame : packed->frames) {
        used += frame.rect.getWidth() * frame.rect.getHeight();
    }
    char info[64];
    std::snprintf(info, sizeof(info), "%zu %s, %.0f%% used", packed->frames.size(), packed->frames.size() == 1 ? "frame" : "frames",
        100.0f * used / (static_cast<float>(packed->width) * packed->height));

    // the toolbar row rises by this, out of a child with no padding
    ImGui::SetCursorPosY(ImGui::GetCursorPosY() + (ImGui::GetFrameHeight() - ImGui::GetTextLineHeight()) * 0.5f);
    canvas.drawToolbar(static_cast<float>(packed->width), static_cast<float>(packed->height), info);
    const ImageCanvas::View view = canvas.draw(render, static_cast<float>(packed->width), static_cast<float>(packed->height));

    // the frames of the row under the pointer, or of its folder
    const SpriteSheet::Entry* folder = (listHoverEntry >= 0 && listHoverEntry < static_cast<int>(sheet.entries.size()))
        ? &sheet.entries[listHoverEntry] : nullptr;
    const ImVec2 mouse = ImGui::GetIO().MousePos;
    const bool pointing = view.hovered && !ImGui::IsMouseDown(ImGuiMouseButton_Left) && !ImGui::IsMouseDown(ImGuiMouseButton_Middle);

    ImDrawList* drawList = ImGui::GetWindowDrawList();
    drawList->PushClipRect(view.canvasMin, view.canvasMax, true);
    const SheetFrame* pointed = nullptr;
    for (const SheetFrame& frame : packed->frames) {
        const ImVec2 frameMin(view.imageMin.x + frame.rect.getX() * view.scale, view.imageMin.y + frame.rect.getY() * view.scale);
        const ImVec2 frameMax(frameMin.x + frame.rect.getWidth() * view.scale, frameMin.y + frame.rect.getHeight() * view.scale);
        if (pointing && mouse.x >= frameMin.x && mouse.x < frameMax.x && mouse.y >= frameMin.y && mouse.y < frameMax.y) {
            pointed = &frame;
        }
        const bool highlighted = &frame == pointed || frame.name == listHoverFrame ||
            (folder && FileUtils::pathFromUtf8(frame.image).parent_path() == FileUtils::pathFromUtf8(folder->path));
        if (highlighted) {
            drawList->AddRect(frameMin, frameMax, IM_COL32(255, 200, 60, 255), 0.0f, ImDrawFlags_None, Theme::dpi(2.0f));
        } else {
            drawList->AddRect(frameMin, frameMax, IM_COL32(255, 255, 255, 70));
        }
    }
    drawList->PopClipRect();

    if (pointed) {
        previewHoverFrame = pointed->name;
        if (ImGui::BeginTooltip()) {
            ImGui::TextUnformatted(pointed->name.c_str());
            ImGui::TextDisabled("%s", pointed->image.c_str());
            ImGui::TextDisabled("%u x %u", pointed->width, pointed->height);
            ImGui::EndTooltip();
        }
    }
}

void editor::SpriteSheetWindow::show() {
    if (!windowOpen) {
        focused = false;
        return;
    }

    ImGui::SetNextWindowSize(ImVec2(Theme::dpi(720.0f), Theme::dpi(520.0f)), ImGuiCond_FirstUseEver);
    if (focusRequested) {
        ImGui::SetNextWindowFocus();
        focusRequested = false;
    }

    const std::string title = std::string(ICON_FA_IMAGES "  ") +
        (sheetPath.empty() ? WINDOW_NAME : FileUtils::pathToUtf8(FileUtils::pathFromUtf8(sheetPath).filename())) + WINDOW_ID;
    if (!ImGui::Begin(title.c_str(), &windowOpen)) {
        focused = false;
        ImGui::End();
        return;
    }
    focused = ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows);

    // imported again, as after undo or an outside edit
    std::error_code ec;
    if (!sheetPath.empty() && !fs::is_regular_file(project->resolveAssetPath(FileUtils::pathFromUtf8(sheetPath)), ec)) {
        sheetPath.clear();
    } else if (!sheetPath.empty() && project->getSheetGeneration(sheetPath) != generation && !ImGui::IsAnyItemActive()) {
        load();
    }

    if (sheetPath.empty()) {
        ImGui::TextDisabled("Open a sprite sheet from the Resources browser.");
        ImGui::End();
        return;
    }
    if (!loadError.empty()) {
        ImGui::TextColored(ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled), "Unable to read the sprite sheet");
        ImGui::Spacing();
        ImGui::TextWrapped("%s", loadError.c_str());
        ImGui::End();
        return;
    }

    const PackedSheet* packed = project->getPackedSheet(sheetPath);

    const float sideWidth = std::min(ImGui::GetFontSize() * 22.0f, ImGui::GetContentRegionAvail().x * 0.5f);
    ImGui::BeginChild("##sheet_side", ImVec2(sideWidth, 0.0f));

    ImGui::SeparatorText("Packing");
    drawSettings();

    ImGui::SeparatorText("Images");
    if (ImGui::Button(ICON_FA_PLUS " Add Images", ImVec2(ImGui::GetContentRegionAvail().x, 0))) {
        addPaths(FileDialogs::openFileDialogMultiple());
    }
    ImGui::SetItemTooltip("Images and folders can also be dragged here from the Resources browser");
    ImGui::BeginChild("##sheet_entries");
    if (edited.entries.empty()) {
        ImGui::Spacing();
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
        ImGui::TextWrapped("Drag images or folders here from the Resources browser.");
        ImGui::PopStyleColor();
    }
    drawEntries(packed);
    ImGui::EndChild();
    if (ImGui::BeginDragDropTarget()) {
        if (const ImGuiPayload* payload = ImGui::AcceptDragDropPayload("resource_files")) {
            addPaths(Util::getStringsFromPayload(payload));
        }
        ImGui::EndDragDropTarget();
    }
    ImGui::EndChild();

    ImGui::SameLine();
    ImGui::BeginChild("##sheet_preview");
    drawPreview(packed);
    ImGui::EndChild();

    ImGui::End();
}
