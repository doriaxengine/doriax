// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#pragma once

#include "CommandRunner.h"
#include "ai/AiTypes.h"

#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

namespace doriax::editor {

    class EditorExtensions;

    // A plugin's editor part: what it asked of the editor, in any language
    class EditorExtension {
    public:
        struct MenuItem {
            std::string path; // "Group/Item"
            std::function<void()> run;
        };

        struct Window {
            std::string title;
            std::function<void()> draw;
            bool open = false;
            std::string error; // stops drawing it until a reload
        };

        // The scene view a gizmo draws in
        struct GizmoView {
            uint32_t sceneId = 0;
            std::string path; // of its file; empty if never saved
            std::string type; // "2d", "3d" or "ui"
            std::vector<uint32_t> selected; // entities
        };

        // What a context menu item or an inspector acts on
        struct Context {
            uint32_t sceneId = 0;
            std::vector<uint32_t> entities;
            // relative to the project folder, with "/"
            std::vector<std::string> files;
        };

        struct ContextItem {
            std::string menu; // "entity" or "file"
            std::string path; // "Group/Item"
            std::function<void(const Context&)> run;
        };

        // A section of the Properties window
        struct Inspector {
            std::string title;
            // shown when every selected entity has all of them
            std::vector<std::string> components;
            std::function<void(const Context&)> draw;
            std::string error; // stops drawing it until a reload
        };

        // A button of the scene views' toolbar
        struct ToolbarButton {
            std::string label;
            std::string tooltip;
            std::function<void(const Context&)> run;
        };

        // Where a file was dropped into a scene view
        struct AssetDrop {
            uint32_t sceneId = 0;
            std::string sceneType; // "3d", "2d" or "ui"
            float x = 0;
            float y = 0;
            float z = 0;
            uint32_t entity = 0; // under the mouse, 0 for none
            std::string asset; // the file as scenes name it, in the assets
        };

        // A kind of file the editor does not know, which a plugin handles
        struct AssetType {
            std::string name;
            std::vector<std::string> extensions; // lower case, with the dot
            std::string icon; // absolute, empty for none
            // imports are made again when it changes
            std::string version;
            // exports take the file too, not only what its import made
            bool shipSource = false;
            // each gets the file, relative to the project folder
            std::function<void(const std::string&)> open;
            // output: the file in the import mirror, to add extensions to;
            // asset: as scenes name it. Returns why it failed, or nothing
            std::function<std::string(const std::string& path, const std::string& output, const std::string& asset)> importFile;
            std::function<void(const std::string& path, const AssetDrop& drop)> drop;
        };

        struct Handler {
            std::string event;
            // returns why what the event announces must stop, or nothing
            std::function<std::string(const std::vector<std::string>&)> run;
        };

        // A program of run(), on a thread of its own
        struct Run {
            int id = 0;
            // as the Output shows it
            std::string command;
            // a command line export waits for it before it ends
            bool waited = false;
            std::function<void(const std::string&, int)> done;
            std::function<void(const std::string&)> line;
            CommandRunner runner;
            std::thread thread;
            std::mutex mutex;
            // what the thread read and the main one has not taken
            std::string pending;
            bool ended = false;
            std::string output;
            size_t lineStart = 0;
            bool cancelled = false;
        };

        enum class LogLevel { Info, Warning, Error };
        enum class CallState { Ran, Busy, NoProject };

        EditorExtension(EditorExtensions& manager, const std::string& plugin, const std::filesystem::path& dir);
        virtual ~EditorExtension();

        EditorExtension(const EditorExtension&) = delete;
        EditorExtension& operator=(const EditorExtension&) = delete;

        // Runs the plugin's code, which asks for menus, windows and events
        void start();
        // Ends its programs and all it asked for; windows keep their place
        virtual void stop();
        // Its sources with sizes and times, to reload on a change
        virtual std::string getSourcesState() const = 0;
        // Once a frame
        virtual void update() {}
        // What the Output says after a reload, if anything
        virtual std::string getReloadText() const { return ""; }
        // Its code is not ready yet, as a C++ part that builds
        virtual bool isLoading() const { return false; }
        // "lua" or "native", which tells a plugin's two parts apart
        virtual const char* getKind() const = 0;
        // The commands of its programs an export waits for
        std::vector<std::string> getWaitedRuns() const;
        // Titles of its open windows, and of those that wait for its code
        std::set<std::string> getOpenWindows() const;

