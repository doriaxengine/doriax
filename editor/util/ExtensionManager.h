// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#pragma once

#include "PlatformMenu.h"
#include "EditorExtension.h"
#include "ExtensionGizmo.h"
#include "PluginImports.h"

#include <deque>
#include <filesystem>
#include <future>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <vector>

namespace doriax::editor {

    class Project;
    class ResourcesWindow;

    // Runs plugins' editor parts: their menus, windows, events
    class ExtensionManager {
    public:
        ExtensionManager();
        ~ExtensionManager();

        ExtensionManager(const ExtensionManager&) = delete;
        ExtensionManager& operator=(const ExtensionManager&) = delete;

        void update(Project* project, ResourcesWindow* resourcesWindow);
        void loadHeadless(Project* project, bool trust);
        const std::vector<std::string>& getUntrustedPlugins() const;
        // beforePlay and its programs; the reason when one stops it
        std::string prepareHeadless(const std::string& scene);
        bool closeHeadless();
        // Waits for the program and returns its exit code
        int runSync(const std::string& command, const std::vector<std::string>& program, const std::filesystem::path& folder, std::string& output);
        void updateHeadless();
        void reload();
        std::vector<std::string> takeTrustRequest();

        // An Editor.on event, from any thread, run next frame
        void post(const std::string& event, const std::vector<std::string>& args = {});
        std::string run(const std::string& event, const std::vector<std::string>& args = {});
        // projectClosed, then the project's extensions stop
        void closeProject();
        std::string importForExport();
        // from the opening of a project to the end of its first imports
        bool isImporting() const;

        PlatformMenuItem buildMenu(uint32_t commandId, bool keys) const;
        void runCommand(const std::string& payload);
        void runShortcuts();
        std::vector<std::string> getShortcutLines() const;
        std::string findShortcut(const EditorExtension::Shortcut& shortcut, const EditorExtension& asking) const;
        std::vector<std::string> getPlayRuns() const;
        void cancelPlayRuns();
        void playRunStopped(const std::string& reason);
        std::string takePlayStop();
        void drawWindows();
        bool drawGizmos(const ExtensionGizmo::View& view, const EditorExtension::GizmoView& info);
        void drawContextItems(const std::string& menu, const EditorExtension::Context& context);
        void drawInspectors(const EditorExtension::Context& context, const std::vector<std::string>& components);
        void drawToolbar(const EditorExtension::Context& context);
        const EditorExtension::AssetType* findAssetType(const std::string& path, EditorExtension** owner = nullptr) const;
        bool openFile(const std::string& path);
        bool canDrop(const std::string& path) const;
        void dropFile(const std::string& path, EditorExtension::AssetDrop drop);
        bool getAssetView(const std::string& path, std::string& typeName, std::string& image);
        uint64_t getAssetGeneration() const;
        const EditorExtension::Language* findLanguage(const std::string& path, EditorExtension** owner = nullptr) const;
        // the file a plugin makes a script from, relative to the project
        std::string findScriptSource(const std::filesystem::path& script) const;
        // languages, script sources or script types changed
        void codeChanged();
        std::string findScriptType(const std::string& extension, const EditorExtension& asking) const;
        uint64_t getCodeGeneration() const;
        // patterns of what exports leave out
        std::vector<std::string> getExportExclusions() const;
        void assetTypesChanged();
        void retryImports(const std::string& plugin);
        bool setThumbnail(const std::string& path, const std::string& image);
        ai::Json& getSettings(bool user);
        bool saveSettings(bool user, const ai::Json& values);

        bool hasInspectors() const;
        bool hasGizmos() const;
        bool hasToolbarButtons() const;

        Project* getProject() const;
        ResourcesWindow* getResourcesWindow() const;
        bool isDrawing() const;
        bool isHeadless() const;
        bool isBusy() const;
        bool areRunsWaited() const;
        bool isPreparingPlay() const;

    private:
        struct Event {
            std::string name;
            std::vector<std::string> args;
        };

        struct FileScan {
            std::map<std::string, std::filesystem::file_time_type> files;
            std::vector<Event> events;
            // else files is the previous snapshot
            bool complete = true;
        };

        std::vector<std::unique_ptr<EditorExtension>> extensions;
        Project* project = nullptr;
        ResourcesWindow* resourcesWindow = nullptr;
        std::filesystem::path loadedProjectPath;
        std::set<std::string> loadedDisabledPlugins;
        std::map<std::string, std::string> loadedLibraryPlugins;
        std::vector<std::filesystem::path> loadedLibraryFolders;
        bool loadedTrusted = false;
        std::vector<std::string> untrustedPlugins;
        bool trustAsked = false;
        bool reloadRequested = false;
        bool modulesStale = false;
        bool drawing = false;
        double nextScriptsCheck = 0;

        std::vector<std::function<void()>> picked;

        struct SettingsFile {
            ai::Json values;
            std::filesystem::path path;
            std::filesystem::file_time_type time;
            bool broken = false;
        };
        SettingsFile settings[2];

        struct FailedImport {
            PluginImports::Stamp stamp;
            std::string reason;
        };
        PluginImports::Record assetRecord;
        std::filesystem::path assetRecordProject;
        std::map<std::string, FailedImport> failedImports;
        std::deque<std::string> importQueue;
        std::set<std::string> queuedImports;
        uint64_t assetGeneration = 0;
        uint64_t codeGeneration = 0;
        bool assetsOutsideTold = false;
        bool importsChecked = false;
        bool assetRecordDirty = false;
        // inside beforeExport or an import, where an export can't start
        int busy = 0;
        bool headless = false;
        bool runsWaited = false;
        bool preparingPlay = false;
        std::string playStop;

        std::mutex eventsMutex;
        std::vector<Event> events;
        // project files and their write times, for the file events
        std::map<std::string, std::filesystem::file_time_type> files;
        std::future<FileScan> filesScan;
        bool filesKnown = false;
        double nextFilesScan = 0;

        void load(const std::map<std::string, std::set<std::string>>& openWindows);
        void shareScriptTypes();
        void unload();
        std::string dispatch(const Event& event);
        void dispatchPending();
        // false when Ctrl+C or a stop ended it
        bool waitRuns();
        // a scan a second, off the main thread, for file handlers
        void updateFiles(const std::filesystem::path& projectPath, double now);
        void stopFiles();
        // files, and the events since a known previous scan
        PluginImports::Record& getAssetRecord();
        void saveAssetRecord();
        bool flushAssetRecord();
        std::string toAssetPath(const std::string& path) const;
        std::string fromAssetPath(const std::string& asset) const;
        bool hasImports() const;
        bool isLoading() const;
        bool scansAssets();
        void reconcileImports(const std::map<std::string, std::filesystem::file_time_type>& scanned, bool checkOutputs, bool forExport = false);
        bool importAsset(const std::string& path, std::string& failure);
        void runImports(double seconds);
        std::string importAll();
        static FileScan scanFiles(const std::filesystem::path& projectPath, std::map<std::string, std::filesystem::file_time_type> previous, bool known);
    };

}
