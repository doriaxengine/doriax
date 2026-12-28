// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#include "EditorExtension.h"

#include "ExtensionManager.h"
#include "ExtensionGizmo.h"
#include "util/FileUtils.h"
#include "util/SpriteSheet.h"
#include "util/Util.h"
#include "Out.h"
#include "Project.h"
#include "util/TextEncoding.h"
#include "ai/EditorActionExecutor.h"
#include "ai/EditorActionRegistry.h"
#include "ai/HttpClient.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <set>

using namespace doriax;

namespace fs = std::filesystem;

namespace {

    const char* eventNames[] = {
        "fileCreated", "fileChanged", "fileDeleted", "fileRenamed",
        "sceneOpened", "sceneSaved", "sceneClosed", "beforePlay", "playStarted", "playStopped",
        "beforeExport", "afterExport", "projectClosed"
    };

}

editor::EditorExtension::EditorExtension(ExtensionManager& manager, const std::string& plugin, const fs::path& dir)
    : manager(manager), plugin(plugin), dir(dir) {
}

editor::EditorExtension::~EditorExtension() {
    stopRuns();
}

const std::string& editor::EditorExtension::getPlugin() const {
    return plugin;
}

const fs::path& editor::EditorExtension::getDir() const {
    return dir;
}

editor::ExtensionManager& editor::EditorExtension::getManager() const {
    return manager;
}

void editor::EditorExtension::start() {
    sourcesState = getSourcesState();
    reopenWindows = getOpenWindows();
    std::vector<Window> waiting = std::move(windows);
    menuItems.clear();
    windows.clear();
    handlers.clear();
    gizmos.clear();
    contextItems.clear();
    inspectors.clear();
    toolbarButtons.clear();
    clearAssetTypes();
    clearCode();
    exportExclusions.clear();
    manager.retryImports(plugin);

    startError.clear();
    starting = true;
    const std::string error = load();
    starting = false;
    if (!error.empty()) {
        startError = error;
        Out::error(error);
        // the windows it did not add again wait for the code, showing why
        for (Window& window : waiting) {
            const bool added = std::any_of(windows.begin(), windows.end(), [&window](const Window& other) { return other.title == window.title; });
            if (added) continue;
            window.draw = nullptr;
            window.error = error;
            windows.push_back(std::move(window));
        }
    }
}

std::set<std::string> editor::EditorExtension::getOpenWindows() const {
    std::set<std::string> titles = reopenWindows;
    for (const Window& window : windows) {
        if (window.open) titles.insert(window.title);
        else titles.erase(window.title);
    }
    return titles;
}

bool editor::EditorExtension::getRunFolder(const std::string& folder, fs::path& path) const {
    Project* project = manager.getProject();
    path = project ? project->getProjectPath() : fs::path();
    if (folder.empty()) return true;
    path /= fs::u8path(folder);
    std::error_code ec;
    return fs::is_directory(path, ec);
}

void editor::EditorExtension::stop() {
    stopRuns();
    menuItems.clear();
    handlers.clear();
    gizmos.clear();
    contextItems.clear();
    inspectors.clear();
    toolbarButtons.clear();
    clearAssetTypes();
    clearCode();
    exportExclusions.clear();
    for (Window& window : windows) {
        window.draw = nullptr;
    }
}

void editor::EditorExtension::log(LogLevel level, const std::string& text) {
    const std::string line = "[" + plugin + "] " + text;
    if (level == LogLevel::Error) Out::error(line);
    else if (level == LogLevel::Warning) Out::warning(line);
    else Out::info(line);
}

namespace {

    bool isMenuPath(const std::string& path) {
        return !path.empty() && path.front() != '/' && path.back() != '/' && path.find("//") == std::string::npos;
    }

    // function keys with any modifiers, Ctrl ones with any others
    bool isEditorShortcut(const editor::EditorExtension::Shortcut& shortcut) {
        static const std::set<std::string> functionKeys = {"F1", "F2", "F5", "F6", "F7", "F8", "F9", "F10", "F11"};
        static const std::string ctrlKeys = "ACDFHOQSVXYZ0";
        if (functionKeys.count(shortcut.key) || (shortcut.alt && shortcut.key == "F4")) return true;
        return shortcut.ctrl && shortcut.key.size() == 1 && ctrlKeys.find(shortcut.key[0]) != std::string::npos;
    }

}