        const std::string& getPlugin() const;
        const std::filesystem::path& getDir() const;
        EditorExtensions& getManager() const;

        // What a plugin calls. A text returned is why it can't be done

        void log(LogLevel level, const std::string& text);
        std::string addMenuItem(const std::string& path, std::function<void()> run);
        std::string addWindow(const std::string& title, std::function<void()> draw, bool open);
        // False with no window of this title
        bool setWindowOpen(const std::string& title, bool open);
        std::string on(const std::string& event, std::function<std::string(const std::vector<std::string>&)> run);
        // draw runs each frame for each scene view being edited
        void addGizmo(std::function<void(const GizmoView&)> draw);
        // An item of the entities' or the files' context menu
        std::string addContextItem(const std::string& menu, const std::string& path, std::function<void(const Context&)> run);
        std::string addInspector(const std::string& title, const std::vector<std::string>& components, std::function<void(const Context&)> draw);
        std::string addToolbarButton(const std::string& label, const std::string& tooltip, std::function<void(const Context&)> run);
        std::string addAssetType(AssetType type);
        // The image the Resources window shows for a file of its types,
        // relative to the project folder or absolute; empty removes it
        std::string setThumbnail(const std::string& path, const std::string& image);
        // A value the plugin keeps: in the project, for everyone, or only
        // for this user. Null when it has none
        ai::Json getSetting(const std::string& name, bool user) const;
        // Null removes it. Returns why it could not be saved
        std::string setSetting(const std::string& name, const ai::Json& value, bool user);
        // An editor action; result is set when it ran
        CallState call(const std::string& action, const ai::Json& arguments, ai::ActionResult& result);
        // A shell command, or a program with its arguments when it has one.
        // Returns its id; line may be empty
        int run(const std::string& command, const std::vector<std::string>& program, const std::filesystem::path& folder,
                std::function<void(const std::string&, int)> done, std::function<void(const std::string&)> line);
        // False when it had ended; its done is not called
        bool cancel(int id);
        // The folder run() takes, of one relative to the project's or
        // absolute; false when it does not exist
        bool getRunFolder(const std::string& folder, std::filesystem::path& path) const;
        // A function of the plugin raised an error
        void failed(const std::string& error);

        // Read by the manager

        std::vector<MenuItem> menuItems;
        std::vector<Window> windows;
        std::vector<Handler> handlers;
        std::vector<std::function<void(const GizmoView&)>> gizmos;
        std::vector<ContextItem> contextItems;
        std::vector<Inspector> inspectors;
        std::vector<ToolbarButton> toolbarButtons;
        std::vector<AssetType> assetTypes;
        std::string sourcesState;
        // of the last function that failed
        std::string lastError;

        // Gives the programs' output to their functions
        void updateRuns();
        // Why its code did not start, which stops exports
        const std::string& getStartError() const;

    protected:
        // The language's side of start(); a text when the code can't run
        virtual std::string load() = 0;
        // of files in its editor folder; a deleted one counts
        std::string getFilesState(const std::vector<std::filesystem::path>& files) const;

        // while its code starts, where a failure is a start error
        bool starting = false;
        std::string startError;

    private:
        EditorExtensions& manager;
        std::string plugin;
        std::filesystem::path dir;
        std::vector<std::unique_ptr<Run>> runs;
        int lastRun = 0;
        // whose function runs: what it starts is waited for alike
        const Run* callingRun = nullptr;
        // windows that open again when the code adds them
        std::set<std::string> reopenWindows;
        // actions the Output named in the drag of a handle
        std::set<std::string> dragActions;

        void stopRuns();
        void clearAssetTypes();
    };

}
