// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#include "SearchDialog.h"
#include "App.h"
#include "Backend.h"
#include "Catalog.h"
#include "Theme.h"
#include "window/Widgets.h"
#include "imgui_internal.h"
#include "external/IconsFontAwesome6.h"
#include "util/BidiText.h"
#include "util/FileUtils.h"
#include "util/Util.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <fstream>
#include <future>
#include <map>
#include <sstream>

namespace doriax::editor {
namespace {

enum Kind { All, Files, Scenes, Entities, Components, Text, EngineSource, Commands };
constexpr const char* labels[] = {"All", "Files", "Scenes", "Entities", "Components", "Text", "Engine", "Commands"};

struct Result {
    Kind kind;
    std::string label;
    fs::path path;
    int line = 0;
    uint32_t scene = NULL_PROJECT_SCENE;
    Entity entity = NULL_ENTITY;
    PlatformMenuCommand command;
};

int priority(const Result& result) {
    // Put navigation targets ahead of potentially hundreds of matching lines.
    if (result.kind == EngineSource) return result.line ? 7 : 6;
    if (result.kind == Text) return 5;
    if (result.kind == Commands) return 4;
    if (result.kind == Components) return 3;
    if (result.kind == Files) return 2;
    return 1;
}

std::string lower(std::string value) {
    for (char& c : value) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return value;
}

bool revealOnlyFile(const fs::path& path) {
    const auto extension = path.extension().string();
    return Util::isAudioFile(extension) || Util::isModelFile(extension) || Util::isFontFile(extension);
}

bool consumeEnter() {
    if (!ImGui::IsKeyPressed(ImGuiKey_Enter, false) && !ImGui::IsKeyPressed(ImGuiKey_KeypadEnter, false))
        return false;
    // The editor receiving focus later in this frame must not also insert a newline.
    ImGui::SetKeyOwner(ImGuiKey_Enter, ImGuiKeyOwner_Any, ImGuiInputFlags_LockUntilRelease);
    ImGui::SetKeyOwner(ImGuiKey_KeypadEnter, ImGuiKeyOwner_Any, ImGuiInputFlags_LockUntilRelease);
    return true;
}

using Buffers = std::map<fs::path, std::string>;
constexpr size_t maxLines = 500;
constexpr size_t maxBytes = 4 * 1024 * 1024;

void searchFolder(const fs::path& root, bool engine, bool filesOnly, const std::string& query,
                  const Buffers& buffers, const std::atomic_bool& cancel, std::vector<Result>& results) {
    if (root.empty()) return;
    size_t lines = 0;
    std::error_code ec;
    fs::recursive_directory_iterator it(root, fs::directory_options::skip_permission_denied, ec), end;
    for (; !ec && it != end && !cancel; it.increment(ec)) {
        const auto& path = it->path();
        std::error_code error;
        const auto filename = path.filename();
        if (filename.empty() || filename.native().front() == '.' || !FileUtils::isNarrowPath(path) || it->is_symlink(error)) {
            it.disable_recursion_pending();
            continue;
        }
        if (engine && path.parent_path() == root && it->is_directory(error) &&
            (filename == "libs" || filename == "workspaces")) {
            it.disable_recursion_pending();
            continue;
        }
        if (!it->is_regular_file(error)) continue;
        const auto relative = path.lexically_relative(root);
        const std::string name = FileUtils::pathToGenericUtf8(relative);
        if (filename != "project.yaml" && lower(name).find(query) != std::string::npos)
            results.push_back({engine ? EngineSource : Files, name, path});

        if (filesOnly || lines >= maxLines || Util::isAssetFile(path.extension().string())) continue;

        std::string content;
        auto buffer = buffers.find(path.lexically_normal());
        if (buffer != buffers.end()) {
            content = buffer->second;
        } else {
            const auto size = it->file_size(error);
            if (error || size > maxBytes) continue;
            std::ifstream input(path, std::ios::binary);
            content.resize(size);
            if (!input.read(content.data(), size) || content.find('\0') != std::string::npos) continue;
        }
        std::istringstream stream(content);
        std::string line;
        int number = 0;
        while (!cancel && lines < maxLines && std::getline(stream, line)) {
            ++number;
            if (!line.empty() && line.back() == '\r') line.pop_back();
            const auto pos = lower(line).find(query);
            if (pos == std::string::npos) continue;
            auto start = pos > 45 ? pos - 45 : 0;
            while (start < pos && (static_cast<unsigned char>(line[start]) & 0xc0) == 0x80) ++start;
            auto end = std::min(start + 160, line.size());
            while (end < line.size() && end > start && (static_cast<unsigned char>(line[end]) & 0xc0) == 0x80) --end;
            const auto preview = line.substr(start, end - start);
            results.push_back({engine ? EngineSource : Text, name + ":" + std::to_string(number) + "   " + preview, path, number});
            ++lines;
        }
    }
}

void collectCommands(const std::vector<PlatformMenuItem>& items, const std::string& parent,
                     uint32_t searchCommandId, std::vector<Result>& entries) {
    for (const auto& item : items) {
        if (!item.enabled) continue;
        if (item.type == PlatformMenuItemType::Submenu) {
            collectCommands(item.children, parent + item.label + " / ", searchCommandId, entries);
        } else if (item.type == PlatformMenuItemType::Command && item.command.id != searchCommandId) {
            Result entry{Commands, parent + item.label};
            entry.command = item.command;
            entries.push_back(std::move(entry));
        }
    }
}

void collectScenes(Project& project, std::vector<Result>& entries) {
    for (const auto& scene : project.getScenes()) {
        entries.push_back({Scenes, scene.name, scene.filepath, 0, scene.id});
        if (!scene.opened || !scene.scene) continue;
        for (auto entity : scene.entities) {
            if (!scene.scene->isEntityCreated(entity)) continue;
            const auto name = scene.scene->getEntityName(entity) + "  #" + std::to_string(entity);
            const auto location = "   /   " + scene.name;
            entries.push_back({Entities, name + location, {}, 0, scene.id, entity});
            for (auto component : Catalog::findComponents(scene.scene, entity)) {
                entries.push_back({Components, Catalog::getComponentName(component) + "   /   " + name + location,
                                   {}, 0, scene.id, entity});
            }
        }
    }
}

void selectScene(Project& project, const Result& result) {
    const auto* scene = project.getScene(result.scene);
    if (!scene) return;
    if (!scene->opened) {
        project.requestOpenScene(scene->filepath, false);
        return;
    }
    project.setSelectedSceneId(scene->id);
    project.setSelectedSceneForProperties(scene->id);
    const std::string window = "###Scene" + std::to_string(scene->id);
    ImGui::SetWindowCollapsed(window.c_str(), false);
    ImGui::SetWindowFocus(window.c_str());
    if (result.entity != NULL_ENTITY && scene->scene && scene->scene->isEntityCreated(result.entity)) {
        project.setSelectedEntity(scene->id, result.entity);
        auto* structure = Backend::getApp().getStructureWindow();
        structure->setOpen(true);
        structure->revealEntity(scene->id, result.entity);
    }
}

} // namespace

struct SearchState {
    fs::path root;
    char input[256] = {};
    Kind filter = All;
    int selected = 0;
    bool resetList = true;
    bool focusInput = true;
    std::vector<Result> entries, results;
    std::vector<int> visible;
    Buffers buffers;
    double deadline = 0;
    std::atomic_bool cancel{false};
    std::future<std::vector<Result>> worker;

