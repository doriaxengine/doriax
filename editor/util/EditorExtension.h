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

    class ExtensionManager;

    // A plugin's editor part: what it asked of the editor, in any language
    class EditorExtension {
    public:
        struct Shortcut {
            bool ctrl = false;
            bool alt = false;
            bool shift = false;
            std::string key; // "B", "7" or "F3"; empty for none
            std::string getText() const;
        };

        struct MenuItem {
            std::string path; // "Group/Item"
            std::function<void()> run;
            Shortcut shortcut;
            bool separator = false; // a line in the menu of path; no run
        };

        struct Window {
            std::string title;
            std::function<void()> draw;
            bool open = false;
            std::string error; // stops drawing it until a reload
        };

        struct GizmoView {
            uint32_t sceneId = 0;
            std::string path; // of its file; empty if never saved
            std::string type; // "2d", "3d" or "ui"
            std::vector<uint32_t> selected; // entities
        };

        struct Context {
            uint32_t sceneId = 0;
            std::vector<uint32_t> entities;
            std::vector<std::string> files;
        };

        struct ContextItem {
            std::string menu; // "entity" or "file"
            std::string path; // "Group/Item"
            std::function<void(const Context&)> run;
        };

        struct Inspector {
            std::string title;
            std::vector<std::string> components;
            std::function<void(const Context&)> draw;
            std::string error; // stops drawing it until a reload
        };

        struct ToolbarButton {
            std::string label;
            std::string tooltip;
            std::function<void(const Context&)> run;
        };

        struct AssetDrop {
            uint32_t sceneId = 0;
            std::string sceneType; // "3d", "2d" or "ui"
            float x = 0;
            float y = 0;
            float z = 0;
            uint32_t entity = 0; // under the mouse, 0 for none
            std::string asset; // the file as scenes name it, in the assets
        };

        struct AssetType {
            std::string name;
            std::vector<std::string> extensions; // lower case, with the dot
            std::string icon; // absolute, empty for none
            std::string version;
            bool shipSource = false;
            std::function<void(const std::string&)> open;
            std::function<std::string(const std::string& path, const std::string& output, const std::string& asset)> importFile;
            std::function<void(const std::string& path, const AssetDrop& drop)> drop;
        };

        struct Language {
            std::string name;
            std::vector<std::string> extensions; // lower case, with the dot
            std::vector<std::string> keywords;
            std::vector<std::string> types;
            std::string lineComment;
            std::string blockCommentStart;
            std::string blockCommentEnd;
            std::string quotes = "\"'";
            std::vector<std::string> longStrings;
        };

        // files attached as scripts, whose Lua or C++ the plugin makes
        struct ScriptType {
            std::string name;
            std::vector<std::string> extensions; // lower case, with the dot
            std::string templateText;
            std::string target; // "lua", as when empty, or "cpp"
        };

        struct ScriptSource {
            std::string script; // relative to the project, '*' for any part
            std::string source;
        };

        struct Handler {
            std::string event;
            std::function<std::string(const std::vector<std::string>&)> run;
        };

        struct Run {
            int id = 0;
            std::string command;
            bool waited = false;
            bool forPlay = false; // Play waits for it
            std::function<void(const std::string&, int)> done;
            std::function<void(const std::string&)> line;
            CommandRunner runner;
            std::thread thread;
            std::mutex mutex;
            std::string pending;
            bool ended = false;
            std::string output;
            size_t lineStart = 0;
            bool cancelled = false;
        };

        enum class LogLevel { Info, Warning, Error };
        enum class CallState { Ran, Busy, NoProject };

        EditorExtension(ExtensionManager& manager, const std::string& plugin, const std::filesystem::path& dir);
        virtual ~EditorExtension();

        EditorExtension(const EditorExtension&) = delete;
        EditorExtension& operator=(const EditorExtension&) = delete;

        void start();
        virtual void stop();
        virtual std::string getSourcesState() const = 0;
        virtual void update() {}
        virtual std::string getReloadText() const { return ""; }
        virtual bool isLoading() const { return false; }
        virtual const char* getKind() const = 0;
        std::vector<std::string> getWaitedRuns() const;
        std::vector<std::string> getPlayRuns() const;
        void cancelPlayRuns();
        std::set<std::string> getOpenWindows() const;

        const std::string& getPlugin() const;
        const std::filesystem::path& getDir() const;
        ExtensionManager& getManager() const;

        void log(LogLevel level, const std::string& text);
        std::string addMenuItem(const std::string& path, std::function<void()> run, const std::string& shortcut = "");
        std::string addMenuSeparator(const std::string& path);
        std::string addWindow(const std::string& title, std::function<void()> draw, bool open);
        bool setWindowOpen(const std::string& title, bool open);
        std::string on(const std::string& event, std::function<std::string(const std::vector<std::string>&)> run);
        void addGizmo(std::function<void(const GizmoView&)> draw);
        std::string addContextItem(const std::string& menu, const std::string& path, std::function<void(const Context&)> run);
        std::string addInspector(const std::string& title, const std::vector<std::string>& components, std::function<void(const Context&)> draw);
        std::string addToolbarButton(const std::string& label, const std::string& tooltip, std::function<void(const Context&)> run);
        std::string addAssetType(AssetType type);
        std::string setThumbnail(const std::string& path, const std::string& image);
        std::string addLanguage(Language language);
        std::string excludeFromExport(const std::vector<std::string>& patterns);
        std::string setScriptSource(const std::string& script, const std::string& source);
        std::string addScriptType(ScriptType type);
        std::string getScriptOutputPath() const;
        ai::Json getSetting(const std::string& name, bool user) const;
        std::string setSetting(const std::string& name, const ai::Json& value, bool user);
        CallState call(const std::string& action, const ai::Json& arguments, ai::ActionResult& result);
        int run(const std::string& command, const std::vector<std::string>& program, const std::filesystem::path& folder,
                std::function<void(const std::string&, int)> done, std::function<void(const std::string&)> line);
        bool cancel(int id);
        bool stopPlay(const std::string& reason);
        bool getRunFolder(const std::string& folder, std::filesystem::path& path) const;
        void failed(const std::string& error);

        std::vector<MenuItem> menuItems;
        std::vector<Window> windows;
        std::vector<Handler> handlers;
        std::vector<std::function<void(const GizmoView&)>> gizmos;
        std::vector<ContextItem> contextItems;
        std::vector<Inspector> inspectors;
        std::vector<ToolbarButton> toolbarButtons;
        std::vector<AssetType> assetTypes;
        std::vector<Language> languages;
        std::vector<std::string> exportExclusions;
        std::vector<ScriptSource> scriptSources;
        std::vector<ScriptType> scriptTypes;
        std::string sourcesState;
        std::string lastError;

        void updateRuns();
        // Keeps the last 8 MB, cutting up to limit; returns what it cut
        static size_t trimOutput(std::string& output, size_t limit = std::string::npos);
        const std::string& getStartError() const;
        // "ctrl+shift+b" read; returns why it can't be one
        static std::string readShortcut(const std::string& text, Shortcut& shortcut);

    protected:
        virtual std::string load() = 0;
        std::string getFilesState(const std::vector<std::filesystem::path>& files) const;

        bool starting = false;
        std::string startError;

    private:
        ExtensionManager& manager;
        std::string plugin;
        std::filesystem::path dir;
        std::vector<std::unique_ptr<Run>> runs;
        int lastRun = 0;
        const Run* callingRun = nullptr;
        std::set<std::string> reopenWindows;
        std::set<std::string> dragActions;

        void stopRuns();
        void clearAssetTypes();
        void clearCode();
    };

}
