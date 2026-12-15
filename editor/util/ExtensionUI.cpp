// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#include "ExtensionUI.h"

#include "util/FileDialogs.h"
#include "util/FileUtils.h"
#include "util/UIUtils.h"

#include "imgui.h"

#include <algorithm>
#include <cfloat>
#include <cstring>
#include <filesystem>
#include <vector>

using namespace doriax;
namespace fs = std::filesystem;

namespace {

    // Fields go in a "Name | field" table, as in the Properties window
    bool rowsOpen = false;
    bool rowsFailed = false;
    bool keepCell = false;
    bool afterSameLine = false;
    int tableCount = 0;
    ImGuiID labelsKey = 0;

    std::string visibleLabel(const char* label) {
        const char* end = std::strstr(label, "##");
        return end ? std::string(label, end) : std::string(label);
    }

    // the widest label of this window, last frame and this one
    float labelColumnWidth(float width) {
        ImGuiStorage* storage = ImGui::GetStateStorage();
        const ImGuiID frameKey = labelsKey;
        const ImGuiID lastKey = labelsKey + 1;
        const ImGuiID nextKey = labelsKey + 2;
        const int frame = ImGui::GetFrameCount();
        if (storage->GetInt(frameKey, -1) != frame) {
            storage->SetInt(frameKey, frame);
            storage->SetFloat(lastKey, storage->GetFloat(nextKey, 0.0f));
            storage->SetFloat(nextKey, 0.0f);
        }
        storage->SetFloat(nextKey, std::max(storage->GetFloat(nextKey, 0.0f), width));
        return std::max(storage->GetFloat(lastKey, 0.0f), width);
    }

    void closeRows() {
        if (rowsOpen) ImGui::EndTable();
        rowsOpen = false;
        rowsFailed = false;
    }

    // what is not a field ends the table, unless sameLine came first
    void leaveRows() {
        if (keepCell) {
            keepCell = false;
            return;
        }
        closeRows();
    }

    // after sameLine, what does not fit goes below
    void fitLine(float width) {
        if (afterSameLine && ImGui::GetContentRegionAvail().x < width) ImGui::NewLine();
        afterSameLine = false;
    }

    float buttonWidth(const char* label) {
        return ImGui::CalcTextSize(label, nullptr, true).x + ImGui::GetStyle().FramePadding.x * 2.0f;
    }

    // a label cut to the column, all of it in a tooltip
    void drawLabel(const std::string& label, float width) {
        ImGui::AlignTextToFramePadding();
        if (ImGui::CalcTextSize(label.c_str()).x <= width) {
            ImGui::TextUnformatted(label.c_str());
            return;
        }
        std::string shown = label;
        while (!shown.empty() && ImGui::CalcTextSize((shown + "...").c_str()).x > width) {
            // a whole character: its continuation bytes, then its first
            while (!shown.empty() && (static_cast<unsigned char>(shown.back()) & 0xC0) == 0x80) shown.pop_back();
            if (!shown.empty()) shown.pop_back();
        }
        ImGui::TextUnformatted((shown + "...").c_str());
        ImGui::SetItemTooltip("%s", label.c_str());
    }

    // the label's row; returns the field's id
    std::string beginField(const char* label) {
        keepCell = false;
        afterSameLine = false;
        const std::string name = visibleLabel(label);
        if (name.empty()) {
            closeRows();
            ImGui::SetNextItemWidth(-FLT_MIN);
            return label;
        }
        const float textWidth = ImGui::CalcTextSize(name.c_str()).x + ImGui::GetStyle().ItemInnerSpacing.x;
        const float width = std::min(labelColumnWidth(textWidth), ImGui::GetContentRegionAvail().x * 0.45f);
        if (!rowsOpen && !rowsFailed) {
            const std::string id = "##fields" + std::to_string(tableCount++);
            rowsOpen = ImGui::BeginTable(id.c_str(), 2, ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_NoSavedSettings);
            rowsFailed = !rowsOpen;
            if (rowsOpen) {
                ImGui::TableSetupColumn("Name", ImGuiTableColumnFlags_WidthFixed, std::max(1.0f, width));
                ImGui::TableSetupColumn("Value", ImGuiTableColumnFlags_WidthStretch);
            }
        }
        if (rowsOpen) {
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            drawLabel(name, ImGui::GetContentRegionAvail().x);
            ImGui::TableNextColumn();
        }
        ImGui::SetNextItemWidth(-FLT_MIN);
        return std::string("##") + label;
    }

}

void editor::ExtensionUI::begin() {
    rowsOpen = false;
    rowsFailed = false;
    keepCell = false;
    afterSameLine = false;
    tableCount = 0;
    labelsKey = ImGui::GetID("##labels");
}