    ~SearchState() { cancel = true; } // the future joins before buffers and cancel are destroyed

    void drawQuery(const char* hint, bool filesOnly) {
        // Keep Up/Down in the input while the result list handles the arrows.
        if (ImGui::InputTextWithHint("##query", hint, input, sizeof(input),
                                     ImGuiInputTextFlags_CallbackHistory, [](ImGuiInputTextCallbackData*) { return 0; })) {
            cancel = true;
            deadline = *input ? ImGui::GetTime() + 0.14 : 0;
            results.clear();
            resetList = true;
        }
        update(filesOnly);
    }

    void update(bool filesOnly) {
        if (worker.valid()) {
            if (worker.wait_for(std::chrono::seconds(0)) != std::future_status::ready) {
                Backend::getApp().requestRedraw();
                return;
            }
            auto found = worker.get();
            if (!cancel) {
                results = std::move(found);
                resetList = true;
            }
        }
        if (!deadline) return;
        Backend::getApp().requestRedraw();
        if (ImGui::GetTime() < deadline) return;
        deadline = 0;
        cancel = false;
        const auto engine = FileUtils::getEngineDir();
        worker = std::async(std::launch::async, [this, filesOnly, engine, query = lower(input)] {
            std::vector<Result> found;
            for (const auto& entry : entries) {
                if (cancel) return found;
                if (lower(entry.label).find(query) != std::string::npos) found.push_back(entry);
            }
            searchFolder(root, false, filesOnly, query, buffers, cancel, found);
            if (!filesOnly && !cancel) searchFolder(engine, true, false, query, buffers, cancel, found);
            std::stable_sort(found.begin(), found.end(), [](const Result& a, const Result& b) {
                const int left = priority(a), right = priority(b);
                if (left != right) return left < right;
                if (!a.line && !b.line) return a.label < b.label;
                return false;
            });
            return found;
        });
    }
};

ResourceSearch::ResourceSearch() = default;
ResourceSearch::~ResourceSearch() = default;

void ResourceSearch::clear() {
    state.reset();
}

bool ResourceSearch::active() const {
    return state && *state->input;
}

void ResourceSearch::open(Project& project) {
    if (!state) {
        state = std::make_unique<SearchState>();
        state->root = project.getProjectPath();
    }
    state->focusInput = true;
    Backend::getApp().requestRedraw();
}

void ResourceSearch::drawInput(float width) {
    ImGui::PushID("ResourceSearch");
    if (state->focusInput) {
        ImGui::SetKeyboardFocusHere();
        state->focusInput = false;
    }
    const bool focused = ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows);
    const float clearWidth = ImGui::CalcTextSize(ICON_FA_XMARK).x + 2 * ImGui::GetStyle().FramePadding.x;
    ImGui::SetNextItemWidth(std::max(1.f, width - clearWidth - ImGui::GetStyle().ItemSpacing.x));
    state->drawQuery("Search resources", true);
    ImGui::SameLine();
    if (ImGui::Button(ICON_FA_XMARK) || (focused && ImGui::IsKeyPressed(ImGuiKey_Escape, false))) {
        ImGui::ClearActiveID();
        clear();
        Backend::getApp().requestRedraw();
    }
    if (ImGui::IsItemHovered()) ImGui::SetTooltip("Close search (Esc)");
    ImGui::PopID();
}

