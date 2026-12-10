// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#pragma once

#include "PlatformMenu.h"
#include "CommandRunner.h"

#include <filesystem>
#include <future>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <vector>

typedef struct lua_State lua_State;

namespace doriax::editor {

    class Project;
    class ResourcesWindow;

    // Runs the Lua of plugins' editor parts: menus, windows, tools
    class EditorExtensions {
    public:
        struct MenuItem {
            std::string path; // "Group/Item"
            int callback = 0;
        };

        struct Window {
            std::string title;
            int callback = 0;
            bool open = false;
            std::string error; // stops drawing it until a reload
        };

        struct Handler {
            std::string event;
            int callback = 0;
        };

        // A program of Editor.run, on a thread of its own
        struct Run {
            int id = 0;
            int callback = 0;
            int lineCallback = 0; // 0 for none
            CommandRunner runner;
            std::thread thread;
            std::mutex mutex;
            // what the thread read and the main one has not taken
            std::string pending;
            bool done = false;
            std::string output;
            size_t lineStart = 0;
            bool cancelled = false;
        };

        struct Extension {
            std::string plugin;
            std::filesystem::path dir;
            lua_State* state = nullptr;
            std::vector<MenuItem> menuItems;
            std::vector<Window> windows;
            std::vector<Handler> handlers;
            std::vector<std::unique_ptr<Run>> runs;
            int lastRun = 0;
            // newest write time of its scripts, for the reload on a change
            std::filesystem::file_time_type scriptsTime;
        };

        EditorExtensions() = default;
        ~EditorExtensions();

        EditorExtensions(const EditorExtensions&) = delete;
        EditorExtensions& operator=(const EditorExtensions&) = delete;

        // Once a frame: follows the project and script changes
        void update(Project* project, ResourcesWindow* resourcesWindow);
        // Reads the project's plugins again
        void reload();
        // Plugins waiting for trust, once per project opening
        std::vector<std::string> takeTrustRequest();

        // An Editor.on event, from any thread, run next frame
        void post(const std::string& event, const std::vector<std::string>& args = {});
        // Runs it now, on the main thread
        void run(const std::string& event, const std::vector<std::string>& args = {});
        // projectClosed, then the project's extensions stop
        void closeProject();

        // The Plugins menu, with payloads for runCommand(); no children, no menu
        PlatformMenuItem buildMenu(uint32_t commandId) const;
        void runCommand(const std::string& payload);
        void drawWindows();

        // Called from Lua
        // program: with its arguments, in place of a shell command
        int startRun(Extension& extension, const std::string& command, const std::vector<std::string>& program,
                     const std::filesystem::path& folder, int callback, int lineCallback);
        bool cancelRun(Extension& extension, int id);
        Project* getProject() const;
        ResourcesWindow* getResourcesWindow() const;
        bool isDrawing() const;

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

        std::vector<std::unique_ptr<Extension>> extensions;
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
        void start(Extension& extension);
        void stop(Extension& extension);
        // Runs a Lua function from the registry; logs its error, which it returns
        // number: one more argument, after args
        std::string runCallback(Extension& extension, int callback, const std::vector<std::string>& args = {}, std::optional<int> number = {});
        void dispatch(const Event& event);
        void dispatchPending();
        // gives the programs' output to their functions
        void updateRuns();
        void stopRuns(Extension& extension);
        // a scan a second, off the main thread, for file handlers
        void updateFiles(const std::filesystem::path& projectPath, double now);
        void stopFiles();
        // files, and the events since a known previous scan
        static FileScan scanFiles(const std::filesystem::path& projectPath, std::map<std::string, std::filesystem::file_time_type> previous, bool known);
        static std::filesystem::file_time_type getScriptsTime(const std::filesystem::path& dir);
    };

}
