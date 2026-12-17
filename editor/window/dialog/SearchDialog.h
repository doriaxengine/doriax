// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#pragma once

#include "PlatformMenu.h"
#include <memory>
#include <optional>

namespace doriax::editor {

class Project;
class ResourcesWindow;
class CodeEditor;

struct SearchState;

class ResourceSearch {
    std::unique_ptr<SearchState> state;
public:
    ResourceSearch();
    ~ResourceSearch();
    void open(Project& project);
    bool visible() const { return state != nullptr; }
    void clear();
    bool active() const;
    void drawInput(float width);
    void drawResults(ResourcesWindow& resources);
};

class SearchDialog {
    std::unique_ptr<SearchState> state;
    bool requested = false;

public:
    SearchDialog();
    ~SearchDialog();
    void open();
    std::optional<PlatformMenuCommand> show(Project& project, ResourcesWindow& resources,
                                          CodeEditor& code, const PlatformMenuModel& menu,
                                          uint32_t searchCommandId);
};

}