void ResourceSearch::drawResults(ResourcesWindow& resources) {
    SearchState& s = *state;
    const int count = static_cast<int>(s.results.size());
    const bool focused = ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows);
    ImGui::BeginChild("##ResourceMatches", ImVec2(0, 0), true);
    if (s.resetList) {
        s.selected = 0;
        ImGui::SetScrollY(0);
        s.resetList = false;
    }
    if (s.deadline || s.worker.valid()) ImGui::TextDisabled("Searching...");
    else if (!count) ImGui::TextDisabled("No matching files");

    const int previous = s.selected;
    bool open = false, reveal = false;
    if (focused && count) {
        if (ImGui::IsKeyPressed(ImGuiKey_DownArrow) && s.selected + 1 < count) ++s.selected;
        if (ImGui::IsKeyPressed(ImGuiKey_UpArrow) && s.selected > 0) --s.selected;
        open = consumeEnter();
    }

    const float height = 2 * ImGui::GetTextLineHeightWithSpacing();
    const float buttonWidth = ImGui::CalcTextSize(ICON_FA_FOLDER_OPEN).x + 2 * ImGui::GetStyle().FramePadding.x;
    ImGuiListClipper clipper;
    clipper.Begin(count, height + ImGui::GetStyle().ItemSpacing.y);
    if (previous != s.selected) clipper.IncludeItemByIndex(s.selected);
    while (clipper.Step()) {
        for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i) {
            const auto& result = s.results[i];
            const float width = std::max(1.f, ImGui::GetContentRegionAvail().x - buttonWidth - ImGui::GetStyle().ItemSpacing.x);
            const ImVec2 pos = ImGui::GetCursorScreenPos();
            ImGui::PushID(i);
            if (ImGui::Selectable("##file", s.selected == i, ImGuiSelectableFlags_AllowDoubleClick, ImVec2(width, height))) {
                s.selected = i;
                open = ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left);
            }
            if (i == s.selected && previous != i) ImGui::SetScrollHereY();
            if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal)) ImGui::SetTooltip("%s", result.label.c_str());
            if (ImGui::BeginDragDropSource()) {
                const std::string path = result.path.string();
                ImGui::SetDragDropPayload("resource_files", path.c_str(), path.size() + 1);
                ImGui::TextUnformatted(result.label.c_str());
                ImGui::EndDragDropSource();
            }
            const auto name = BidiText::toVisual(FileUtils::pathToUtf8(result.path.filename()));
            const auto folder = BidiText::toVisual(FileUtils::pathToGenericUtf8(result.path.parent_path().lexically_relative(s.root)));
            auto* draw = ImGui::GetWindowDrawList();
            draw->PushClipRect(pos, ImVec2(pos.x + width, pos.y + height), true);
            const auto muted = ImGui::GetColorU32(ImGuiCol_TextDisabled);
            const float inset = ImGui::GetStyle().FramePadding.x;
            const float side = std::min(height, Theme::dpi(36.f));
            const float textX = pos.x + inset * 2 + side;
            int w, h;
            const auto preview = resources.getSearchPreview(result.path, w, h);
            if (w > 0 && h > 0) {
                const float scale = side / std::max(w, h);
                const ImVec2 topLeft(pos.x + inset + (side - scale * w) * 0.5f,
                                     pos.y + (height - scale * h) * 0.5f);
                Widgets::addImage(draw, preview, topLeft, ImVec2(topLeft.x + scale * w, topLeft.y + scale * h));
            }
            draw->AddText(ImVec2(textX, pos.y), ImGui::GetColorU32(ImGuiCol_Text), name.c_str());
            draw->AddText(ImVec2(textX, pos.y + ImGui::GetTextLineHeightWithSpacing()), muted,
                          folder == "." ? "/" : folder.c_str());
            draw->PopClipRect();
            ImGui::SameLine();
            if (ImGui::Button(ICON_FA_FOLDER_OPEN, ImVec2(buttonWidth, height))) {
                s.selected = i;
                reveal = true;
            }
            if (ImGui::IsItemHovered()) ImGui::SetTooltip("Show in folder");
            ImGui::PopID();
        }
    }
    ImGui::EndChild();
    if (open || reveal) {
        // Revealing the file clears the search, so keep a copy of its path.
        const auto path = s.results[s.selected].path;
        resources.openSearchResult(path, reveal || revealOnlyFile(path));
    }
}