void editor::ExtensionUI::end() {
    closeRows();
    keepCell = false;
}

void editor::ExtensionUI::text(const std::string& text) {
    leaveRows();
    fitLine(ImGui::CalcTextSize(text.data(), text.data() + text.size()).x);
    ImGui::TextUnformatted(text.data(), text.data() + text.size());
}

void editor::ExtensionUI::textWrapped(const char* text) {
    leaveRows();
    fitLine(std::min(ImGui::CalcTextSize(text).x, ImGui::GetFontSize() * 8.0f));
    ImGui::TextWrapped("%s", text);
}

void editor::ExtensionUI::textDisabled(const char* text) {
    leaveRows();
    fitLine(ImGui::CalcTextSize(text).x);
    ImGui::TextDisabled("%s", text);
}

void editor::ExtensionUI::separator() {
    closeRows();
    keepCell = false;
    afterSameLine = false;
    ImGui::Separator();
}

void editor::ExtensionUI::sameLine() {
    if (rowsOpen) keepCell = true;
    afterSameLine = true;
    ImGui::SameLine();
}

void editor::ExtensionUI::spacing() {
    closeRows();
    keepCell = false;
    afterSameLine = false;
    ImGui::Spacing();
}

bool editor::ExtensionUI::button(const char* label) {
    leaveRows();
    fitLine(buttonWidth(label));
    return ImGui::Button(label);
}

bool editor::ExtensionUI::collapsingHeader(const char* label, bool open) {
    closeRows();
    keepCell = false;
    afterSameLine = false;
    return ImGui::CollapsingHeader(label, open ? ImGuiTreeNodeFlags_DefaultOpen : 0);
}

bool editor::ExtensionUI::checkbox(const char* label, bool& value) {
    return ImGui::Checkbox(beginField(label).c_str(), &value);
}

namespace {

    bool textField(const std::string& id, std::string& text) {
        // room for the text and what is typed this frame
        std::vector<char> buffer(std::max<size_t>(text.size() + 1024, 4096));
        std::memcpy(buffer.data(), text.data(), text.size());
        buffer[text.size()] = '\0';
        const bool changed = ImGui::InputText(id.c_str(), buffer.data(), buffer.size());
        if (changed) text = buffer.data();
        return changed;
    }

}

bool editor::ExtensionUI::inputText(const char* label, std::string& text) {
    return textField(beginField(label), text);
}

bool editor::ExtensionUI::inputPath(const char* label, std::string& path, bool folder) {
    const std::string id = beginField(label);
    const float browseWidth = buttonWidth("Browse") + ImGui::GetStyle().ItemSpacing.x;
    ImGui::SetNextItemWidth(std::max(1.0f, ImGui::GetContentRegionAvail().x - browseWidth));
    bool changed = textField(id, path);
    ImGui::SameLine();
    // a "###" label would give the field's id to the button too
    ImGui::PushID(id.c_str());
    const bool browse = ImGui::Button("Browse");
    ImGui::PopID();
    if (browse) {
        std::error_code ec;
        fs::path start = FileUtils::pathFromUtf8(path);
        if (!fs::is_directory(start, ec)) start = start.parent_path();
        const std::string picked = FileDialogs::openFileDialog(FileUtils::pathToUtf8(start), FILE_DIALOG_ALL, folder);
        if (!picked.empty() && picked != path) {
            path = picked;
            changed = true;
        }
    }
    return changed;
}

bool editor::ExtensionUI::inputFloat(const char* label, float& value) {
    return UIUtils::inputFloat(beginField(label).c_str(), &value);
}

bool editor::ExtensionUI::inputInt(const char* label, int& value) {
    return UIUtils::inputInt(beginField(label).c_str(), &value);
}

bool editor::ExtensionUI::sliderFloat(const char* label, float& value, float minValue, float maxValue) {
    return UIUtils::sliderFloat(beginField(label).c_str(), &value, minValue, maxValue);
}

bool editor::ExtensionUI::combo(const char* label, int& index, const std::vector<std::string>& items) {
    bool changed = false;
    const char* preview = (index >= 0 && index < static_cast<int>(items.size())) ? items[index].c_str() : "";
    if (ImGui::BeginCombo(beginField(label).c_str(), preview)) {
        for (int i = 0; i < static_cast<int>(items.size()); i++) {
            ImGui::PushID(i);
            if (ImGui::Selectable(items[i].c_str(), i == index)) {
                changed = (i != index);
                index = i;
            }
            ImGui::PopID();
        }
        ImGui::EndCombo();
    }
    return changed;
}
