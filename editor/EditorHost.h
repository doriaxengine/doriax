// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace doriax::editor {

    class CodeEditor;
    class GraphEditorWindow;
    class ImageViewerWindow;
    class SpriteSheetWindow;
    class ResourcesWindow;
    class Properties;

    class EditorHost {
    public:
        virtual ~EditorHost() = default;

        virtual void enqueueMainThreadTask(std::function<void()> task);
        // Scene preparation can pump the loading UI, so the editor runs it between frames.
        virtual void enqueueSceneExport(std::function<void()> task) { enqueueMainThreadTask(std::move(task)); }
        virtual void processMainThreadTasks();
        virtual bool isMainThread() const;

        virtual void addNewSceneToDock(uint32_t sceneId);
        virtual void clearSceneWindowState(uint32_t sceneId);
        virtual void prepareForProjectSwitch();
        virtual void resetLastActivatedScene();
        virtual bool shouldSyncEngineApi() const;
        // false on the command line, so an export doesn't change the editor's recent projects
        virtual bool recordsRecentProjects() const;
        // false on the command line and in benchmarks, which may run on a project the editor has open
        virtual bool locksProjects() const;
        virtual void updateResourcesPath();
        virtual void updateWindowTitle(const std::string& projectName);
        virtual void stopTransientPreviews();
        virtual void flushSceneMaterialWrites(uint32_t sceneId);
        virtual void saveAllCodeEditors();
        virtual void reloadPlugins();
        // Events for editor parts, posted for the next frame or run now
        virtual void postPluginEvent(const std::string& event, const std::vector<std::string>& args = {});
        virtual std::string runPluginEvent(const std::string& event, const std::vector<std::string>& args = {});
        virtual std::string importPluginAssets();
        // what editor parts keep out of exports, as patterns
        virtual std::vector<std::string> getExportExclusions() const;
        // programs beforePlay started, which Play waits for
        virtual std::vector<std::string> getPluginPlayRuns() const;
        virtual void cancelPluginPlayRuns();
        virtual std::string takePluginPlayStop();
        // One more frame for an idle editor
        virtual void requestFrame();
        virtual void requestScenePlayFocus(uint32_t sceneId);
        // Gives the engine the size of the scene's play or editing view
        virtual void applySceneViewSize(uint32_t sceneId, bool playView);
        // Runs the change between frames; false if another one is pending
        virtual bool requestProjectChange(std::function<void()> change);
        virtual bool hasOpenDialog() const;

        // Refresh the loading UI and native events at project loading checkpoints.
        virtual void reportLoadingProgress(const std::string& status = {});

        virtual void registerAlert(std::string title, std::string message);
        virtual void registerConfirmAlert(std::string title, std::string message, std::function<void()> onYes, std::function<void()> onNo = nullptr, bool focusNo = false);
        virtual void registerThreeButtonAlert(std::string title, std::string message, std::function<void()> onYes, std::function<void()> onNo = nullptr, std::function<void()> onCancel = nullptr);
        // callback(false) if the dialog is cancelled or the save fails
        virtual void registerSaveSceneDialog(uint32_t sceneId, std::function<void(bool)> callback = nullptr);
        virtual void registerProjectSaveDialog(std::function<void(bool)> callback = nullptr);

        virtual Properties* getPropertiesWindow() const;
        virtual CodeEditor* getCodeEditor() const;
        virtual ImageViewerWindow* getImageViewerWindow() const;
        virtual GraphEditorWindow* getGraphEditorWindow() const;
        virtual SpriteSheetWindow* getSpriteSheetWindow() const;
        virtual ResourcesWindow* getResourcesWindow() const;
    };

    void setEditorHost(EditorHost* host);
    EditorHost& getEditorHost();

}