SearchDialog::SearchDialog() = default;
SearchDialog::~SearchDialog() = default;

void SearchDialog::open() {
    requested = true;
}

std::optional<PlatformMenuCommand> SearchDialog::show(Project& project, ResourcesWindow& resources,
                                                      CodeEditor& code, const PlatformMenuModel& menu,
                                                      uint32_t searchCommandId) {
    if (!requested && !state) return {};
    const char* title = "Search Everywhere";
    if (requested) {
        requested = false;
        state = std::make_unique<SearchState>();
        state->root = project.getProjectPath();
        collectCommands(menu.menus, "", searchCommandId, state->entries);
        collectScenes(project, state->entries);
        for (const auto& path : code.getOpenPaths()) {
            if (code.isFileModified(path.string()))
                state->buffers[(state->root / path).lexically_normal()] = code.getText(path.string());
        }
        ImGui::OpenPopup(title);
    }

    auto* viewport = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(viewport->GetCenter(), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(std::min(Theme::dpi(790.f), viewport->Size.x * 0.92f),
                                   std::min(Theme::dpi(480.f), viewport->Size.y * 0.85f)), ImGuiCond_Appearing);
    bool open = true;
    if (!ImGui::BeginPopupModal(title, &open, ImGuiWindowFlags_NoSavedSettings)) {
        state.reset();
        return {};
    }

    SearchState& s = *state;
    if (s.focusInput) {
        ImGui::SetKeyboardFocusHere();
        s.focusInput = false;
    }
    ImGui::SetNextItemWidth(-1);
    const char* hint = "Search project, engine source and editor commands";
    s.drawQuery(hint, false);

    for (int i = All; i <= Commands; ++i) {
        const float width = ImGui::CalcTextSize(labels[i]).x + ImGui::GetFrameHeight()
            + ImGui::GetStyle().ItemInnerSpacing.x + ImGui::GetStyle().ItemSpacing.x;
        const float right = ImGui::GetCursorScreenPos().x + ImGui::GetContentRegionAvail().x;
        if (i != All && ImGui::GetItemRectMax().x + width < right) ImGui::SameLine();
        if (ImGui::RadioButton(labels[i], s.filter == i)) {
            s.filter = static_cast<Kind>(i);
            s.focusInput = true;
            s.resetList = true;
        }
    }

    if (s.resetList) {
        s.visible.clear();
        s.selected = 0;
        for (int i = 0; i < static_cast<int>(s.results.size()); ++i)
            if (s.filter == All || s.results[i].kind == s.filter) s.visible.push_back(i);
    }

    const int count = static_cast<int>(s.visible.size());
    const int previous = s.selected;
    if (ImGui::IsKeyPressed(ImGuiKey_DownArrow) && s.selected + 1 < count) ++s.selected;
    if (ImGui::IsKeyPressed(ImGuiKey_UpArrow) && s.selected > 0) --s.selected;
    const bool enter = consumeEnter();
    if (enter && !count) s.focusInput = true;
    const bool escape = ImGui::IsKeyPressed(ImGuiKey_Escape, false);
    bool activate = count && enter;
    ImGui::BeginChild("##results", ImVec2(0, -ImGui::GetFrameHeightWithSpacing()), true,
                      ImGuiWindowFlags_HorizontalScrollbar);
    if (s.resetList) {
        ImGui::SetScrollX(0);
        ImGui::SetScrollY(0);
        s.resetList = false;
    }
    if (!*s.input) ImGui::TextDisabled("Type to search");
    else if (s.deadline || s.worker.valid()) ImGui::TextDisabled("Searching...");
    else if (!count) ImGui::TextDisabled("No matches");

    ImGuiListClipper clipper;
    clipper.Begin(count);
    if (count) clipper.IncludeItemByIndex(s.selected);
    while (clipper.Step()) {
        for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i) {
            const Result& result = s.results[s.visible[i]];
            ImGui::PushID(i);
            if (ImGui::Selectable("##match", s.selected == i,
                                  ImGuiSelectableFlags_NoAutoClosePopups | ImGuiSelectableFlags_AllowDoubleClick)) {
                s.selected = i;
                activate = ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left);
            }
            if (i == s.selected && previous != i) ImGui::SetScrollHereY();
            ImGui::SameLine();
            ImGui::TextDisabled("%s", labels[result.kind]);
            ImGui::SameLine(Theme::dpi(115.f));
            ImGui::TextUnformatted(result.label.c_str());
            ImGui::PopID();
        }
    }
    ImGui::EndChild();

    const Result* selected = count ? &s.results[s.visible[s.selected]] : nullptr;
    bool reveal = false;
    if (!selected) {
        ImGui::TextDisabled("Text limits   %zu lines each in project and SDK, %zu MiB per file", maxLines, maxBytes / 1024 / 1024);
    }
    if (selected) {
        ImGui::TextDisabled("%d of %d", s.selected + 1, count);
        ImGui::SameLine();
        const bool revealOnly = selected->kind == Files && revealOnlyFile(selected->path);
        if (revealOnly) {
            reveal = activate || ImGui::Button("Show in Resources");
        } else if (ImGui::Button(selected->kind == Commands ? "Run" : "Open")) {
            activate = true;
        }
        if (selected->kind == Files && !revealOnly) {
            ImGui::SameLine();
            reveal = ImGui::Button("Show in Resources");
        }
    }
    std::optional<Result> chosen;
    if (escape || s.root != project.getProjectPath()) open = false;
    if (open && selected && (activate || reveal)) {
        chosen = *selected;
        open = false;
    }
    if (!open) ImGui::CloseCurrentPopup();
    ImGui::EndPopup();
    if (!open) state.reset();
    if (chosen) {
        switch (chosen->kind) {
            case Files: resources.openSearchResult(chosen->path, reveal); break;
            case Scenes:
            case Entities:
            case Components: selectScene(project, *chosen); break;
            case Text:
            case EngineSource: code.openFileAt(chosen->path.string(), chosen->line); break;
            case Commands: return chosen->command;
            default: break;
        }
    }
    return {};
}

} // namespace doriax::editor
