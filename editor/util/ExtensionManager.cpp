// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#include "ExtensionManager.h"

#include "EditorHost.h"

#include "LuaExtension.h"
#include "NativeExtension.h"
#include "Project.h"
#include "AppSettings.h"
#include "Out.h"
#include "Theme.h"
#include "util/ExtensionUI.h"
#include "util/FileHash.h"
#include "util/FileUtils.h"
#include "util/NativePlugins.h"
#include "util/PluginScripts.h"
#include "util/TextEncoding.h"
#include "util/UIUtils.h"
#include "util/Util.h"

#include "imgui.h"
#include "imgui_internal.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <fstream>
#include <map>
#include <thread>

#ifndef _WIN32
#include <signal.h>
#endif

using namespace doriax;

namespace fs = std::filesystem;

namespace {

    editor::PlatformMenuItem& submenu(std::vector<editor::PlatformMenuItem>& items, const std::string& label) {
        for (auto& item : items) {
            if (item.type == editor::PlatformMenuItemType::Submenu && item.label == label) return item;
        }
        editor::PlatformMenuItem item;
        item.type = editor::PlatformMenuItemType::Submenu;
        item.label = label;
        items.push_back(item);
        return items.back();
    }

    // null when no item made this menu yet
    std::vector<editor::PlatformMenuItem>* findMenu(std::vector<editor::PlatformMenuItem>& items, std::string path) {
        std::vector<editor::PlatformMenuItem>* found = &items;
        while (!path.empty()) {
            const size_t slash = path.find('/');
            const std::string label = path.substr(0, slash);
            path = (slash == std::string::npos) ? "" : path.substr(slash + 1);
            const auto menu = std::find_if(found->begin(), found->end(), [&label](const editor::PlatformMenuItem& item) {
                return item.type == editor::PlatformMenuItemType::Submenu && item.label == label;
            });
            if (menu == found->end()) return nullptr;
            found = &menu->children;
        }
        return found;
    }

    // separators that no item follows
    void trimSeparators(std::vector<editor::PlatformMenuItem>& items) {
        while (!items.empty() && items.back().type == editor::PlatformMenuItemType::Separator) items.pop_back();
        for (auto& item : items) trimSeparators(item.children);
    }

#ifndef _WIN32
    volatile sig_atomic_t waitInterrupted = 0;
    int waitDepth = 0;

    void interruptWait(int signal) {
        waitInterrupted = signal;
    }
#endif

    // Ctrl+C stops a wait; the programs end with the plugins
    struct InterruptGuard {
#ifndef _WIN32
        struct sigaction oldInt = {};
        struct sigaction oldTerm = {};
        bool resend;
        explicit InterruptGuard(bool resend = false) : resend(resend) {
            if (waitDepth++ > 0) return;
            waitInterrupted = 0;
            struct sigaction stop = {};
            stop.sa_handler = interruptWait;
            sigemptyset(&stop.sa_mask);
            sigaction(SIGINT, &stop, &oldInt);
            sigaction(SIGTERM, &stop, &oldTerm);
        }
        ~InterruptGuard() {
            if (--waitDepth > 0) return;
            sigaction(SIGINT, &oldInt, nullptr);
            sigaction(SIGTERM, &oldTerm, nullptr);
            if (resend && waitInterrupted) raise(waitInterrupted);
        }
        bool isInterrupted() const { return waitInterrupted; }
#else
        explicit InterruptGuard(bool = false) {}
        bool isInterrupted() const { return false; }
#endif
    };

    template<typename Uses>
    std::string pluginLabel(const std::vector<std::unique_ptr<editor::EditorExtension>>& extensions,
                            const std::string& plugin, const std::string& label, Uses uses) {
        for (const auto& extension : extensions) {
            if (extension->getPlugin() != plugin && uses(*extension)) return label + " (" + plugin + ")";
        }
        return label;
    }

    std::string windowLabel(const std::vector<std::unique_ptr<editor::EditorExtension>>& extensions,
                            const std::string& plugin, const std::string& title) {
        return pluginLabel(extensions, plugin, title, [&title](const editor::EditorExtension& other) {
            return std::any_of(other.windows.begin(), other.windows.end(), [&title](const auto& o) { return o.title == title; });
        });
    }

}

editor::ExtensionManager::ExtensionManager() = default;

editor::ExtensionManager::~ExtensionManager() {
    unload();
}

editor::Project* editor::ExtensionManager::getProject() const {
    return project;
}

editor::ResourcesWindow* editor::ExtensionManager::getResourcesWindow() const {
    return resourcesWindow;
}

bool editor::ExtensionManager::isDrawing() const {
    return drawing;
}

bool editor::ExtensionManager::isHeadless() const {
    return headless;
}

bool editor::ExtensionManager::isBusy() const {
    return busy > 0 || drawing;
}

bool editor::ExtensionManager::hasInspectors() const {
    return std::any_of(extensions.begin(), extensions.end(), [](const auto& part) { return !part->inspectors.empty(); });
}

bool editor::ExtensionManager::hasGizmos() const {
    return std::any_of(extensions.begin(), extensions.end(), [](const auto& part) { return !part->gizmos.empty(); });
}

bool editor::ExtensionManager::hasToolbarButtons() const {
    return std::any_of(extensions.begin(), extensions.end(), [](const auto& part) { return !part->toolbarButtons.empty(); });
}

bool editor::ExtensionManager::areRunsWaited() const {
    return runsWaited;
}

bool editor::ExtensionManager::isPreparingPlay() const {
    return preparingPlay;
}

void editor::ExtensionManager::reload() {
    reloadRequested = true;
}

std::vector<std::string> editor::ExtensionManager::takeTrustRequest() {
    if (trustAsked || untrustedPlugins.empty()) return {};
    trustAsked = true;
    return untrustedPlugins;
}

void editor::ExtensionManager::post(const std::string& event, const std::vector<std::string>& args) {
    std::lock_guard<std::mutex> lock(eventsMutex);
    events.push_back({event, args});
}

std::string editor::ExtensionManager::run(const std::string& event, const std::vector<std::string>& args) {
    if (event == "beforeExport") {
        for (const auto& extension : extensions) {
            if (extension->isLoading()) {
                return "Plugin " + extension->getPlugin() + ": its C++ editor part is still building; export again once it is loaded";
            }
            if (!extension->getStartError().empty()) {
                return "Plugin " + extension->getPlugin() + ": its editor part did not start, so its imports and export checks can't run. "
                    "Fix the error in the Output, or turn the plugin off in Project Settings";
            }
        }
    }
    if (event == "beforePlay") {
        for (const auto& extension : extensions) {
            if (extension->isLoading()) {
                return "Plugin " + extension->getPlugin() + ": its C++ editor part is still building; play again once it is loaded";
            }
            if (!extension->getStartError().empty()) {
                Out::warning("Plugin " + extension->getPlugin() + " did not start, so its beforePlay does not run");
            }
        }
        // the programs it starts make Play wait
        preparingPlay = true;
        const std::string stopped = dispatch({event, args});
        preparingPlay = false;
        return stopped;
    }
    if (event != "beforeExport") return dispatch({event, args});
    busy++;
    const std::string stopped = dispatch({event, args});
    busy--;
    return stopped;
}

std::string editor::ExtensionManager::importForExport() {
    const std::string failed = importAll();
    if (!flushAssetRecord() && failed.empty()) return "The record of what plugins imported, .doriax/plugin-imports.json, could not be written";
    return failed;
}

void editor::ExtensionManager::closeProject() {
    // what the project did last, then its end
    dispatchPending();
    for (auto& extension : extensions) extension->updateRuns();
    run("projectClosed");
    unload();
    loadedProjectPath.clear();
}

