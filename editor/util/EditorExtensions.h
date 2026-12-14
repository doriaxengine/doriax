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
    class EditorExtensions {
    public:
        EditorExtensions();
        ~EditorExtensions();

        EditorExtensions(const EditorExtensions&) = delete;
        EditorExtensions& operator=(const EditorExtensions&) = delete;

        // Once a frame: follows the project and script changes
        void update(Project* project, ResourcesWindow* resourcesWindow);
        // Without the editor's windows, as for an export from the command
        // line: loads the plugins' editor parts and waits for their C++ to
        // build. trust runs the project's own, as for a trusted project
        void loadHeadless(Project* project, bool trust);
        // The plugins whose editor parts wait for the project's trust
        const std::vector<std::string>& getUntrustedPlugins() const;
        // After loadHeadless: the export's events and programs end, then
        // projectClosed runs and the editor parts stop
        void closeHeadless();
        // Reads the project's plugins again
        void reload();
        // Plugins waiting for trust, once per project opening
        std::vector<std::string> takeTrustRequest();

        // An Editor.on event, from any thread, run next frame
        void post(const std::string& event, const std::vector<std::string>& args = {});
        // Runs it now, on the main thread. Returns the first reason a
        // function gave to stop what the event announces
        std::string run(const std::string& event, const std::vector<std::string>& args = {});
        // projectClosed, then the project's extensions stop
        void closeProject();
        // For an export, after beforeExport: the imports due, checked
        // by their bytes too. Returns what failed
        std::string importForExport();

        // The Plugins menu, with payloads for runCommand(); no children, no menu
        PlatformMenuItem buildMenu(uint32_t commandId) const;
        void runCommand(const std::string& payload);
        void drawWindows();
        // The extensions' gizmos over a scene view being edited.
        // True when one of their handles has the mouse
        bool drawGizmos(const ExtensionGizmo::View& view, const EditorExtension::GizmoView& info);
        // Inside an open context menu, "entity" or "file": the extensions'
        // items for it. A picked one runs on the next frame
        void drawContextItems(const std::string& menu, const EditorExtension::Context& context);
        // At the end of the Properties window: the extensions' sections for
        // the selection, whose entities all have these components
        void drawInspectors(const EditorExtension::Context& context, const std::vector<std::string>& components);
        // In a scene view's toolbar, after its buttons
        void drawToolbar(const EditorExtension::Context& context);
        // The first of the extensions' asset types for a file, relative to
        // the project folder; nullptr for none
        const EditorExtension::AssetType* findAssetType(const std::string& path, EditorExtension** owner = nullptr) const;
        // True when an extension opens files of this type; it runs on the
        // next frame. path is relative to the project folder
        bool openFile(const std::string& path);
        bool canDrop(const std::string& path) const;
        // A file dropped into a scene view, given to its type next frame
        void dropFile(const std::string& path, EditorExtension::AssetDrop drop);
        // For the Resources window: the name of the file's type and the
        // image to show, absolute; false when no extension has its type
        bool getAssetView(const std::string& path, std::string& typeName, std::string& image);
        // Changes when what getAssetView answers may have changed
        uint64_t getAssetGeneration() const;
        void assetTypesChanged();
        // What a plugin failed to import is tried again: its code changed
        void retryImports(const std::string& plugin);
        // False for a file outside the assets
        bool setThumbnail(const std::string& path, const std::string& image);
        // What the plugins keep, by plugin and name: in the project's
        // plugin-settings.json, or in the user's one under .doriax/user
        ai::Json& getSettings(bool user);
        // values for all plugins; kept only when written
        bool saveSettings(bool user, const ai::Json& values);

        // Whether a plugin has any, so views skip what they would pass
        bool hasInspectors() const;
        bool hasGizmos() const;
        bool hasToolbarButtons() const;

        // Called by the extensions
        Project* getProject() const;
        ResourcesWindow* getResourcesWindow() const;
        bool isDrawing() const;
        // Loaded by loadHeadless(), with no windows
        bool isHeadless() const;
        // Programs started now are waited for at the end
        bool areRunsWaited() const;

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
        // editor parts that wait for the project to be trusted
        std::vector<std::string> untrustedPlugins;
        bool trustAsked = false;
        bool reloadRequested = false;
        // modules cached from plugins as they were before a reload
        bool modulesStale = false;
        bool drawing = false;
        double nextScriptsCheck = 0;

        // context menu items picked in the last frame
        std::vector<std::function<void()>> picked;

        struct SettingsFile {
            ai::Json values;
            std::filesystem::path path;
            std::filesystem::file_time_type time;
            // there and not JSON, as after a merge: never written over
            bool broken = false;
        };
        // the project's and the user's
        SettingsFile settings[2];

        struct FailedImport {
            PluginImports::Stamp stamp;
            std::string reason;
        };
        PluginImports::Record assetRecord;
        // the project the record is of
        std::filesystem::path assetRecordProject;
        // by asset, until its file or its type changes
        std::map<std::string, FailedImport> failedImports;
        // files relative to the project folder
        std::deque<std::string> importQueue;
        std::set<std::string> queuedImports;
        uint64_t assetGeneration = 0;
        // the Output said the assets folder is out of the scan
        bool assetsOutsideTold = false;
        // import files looked for since the plugins loaded
        bool importsChecked = false;
        bool assetRecordDirty = false;
        bool headless = false;
        // after loadHeadless(), until the plugins stop
        bool runsWaited = false;

        std::mutex eventsMutex;
        std::vector<Event> events;
        // project files and their write times, for the file events
        std::map<std::string, std::filesystem::file_time_type> files;
        std::future<FileScan> filesScan;
        bool filesKnown = false;
        double nextFilesScan = 0;

        // openWindows: titles by plugin, kept from before a reload
        void load(const std::map<std::string, std::set<std::string>>& openWindows);
        void unload();
        std::string dispatch(const Event& event);
        void dispatchPending();
        // a scan a second, off the main thread, for file handlers
        void updateFiles(const std::filesystem::path& projectPath, double now);
        void stopFiles();
        // files, and the events since a known previous scan
        PluginImports::Record& getAssetRecord();
        // written once a frame, or at once by flushAssetRecord()
        void saveAssetRecord();
        bool flushAssetRecord();
        // between paths of the project and of the assets; empty outside
        std::string toAssetPath(const std::string& path) const;
        std::string fromAssetPath(const std::string& asset) const;
        bool hasImports() const;
        // The project's scan sees the assets folder, whose files it imports
        bool scansAssets();
        // queues the imports a scan finds due; checkOutputs adds those
        // whose files are gone, forExport those whose bytes changed,
        // and drops imports of types gone
        void reconcileImports(const std::map<std::string, std::filesystem::file_time_type>& scanned, bool checkOutputs, bool forExport = false);
        // false, with failure, when the import failed
        bool importAsset(const std::string& path, std::string& failure);
        void runImports(double seconds);
        // every import that is due, at once; returns what failed
        std::string importAll();
        static FileScan scanFiles(const std::filesystem::path& projectPath, std::map<std::string, std::filesystem::file_time_type> previous, bool known);
    };

}