std::string editor::EditorExtension::Shortcut::getText() const {
    if (key.empty()) return "";
    return std::string(ctrl ? "Ctrl+" : "") + (alt ? "Alt+" : "") + (shift ? "Shift+" : "") + key;
}

std::string editor::EditorExtension::readShortcut(const std::string& text, Shortcut& shortcut) {
    shortcut = Shortcut();
    const std::string format = "the shortcut \"" + text + "\" is modifiers and a key, as \"Ctrl+Shift+B\"";
    size_t start = 0;
    while (true) {
        const size_t plus = text.find('+', start);
        std::string part = text.substr(start, plus == std::string::npos ? std::string::npos : plus - start);
        part.erase(0, part.find_first_not_of(' '));
        part.erase(part.find_last_not_of(' ') + 1);
        std::string lower = part;
        for (char& c : lower) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        const bool functionKey = lower.size() > 1 && lower.size() <= 3 && lower[0] == 'f'
            && lower.find_first_not_of("0123456789", 1) == std::string::npos;
        const int number = functionKey ? std::atoi(lower.c_str() + 1) : 0;
        if (!shortcut.key.empty()) return format;
        if (lower == "ctrl" || lower == "cmd") shortcut.ctrl = true;
        else if (lower == "alt" || lower == "option") shortcut.alt = true;
        else if (lower == "shift") shortcut.shift = true;
        else if (lower.size() == 1 && ((lower[0] >= 'a' && lower[0] <= 'z') || (lower[0] >= '0' && lower[0] <= '9'))) {
            shortcut.key = std::string(1, static_cast<char>(std::toupper(static_cast<unsigned char>(lower[0]))));
        } else if (number >= 1 && number <= 12) shortcut.key = "F" + std::to_string(number);
        else return format;
        if (plus == std::string::npos) break;
        start = plus + 1;
    }
    if (shortcut.key.empty()) return format;
    // so it never takes a key that is typed
    if (shortcut.key.size() == 1 && !shortcut.ctrl && !shortcut.alt) {
        return "the shortcut " + shortcut.getText() + " needs Ctrl or Alt, or a key from F1 to F12";
    }
    if (isEditorShortcut(shortcut)) return "the editor takes " + shortcut.getText();
    return "";
}

std::string editor::EditorExtension::addMenuItem(const std::string& path, std::function<void()> run, const std::string& shortcut) {
    if (manager.isDrawing()) return "Editor.addMenuItem can't run while a window draws";
    if (!isMenuPath(path)) {
        return "Editor.addMenuItem(\"" + path + "\"): every part of the path needs a name";
    }
    MenuItem item{path, std::move(run), {}};
    if (!shortcut.empty()) {
        const std::string error = readShortcut(shortcut, item.shortcut);
        if (!error.empty()) return "Editor.addMenuItem(\"" + path + "\"): " + error;
        const std::string owner = manager.findShortcut(item.shortcut, *this);
        if (!owner.empty()) {
            log(LogLevel::Warning, item.shortcut.getText() + " runs " + owner + ", so \"" + path + "\" has no shortcut");
            item.shortcut = Shortcut();
        }
    }
    menuItems.push_back(std::move(item));
    return "";
}

std::string editor::EditorExtension::addMenuSeparator(const std::string& path) {
    if (manager.isDrawing()) return "Editor.addMenuSeparator can't run while a window draws";
    // "Group/" and "Group" are the same menu; "" is the Plugins menu
    std::string menu = path;
    if (!menu.empty() && menu.back() == '/') menu.pop_back();
    if (!menu.empty() && !isMenuPath(menu)) {
        return "Editor.addMenuSeparator(\"" + path + "\"): every part of the path needs a name";
    }
    MenuItem item{menu, nullptr, {}};
    item.separator = true;
    menuItems.push_back(std::move(item));
    return "";
}

std::string editor::EditorExtension::addWindow(const std::string& title, std::function<void()> draw, bool open) {
    if (manager.isDrawing()) return "Editor.addWindow can't run while a window draws";
    if (title.empty()) return "Editor.addWindow: the title is empty";
    for (Window& window : windows) {
        if (window.title == title) {
            window.draw = std::move(draw);
            window.open = window.open || open;
            window.error.clear();
            return "";
        }
    }
    windows.push_back({title, std::move(draw), open || reopenWindows.count(title) > 0, ""});
    return "";
}

