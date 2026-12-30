// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#pragma once

#include "command/CommandHistory.h"
#include "graph/GraphNodes.h"
#include "logic/LogicGraphCompiler.h"
#include "render/preview/ShaderPreviewRender.h"
#include "shader/graph/ShaderGraphCompiler.h"
#include "widget/NodeCanvas.h"

#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace doriax::editor {

    class Project;
    class GraphEditCmd;

    // .shader and .logic graphs, each docked with its own undo
    class GraphEditorWindow {
    private:
        struct Instance {
            std::filesystem::path filepath;          // project relative
            GraphDocument document;
            std::string text;                        // the document as last applied
            std::string savedText;                   // what the file holds
            std::string loadError;
            std::unique_ptr<CommandHistory> history;
            GraphEditCmd* lastEdit = nullptr;        // the step a drag or typing still extends
            NodeCanvas canvas;
            ShaderGraphResult compiled;
            LogicLanguage language = LogicLanguage::LUA;    // what a logic graph was compiled as
            std::filesystem::file_time_type writeTime;
            bool isOpen = true;
            bool focusRequested = false;
            bool changedOnDisk = false;
            bool showCode = false;
            double previewAt = -1.0;                 // when the scene builds the edits, -1 for none
            std::unique_ptr<ShaderPreviewRender> preview;
            uint32_t previewGeneration = 0;
            bool previewSelection = false;           // the preview draws the selected node
            std::string nodePreviewOf;               // the node and graph it was worked out for
            int nodePreviewNode = 0;                 // that node, 0 until it compiles
            std::string nodePreviewSource;           // the graph text it was built from
            std::string nodePreviewCode;             // and the code it built
            std::string builtCode;                   // what the scene was last asked to build
            std::string liveCode;                    // code with pin numbers as parameters
            std::vector<std::pair<std::string, Vector4>> liveValues;    // those pin numbers, as last set
            uint32_t compiledGeneration = 0;         // the shaders compiled was checked against
            double checkAt = 0.0;                    // when the file is next looked at

            // the add-node search
            bool addRequested = false;
            ImVec2 addPosition;
            int addFromNode = 0;
            std::string addFromPin;
            bool addFromOutput = true;
            std::string addFromType;
            std::string search;

            int parameter = 0;                       // the one being edited
            std::string parameterName;               // its name while typed
            int inspected = 0;                       // what the side panel shows
            std::map<int, NamedPins> named;          // by node, as typing began
        };

        Project* project;
        std::unordered_map<std::string, std::unique_ptr<Instance>> instances;
        std::unordered_map<std::string, std::vector<int>> ranNodes; // by file, the node of each line of the script Play runs
        // previews of closed graphs, freed once the engine no longer draws them
        std::vector<std::unique_ptr<ShaderPreviewRender>> retiredPreviews;
        Instance* focused = nullptr;                 // this frame
        Instance* lastFocused = nullptr;             // what save and undo act on, while a menu has the focus
        std::vector<std::string> functionGraphs;     // what a Subgraph's picker lists, found as it opens
        std::filesystem::path openRequested;         // a function a Subgraph node asked to open

        std::string toRelativePath(const std::filesystem::path& path) const;
        bool load(Instance& instance);
        bool save(Instance& instance);
        // the Lua script of a logic graph, where the editor keeps it
        void writeScript(Instance& instance);
        // with the project's function graphs as edited
        void compile(Instance& instance);
        const std::string& getBuiltCode(const Instance& instance) const;
        // an open graph follows its file to another path
        void moveInstance(const std::string& oldKey, const std::string& newKey);
        // one undo step for what changed in the document
        void edit(Instance& instance, const std::string& mergeKey = std::string());
        void applyText(Instance& instance, const std::string& text);
        void documentChanged(Instance& instance, const std::string& text);
        void close(const std::string& key);
        void erase(const std::string& key);

        void drawToolbar(Instance& instance);
        void drawPreview(Instance& instance);
        void drawParameters(Instance& instance);
        void drawInspector(Instance& instance);
        bool drawLayoutInspector(Instance& instance);
        std::vector<GraphMessage> getErrors(const Instance& instance) const;
        void drawErrors(Instance& instance);
        void showNode(Instance& instance, int node);
        void drawAddPopup(Instance& instance);
        void drawCanvas(Instance& instance);
        void applyCanvasEdits(Instance& instance, const std::vector<CanvasEdit>& edits);
        CanvasModel buildModel(const Instance& instance) const;
        void addNode(Instance& instance, const NodeType& type);
        std::string copySelection(const Instance& instance, const std::vector<int>& ids) const;
        void paste(Instance& instance, const std::string& text, const ImVec2& position);
        void convertToCode(Instance& instance);

    public:
        explicit GraphEditorWindow(Project* project);
        ~GraphEditorWindow();

        void openFile(const std::filesystem::path& path, bool dockToCentral = true);
        // at the node a line of its script came from
        void openFileAt(const std::filesystem::path& path, int line);
        // the scripts now written are the ones that run
        void keepRanNodes();
        void closeFile(const std::filesystem::path& path);
        void closeAll();
        // after shaders were destroyed for a rebuild
        void reloadPreviews();
        void show();

        bool isFileOpen(const std::filesystem::path& path) const;
        bool isFileModified(const std::filesystem::path& path) const;
        // an outside edit, as one undo step, saved; false when closed
        bool replaceFileText(const std::filesystem::path& path, const std::string& text);
        // remaps open graphs and their histories
        void remapOpenGraphs(const std::function<bool(GraphDocument&)>& remap);
        bool isFocused() const;
        bool handleFileRename(const std::filesystem::path& oldPath, const std::filesystem::path& newPath);

        bool saveLastFocused();
        void saveAll();
        bool hasUnsavedChanges() const;
        bool hasLastFocusedUnsavedChanges() const;
        bool canUndoLastFocused() const;
        bool canRedoLastFocused() const;
        void undoLastFocused();
        void redoLastFocused();

        static std::string getWindowId(const std::filesystem::path& relativePath);
    };

}
