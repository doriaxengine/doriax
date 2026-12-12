// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#include "ExtensionUI.h"

#include "util/UIUtils.h"

#include "imgui.h"

#include <algorithm>
#include <cstring>
#include <vector>

using namespace doriax;

void editor::ExtensionUI::text(const std::string& text) {
    ImGui::TextUnformatted(text.data(), text.data() + text.size());
}

void editor::ExtensionUI::textWrapped(const char* text) {
    ImGui::TextWrapped("%s", text);
}

void editor::ExtensionUI::textDisabled(const char* text) {
    ImGui::TextDisabled("%s", text);
}

void editor::ExtensionUI::separator() {
    ImGui::Separator();
}

void editor::ExtensionUI::sameLine() {
    ImGui::SameLine();
}

void editor::ExtensionUI::spacing() {
    ImGui::Spacing();
}

bool editor::ExtensionUI::button(const char* label) {
    return ImGui::Button(label);
}

bool editor::ExtensionUI::collapsingHeader(const char* label, bool open) {
    return ImGui::CollapsingHeader(label, open ? ImGuiTreeNodeFlags_DefaultOpen : 0);
}

bool editor::ExtensionUI::checkbox(const char* label, bool& value) {
    return ImGui::Checkbox(label, &value);
}

bool editor::ExtensionUI::inputText(const char* label, std::string& text) {
    // room for the text and what is typed this frame
    std::vector<char> buffer(std::max<size_t>(text.size() + 1024, 4096));
    std::memcpy(buffer.data(), text.data(), text.size());
    buffer[text.size()] = '\0';
    const bool changed = ImGui::InputText(label, buffer.data(), buffer.size());
    // untouched, it stays whole
    if (changed) text = buffer.data();
    return changed;
}

bool editor::ExtensionUI::inputFloat(const char* label, float& value) {
    return UIUtils::inputFloat(label, &value);
}

bool editor::ExtensionUI::inputInt(const char* label, int& value) {
    return UIUtils::inputInt(label, &value);
}

bool editor::ExtensionUI::sliderFloat(const char* label, float& value, float minValue, float maxValue) {
    return UIUtils::sliderFloat(label, &value, minValue, maxValue);
}

bool editor::ExtensionUI::combo(const char* label, int& index, const std::vector<std::string>& items) {
    bool changed = false;
    const char* preview = (index >= 0 && index < static_cast<int>(items.size())) ? items[index].c_str() : "";
    if (ImGui::BeginCombo(label, preview)) {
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