bool editor::EditorExtension::setWindowOpen(const std::string& title, bool open) {
    for (Window& window : windows) {
        if (window.title == title) {
            window.open = open;
            return true;
        }
    }
    return false;
}

std::string editor::EditorExtension::on(const std::string& event, std::function<std::string(const std::vector<std::string>&)> run) {
    const auto known = std::find_if(std::begin(eventNames), std::end(eventNames),
        [&event](const char* name) { return event == name; });
    if (known == std::end(eventNames)) {
        return "Editor.on(\"" + event + "\"): no event with this name";
    }
    handlers.push_back({event, std::move(run)});
    return "";
}

std::string editor::EditorExtension::addContextItem(const std::string& menu, const std::string& path, std::function<void(const Context&)> run) {
    if (menu != "entity" && menu != "file") {
        return "Editor.addContextItem(\"" + menu + "\"): the menu is \"entity\" or \"file\"";
    }
    if (!isMenuPath(path)) {
        return "Editor.addContextItem(\"" + path + "\"): every part of the path needs a name";
    }
    contextItems.push_back({menu, path, std::move(run)});
    return "";
}

std::string editor::EditorExtension::addInspector(const std::string& title, const std::vector<std::string>& components, std::function<void(const Context&)> draw) {
    if (manager.isDrawing()) return "Editor.addInspector can't run while a window draws";
    if (title.empty()) return "Editor.addInspector: the title is empty";
    for (Inspector& inspector : inspectors) {
        if (inspector.title == title) {
            inspector.components = components;
            inspector.draw = std::move(draw);
            inspector.error.clear();
            return "";
        }
    }
    inspectors.push_back({title, components, std::move(draw), ""});
    return "";
}

std::string editor::EditorExtension::addToolbarButton(const std::string& label, const std::string& tooltip, std::function<void(const Context&)> run) {
    if (label.empty()) return "Editor.addToolbarButton: the label is empty";
    for (ToolbarButton& button : toolbarButtons) {
        if (button.label == label) {
            button.tooltip = tooltip;
            button.run = std::move(run);
            return "";
        }
    }
    toolbarButtons.push_back({label, tooltip, std::move(run)});
    return "";
}

void editor::EditorExtension::clearAssetTypes() {
    if (assetTypes.empty()) return;
    assetTypes.clear();
    manager.assetTypesChanged();
}