std::string editor::ExtensionManager::dispatch(const Event& event) {
    std::string stopped;
    for (auto& extension : extensions) {
        // a handler can add others
        const std::vector<EditorExtension::Handler> handlers = extension->handlers;
        for (const EditorExtension::Handler& handler : handlers) {
            if (handler.event != event.name) continue;
            const std::string reason = handler.run(event.args);
            if (stopped.empty() && !reason.empty()) stopped = "Plugin " + extension->getPlugin() + ": " + reason;
        }
    }
    return stopped;
}

void editor::ExtensionManager::dispatchPending() {
    std::vector<Event> pending;
    {
        std::lock_guard<std::mutex> lock(eventsMutex);
        pending.swap(events);
    }
    for (const Event& event : pending) {
        dispatch(event);
    }
}

void editor::ExtensionManager::updateFiles(const fs::path& projectPath, double now) {
    const bool imports = hasImports();
    const bool wanted = imports || std::any_of(extensions.begin(), extensions.end(), [](const auto& extension) {
        return std::any_of(extension->handlers.begin(), extension->handlers.end(),
            [](const EditorExtension::Handler& handler) { return handler.event.compare(0, 4, "file") == 0; });
    });

    if (filesScan.valid()) {
        if (filesScan.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return;
        FileScan scan = filesScan.get();
        if (wanted) {
            files = std::move(scan.files);
            // a failed one gave the last snapshot back, to try again
            if (scan.complete) {
                filesKnown = true;
                {
                    std::lock_guard<std::mutex> lock(eventsMutex);
                    events.insert(events.end(), scan.events.begin(), scan.events.end());
                }
                // not under an export, which copies what imports made
                if (imports && !(project && project->areFbxImportsPaused())) {
                    reconcileImports(files, !importsChecked);
                    // a part that still builds adds its types later
                    importsChecked = importsChecked || !isLoading();
                }
            }
        }
    }

    if (!wanted) {
        files.clear();
        filesKnown = false;
    } else if (now >= nextFilesScan) {
        nextFilesScan = now + 1.0;
        filesScan = std::async(std::launch::async, scanFiles, projectPath, std::move(files), filesKnown);
    }
}

void editor::ExtensionManager::stopFiles() {
    if (filesScan.valid()) filesScan.wait();
    filesScan = {};
    files.clear();
    filesKnown = false;
}

editor::ExtensionManager::FileScan editor::ExtensionManager::scanFiles(const fs::path& projectPath, std::map<std::string, fs::file_time_type> previous, bool known) {
    FileScan scan;
    const std::string root = FileUtils::pathToGenericUtf8(projectPath / "");
    // an unreadable folder or file keeps what it had
    const auto keep = [&](const std::string& prefix, bool folder) {
        for (auto it = previous.lower_bound(prefix); it != previous.end() && it->first.compare(0, prefix.size(), prefix) == 0; ++it) {
            if (folder || it->first == prefix) scan.files.insert(*it);
        }
    };
    std::vector<fs::path> folders = {projectPath};
    while (!folders.empty()) {
        const fs::path folder = folders.back();
        folders.pop_back();
        const std::string prefix = FileUtils::pathToGenericUtf8(folder / "").substr(root.size());
        std::error_code ec;
        fs::directory_iterator it(folder, ec);
        for (fs::directory_iterator end; !ec && it != end; it.increment(ec)) {
            // hidden ones too, such as .doriax and .git
            const fs::path name = it->path().filename();
            if (!name.native().empty() && name.native()[0] == '.') continue;
            const std::string path = prefix + FileUtils::pathToGenericUtf8(name);
            std::error_code fileEc;
            if (it->is_directory(fileEc) && !it->is_symlink(fileEc)) {
                folders.push_back(it->path());
                continue;
            }
            const bool regular = it->is_regular_file(fileEc);
            const fs::file_time_type time = regular ? it->last_write_time(fileEc) : fs::file_time_type();
            // one deleted while listing is gone
            if (fileEc) {
                if (fileEc != std::errc::no_such_file_or_directory) keep(path, false);
            } else if (regular) {
                scan.files.emplace(path, time);
            }
        }
        if (ec) {
            if (folder == projectPath) {
                scan.files = std::move(previous);
                scan.complete = false;
                return scan;
            }
            keep(prefix, true);
        }
    }
    if (!known) return scan;

    // gone ones by write time, which a rename keeps
    std::multimap<fs::file_time_type, std::string> deleted;
    for (const auto& [path, time] : previous) {
        if (!scan.files.count(path)) deleted.emplace(time, path);
    }
    // and the name or the folder
    const auto renamed = [](const std::string& from, const std::string& to) {
        const size_t fromName = from.rfind('/') + 1;
        const size_t toName = to.rfind('/') + 1;
        return from.compare(fromName, std::string::npos, to, toName, std::string::npos) == 0 ||
            (fromName == toName && from.compare(0, fromName, to, 0, toName) == 0);
    };
    // each new path's one possible source, and each source's count
    std::vector<std::pair<std::string, std::string>> created;
    std::map<std::string, int> destinations;
    for (const auto& [path, time] : scan.files) {
        const auto old = previous.find(path);
        if (old != previous.end()) {
            if (old->second != time) scan.events.push_back({"fileChanged", {path}});
            continue;
        }
        std::string source;
        int sources = 0;
        const auto [first, last] = deleted.equal_range(time);
        for (auto candidate = first; candidate != last; ++candidate) {
            if (renamed(candidate->second, path)) {
                source = candidate->second;
                sources++;
                destinations[candidate->second]++;
            }
        }
        created.push_back({path, sources == 1 ? source : std::string()});
    }
    // a rename when each side has only the other
    std::set<std::string> moved;
    for (const auto& [path, source] : created) {
        if (!source.empty() && destinations[source] == 1) {
            scan.events.push_back({"fileRenamed", {source, path}});
            moved.insert(source);
        } else {
            scan.events.push_back({"fileCreated", {path}});
        }
    }
    for (const auto& [time, path] : deleted) {
        if (!moved.count(path)) scan.events.push_back({"fileDeleted", {path}});
    }
    return scan;
}

void editor::ExtensionManager::update(Project* project, ResourcesWindow* resourcesWindow) {
    this->project = project;
    this->resourcesWindow = resourcesWindow;

    const fs::path projectPath = project ? project->getProjectPath() : fs::path();
    // never under a running game, which would get a second copy
    if (modulesStale && !(project && project->isAnyScenePlaying())) {
        LuaBinding::clearLoadedProjectModules();
        modulesStale = false;
    }
    // another editor may have changed them
    if (projectPath != loadedProjectPath) {
        AppSettings::loadTrustedProjects();
        AppSettings::loadPluginLibrary();
    }
    const std::set<std::string> disabled = project ? project->getDisabledPlugins() : std::set<std::string>();
    const std::map<std::string, std::string> library = project ? project->getLibraryPlugins() : std::map<std::string, std::string>();
    const std::vector<fs::path> libraryFolders = AppSettings::getPluginLibraryFolders();
    const bool trusted = AppSettings::isTrustedProject(projectPath);
    if (reloadRequested || projectPath != loadedProjectPath || disabled != loadedDisabledPlugins || library != loadedLibraryPlugins
            || libraryFolders != loadedLibraryFolders || trusted != loadedTrusted) {
        reloadRequested = false;
        std::map<std::string, std::set<std::string>> openWindows;
        if (projectPath == loadedProjectPath) {
            for (const auto& extension : extensions) {
                for (const std::string& title : extension->getOpenWindows()) {
                    openWindows[extension->getPlugin() + "\n" + extension->getKind()].insert(title);
                }
            }
            // turned off by the user, so not asked again
            if (loadedTrusted && !trusted) trustAsked = true;
        } else {
            trustAsked = false;
        }
        unload();
        modulesStale = true;
        loadedProjectPath = projectPath;
        loadedDisabledPlugins = disabled;
        loadedLibraryPlugins = library;
        loadedLibraryFolders = libraryFolders;
        loadedTrusted = trusted;
        if (!projectPath.empty()) load(openWindows);
        return;
    }

    dispatchPending();
    std::vector<std::function<void()>> runs;
    runs.swap(picked);
    for (const auto& run : runs) run();
    // gone before a plugin reloads below
    runs.clear();
    for (auto& extension : extensions) {
        extension->updateRuns();
        extension->update();
    }
    ExtensionGizmo::update();
    runImports(0.03);

    const double now = ImGui::GetTime();
    updateFiles(projectPath, now);
    flushAssetRecord();

    // An edited script restarts its plugin, checked once a second
    if (now < nextScriptsCheck) return;
    nextScriptsCheck = now + 1.0;
    for (auto& extension : extensions) {
        if (extension->getSourcesState() == extension->sourcesState) continue;
        extension->stop();
        extension->start();
        // what it shows changed while the editor may be idle
        getEditorHost().requestFrame();
        const std::string text = extension->getReloadText();
        if (!text.empty()) Out::info("[" + extension->getPlugin() + "] " + text);
    }
}

void editor::ExtensionManager::loadHeadless(Project* project, bool trust) {
    unload();
    this->project = project;
    resourcesWindow = nullptr;
    headless = true;
    runsWaited = false;
    AppSettings::loadTrustedProjects();
    AppSettings::loadPluginLibrary();
    loadedProjectPath = project->getProjectPath();
    loadedDisabledPlugins = project->getDisabledPlugins();
    loadedLibraryPlugins = project->getLibraryPlugins();
    loadedLibraryFolders = AppSettings::getPluginLibraryFolders();
    loadedTrusted = trust || AppSettings::isTrustedProject(loadedProjectPath);
    load({});
    bool loading = true;
    while (loading) {
        loading = false;
        for (auto& extension : extensions) {
            extension->updateRuns();
            extension->update();
            loading = loading || extension->isLoading();
        }
        if (loading) std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    // the frames after a C++ part started, which clear its crash marker
    for (int frame = 0; frame < 3; frame++) {
        for (auto& extension : extensions) extension->update();
    }
    runsWaited = true;
}

void editor::ExtensionManager::updateHeadless() {
    dispatchPending();
    for (auto& extension : extensions) {
        extension->updateRuns();
        extension->update();
    }
}

std::string editor::ExtensionManager::prepareHeadless(const std::string& scene) {
    const InterruptGuard interrupt;
    std::string stopped = run("beforePlay", {scene, "play"});
    for (const std::string& waiting : getPlayRuns()) Out::info("Waiting for " + waiting);
    while (stopped.empty()) {
        stopped = interrupt.isInterrupted() ? "Stopped waiting for the programs of plugins" : takePlayStop();
        if (getPlayRuns().empty()) break;
        updateHeadless();
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    cancelPlayRuns();
    return stopped;
}

int editor::ExtensionManager::runSync(const std::string& command, const std::vector<std::string>& program, const fs::path& folder, std::string& output) {
    // the signal still ends the editor, after the program
    const InterruptGuard interrupt(true);
    if (interrupt.isInterrupted()) return -1;
    CommandRunner runner;
    runner.setRawOutput(true);
    runner.setQuiet(true);
    const auto read = [&output](const std::string& text) {
        output += text;
        // not at each read, as it moves all of it
        if (output.size() > size_t(16) << 20) EditorExtension::trimOutput(output);
    };
    const std::future<bool> ended = std::async(std::launch::async, [&]() {
        return program.empty() ? runner.run(command, folder, read) : runner.runProgram(program, folder, read);
    });
    while (ended.wait_for(std::chrono::milliseconds(20)) != std::future_status::ready) {
        if (interrupt.isInterrupted() && !runner.isCancelRequested()) runner.cancel();
    }
    EditorExtension::trimOutput(output);
    output = TextEncoding::consoleToUtf8(output);
    return runner.getExitCode();
}

bool editor::ExtensionManager::waitRuns() {
    const InterruptGuard interrupt;
    std::string told;
    while (true) {
        if (interrupt.isInterrupted()) {
            Out::warning("Stopped waiting for the programs plugins started: they end now");
            break;
        }
        dispatchPending();
        std::string waiting;
        for (auto& extension : extensions) {
            extension->updateRuns();
            for (const std::string& command : extension->getWaitedRuns()) {
                waiting += "\n    [" + extension->getPlugin() + "] " + command;
            }
        }
        bool pending = false;
        {
            std::lock_guard<std::mutex> lock(eventsMutex);
            pending = !events.empty();
        }
        if (waiting.empty() && !pending) break;
        if (!waiting.empty() && waiting != told) {
            Out::info("Waiting for the programs plugins started to end:" + waiting);
        }
        told = waiting;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    return !interrupt.isInterrupted();
}

bool editor::ExtensionManager::closeHeadless() {
    const bool waited = waitRuns();
    run("projectClosed");
    unload();
    loadedProjectPath.clear();
    headless = false;
    runsWaited = false;
    return waited;
}

const std::vector<std::string>& editor::ExtensionManager::getUntrustedPlugins() const {
    return untrustedPlugins;
}

void editor::ExtensionManager::load(const std::map<std::string, std::set<std::string>>& openWindows) {
    // what happened before they run
    {
        std::lock_guard<std::mutex> lock(eventsMutex);
        events.clear();
    }
    importsChecked = false;
    const std::vector<NativePluginInfo> plugins = NativePlugins::select(NativePlugins::scan(loadedProjectPath, loadedLibraryFolders),
        loadedDisabledPlugins, loadedLibraryPlugins);
    for (const NativePluginInfo& plugin : plugins) {
        // the editor runs scripts too, to read their properties
        if (plugin.hasLua && plugin.error.empty()) {
            LuaBinding::addModuleRoot(plugin.name, FileUtils::pathToUtf8(plugin.getLuaDir()));
        }
        if (!plugin.hasEditor) continue;
        if (!plugin.error.empty()) {
            Out::warning("Plugin " + plugin.name + " is left out of the editor: " + NativePlugins::descriptorName + " " + plugin.error);
            continue;
        }
        // a project's Lua waits for trust; the library's is the user's own
        if (!loadedTrusted && !plugin.library) {
            untrustedPlugins.push_back(plugin.name);
            continue;
        }
        const fs::path dir = plugin.getEditorDir();
        const bool native = NativeExtension::hasSources(dir);
        std::error_code ec;
        std::vector<std::unique_ptr<EditorExtension>> parts;
        if (!native || fs::exists(dir / NativePlugins::editorScriptName, ec)) {
            parts.push_back(std::make_unique<LuaExtension>(*this, plugin.name, dir));
        }
        if (native) {
            parts.push_back(std::make_unique<NativeExtension>(*this, plugin.name, dir, loadedProjectPath));
        }
        for (auto& extension : parts) {
            const auto open = openWindows.find(plugin.name + "\n" + extension->getKind());
            if (open != openWindows.end()) {
                for (const std::string& title : open->second) extension->windows.push_back({title, nullptr, true, ""});
            }
            extension->start();
            extensions.push_back(std::move(extension));
        }
    }
    // the parts added theirs before they were in the list
    shareScriptTypes();
}

void editor::ExtensionManager::unload() {
    flushAssetRecord();
    ExtensionGizmo::cancel();
    stopFiles();
    picked.clear();
    // out of the list first: a part that stops looks at the others
    std::vector<std::unique_ptr<EditorExtension>> stopping;
    stopping.swap(extensions);
    stopping.clear();
    shareScriptTypes();
    untrustedPlugins.clear();
    LuaBinding::clearModuleRoots();
}

editor::PlatformMenuItem editor::ExtensionManager::buildMenu(uint32_t commandId, bool keys) const {
    PlatformMenuItem menu;
    menu.type = PlatformMenuItemType::Submenu;
    menu.label = "Plugins";

    auto command = [&](const std::string& label, const std::string& payload, bool checked) {
        PlatformMenuItem item;
        item.label = label;
        item.command.id = commandId;
        item.command.payload = payload;
        item.checked = checked;
        return item;
    };

    const auto before = [this](size_t index, bool windows) {
        size_t count = 0;
        for (size_t e = 0; e < index; e++) {
            if (extensions[e]->getPlugin() != extensions[index]->getPlugin()) continue;
            count += windows ? extensions[e]->windows.size() : extensions[e]->menuItems.size();
        }
        return count;
    };

    // library tools run in an untrusted project too
    if (!untrustedPlugins.empty()) {
        menu.children.push_back(command("Run Editor Extensions...", "trust", false));
        bool items = false;
        for (const auto& extension : extensions) {
            for (const EditorExtension::MenuItem& item : extension->menuItems) {
                if (!item.separator) items = true;
            }
        }
        if (items) {
            PlatformMenuItem separator;
            separator.type = PlatformMenuItemType::Separator;
            menu.children.push_back(separator);
        }
    }

    for (size_t e = 0; e < extensions.size(); e++) {
        const EditorExtension& extension = *extensions[e];
        for (size_t i = 0; i < extension.menuItems.size(); i++) {
            if (extension.menuItems[i].separator) {
                // never first in a menu, nor after another
                std::vector<PlatformMenuItem>* items = findMenu(menu.children, extension.menuItems[i].path);
                if (items && !items->empty() && items->back().type != PlatformMenuItemType::Separator) {
                    PlatformMenuItem separator;
                    separator.type = PlatformMenuItemType::Separator;
                    items->push_back(separator);
                }
                continue;
            }
            std::vector<PlatformMenuItem>* items = &menu.children;
            std::string path = extension.menuItems[i].path;
            size_t slash;
            while ((slash = path.find('/')) != std::string::npos) {
                items = &submenu(*items, path.substr(0, slash)).children;
                path = path.substr(slash + 1);
            }
            const std::string& full = extension.menuItems[i].path;
            const std::string label = pluginLabel(extensions, extension.getPlugin(), path, [&full](const EditorExtension& other) {
                return std::any_of(other.menuItems.begin(), other.menuItems.end(), [&full](const auto& o) { return !o.separator && o.path == full; });
            });
            items->push_back(command(label, "item\n" + extension.getPlugin() + "\n" + std::to_string(before(e, false) + i), false));
            if (keys) items->back().shortcut = extension.menuItems[i].shortcut.getText();
        }
    }

    trimSeparators(menu.children);

    bool windows = false;
    for (const auto& extension : extensions) {
        if (!extension->windows.empty()) windows = true;
    }
    if (windows) {
        if (!menu.children.empty()) {
            PlatformMenuItem separator;
            separator.type = PlatformMenuItemType::Separator;
            menu.children.push_back(separator);
        }
        for (size_t e = 0; e < extensions.size(); e++) {
            const EditorExtension& extension = *extensions[e];
            for (size_t w = 0; w < extension.windows.size(); w++) {
                const EditorExtension::Window& window = extension.windows[w];
                menu.children.push_back(command(windowLabel(extensions, extension.getPlugin(), window.title),
                    "window\n" + extension.getPlugin() + "\n" + std::to_string(before(e, true) + w), window.open));
            }
        }
    }

    return menu;
}

void editor::ExtensionManager::runCommand(const std::string& payload) {
    if (payload == "trust") {
        trustAsked = false;
        return;
    }

    const size_t first = payload.find('\n');
    const size_t second = (first == std::string::npos) ? std::string::npos : payload.find('\n', first + 1);
    if (second == std::string::npos) return;
    const std::string kind = payload.substr(0, first);
    const std::string plugin = payload.substr(first + 1, second - first - 1);
    size_t index = std::strtoul(payload.c_str() + second + 1, nullptr, 10);

    for (auto& extension : extensions) {
        if (extension->getPlugin() != plugin) continue;
        // past this part's list: the plugin's next part has it
        const size_t count = (kind == "window") ? extension->windows.size() : extension->menuItems.size();
        if (index >= count) {
            index -= count;
            continue;
        }
        if (kind == "item") {
            // a copy: the item can add others
            const std::function<void()> run = extension->menuItems[index].run;
            if (run) run();
        } else if (kind == "window") {
            extension->windows[index].open = !extension->windows[index].open;
        }
        return;
    }
}

void editor::ExtensionManager::runShortcuts() {
    const ImGuiIO& io = ImGui::GetIO();
    for (const auto& extension : extensions) {
        for (const EditorExtension::MenuItem& item : extension->menuItems) {
            const EditorExtension::Shortcut& shortcut = item.shortcut;
            if (shortcut.key.empty() || shortcut.ctrl != io.KeyCtrl || shortcut.alt != io.KeyAlt || shortcut.shift != io.KeyShift) continue;
            const char first = shortcut.key[0];
            ImGuiKey key = static_cast<ImGuiKey>(ImGuiKey_A + (first - 'A'));
            if (shortcut.key.size() > 1) key = static_cast<ImGuiKey>(ImGuiKey_F1 + std::atoi(shortcut.key.c_str() + 1) - 1);
            else if (first >= '0' && first <= '9') key = static_cast<ImGuiKey>(ImGuiKey_0 + (first - '0'));
            if (!ImGui::IsKeyPressed(key, false)) continue;
            // no window takes the key too
            ImGui::SetKeyOwner(key, ImGuiKeyOwner_Any, ImGuiInputFlags_LockUntilRelease);
            // a copy: the item can add others
            const std::function<void()> run = item.run;
            run();
            return;
        }
    }
}

std::vector<std::string> editor::ExtensionManager::getShortcutLines() const {
    std::vector<std::string> lines;
    for (const auto& extension : extensions) {
        for (const EditorExtension::MenuItem& item : extension->menuItems) {
            if (item.shortcut.key.empty()) continue;
            lines.push_back(item.shortcut.getText() + "    " + item.path + " (" + extension->getPlugin() + ")");
        }
    }
    return lines;
}

std::string editor::ExtensionManager::findShortcut(const EditorExtension::Shortcut& shortcut, const EditorExtension& asking) const {
    const std::string text = shortcut.getText();
    const auto owner = [&text](const EditorExtension& extension) -> std::string {
        for (const EditorExtension::MenuItem& item : extension.menuItems) {
            if (!item.separator && item.shortcut.getText() == text) return "\"" + item.path + "\" of plugin " + extension.getPlugin();
        }
        return "";
    };
    // a starting part is not in the list yet
    std::string found = owner(asking);
    for (const auto& extension : extensions) {
        if (found.empty() && extension.get() != &asking) found = owner(*extension);
    }
    return found;
}

std::vector<std::string> editor::ExtensionManager::getPlayRuns() const {
    std::vector<std::string> waiting;
    for (const auto& extension : extensions) {
        for (const std::string& command : extension->getPlayRuns()) waiting.push_back(extension->getPlugin() + ": " + command);
    }
    return waiting;
}

void editor::ExtensionManager::cancelPlayRuns() {
    for (auto& extension : extensions) extension->cancelPlayRuns();
}

void editor::ExtensionManager::playRunStopped(const std::string& reason) {
    if (playStop.empty()) playStop = reason;
}

std::string editor::ExtensionManager::takePlayStop() {
    std::string reason;
    reason.swap(playStop);
    return reason;
}

bool editor::ExtensionManager::drawGizmos(const ExtensionGizmo::View& view, const EditorExtension::GizmoView& info) {
    ExtensionGizmo::begin(view);
    for (size_t e = 0; e < extensions.size() && ExtensionGizmo::hasView(); e++) {
        EditorExtension& extension = *extensions[e];
        if (extension.gizmos.empty()) continue;
        ExtensionGizmo::setOwner(extension.getPlugin() + ":" + extension.getKind());
        // a copy: a gizmo can add others
        const auto gizmos = extension.gizmos;
        for (const auto& draw : gizmos) {
            draw(info);
            // one that added or closed a scene ends the view's gizmos
            if (!ExtensionGizmo::hasView()) break;
        }
    }
    return ExtensionGizmo::end();
}

namespace {

    struct ContextNode {
        std::string label;
        std::vector<ContextNode> children;
        const editor::EditorExtension::ContextItem* item = nullptr;
    };

    void drawContextNode(const ContextNode& node, const editor::EditorExtension::Context& context, std::vector<std::function<void()>>& picked) {
        int index = 0;
        for (const ContextNode& child : node.children) {
            ImGui::PushID(index++);
            if (child.item) {
                if (ImGui::MenuItem(child.label.c_str())) {
                    const auto run = child.item->run;
                    picked.push_back([run, context]() { run(context); });
                }
            } else if (ImGui::BeginMenu(child.label.c_str())) {
                drawContextNode(child, context, picked);
                ImGui::EndMenu();
            }
            ImGui::PopID();
        }
    }

}

void editor::ExtensionManager::drawContextItems(const std::string& menu, const EditorExtension::Context& context) {
    ContextNode root;
    for (const auto& extension : extensions) {
        for (const EditorExtension::ContextItem& item : extension->contextItems) {
            if (item.menu != menu) continue;
            ContextNode* node = &root;
            std::string path = item.path;
            size_t slash;
            while ((slash = path.find('/')) != std::string::npos) {
                const std::string label = path.substr(0, slash);
                path = path.substr(slash + 1);
                auto group = std::find_if(node->children.begin(), node->children.end(),
                    [&label](const ContextNode& child) { return !child.item && child.label == label; });
                if (group == node->children.end()) {
                    node->children.push_back({label, {}, nullptr});
                    group = node->children.end() - 1;
                }
                node = &*group;
            }
            const std::string label = pluginLabel(extensions, extension->getPlugin(), path, [&item](const EditorExtension& other) {
                return std::any_of(other.contextItems.begin(), other.contextItems.end(),
                    [&item](const auto& o) { return o.menu == item.menu && o.path == item.path; });
            });
            node->children.push_back({label, {}, &item});
        }
    }
    if (root.children.empty()) return;
    ImGui::Separator();
    ImGui::PushID("extensions");
    drawContextNode(root, context, picked);
    ImGui::PopID();
}

void editor::ExtensionManager::drawToolbar(const EditorExtension::Context& context) {
    for (size_t e = 0; e < extensions.size(); e++) {
        const auto& extension = extensions[e];
        for (const EditorExtension::ToolbarButton& button : extension->toolbarButtons) {
            UIUtils::toolbarSameLine(button.label.c_str());
            ImGui::PushID(static_cast<int>(e));
            ImGui::PushID(button.label.c_str());
            if (ImGui::Button(button.label.c_str())) {
                const auto run = button.run;
                picked.push_back([run, context]() { run(context); });
            }
            ImGui::PopID();
            ImGui::PopID();
            if (!button.tooltip.empty()) ImGui::SetItemTooltip("%s", button.tooltip.c_str());
        }
    }
}

const editor::EditorExtension::AssetType* editor::ExtensionManager::findAssetType(const std::string& path, EditorExtension** owner) const {
    std::string extension = FileUtils::pathToUtf8(FileUtils::pathFromUtf8(path).extension());
    if (extension.empty()) return nullptr;
    std::transform(extension.begin(), extension.end(), extension.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    for (const auto& part : extensions) {
        for (const EditorExtension::AssetType& type : part->assetTypes) {
            if (std::find(type.extensions.begin(), type.extensions.end(), extension) == type.extensions.end()) continue;
            if (owner) *owner = part.get();
            return &type;
        }
    }
    return nullptr;
}

bool editor::ExtensionManager::openFile(const std::string& path) {
    const EditorExtension::AssetType* type = findAssetType(path);
    if (!type || !type->open) return false;
    const auto open = type->open;
    picked.push_back([open, path]() { open(path); });
    return true;
}

bool editor::ExtensionManager::canDrop(const std::string& path) const {
    const EditorExtension::AssetType* type = findAssetType(path);
    return type && type->drop;
}

void editor::ExtensionManager::dropFile(const std::string& path, EditorExtension::AssetDrop drop) {
    const EditorExtension::AssetType* type = findAssetType(path);
    if (!type || !type->drop) return;
    drop.asset = toAssetPath(path);
    const auto run = type->drop;
    picked.push_back([run, path, drop]() { run(path, drop); });
}

bool editor::ExtensionManager::getAssetView(const std::string& path, std::string& typeName, std::string& image) {
    const EditorExtension::AssetType* type = findAssetType(path);
    if (!type) return false;
    typeName = type->name;
    image = type->icon;
    const PluginImports::Record& record = getAssetRecord();
    const auto thumbnail = record.thumbnails.find(toAssetPath(path));
    if (thumbnail != record.thumbnails.end()) {
        fs::path file = FileUtils::pathFromUtf8(thumbnail->second);
        if (file.is_relative()) file = loadedProjectPath / file;
        std::error_code ec;
        if (fs::is_regular_file(file, ec)) image = FileUtils::pathToUtf8(file);
    }
    return true;
}

uint64_t editor::ExtensionManager::getAssetGeneration() const {
    return assetGeneration;
}

void editor::ExtensionManager::assetTypesChanged() {
    assetGeneration++;
}

const editor::EditorExtension::Language* editor::ExtensionManager::findLanguage(const std::string& path, EditorExtension** owner) const {
    std::string extension = FileUtils::pathToUtf8(FileUtils::pathFromUtf8(path).extension());
    if (extension.empty()) return nullptr;
    std::transform(extension.begin(), extension.end(), extension.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    for (const auto& part : extensions) {
        for (const EditorExtension::Language& language : part->languages) {
            if (std::find(language.extensions.begin(), language.extensions.end(), extension) == language.extensions.end()) continue;
            if (owner) *owner = part.get();
            return &language;
        }
    }
    return nullptr;
}

void editor::ExtensionManager::codeChanged() {
    codeGeneration++;
    shareScriptTypes();
    getEditorHost().requestFrame();
}

void editor::ExtensionManager::shareScriptTypes() {
    std::vector<PluginScripts::Type> types;
    for (const auto& extension : extensions) {
        for (const EditorExtension::ScriptType& type : extension->scriptTypes) {
            for (const std::string& name : type.extensions) types.push_back({type.name, name, extension->getPlugin(), type.templateText, type.target == "cpp"});
        }
    }
    // kept for when a plugin is off
    std::map<std::string, std::map<std::string, std::string>> targets;
    for (const PluginScripts::Type& type : types) targets[type.plugin][type.extension] = type.cpp ? "cpp" : "lua";
    PluginImports::Record& record = getAssetRecord();
    targets.insert(record.scripts.begin(), record.scripts.end());
    if (targets != record.scripts) {
        record.scripts = std::move(targets);
        saveAssetRecord();
    }
    PluginScripts::set(std::move(types));
    std::vector<std::string> luaRoots;
    if (project) {
        for (const fs::path& made : project->getScriptOutputPaths(false)) luaRoots.push_back(FileUtils::pathToUtf8(made));
    }
    LuaBinding::setLuaRoots(luaRoots);
}

std::string editor::ExtensionManager::findScriptType(const std::string& extension, const EditorExtension& asking) const {
    const auto owner = [&extension](const EditorExtension& part) -> std::string {
        for (const EditorExtension::ScriptType& type : part.scriptTypes) {
            if (std::find(type.extensions.begin(), type.extensions.end(), extension) != type.extensions.end()) {
                return "the " + type.name + " scripts of plugin " + part.getPlugin();
            }
        }
        return "";
    };
    std::string found = owner(asking);
    for (const auto& extension : extensions) {
        if (found.empty() && extension.get() != &asking) found = owner(*extension);
    }
    return found;
}

uint64_t editor::ExtensionManager::getCodeGeneration() const {
    return codeGeneration;
}

namespace {

    // the source for a script path, by a pattern with one '*' or none
    std::string mapScriptSource(const editor::EditorExtension::ScriptSource& entry, const std::string& path) {
        const size_t star = entry.script.find('*');
        if (star == std::string::npos) return path == entry.script ? entry.source : "";
        const std::string head = entry.script.substr(0, star);
        const std::string tail = entry.script.substr(star + 1);
        if (path.size() <= head.size() + tail.size() || path.compare(0, head.size(), head) != 0
                || path.compare(path.size() - tail.size(), tail.size(), tail) != 0) {
            return "";
        }
        const std::string middle = path.substr(head.size(), path.size() - head.size() - tail.size());
        const size_t sourceStar = entry.source.find('*');
        return entry.source.substr(0, sourceStar) + middle + entry.source.substr(sourceStar + 1);
    }

}

std::string editor::ExtensionManager::findScriptSource(const fs::path& script) const {
    if (!project || script.empty()) return "";
    const fs::path root = project->getProjectPath().lexically_normal();
    fs::path relative = script.is_absolute() ? script.lexically_normal().lexically_relative(root) : script.lexically_normal();
    // a path through a link or a ".." the project path has
    if (script.is_absolute() && (relative.empty() || *relative.begin() == "..")) {
        std::error_code ec;
        relative = fs::weakly_canonical(script, ec).lexically_relative(fs::weakly_canonical(root, ec));
    }
    if (relative.empty() || relative.is_absolute() || *relative.begin() == "..") return "";
    const std::string path = FileUtils::pathToGenericUtf8(relative);
    // the exact one first, then the longest pattern
    std::string found;
    size_t best = 0;
    for (const auto& part : extensions) {
        for (const EditorExtension::ScriptSource& entry : part->scriptSources) {
            const bool exact = entry.script.find('*') == std::string::npos;
            const size_t rank = exact ? std::string::npos : entry.script.size();
            if (!found.empty() && rank <= best) continue;
            const std::string source = mapScriptSource(entry, path);
            if (source.empty()) continue;
            const fs::path sourcePath = FileUtils::pathFromUtf8(source).lexically_normal();
            const bool inside = !sourcePath.empty() && !sourcePath.is_absolute()
                && std::none_of(sourcePath.begin(), sourcePath.end(), [](const fs::path& piece) { return piece == ".."; });
            std::error_code ec;
            if (!inside || !fs::is_regular_file(root / sourcePath, ec)) continue;
            found = FileUtils::pathToGenericUtf8(sourcePath);
            best = rank;
        }
    }
    return found;
}

std::vector<std::string> editor::ExtensionManager::getExportExclusions() const {
    std::vector<std::string> patterns;
    for (const auto& part : extensions) {
        patterns.insert(patterns.end(), part->exportExclusions.begin(), part->exportExclusions.end());
    }
    return patterns;
}

void editor::ExtensionManager::retryImports(const std::string& plugin) {
    for (auto it = failedImports.begin(); it != failedImports.end();) {
        if (it->second.stamp.plugin == plugin) it = failedImports.erase(it);
        else ++it;
    }
}

bool editor::ExtensionManager::setThumbnail(const std::string& path, const std::string& image) {
    const std::string asset = toAssetPath(path);
    if (asset.empty()) return false;
    PluginImports::Record& record = getAssetRecord();
    fs::path file = FileUtils::pathFromUtf8(image).lexically_normal();
    if (file.is_absolute()) file = file.lexically_relative(project->getProjectPath().lexically_normal());
    // an image of the project, as the record names nothing outside it
    if (!image.empty() && (file.empty() || file.is_absolute() || *file.begin() == "..")) return false;
    if (image.empty()) record.thumbnails.erase(asset);
    else record.thumbnails[asset] = FileUtils::pathToGenericUtf8(file);
    saveAssetRecord();
    assetGeneration++;
    return true;
}

editor::PluginImports::Record& editor::ExtensionManager::getAssetRecord() {
    if (assetRecordProject != loadedProjectPath) {
        assetRecordProject = loadedProjectPath;
        assetRecord = loadedProjectPath.empty() ? PluginImports::Record() : PluginImports::read(loadedProjectPath);
        failedImports.clear();
        importQueue.clear();
        queuedImports.clear();
        assetsOutsideTold = false;
    }
    return assetRecord;
}

void editor::ExtensionManager::saveAssetRecord() {
    assetRecordDirty = true;
}

bool editor::ExtensionManager::flushAssetRecord() {
    if (!assetRecordDirty) return true;
    assetRecordDirty = false;
    if (!assetRecordProject.empty() && !PluginImports::write(assetRecordProject, assetRecord)) {
        Out::error("Could not write .doriax/plugin-imports.json");
        return false;
    }
    return true;
}

std::string editor::ExtensionManager::toAssetPath(const std::string& path) const {
    if (!project || path.empty()) return "";
    const fs::path file = project->getProjectPath() / FileUtils::pathFromUtf8(path);
    if (!project->isInsideAssetsPath(file)) return "";
    return FileUtils::pathToGenericUtf8(project->normalizeToAssetsRelative(file));
}

std::string editor::ExtensionManager::fromAssetPath(const std::string& asset) const {
    if (!project) return "";
    const fs::path file = (project->getAssetsPath() / FileUtils::pathFromUtf8(asset)).lexically_normal();
    return FileUtils::pathToGenericUtf8(file.lexically_relative(project->getProjectPath().lexically_normal()));
}

bool editor::ExtensionManager::hasImports() const {
    return std::any_of(extensions.begin(), extensions.end(), [](const auto& extension) {
        return std::any_of(extension->assetTypes.begin(), extension->assetTypes.end(),
            [](const EditorExtension::AssetType& type) { return static_cast<bool>(type.importFile); });
    });
}

bool editor::ExtensionManager::scansAssets() {
    if (!project) return false;
    const auto clean = [](fs::path path) {
        path = path.lexically_normal();
        if (!path.empty() && path.filename().empty()) path = path.parent_path();
        return path;
    };
    const fs::path projectPath = clean(project->getProjectPath());
    const fs::path assetsPath = clean(project->getAssetsPath());
    // the scan names files as the folders are named on disk, and
    // leaves out hidden folders and links: so the way down matches
    const fs::path named = assetsPath.lexically_relative(projectPath);
    std::error_code ec;
    const fs::path canonicalProject = fs::canonical(projectPath, ec);
    const fs::path real = ec ? fs::path() : clean(fs::weakly_canonical(assetsPath, ec)).lexically_relative(canonicalProject);
    bool scanned = !ec && !named.empty() && *named.begin() != ".." && named == real;
    for (const fs::path& part : named) {
        const std::string name = FileUtils::pathToUtf8(part);
        if (name != "." && !name.empty() && name[0] == '.') scanned = false;
    }
    if (!scanned && !assetsOutsideTold) {
        assetsOutsideTold = true;
        Out::warning("Editor extensions import only from an assets folder named in the project as on disk, not reached through a link: " +
            FileUtils::pathToUtf8(assetsPath) + " is not, so nothing in it is imported");
    }
    return scanned;
}

void editor::ExtensionManager::reconcileImports(const std::map<std::string, fs::file_time_type>& scanned, bool checkOutputs, bool forExport) {
    if (!project || !scansAssets()) return;
    PluginImports::Record& record = getAssetRecord();
    const fs::path importPath = project->getImportPath();
    for (const auto& [path, time] : scanned) {
        EditorExtension* owner = nullptr;
        const EditorExtension::AssetType* type = findAssetType(path, &owner);
        if (!type || !type->importFile) continue;
        const std::string asset = toAssetPath(path);
        if (asset.empty()) continue;
        const PluginImports::Stamp stamp{owner->getPlugin(), type->version, static_cast<long long>(time.time_since_epoch().count())};
        // the time is a hint; an export reads the bytes
        const std::string hash = forExport ? hashFileContents(project->getProjectPath() / FileUtils::pathFromUtf8(path)) : std::string();
        const auto imported = record.imports.find(asset);
        bool current = imported != record.imports.end() && imported->second == stamp;
        if (current && imported->second.shipSource != type->shipSource) {
            imported->second.shipSource = type->shipSource;
            saveAssetRecord();
        }
        if (current && checkOutputs) current = imported->second.listed && PluginImports::hasOutputs(importPath, asset, imported->second);
        // a record from before hashes were kept is made again once
        if (current && forExport) current = imported->second.hash == hash;
        if (current) continue;
        const auto failed = failedImports.find(asset);
        if (failed != failedImports.end() && failed->second.stamp == stamp && (!forExport || failed->second.stamp.hash == hash)) continue;
        if (queuedImports.insert(path).second) importQueue.push_back(path);
    }

    bool changed = false;
    if (forExport) {
        for (auto it = record.imports.begin(); it != record.imports.end();) {
            const std::string& plugin = it->second.plugin;
            const bool runs = std::any_of(extensions.begin(), extensions.end(), [&plugin](const auto& part) { return part->getPlugin() == plugin; });
            const EditorExtension::AssetType* type = findAssetType(fromAssetPath(it->first));
            if (!runs || (type && type->importFile)) {
                ++it;
                continue;
            }
            PluginImports::removeOutputs(importPath, it->first, record);
            failedImports.erase(it->first);
            record.thumbnails.erase(it->first);
            it = record.imports.erase(it);
            changed = true;
        }
    }
    for (auto it = record.imports.begin(); it != record.imports.end();) {
        if (scanned.count(fromAssetPath(it->first))) {
            ++it;
            continue;
        }
        PluginImports::removeOutputs(project->getImportPath(), it->first, record);
        failedImports.erase(it->first);
        it = record.imports.erase(it);
        changed = true;
    }
    for (auto it = record.thumbnails.begin(); it != record.thumbnails.end();) {
        if (scanned.count(fromAssetPath(it->first))) {
            ++it;
            continue;
        }
        it = record.thumbnails.erase(it);
        changed = true;
    }
    if (changed) {
        saveAssetRecord();
        assetGeneration++;
    }
}

bool editor::ExtensionManager::importAsset(const std::string& path, std::string& failure) {
    EditorExtension* owner = nullptr;
    const EditorExtension::AssetType* type = findAssetType(path, &owner);
    const std::string asset = toAssetPath(path);
    if (!type || !type->importFile || asset.empty()) return true;
    const fs::path source = project->getProjectPath() / FileUtils::pathFromUtf8(path);
    std::error_code ec;
    const fs::file_time_type time = fs::last_write_time(source, ec);
    if (ec) return true;

    // copies: the plugin can add types while it imports
    PluginImports::Stamp stamp{owner->getPlugin(), type->version, static_cast<long long>(time.time_since_epoch().count())};
    stamp.hash = hashFileContents(source);
    stamp.shipSource = type->shipSource;
    const auto importFile = type->importFile;
    const fs::path importPath = project->getImportPath();
    const fs::path assetPath = FileUtils::pathFromUtf8(asset);
    // apart: its files are known, a failure keeps the last
    const fs::path staging = project->getProjectInternalPath() / "import-staging";
    fs::remove_all(staging, ec);
    fs::create_directories(staging, ec);
    const fs::path staged = staging / assetPath.filename();
    std::string thumbnail;
    const bool hadThumbnail = getAssetRecord().thumbnails.count(asset) > 0;
    if (hadThumbnail) thumbnail = getAssetRecord().thumbnails[asset];
    busy++;
    std::string reason = importFile(path, FileUtils::pathToGenericUtf8(staged), asset);
    busy--;

    PluginImports::Record& record = getAssetRecord();
    const fs::path folder = (importPath / assetPath).parent_path();
    PluginImports::Stamp made = stamp;
    made.listed = true;
    if (reason.empty()) {
        const std::string prefix = FileUtils::pathToUtf8(assetPath.filename()) + ".";
        std::vector<fs::path> written;
        for (fs::directory_iterator it(staging, ec), end; !ec && it != end; it.increment(ec)) {
            std::error_code fileEc;
            const std::string name = FileUtils::pathToUtf8(it->path().filename());
            if (it->is_regular_file(fileEc) && name.compare(0, prefix.size(), prefix) == 0) written.push_back(it->path());
        }
        // the last import's files step aside, and come back when a new
        // one can't take its place
        const fs::path aside = staging / "previous";
        std::vector<fs::path> previous;
        if (record.imports.count(asset)) previous = PluginImports::listOutputs(importPath, asset, record);
        fs::create_directories(aside, ec);
        fs::create_directories(folder, ec);
        std::vector<fs::path> moved;
        for (const fs::path& file : previous) {
            std::error_code fileEc;
            if (!fs::is_regular_file(file, fileEc)) continue;
            fs::rename(file, aside / file.filename(), fileEc);
            if (!fileEc) moved.push_back(file);
        }
        std::vector<fs::path> installed;
        for (const fs::path& file : written) {
            const fs::path target = folder / file.filename();
            std::error_code fileEc;
            fs::rename(file, target, fileEc);
            if (fileEc) {
                fileEc.clear();
                fs::copy_file(file, target, fs::copy_options::overwrite_existing, fileEc);
            }
            if (fileEc) {
                reason = "its file " + FileUtils::pathToUtf8(file.filename()) + " could not be put in the import folder: " + fileEc.message();
                break;
            }
            installed.push_back(target);
            made.files.push_back(FileUtils::pathToUtf8(file.filename()));
        }
        if (!reason.empty()) {
            std::error_code fileEc;
            for (const fs::path& file : installed) fs::remove(file, fileEc);
            for (const fs::path& file : moved) fs::rename(aside / file.filename(), file, fileEc);
        }
    }

    if (reason.empty()) {
        const auto shown = record.thumbnails.find(asset);
        if (shown != record.thumbnails.end()) {
            const fs::path at = FileUtils::pathFromUtf8(shown->second);
            const fs::path root = project->getProjectPath().lexically_normal();
            const fs::path from = staged.lexically_normal().lexically_relative(root);
            if (at.parent_path() == from.parent_path() || at.parent_path() == staging) {
                shown->second = FileUtils::pathToGenericUtf8((folder / at.filename()).lexically_normal().lexically_relative(root));
            }
        }
        record.imports[asset] = made;
        failedImports.erase(asset);
        Out::info("[" + stamp.plugin + "] Imported " + path);
        for (const std::string& file : made.files) {
            if (Util::isImageFile(FileUtils::pathToUtf8(FileUtils::pathFromUtf8(file).extension()))) {
                project->reloadTextureFile(FileUtils::pathToGenericUtf8(assetPath.parent_path() / FileUtils::pathFromUtf8(file)));
            }
        }
    } else {
        if (hadThumbnail) record.thumbnails[asset] = thumbnail;
        else record.thumbnails.erase(asset);
        failedImports[asset] = {stamp, reason};
        failure = "Plugin " + stamp.plugin + ": could not import " + path + ": " + reason;
        Out::error(failure);
    }
    fs::remove_all(staging, ec);
    saveAssetRecord();
    assetGeneration++;
    return reason.empty();
}

void editor::ExtensionManager::runImports(double seconds) {
    if (project && project->areFbxImportsPaused()) return;
    const auto start = std::chrono::steady_clock::now();
    while (!importQueue.empty()) {
        const std::string path = importQueue.front();
        importQueue.pop_front();
        queuedImports.erase(path);
        std::string failure;
        importAsset(path, failure);
        if (std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count() >= seconds) break;
    }
}

bool editor::ExtensionManager::isImporting() const {
    if (!untrustedPlugins.empty() && !trustAsked) return true;
    return isLoading() || (hasImports() && (!importsChecked || !importQueue.empty()));
}

bool editor::ExtensionManager::isLoading() const {
    return std::any_of(extensions.begin(), extensions.end(), [](const auto& extension) { return extension->isLoading(); });
}

std::string editor::ExtensionManager::importAll() {
    // with no importer left too: what the last ones made is retired
    if (!project || loadedProjectPath.empty() || (!hasImports() && getAssetRecord().imports.empty()) || !scansAssets()) return "";
    const FileScan scan = scanFiles(loadedProjectPath, {}, false);
    if (!scan.complete) return "The project's files could not be read to import what plugins make of them";
    reconcileImports(scan.files, true, true);
    while (!importQueue.empty()) {
        const std::string path = importQueue.front();
        importQueue.pop_front();
        queuedImports.erase(path);
        std::string failure;
        importAsset(path, failure);
    }
    std::vector<std::string> failures;
    for (const auto& [asset, failed] : failedImports) {
        const std::string path = fromAssetPath(asset);
        if (scan.files.count(path)) failures.push_back("Plugin " + failed.stamp.plugin + ": could not import " + path + ": " + failed.reason);
    }
    if (failures.empty()) return "";
    if (failures.size() == 1) return failures[0];
    return failures[0] + " (and " + std::to_string(failures.size() - 1) + " more, in the Output window)";
}

editor::ai::Json& editor::ExtensionManager::getSettings(bool user) {
    SettingsFile& file = settings[user ? 1 : 0];
    const fs::path path = loadedProjectPath.empty() ? fs::path()
        : (user ? loadedProjectPath / ".doriax" / "user" / "plugin-settings.json" : loadedProjectPath / "plugin-settings.json");
    std::error_code ec;
    const fs::file_time_type time = path.empty() ? fs::file_time_type() : fs::last_write_time(path, ec);
    if (path != file.path || ec || time != file.time) {
        file.path = path;
        file.time = ec ? fs::file_time_type() : time;
        file.values = ai::Json::object();
        file.broken = false;
        std::ifstream in(path, std::ios::binary);
        if (!path.empty() && in) {
            ai::Json read = ai::Json::parse(in, nullptr, false);
            if (read.is_object()) file.values = std::move(read);
            else file.broken = true;
        }
    }
    return file.values;
}

bool editor::ExtensionManager::saveSettings(bool user, const ai::Json& values) {
    SettingsFile& file = settings[user ? 1 : 0];
    if (file.path.empty()) return false;
    if (file.broken) {
        Out::error(FileUtils::pathToUtf8(file.path) + " is not valid JSON, so the plugins' settings are not saved; fix it first");
        return false;
    }
    std::error_code ec;
    if (values.empty()) {
        fs::remove(file.path, ec);
        if (ec) return false;
        file.values = values;
        file.time = fs::file_time_type();
        return true;
    }
    fs::create_directories(file.path.parent_path(), ec);
    // whole or not at all
    if (!FileUtils::writeFileReplacing(file.path, values.dump(4, ' ', false, ai::Json::error_handler_t::replace) + "\n")) return false;
    file.values = values;
    file.time = fs::last_write_time(file.path, ec);
    return true;
}

void editor::ExtensionManager::drawInspectors(const EditorExtension::Context& context, const std::vector<std::string>& components) {
    for (size_t e = 0; e < extensions.size(); e++) {
        auto& extension = extensions[e];
        for (size_t i = 0; i < extension->inspectors.size(); i++) {
            EditorExtension::Inspector& inspector = extension->inspectors[i];
            const bool shown = std::all_of(inspector.components.begin(), inspector.components.end(), [&components](const std::string& name) {
                return std::find(components.begin(), components.end(), name) != components.end();
            });
            if (!shown) continue;
            ImGui::PushID(static_cast<int>(e));
            ImGui::PushID(inspector.title.c_str());
            if (ImGui::CollapsingHeader(inspector.title.c_str(), ImGuiTreeNodeFlags_DefaultOpen)) {
                if (inspector.error.empty() && inspector.draw) {
                    extension->lastError.clear();
                    drawing = true;
                    ExtensionUI::begin();
                    inspector.draw(context);
                    ExtensionUI::end();
                    drawing = false;
                    extension->inspectors[i].error = extension->lastError;
                } else if (!inspector.error.empty()) {
                    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.4f, 0.4f, 1.0f));
                    ImGui::TextWrapped("%s", inspector.error.c_str());
                    ImGui::PopStyleColor();
                    ImGui::TextDisabled("Fix the code; it reloads when saved.");
                }
            }
            ImGui::PopID();
            ImGui::PopID();
        }
    }
}

void editor::ExtensionManager::drawWindows() {
    int cascade = 0;
    for (auto& extension : extensions) {
        for (size_t w = 0; w < extension->windows.size(); w++) {
            if (!extension->windows[w].open) continue;
            const std::string title = extension->windows[w].title;
            // the id keeps plugins apart and docking across reloads
            const std::string name = windowLabel(extensions, extension->getPlugin(), title) + "###plugin:" + extension->getPlugin() + ":" + extension->getKind() + ":" + title;
            const ImGuiViewport* viewport = ImGui::GetMainViewport();
            const float step = Theme::dpi(28.0f) * static_cast<float>(cascade++ % 8);
            ImGui::SetNextWindowPos(ImVec2(viewport->WorkPos.x + viewport->WorkSize.x * 0.3f + step,
                                           viewport->WorkPos.y + viewport->WorkSize.y * 0.2f + step), ImGuiCond_FirstUseEver);
            ImGui::SetNextWindowSize(ImVec2(Theme::dpi(360.0f), Theme::dpi(280.0f)), ImGuiCond_FirstUseEver);
            bool open = true;
            if (ImGui::Begin(name.c_str(), &open)) {
                ImGui::PushID(name.c_str());
                EditorExtension::Window& window = extension->windows[w];
                if (window.error.empty() && window.draw) {
                    extension->lastError.clear();
                    drawing = true;
                    ExtensionUI::begin();
                    window.draw();
                    ExtensionUI::end();
                    drawing = false;
                    extension->windows[w].error = extension->lastError;
                } else if (!window.error.empty()) {
                    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.4f, 0.4f, 1.0f));
                    ImGui::TextWrapped("%s", window.error.c_str());
                    ImGui::PopStyleColor();
                    ImGui::TextDisabled("Fix the code; it reloads when saved.");
                }
                ImGui::PopID();
            }
            ImGui::End();
            extension->windows[w].open = open && extension->windows[w].open;
        }
    }
}
