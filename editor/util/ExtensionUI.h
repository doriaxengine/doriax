// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#pragma once

#include <string>
#include <vector>

// Widgets of editor extensions' windows, for any language.
// The ones that edit a value return whether it changed this frame
namespace doriax::editor::ExtensionUI {

    // around each window or inspector that draws
    void begin();
    void end();

    void text(const std::string& text);
    void textWrapped(const char* text);
    void textDisabled(const char* text);
    void separator();
    void sameLine();
    void spacing();
    bool button(const char* label);
    bool collapsingHeader(const char* label, bool open);
    bool checkbox(const char* label, bool& value);
    bool inputText(const char* label, std::string& text);
    bool inputPath(const char* label, std::string& path, bool folder);
    bool inputFloat(const char* label, float& value);
    bool inputInt(const char* label, int& value);
    bool sliderFloat(const char* label, float& value, float minValue, float maxValue);
    bool combo(const char* label, int& index, const std::vector<std::string>& items);

}