std::string editor::EditorExtension::addAssetType(AssetType type) {
    if (type.name.empty()) return "Editor.addAssetType: the name is empty";
    if (type.extensions.empty()) return "Editor.addAssetType(\"" + type.name + "\") needs an extension";
    for (std::string& extension : type.extensions) {
        if (extension.size() < 2 || extension[0] != '.' || extension.find_first_of("/\\") != std::string::npos) {
            return "Editor.addAssetType(\"" + extension + "\"): an extension starts with a dot, as \".txt\"";
        }
        if (extension.find('.', 1) != std::string::npos) {
            return "Editor.addAssetType(\"" + extension + "\"): only the last extension of a name counts, as \"" + extension.substr(extension.rfind('.')) + "\"";
        }
        std::transform(extension.begin(), extension.end(), extension.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        // what the editor opens itself stays its own
        if (Util::isImageFile(extension) || Util::isSceneFile(extension) || Util::isMaterialFile(extension) || Util::isBundleFile(extension)
                || Util::isModelFile(extension) || Util::isLuaFile(extension) || Util::isHeaderFile(extension) || Util::isSourceFile(extension)
                || Util::isAudioFile(extension) || Util::isFontFile(extension) || Util::isGraphFile(extension)
                || SpriteSheet::isSheetFile(fs::u8path("file" + extension))) {
            return "Editor.addAssetType(\"" + extension + "\"): the editor has its own type for it";
        }
        for (const AssetType& other : assetTypes) {
            if (std::find(other.extensions.begin(), other.extensions.end(), extension) != other.extensions.end()) {
                return "Editor.addAssetType(\"" + extension + "\"): the plugin has a type for it already";
            }
        }
        EditorExtension* owner = nullptr;
        if (manager.findAssetType("file" + extension, &owner) && owner->getPlugin() != plugin) {
            log(LogLevel::Warning, "Plugin " + owner->getPlugin() + " handles " + extension + " files already, and keeps them");
        }
    }
    if (!type.icon.empty()) {
        const fs::path icon = dir.parent_path() / fs::u8path(type.icon);
        std::error_code ec;
        if (!fs::is_regular_file(icon, ec)) return "Editor.addAssetType: no icon at " + FileUtils::pathToGenericUtf8(icon);
        type.icon = FileUtils::pathToUtf8(icon);
    }
    assetTypes.push_back(std::move(type));
    manager.assetTypesChanged();
    return "";
}

void editor::EditorExtension::clearCode() {
    if (languages.empty() && scriptSources.empty() && scriptTypes.empty()) return;
    languages.clear();
    scriptSources.clear();
    scriptTypes.clear();
    manager.codeChanged();
}

std::string editor::EditorExtension::getScriptOutputPath() const {
    const Project* project = manager.getProject();
    if (!project) return "";
    const fs::path path = project->getScriptOutputPath(plugin);
    // the plugin makes its own folder in it
    std::error_code ec;
    fs::create_directories(path.parent_path(), ec);
    return FileUtils::pathToGenericUtf8(path);
}

std::string editor::EditorExtension::addScriptType(ScriptType type) {
    if (type.name.empty()) return "Editor.addScriptType: the name is empty";
    const std::string function = "Editor.addScriptType(\"" + type.name + "\")";
    if (type.extensions.empty()) return function + " needs an extension";
    if (!type.target.empty() && type.target != "lua" && type.target != "cpp") return function + ": the target is \"lua\" or \"cpp\"";
    for (std::string& extension : type.extensions) {
        if (extension.size() < 2 || extension[0] != '.' || extension.find_first_of("/\\.", 1) != std::string::npos) {
            return function + ": an extension starts with a dot, as \".ts\"";
        }
        for (char& c : extension) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        if (Util::isScriptFile(extension) || Util::isSourceFile(extension) || Util::isGraphFile(extension) || Util::isSceneFile(extension) ||
                Util::isMaterialFile(extension) || Util::isBundleFile(extension)) {
            return function + ": the editor has " + extension + " files itself";
        }
        const std::string owner = manager.findScriptType(extension, *this);
        if (!owner.empty()) return function + ": " + extension + " files are " + owner + " already";
    }
    std::vector<std::string> unique;
    for (const std::string& extension : type.extensions) {
        if (std::find(unique.begin(), unique.end(), extension) == unique.end()) unique.push_back(extension);
    }
    type.extensions = std::move(unique);
    scriptTypes.push_back(std::move(type));
    manager.codeChanged();
    return "";
}

std::string editor::EditorExtension::addLanguage(Language language) {
    if (language.name.empty()) return "Editor.addLanguage: the name is empty";
    const std::string function = "Editor.addLanguage(\"" + language.name + "\")";
    if (language.extensions.empty()) return function + " needs an extension";
    for (std::string& extension : language.extensions) {
        if (extension.size() < 2 || extension[0] != '.' || extension.find_first_of("/\\.", 1) != std::string::npos) {
            return function + ": an extension starts with a dot, as \".txt\"";
        }
        std::transform(extension.begin(), extension.end(), extension.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        // what the editor highlights itself stays its own
        if (Util::isLuaFile(extension) || Util::isSourceFile(extension) || Util::isHeaderFile(extension)
                || Util::isShaderFile(extension) || extension == ".c" || extension == ".cmake") {
            return function + ": the editor highlights " + extension + " files itself";
        }
        for (const Language& other : languages) {
            if (std::find(other.extensions.begin(), other.extensions.end(), extension) != other.extensions.end()) {
                return function + ": the plugin has a language for " + extension + " already";
            }
        }
        EditorExtension* owner = nullptr;
        if (manager.findLanguage("file" + extension, &owner) && owner->getPlugin() != plugin) {
            log(LogLevel::Warning, "Plugin " + owner->getPlugin() + " highlights " + extension + " files already, and keeps them");
        }
    }
    if (language.blockCommentStart.empty() != language.blockCommentEnd.empty()) {
        return function + ": a block comment has a start and an end";
    }
    for (const char mark : language.quotes) {
        if (std::isalnum(static_cast<unsigned char>(mark)) || std::isspace(static_cast<unsigned char>(mark)) || static_cast<unsigned char>(mark) >= 0x80) {
            return function + ": quotes are marks, as '\"'";
        }
    }
    for (const std::string& mark : language.longStrings) {
        const bool space = std::any_of(mark.begin(), mark.end(), [](unsigned char c) { return std::isspace(c); });
        if (mark.empty() || space) return function + ": a long string mark is a text with no spaces";
    }
    languages.push_back(std::move(language));
    manager.codeChanged();
    return "";
}

namespace {

    // a path in the project, with "/"; false when it leaves it
    bool cleanProjectPath(std::string& path) {
        std::replace(path.begin(), path.end(), '\\', '/');
        if (path.empty() || path[0] == '/') return false;
        path = editor::FileUtils::pathToGenericUtf8(fs::u8path(path).lexically_normal());
        while (path.size() > 1 && path.back() == '/') path.pop_back();
        const fs::path parts = fs::u8path(path);
        const bool up = std::any_of(parts.begin(), parts.end(), [](const fs::path& part) { return part == ".."; });
        return !path.empty() && path != "." && path[0] != '/' && !up && !parts.has_root_name();
    }

}

std::string editor::EditorExtension::excludeFromExport(const std::vector<std::string>& patterns) {
    // all or none
    std::vector<std::string> cleaned;
    for (const std::string& pattern : patterns) {
        std::string clean = pattern;
        std::replace(clean.begin(), clean.end(), '\\', '/');
        const bool root = clean.rfind("./", 0) == 0;
        if (!cleanProjectPath(clean)) {
            return "Editor.excludeFromExport(\"" + pattern + "\"): a pattern is a name, as \"*.ts\", or a path in the project, as \"tools/data\"";
        }
        // "./name" is at the project folder only
        if (root && clean.find('/') == std::string::npos) clean = "/" + clean;
        cleaned.push_back(clean);
    }
    for (const std::string& clean : cleaned) {
        if (std::find(exportExclusions.begin(), exportExclusions.end(), clean) == exportExclusions.end()) exportExclusions.push_back(clean);
    }
    return "";
}

std::string editor::EditorExtension::setScriptSource(const std::string& script, const std::string& source) {
    const std::string function = "Editor.setScriptSource(\"" + script + "\", \"" + source + "\")";
    ScriptSource entry{script, source};
    if (!cleanProjectPath(entry.script)) return function + ": the script is a path in the project";
    if (!Util::isScriptFile(entry.script)) return function + ": the script is a Lua or C++ file, as \"scripts/*.lua\"";
    // no source: the script is its own again
    if (source.empty()) {
        const auto found = std::find_if(scriptSources.begin(), scriptSources.end(), [&entry](const ScriptSource& other) { return other.script == entry.script; });
        if (found == scriptSources.end()) return "";
        scriptSources.erase(found);
        manager.codeChanged();
        return "";
    }
    if (!cleanProjectPath(entry.source)) return function + ": the source is a path in the project";
    const auto stars = [](const std::string& text) { return std::count(text.begin(), text.end(), '*'); };
    if (stars(entry.script) > 1 || stars(entry.script) != stars(entry.source)) {
        return function + ": both have one '*' for the same part, as \"scripts/*.lua\" and \"ts/*.ts\", or none";
    }
    if (entry.script == entry.source) return function + ": a script is not its own source";
    for (ScriptSource& other : scriptSources) {
        if (other.script != entry.script) continue;
        if (other.source != entry.source) {
            other.source = entry.source;
            manager.codeChanged();
        }
        return "";
    }
    scriptSources.push_back(std::move(entry));
    manager.codeChanged();
    return "";
}

std::string editor::EditorExtension::setThumbnail(const std::string& path, const std::string& image) {
    std::string extension = FileUtils::pathToUtf8(fs::u8path(path).extension());
    std::transform(extension.begin(), extension.end(), extension.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    const bool mine = std::any_of(assetTypes.begin(), assetTypes.end(), [&extension](const AssetType& type) {
        return std::find(type.extensions.begin(), type.extensions.end(), extension) != type.extensions.end();
    });
    if (!mine) return "Editor.setThumbnail(\"" + path + "\"): the file is of no asset type of the plugin";
    if (!manager.setThumbnail(path, image)) return "Editor.setThumbnail(\"" + path + "\"): the file is outside the assets, or the image outside the project";
    return "";
}

editor::ai::Json editor::EditorExtension::getSetting(const std::string& name, bool user) const {
    const ai::Json& all = manager.getSettings(user);
    const auto mine = all.find(plugin);
    if (mine == all.end() || !mine->is_object()) return nullptr;
    const auto value = mine->find(name);
    return value == mine->end() ? ai::Json(nullptr) : *value;
}

std::string editor::EditorExtension::setSetting(const std::string& name, const ai::Json& value, bool user) {
    if (name.empty()) return "Editor.setSetting: the name is empty";
    // a copy, which the editor keeps once it is on disk
    ai::Json all = manager.getSettings(user);
    if (value.is_null()) {
        const auto mine = all.find(plugin);
        if (mine == all.end() || !mine->is_object() || !mine->erase(name)) return "";
        if (mine->empty()) all.erase(plugin);
    } else {
        if (!all[plugin].is_object()) all[plugin] = ai::Json::object();
        if (all[plugin].contains(name) && all[plugin][name] == value) return "";
        all[plugin][name] = value;
    }
    return manager.saveSettings(user, all) ? "" : "Editor.setSetting: the settings file could not be written";
}

void editor::EditorExtension::addGizmo(std::function<void(const GizmoView&)> draw) {
    gizmos.push_back(std::move(draw));
}

editor::EditorExtension::CallState editor::EditorExtension::call(const std::string& action, const ai::Json& arguments, ai::ActionResult& result) {
    Project* project = manager.getProject();
    if (!project) return CallState::NoProject;
    if (ai::EditorActionExecutor::mustWait(project, action, arguments)) return CallState::Busy;

    // from a draw, an import or beforeExport it would run in itself
    if (action == "export_project" && (manager.isBusy() || ExtensionGizmo::isDrawing())) {
        result = ai::ActionResult();
        result.success = false;
        result.message = "export_project can't run from a draw function, an import or beforeExport; call it from a menu item or a button's next frame";
        return CallState::Ran;
    }
    const std::string source = "Plugin " + plugin;
    ai::HttpClient httpClient;
    ai::EditorActionExecutor executor(project, manager.getResourcesWindow(), &httpClient);
    const uint64_t scenes = project->getScenesRevision();
    result = executor.execute(action, arguments);
    if (ExtensionGizmo::isDrawing() && project->getScenesRevision() != scenes) ExtensionGizmo::abandon();
    // once for each action in the drag of a handle, which calls every frame
    if (!ExtensionGizmo::isDragging()) dragActions.clear();
    if (result.success && !ai::EditorActionRegistry::isReadOnly(action)
            && (!ExtensionGizmo::isDragging() || dragActions.insert(action).second)) {
        Out::info(source + ": " + action);
    }
    ai::EditorActionExecutor::logFailure(result, source);
    return CallState::Ran;
}

int editor::EditorExtension::run(const std::string& command, const std::vector<std::string>& program, const fs::path& folder,
                                 std::function<void(const std::string&, int)> done, std::function<void(const std::string&)> line) {
    auto run = std::make_unique<Run>();
    Run* state = run.get();
    run->id = ++lastRun;
    run->command = command;
    for (const std::string& part : program) run->command += (run->command.empty() ? "" : " ") + part;
    run->waited = callingRun ? callingRun->waited : manager.areRunsWaited();
    // beforePlay may run inside another program's function
    run->forPlay = manager.isPreparingPlay() || (callingRun && callingRun->forPlay);
    run->done = std::move(done);
    run->line = std::move(line);
    run->runner.setRawOutput(true);
    run->runner.setQuiet(true);
    run->thread = std::thread([state, command, program, folder]() {
        const auto read = [state](const std::string& text) {
            std::lock_guard<std::mutex> lock(state->mutex);
            state->pending += text;
        };
        if (program.empty()) state->runner.run(command, folder, read);
        else state->runner.runProgram(program, folder, read);
        std::lock_guard<std::mutex> lock(state->mutex);
        state->ended = true;
    });
    runs.push_back(std::move(run));
    return state->id;
}

std::vector<std::string> editor::EditorExtension::getWaitedRuns() const {
    std::vector<std::string> commands;
    for (const auto& run : runs) {
        if (run->waited) commands.push_back(run->command);
    }
    return commands;
}

std::vector<std::string> editor::EditorExtension::getPlayRuns() const {
    std::vector<std::string> commands;
    for (const auto& run : runs) {
        if (run->forPlay && !run->cancelled) commands.push_back(run->command);
    }
    return commands;
}

void editor::EditorExtension::cancelPlayRuns() {
    for (auto& run : runs) {
        if (!run->forPlay || run->cancelled) continue;
        run->cancelled = true;
        run->runner.cancel();
    }
}

bool editor::EditorExtension::stopPlay(const std::string& reason) {
    Project* project = manager.getProject();
    const std::string text = "Plugin " + plugin + ": " + (reason.empty() ? "it stopped the scene" : reason);
    if (project && project->stopFromPlugin(text)) return true;
    // the ide command waits with no scene
    if (!manager.isPreparingPlay() && !(callingRun && callingRun->forPlay)) return false;
    manager.playRunStopped(text);
    return true;
}

bool editor::EditorExtension::cancel(int id) {
    for (auto& run : runs) {
        if (run->id != id || run->cancelled) continue;
        if (run->forPlay) manager.playRunStopped("Plugin " + plugin + ": it cancelled " + run->command + ", which Play waited for");
        // updateRuns() takes it away, without its function
        run->cancelled = true;
        run->runner.cancel();
        return true;
    }
    return false;
}

void editor::EditorExtension::failed(const std::string& error) {
    Out::error("Plugin " + plugin + ": " + error);
    lastError = error;
    if (starting && startError.empty()) startError = error;
}

const std::string& editor::EditorExtension::getStartError() const {
    return startError;
}

std::string editor::EditorExtension::getFilesState(const std::vector<fs::path>& files) const {
    std::vector<std::string> lines;
    for (const fs::path& file : files) {
        std::error_code ec;
        const fs::file_time_type time = fs::last_write_time(dir / file, ec);
        const uintmax_t size = ec ? 0 : fs::file_size(dir / file, ec);
        lines.push_back(FileUtils::pathToGenericUtf8(file) + "|" + std::to_string(static_cast<long long>(time.time_since_epoch().count())) + "|" + std::to_string(size));
    }
    std::sort(lines.begin(), lines.end());
    std::string state;
    for (const std::string& line : lines) state += line + "\n";
    return state;
}

void editor::EditorExtension::stopRuns() {
    for (auto& run : runs) {
        if (run->forPlay && !run->cancelled) manager.playRunStopped("Plugin " + plugin + ": it stopped while Play waited for " + run->command);
        run->runner.cancel();
    }
    for (auto& run : runs) {
        run->thread.join();
    }
    runs.clear();
}

void editor::EditorExtension::updateRuns() {
    for (size_t i = 0; i < runs.size(); i++) {
        Run* run = runs[i].get();
        bool ended = false;
        {
            std::lock_guard<std::mutex> lock(run->mutex);
            run->output += run->pending;
            run->pending.clear();
            ended = run->ended;
        }
        while (run->line && !run->cancelled) {
            size_t end = run->output.find('\n', run->lineStart);
            if (end == std::string::npos) {
                if (!ended || run->lineStart == run->output.size()) break;
                end = run->output.size();
            }
            std::string line = run->output.substr(run->lineStart, end - run->lineStart);
            run->lineStart = std::min(end + 1, run->output.size());
            if (!line.empty() && line.back() == '\r') line.pop_back();
            const Run* calling = callingRun;
            callingRun = run;
            run->line(TextEncoding::consoleToUtf8(line));
            callingRun = calling;
        }
        const size_t keep = size_t(8) << 20;
        if (run->output.size() > keep) {
            // not into a line its function has not had yet
            const size_t over = run->output.size() - keep;
            // a line longer than all of it gives way too
            const size_t cut = (run->line && run->lineStart > 0) ? std::min(over, run->lineStart) : over;
            // from the start of a character
            size_t whole = cut;
            while (whole < run->output.size() && (static_cast<unsigned char>(run->output[whole]) & 0xC0) == 0x80) whole++;
            run->output.erase(0, whole);
            run->lineStart = run->lineStart > whole ? run->lineStart - whole : 0;
        }
        if (!ended) continue;

        // out of the list first: its function can't cancel it
        std::unique_ptr<Run> finished = std::move(runs[i]);
        runs.erase(runs.begin() + i--);
        finished->thread.join();
        if (!finished->cancelled) {
            const Run* calling = callingRun;
            callingRun = finished.get();
            finished->done(TextEncoding::consoleToUtf8(finished->output), finished->runner.getExitCode());
            callingRun = calling;
        }
    }
}
