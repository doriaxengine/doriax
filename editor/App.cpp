// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#include "App.h"

#include "imgui_internal.h"
#include "Platform.h"
#include "Backend.h"
#include "Engine.h"
#include "manager/SceneManager.h"
#include "render/SystemRender.h"
#include "thread/ResourceProgress.h"

#include "external/IconsFontAwesome6.h"
#include "command/CommandHandle.h"
#include "command/type/DeleteEntityCmd.h"
#include "command/type/DuplicateEntityCmd.h"
#include "command/type/RemoveChildSceneCmd.h"

#include "util/CrashHandler.h"
#include "util/FileDialogs.h"
#include "util/FileUtils.h"
#include "util/TextEncoding.h"
#include "util/ProjectUtils.h"
#include "util/SystemFonts.h"
#include "util/UIUtils.h"
#include "util/Util.h"

#include "EditorVersion.h"
#include "Out.h"
#include "AppSettings.h"
#include "util/ExternalEditor.h"
#include "Theme.h"
#include "ai/McpServer.h"
#include "DebugAdapter.h"
#include "resources/fonts/fa-solid-900_ttf.h"
#include "resources/fonts/jetbrains-mono-regular_ttf.h"
//#include "recources/fonts/roboto-v20-latin-regular_ttf.h"
#include "util/DefaultFont.h"
#include "util/DefaultFontArabic.h"

#include "shader/ShaderBuilder.h"
#include "shader/graph/ShaderNodes.h"
#include "subsystem/MeshSystem.h"
#include "subsystem/RenderSystem.h"
#include "subsystem/UISystem.h"

#include <filesystem>
#include <cstdlib>
#include <cmath>
#include <algorithm>
#include <limits>
#include <utility>
#include <iostream>
#include <fstream>
#include <sstream>
#include <iomanip>
#include <cstdint>
#include <cstring>
#include <cstdio>

#if defined(_WIN32)
  #include <windows.h>
  #include <shlobj.h>
#endif

using namespace doriax;

namespace {

// A scale no monitor reports means the value is missing or corrupt.
float sanitizeUiScale(float scale) {
    return (scale >= 0.5f && scale <= 8.0f) ? scale : 1.0f;
}

// Saved sizes are physical pixels, so they only mean the same window again at
// the scale they were captured at. Settings from before the editor tracked DPI
// carry no scale and read as 1.0, which is what a DPI-unaware process reported.
int scaleSavedWindowSize(int saved, float uiScale) {
    const float savedScale = sanitizeUiScale(editor::AppSettings::getWindowUiScale());
    const float ratio = sanitizeUiScale(uiScale) / savedScale;
    return std::max(1, static_cast<int>(std::lround(saved * ratio)));
}

// The dockspace lives on the main viewport, so that is the scale it has to match.
float mainViewportScale() {
    return sanitizeUiScale(ImGui::GetMainViewport()->DpiScale) * editor::Theme::uiScale();
}

// DPI times UI scale, so a wider range than sanitizeUiScale().
float sanitizeLayoutScale(float scale) {
    return (scale >= 0.25f && scale <= 24.0f) ? scale : 1.0f;
}

// Share of the window a panel beside the scene may take.
constexpr float sidePanelMaxShare = 0.3f;
constexpr float bottomPanelMaxShare = 0.4f;

// HasCentralNodeChild is not set yet when a restored layout is rescaled.
bool holdsCentralNode(const ImGuiDockNode* node) {
    if (!node) return false;
    if (node->LocalFlags & ImGuiDockNodeFlags_CentralNode) return true;
    return holdsCentralNode(node->ChildNodes[0]) || holdsCentralNode(node->ChildNodes[1]);
}

}

ImFont* editor::App::codeFont = nullptr;

editor::App::App(){
    mainThreadId = std::this_thread::get_id();
    propertiesWindow = new Properties(&project);
    outputWindow = new OutputWindow();
    sceneWindow = new SceneWindow(&project);
    propertiesWindow->setSceneWindow(sceneWindow);
    structureWindow = new Structure(&project, sceneWindow);
    codeEditor = new CodeEditor(&project, &gitMonitor);
    debuggerWindow = new DebuggerWindow(&project, codeEditor);
    imageViewerWindow = new ImageViewerWindow(&project);
    graphEditorWindow = new GraphEditorWindow(&project);
    spriteSheetWindow = new SpriteSheetWindow(&project);
    resourcesWindow = new ResourcesWindow(&project, codeEditor, imageViewerWindow, graphEditorWindow, spriteSheetWindow);
    loadingWindow = new LoadingWindow();
    animationWindow = new AnimationWindow(&project);
    terrainEditWindow = new TerrainEditWindow(&project);
    tilemapEditWindow = new TilemapEditWindow(&project);
    aiChatWindow = new AiChatWindow(&project, resourcesWindow);
    mcpServer = new ai::McpServer(&project, resourcesWindow);
    debugAdapterServer = new DebugAdapterServer(&project);
    // Subgraph nodes show the pins of the project's function graphs
    ShaderNodes::setFunctionPins([this](const std::string& path, std::vector<NodePin>& inputs, std::vector<NodePin>& outputs) {
        return ShaderBuilder::getFunctionPins(&project, path, inputs, outputs);
    });

    isInitialized = false;
    dockspaceNeedsRebuild = false;

    lastFocusedWindow = LastFocusedWindow::None;

    Out::setOutputWindow(outputWindow);

    isDroppedExternalPaths = false;

    resetLastActivatedScene();
}

void editor::App::saveFunc(){
    if (saveDialogInProgress) return;
    if (project.isTempProject()) {
        saveAllFunc();
        return;
    }
    if (lastFocusedWindow == LastFocusedWindow::Code) {
        if (!codeEditor->saveLastFocused()) {
            registerAlert("Save Failed", "The script could not be saved. Check its file permissions and try again.");
        }
    }else if (lastFocusedWindow == LastFocusedWindow::Graph) {
        if (!graphEditorWindow->saveLastFocused()) {
            registerAlert("Save Failed", "The graph could not be saved. Check its file permissions and try again.");
        }
    }else if (project.isPlaySessionActive()) {
        registerAlert("Scene Running", "A scene is currently running or stopping. Stop it before saving.");
    }else if (!project.isAnyScenePlaying()) {
        project.saveLastSelectedScene();
    }
}

void editor::App::saveAllFunc(std::function<void(bool)> callback){
    if (project.isAnyScenePlaying() || saveDialogInProgress) {
        if (project.isPlaySessionActive()) {
            registerAlert("Scene Running", "A scene is currently running or stopping. Stop it before saving.");
        }
        if (callback) callback(false);
        return;
    }
    codeEditor->saveAll();
    if (codeEditor->hasUnsavedChanges()) {
        registerAlert("Save Failed", "Some scripts could not be saved. Check their file permissions and try again.");
        if (callback) callback(false);
        return;
    }
    graphEditorWindow->saveAll();
    if (graphEditorWindow->hasUnsavedChanges()) {
        registerAlert("Save Failed", "Some graphs could not be saved. Check their file permissions and try again.");
        if (callback) callback(false);
        return;
    }
    project.saveAllScenes([this, callback](bool success) {
        if (!success) {
            if (callback) callback(false);
            return;
        }
        // saveAllScenes() skips untouched scenes with no file, like a new project's first one
        if (project.isTempProject()) {
            registerProjectSaveDialog([this, callback](bool saved) {
                if (saved) {
                    project.saveScenesWithoutFile(callback);
                } else if (callback) {
                    callback(false);
                }
            });
        } else if (project.saveProject(true)) {
            project.saveScenesWithoutFile(callback);
        } else {
            registerAlert("Save Failed", "The project could not be saved. Check its directory and try again.");
            if (callback) callback(false);
        }
    });
}

void editor::App::saveAllAndProject(std::function<void()> onSuccess){
    saveAllFunc([onSuccess](bool success) {
        if (success && onSuccess) onSuccess();
    });
}

void editor::App::openProjectFunc(){
    if (project.isAnyScenePlaying()) {
        registerAlert("Scene Running", "A scene is currently running or stopping. Stop it before opening another project.");
        return;
    }

    auto openProject = [this]() {
        #ifdef _WIN32
        const wchar_t* homeDir = _wgetenv(L"USERPROFILE");
        #else
        const char* homeDir = std::getenv("HOME");
        #endif
        const std::string selectedDir = FileDialogs::openFileDialog(
            homeDir ? FileUtils::pathToUtf8(std::filesystem::path(homeDir)) : "", FILE_DIALOG_ALL, true);
        if (selectedDir.empty()) return;

        const std::filesystem::path projectDir = FileUtils::pathFromUtf8(selectedDir);
        std::error_code ec;
        if (!std::filesystem::exists(projectDir / "project.yaml", ec)) {
            registerAlert("Error", "The selected directory is not a valid project. No project.yaml file found!");
            return;
        }

        requestProjectChange([this, projectDir]() { project.loadProject(projectDir); });
    };
    if (project.hasScenesUnsavedChanges() || codeEditor->hasUnsavedChanges() || graphEditorWindow->hasUnsavedChanges() || project.isTempUnsavedProject()) {
        registerThreeButtonAlert(
            "Unsaved Changes",
            "There are unsaved changes. Do you want to save them before opening another project?",
            [this, openProject]() { saveAllAndProject(openProject); },
            openProject);
    } else {
        openProject();
    }
}

namespace {

enum class AppMenuCommand : uint32_t {
    NewProject = 1,
    NewScene3D,
    NewScene2D,
    NewSceneUI,
    OpenProject,
    OpenRecentProject,
    ClearRecentProjects,
    SaveProjectAs,
    Save,
    SaveAll,
    ExportProject,
    EditorSettings,
    Exit,
    Undo,
    Redo,
    DuplicateSelection,
    DeleteSelection,
    ToggleStructure,
    ToggleProperties,
    ToggleResources,
    ToggleOutput,
    ToggleAnimation,
    ToggleTerrain,
    ToggleTilemap,
    ToggleAiChat,
    ToggleDetachableWindows,
    ResetLayout,
    ProjectSettings,
    ProjectScenes,
    ProjectBundles,
    OpenInScriptEditor,
    ClearTrash,
    RunScene,
    DebugScene,
    RunInstance,
    PauseScene,
    ResumeScene,
    StopScene,
    DetachCamera,
    Fullscreen,
    RemoveScene,
    About,
    Documentation,
    KeyboardShortcuts,
    ReportIssue,
    ReloadPlugins,
    PluginCommand,
    SearchEverywhere
};

editor::PlatformMenuItem menuCommand(AppMenuCommand command,
                                     std::string label,
                                     bool enabled = true) {
    editor::PlatformMenuItem item;
    item.type = editor::PlatformMenuItemType::Command;
    item.label = std::move(label);
    item.command.id = static_cast<uint32_t>(command);
    item.enabled = enabled;
    if (command == AppMenuCommand::About) item.role = editor::PlatformMenuRole::About;
    if (command == AppMenuCommand::EditorSettings) item.role = editor::PlatformMenuRole::Settings;
    if (command == AppMenuCommand::Exit) item.role = editor::PlatformMenuRole::Quit;
    return item;
}

editor::PlatformMenuItem menuShortcut(AppMenuCommand command,
                                      std::string label,
                                      std::string shortcut,
                                      bool enabled = true) {
    editor::PlatformMenuItem item = menuCommand(command, std::move(label), enabled);
    item.shortcut = std::move(shortcut);
    return item;
}

editor::PlatformMenuItem menuToggle(AppMenuCommand command,
                                    std::string label,
                                    bool checked) {
    editor::PlatformMenuItem item = menuCommand(command, std::move(label));
    item.checked = checked;
    return item;
}

editor::PlatformMenuItem menuPayloadCommand(AppMenuCommand command,
                                            std::string label,
                                            std::string payload) {
    editor::PlatformMenuItem item = menuCommand(command, std::move(label));
    item.command.payload = std::move(payload);
    return item;
}

editor::PlatformMenuItem menuSeparator() {
    editor::PlatformMenuItem item;
    item.type = editor::PlatformMenuItemType::Separator;
    return item;
}

editor::PlatformMenuItem menuSubmenu(std::string label,
                                     std::vector<editor::PlatformMenuItem> children,
                                     bool enabled = true) {
    editor::PlatformMenuItem item;
    item.type = editor::PlatformMenuItemType::Submenu;
    item.label = std::move(label);
    item.enabled = enabled;
    item.children = std::move(children);
    return item;
}

const char* imguiMenuLabel(const editor::PlatformMenuItem& item) {
    switch (static_cast<AppMenuCommand>(item.command.id)) {
        case AppMenuCommand::NewScene3D: return ICON_FA_CUBES "  3D Scene";
        case AppMenuCommand::NewScene2D: return ICON_FA_CUBES_STACKED "  2D Scene";
        case AppMenuCommand::NewSceneUI: return ICON_FA_WINDOW_RESTORE "  UI Scene";
        default: return item.label.c_str();
    }
}

} // namespace

editor::PlatformMenuModel editor::App::buildMenuModel(){
    SceneProject* selectedScene = project.getSelectedScene();
    uint32_t selectedSceneId = project.getSelectedSceneId();
    bool hasSelectedScene = selectedScene != nullptr;
    bool isProjectBusy = project.isAnyScenePlaying();
    // native menus bind keys the running scene owns
    const bool playKeys = sceneWindow->hasPlayKeys();
    bool isPlaying = hasSelectedScene && selectedScene->playState == ScenePlayState::PLAYING;
    bool isPaused = hasSelectedScene && selectedScene->playState == ScenePlayState::PAUSED;
    // a scene that runs with the debugger shares these commands
    const ScenePlayState controlState = project.getControlState(selectedScene);
    bool canRun = hasSelectedScene && !isProjectBusy && !project.isDebugging() && !project.isWaitingForPlugins();
    bool canPause = hasSelectedScene && controlState == ScenePlayState::PLAYING;
    bool canResume = hasSelectedScene && controlState == ScenePlayState::PAUSED;
    bool canStop = hasSelectedScene && (canPause || canResume || controlState == ScenePlayState::LOADING);
    // not while this editor saves or builds for its own Play
    bool canRunInstance = hasSelectedScene && !instanceEnabled && !project.isAnySceneSaving() && !project.isAnySceneLoading() &&
                          controlState != ScenePlayState::LOADING;
    bool canDetachCamera = hasSelectedScene && (isPlaying || isPaused);
    bool canRemove = hasSelectedScene && !isProjectBusy && project.getScenes().size() > 1;

    bool canSave = false;
    if (!saveDialogInProgress && !playKeys) {
        if (project.isTempProject()) {
            canSave = !isProjectBusy;
        } else if (lastFocusedWindow == LastFocusedWindow::Code) {
            canSave = codeEditor->hasLastFocusedUnsavedChanges();
        } else if (lastFocusedWindow == LastFocusedWindow::Graph) {
            canSave = graphEditorWindow->hasLastFocusedUnsavedChanges();
        } else {
            canSave = !isProjectBusy && project.hasSelectedSceneUnsavedChanges();
        }
    }
    // Project settings are not tracked by the scene and script dirty flags.
    bool canSaveAll = !isProjectBusy && !saveDialogInProgress;

    bool canUndo = false;
    bool canRedo = false;
    if (!ImGui::GetIO().WantTextInput && !playKeys) {
        if (lastFocusedWindow == LastFocusedWindow::Resources) {
            canUndo = project.getProjectCommandHistory()->canUndo();
            canRedo = project.getProjectCommandHistory()->canRedo();
        } else if (lastFocusedWindow == LastFocusedWindow::Code) {
            canUndo = codeEditor->canUndoLastFocused();
            canRedo = codeEditor->canRedoLastFocused();
        } else if (lastFocusedWindow == LastFocusedWindow::Graph) {
            canUndo = graphEditorWindow->canUndoLastFocused();
            canRedo = graphEditorWindow->canRedoLastFocused();
        } else if (lastFocusedWindow != LastFocusedWindow::AI && hasSelectedScene) {
            canUndo = CommandHandle::get(selectedSceneId)->canUndo();
            canRedo = CommandHandle::get(selectedSceneId)->canRedo();
        }
    }

    std::vector<PlatformMenuItem> recentItems;
    std::vector<std::filesystem::path> recentProjects = AppSettings::getRecentProjects();
    if (recentProjects.empty()) {
        recentItems.push_back(menuCommand(AppMenuCommand::OpenRecentProject,
                                          "No Recent Projects", false));
    } else {
        for (const auto& path : recentProjects) {
            recentItems.push_back(menuPayloadCommand(
                AppMenuCommand::OpenRecentProject,
                path.filename().string() + " (" + path.string() + ")",
                path.string()));
        }
        recentItems.push_back(menuSeparator());
        recentItems.push_back(menuCommand(AppMenuCommand::ClearRecentProjects,
                                          "Clear Recent Projects"));
    }

    PlatformMenuModel menu;
    menu.menus.push_back(menuSubmenu("File", {
        menuCommand(AppMenuCommand::NewProject, "New Project", !isProjectBusy),
        menuShortcut(AppMenuCommand::OpenProject, "Open Project...", "Ctrl+O",
                     !isProjectBusy),
        menuSubmenu("Recent Projects", std::move(recentItems), !isProjectBusy),
        menuSeparator(),
        menuShortcut(AppMenuCommand::Save, "Save", "Ctrl+S", canSave),
        menuShortcut(AppMenuCommand::SaveAll, "Save All", "Ctrl+Shift+S", canSaveAll),
        menuCommand(AppMenuCommand::SaveProjectAs, "Save Project As...", canSaveAll),
        menuSeparator(),
        menuCommand(AppMenuCommand::ExportProject, "Export Project..."),
        menuSeparator(),
        menuCommand(AppMenuCommand::Exit, "Exit")
    }));

    menu.menus.push_back(menuSubmenu("Edit", {
        menuShortcut(AppMenuCommand::SearchEverywhere, "Search", "Ctrl+K", !playKeys),
        menuSeparator(),
        menuShortcut(AppMenuCommand::Undo, "Undo", "Ctrl+Z", canUndo),
        menuShortcut(AppMenuCommand::Redo, "Redo", "Ctrl+Shift+Z", canRedo),
        menuSeparator(),
        menuShortcut(AppMenuCommand::DuplicateSelection, "Duplicate", "Ctrl+D", canEditSelection(true)),
        menuShortcut(AppMenuCommand::DeleteSelection, "Delete", "Delete", canEditSelection(false)),
        menuSeparator(),
        menuCommand(AppMenuCommand::EditorSettings, "Editor Settings...")
    }));

    menu.menus.push_back(menuSubmenu("View", {
        menuToggle(AppMenuCommand::ToggleStructure, Structure::WINDOW_NAME,
                   structureWindow->isOpen()),
        menuToggle(AppMenuCommand::ToggleProperties, Properties::WINDOW_NAME,
                   propertiesWindow->isOpen()),
        menuToggle(AppMenuCommand::ToggleResources, ResourcesWindow::WINDOW_NAME,
                   resourcesWindow->isOpen()),
        menuToggle(AppMenuCommand::ToggleOutput, OutputWindow::WINDOW_NAME,
                   outputWindow->isOpen()),
        menuToggle(AppMenuCommand::ToggleAnimation, AnimationWindow::WINDOW_NAME,
                   animationWindow->isOpen()),
        menuToggle(AppMenuCommand::ToggleTerrain, TerrainEditWindow::WINDOW_NAME,
                   terrainEditWindow->isOpen()),
        menuToggle(AppMenuCommand::ToggleTilemap, TilemapEditWindow::WINDOW_NAME,
                   tilemapEditWindow->isOpen()),
        menuToggle(AppMenuCommand::ToggleAiChat, AiChatWindow::WINDOW_NAME,
                   aiChatWindow->isOpen()),
        menuSeparator(),
        menuToggle(AppMenuCommand::ToggleDetachableWindows, "Detachable Windows",
                   AppSettings::getMultiViewportEnabled()),
        menuSeparator(),
        menuCommand(AppMenuCommand::ResetLayout, "Reset Layout")
    }));

    menu.menus.push_back(menuSubmenu("Project", {
        menuCommand(AppMenuCommand::ProjectSettings, "Project Settings..."),
        menuCommand(AppMenuCommand::ProjectScenes, "Manage Scenes...", !isProjectBusy),
        menuCommand(AppMenuCommand::ProjectBundles, "Bundles..."),
        menuCommand(AppMenuCommand::ReloadPlugins, "Reload Plugins"),
        menuSeparator(),
        menuCommand(AppMenuCommand::OpenInScriptEditor, ExternalEditor::getOpenLabel() + (ExternalEditor::isEnabled() ? "" : "..."), !isProjectBusy),
        menuSeparator(),
        menuCommand(AppMenuCommand::ClearTrash, "Empty Project Trash...", !isProjectBusy)
    }));

    PlatformMenuItem detachCameraItem = menuShortcut(AppMenuCommand::DetachCamera, "Detach Camera", "F8", canDetachCamera);
    detachCameraItem.checked = canDetachCamera && selectedScene->sceneRender && selectedScene->sceneRender->isCameraDetached();
    PlatformMenuItem fullscreenItem = menuShortcut(AppMenuCommand::Fullscreen, "Full Screen", "F11", isPlaying || isPaused);
    fullscreenItem.checked = sceneWindow->isFullscreen();

    menu.menus.push_back(menuSubmenu("Scene", {
        menuSubmenu("New Scene", {
            menuCommand(AppMenuCommand::NewScene3D, "3D Scene"),
            menuCommand(AppMenuCommand::NewScene2D, "2D Scene"),
            menuCommand(AppMenuCommand::NewSceneUI, "UI Scene")
        }, !isProjectBusy),
        menuSeparator(),
        menuShortcut(AppMenuCommand::RunScene, "Run Current Scene", "F5", canRun),
        menuShortcut(AppMenuCommand::DebugScene, "Debug Current Scene", "Ctrl+F5", canRun),
        menuCommand(AppMenuCommand::RunInstance, "Run in Another Instance", canRunInstance),
        menuShortcut(AppMenuCommand::PauseScene, "Pause", "F6", canPause),
        menuShortcut(AppMenuCommand::ResumeScene, "Resume", "F5", canResume),
        menuShortcut(AppMenuCommand::StopScene, "Stop", "F7", canStop),
        detachCameraItem,
        fullscreenItem,
        menuSeparator(),
        menuCommand(AppMenuCommand::RemoveScene, "Remove Scene from Project", canRemove)
    }));

    PlatformMenuItem pluginsMenu = extensions.buildMenu(static_cast<uint32_t>(AppMenuCommand::PluginCommand), !playKeys);
    if (!pluginsMenu.children.empty()) {
        menu.menus.push_back(std::move(pluginsMenu));
    }

    menu.menus.push_back(menuSubmenu("Help", {
        menuShortcut(AppMenuCommand::Documentation, "Documentation", playKeys ? "" : "F1"),
        menuCommand(AppMenuCommand::KeyboardShortcuts, "Keyboard Shortcuts"),
        menuCommand(AppMenuCommand::ReportIssue, "Report an Issue..."),
        menuSeparator(),
        menuCommand(AppMenuCommand::About, "About Doriax")
    }));
    return menu;
}

void editor::App::executeMenuCommand(const PlatformMenuCommand& command){
    if (projectLoading || pendingProjectChange) return;

    const auto action = static_cast<AppMenuCommand>(command.id);
    switch (action) {
        case AppMenuCommand::NewProject: {
            if (project.isAnyScenePlaying()) return;
            std::string projectName = "MyDoriaxProject";
            auto startFreshProject = [this, projectName]() {
                requestProjectChange([this, projectName]() {
                    if (project.createTempProject(projectName, true)) aiChatWindow->startNewChat();
                });
            };
            if (project.hasScenesUnsavedChanges() || codeEditor->hasUnsavedChanges() || graphEditorWindow->hasUnsavedChanges() ||
                project.isTempUnsavedProject()) {
                registerThreeButtonAlert(
                    "Unsaved Changes",
                    "There are unsaved changes. Do you want to save them before creating a new project?",
                    [this, startFreshProject]() { saveAllAndProject(startFreshProject); },
                    startFreshProject);
            } else {
                startFreshProject();
            }
            break;
        }
        case AppMenuCommand::NewScene3D:
            if (!project.isAnyScenePlaying())
                project.createNewScene("New Scene", SceneType::SCENE_3D);
            break;
        case AppMenuCommand::NewScene2D:
            if (!project.isAnyScenePlaying())
                project.createNewScene("New Scene", SceneType::SCENE_2D);
            break;
        case AppMenuCommand::NewSceneUI:
            if (!project.isAnyScenePlaying())
                project.createNewScene("New Scene", SceneType::SCENE_UI);
            break;
        case AppMenuCommand::OpenProject:
            openProjectFunc();
            break;
        case AppMenuCommand::OpenRecentProject: {
            if (command.payload.empty() || project.isAnyScenePlaying()) return;
            const std::filesystem::path path(command.payload);
            auto openRecentProject = [this, path]() {
                requestProjectChange([this, path]() { project.loadProject(path); });
            };
            if (project.hasScenesUnsavedChanges() || codeEditor->hasUnsavedChanges() || graphEditorWindow->hasUnsavedChanges() ||
                project.isTempUnsavedProject()) {
                registerThreeButtonAlert(
                    "Unsaved Changes",
                    "There are unsaved changes. Do you want to save them before opening another project?",
                    [this, openRecentProject]() { saveAllAndProject(openRecentProject); },
                    openRecentProject);
            } else {
                openRecentProject();
            }
            break;
        }
        case AppMenuCommand::ClearRecentProjects:
            AppSettings::clearRecentProjects();
            break;
        case AppMenuCommand::SaveProjectAs:
            if (project.isAnyScenePlaying() || saveDialogInProgress) return;
            registerProjectSaveDialog();
            break;
        case AppMenuCommand::Save:
            saveFunc();
            break;
        case AppMenuCommand::SaveAll:
            saveAllFunc();
            break;
        case AppMenuCommand::ExportProject:
            exportWindow.open(&project);
            break;
        case AppMenuCommand::Exit:
            exit();
            break;
        case AppMenuCommand::Undo:
            if (lastFocusedWindow == LastFocusedWindow::Resources) {
                project.getProjectCommandHistory()->undo();
                resourcesWindow->refreshCurrentDirectory();
            } else if (lastFocusedWindow == LastFocusedWindow::Code) {
                codeEditor->undoLastFocused();
            } else if (lastFocusedWindow == LastFocusedWindow::Graph) {
                graphEditorWindow->undoLastFocused();
            } else if (lastFocusedWindow != LastFocusedWindow::AI && project.getSelectedScene()) {
                CommandHandle::get(project.getSelectedSceneId())->undo();
            }
            break;
        case AppMenuCommand::Redo:
            if (lastFocusedWindow == LastFocusedWindow::Resources) {
                project.getProjectCommandHistory()->redo();
                resourcesWindow->refreshCurrentDirectory();
            } else if (lastFocusedWindow == LastFocusedWindow::Code) {
                codeEditor->redoLastFocused();
            } else if (lastFocusedWindow == LastFocusedWindow::Graph) {
                graphEditorWindow->redoLastFocused();
            } else if (lastFocusedWindow != LastFocusedWindow::AI && project.getSelectedScene()) {
                CommandHandle::get(project.getSelectedSceneId())->redo();
            }
            break;
        case AppMenuCommand::ToggleStructure:
            structureWindow->setOpen(!structureWindow->isOpen());
            break;
        case AppMenuCommand::ToggleProperties:
            propertiesWindow->setOpen(!propertiesWindow->isOpen());
            break;
        case AppMenuCommand::ToggleResources:
            resourcesWindow->setOpen(!resourcesWindow->isOpen());
            break;
        case AppMenuCommand::ToggleOutput:
            outputWindow->setOpen(!outputWindow->isOpen());
            break;
        case AppMenuCommand::ToggleAnimation:
            animationWindow->setOpen(!animationWindow->isOpen());
            break;
        case AppMenuCommand::ToggleTerrain:
            terrainEditWindow->setOpen(!terrainEditWindow->isOpen());
            break;
        case AppMenuCommand::ToggleTilemap:
            tilemapEditWindow->setOpen(!tilemapEditWindow->isOpen());
            break;
        case AppMenuCommand::ToggleAiChat:
            aiChatWindow->setOpen(!aiChatWindow->isOpen());
            break;
        case AppMenuCommand::ToggleDetachableWindows: {
            const bool multiViewport = !AppSettings::getMultiViewportEnabled();
            AppSettings::setMultiViewportEnabled(multiViewport);
            AppSettings::saveSettings();
            if (multiViewport && !Backend::isRunningOnWayland())
                ImGui::GetIO().ConfigFlags |= ImGuiConfigFlags_ViewportsEnable;
            else
                ImGui::GetIO().ConfigFlags &= ~ImGuiConfigFlags_ViewportsEnable;
#ifdef __linux__
            if (multiViewport) {
                if (Backend::isRunningOnWayland())
                    registerAlert("Restart Required",
                        "Detachable windows will take effect after you restart the editor.",
                        "Note: This feature may encounter issues on Linux.");
                else
                    registerAlert("Experimental Feature",
                        "Detachable windows are now enabled.",
                        "Note: This feature may encounter issues on Linux.");
            }
#endif
            break;
        }
        case AppMenuCommand::ResetLayout:
            structureWindow->setOpen(true);
            propertiesWindow->setOpen(true);
            resourcesWindow->setOpen(true);
            outputWindow->setOpen(true);
            animationWindow->setOpen(true);
            terrainEditWindow->setOpen(false);
            tilemapEditWindow->setOpen(false);
            aiChatWindow->setOpen(true);
            buildDockspace(true);
            break;
        case AppMenuCommand::ProjectSettings:
            projectSettingsWindow.open(&project);
            break;
        case AppMenuCommand::ReloadPlugins:
            reloadPlugins();
            break;
        case AppMenuCommand::PluginCommand:
            extensions.runCommand(command.payload);
            break;
        case AppMenuCommand::SearchEverywhere:
            searchDialog.open();
            break;
        case AppMenuCommand::EditorSettings:
            editorSettingsWindow.open(&project);
            break;
        case AppMenuCommand::ProjectScenes:
            if (!project.isAnyScenePlaying())
                scenesWindow.open(&project);
            break;
        case AppMenuCommand::ProjectBundles:
            bundlesWindow.open(&project);
            break;
        case AppMenuCommand::OpenInScriptEditor:
            if (!ExternalEditor::isEnabled()) {
                editorSettingsWindow.open(&project, EditorSettingsWindow::Tab::General);
            } else if (project.writeGeneratedSources() && !ExternalEditor::openProject(project.getProjectPath())) {
                registerAlert("Script Editor", ExternalEditor::getStartError());
            }
            break;
        case AppMenuCommand::ClearTrash: {
            if (project.isAnyScenePlaying()) return;
            const auto projectPath = project.getProjectPath();
            registerConfirmAlert("Empty Project Trash",
                "Permanently delete all files in this project's trash?\nThis cannot be undone.",
                [this, projectPath]() {
                    if (project.getProjectPath() == projectPath && !project.isAnyScenePlaying()) project.clearTrash();
                });
            break;
        }
        case AppMenuCommand::RunScene:
            if (project.getSelectedScene() && !project.isAnyScenePlaying() && !project.isDebugging())
                project.start(project.getSelectedSceneId());
            break;
        case AppMenuCommand::DebugScene:
            if (project.getSelectedScene() && !project.isAnyScenePlaying())
                project.startDebug();
            break;
        case AppMenuCommand::RunInstance:
            // the instance plays what is saved
            if (!project.isAnyScenePlaying() && project.hasScenesUnsavedChanges())
                project.saveAllScenes([this](bool saved) { if (saved) runInstance(); });
            else
                runInstance();
            break;
        case AppMenuCommand::PauseScene:
            if (SceneProject* scene = project.getSelectedScene();
                scene && project.getControlState(scene) == ScenePlayState::PLAYING)
                project.pause(project.getSelectedSceneId());
            break;
        case AppMenuCommand::ResumeScene:
            if (SceneProject* scene = project.getSelectedScene();
                scene && project.getControlState(scene) == ScenePlayState::PAUSED)
                project.resume(project.getSelectedSceneId());
            break;
        case AppMenuCommand::StopScene:
            if (SceneProject* scene = project.getSelectedScene(); scene &&
                (project.getControlState(scene) == ScenePlayState::PLAYING ||
                 project.getControlState(scene) == ScenePlayState::PAUSED ||
                 project.getControlState(scene) == ScenePlayState::LOADING))
                project.stop(project.getSelectedSceneId());
            break;
        case AppMenuCommand::DetachCamera:
            project.toggleCameraDetached(project.getSelectedSceneId());
            break;
        case AppMenuCommand::Fullscreen:
            sceneWindow->toggleFullscreen(project.getSelectedSceneId());
            break;
        case AppMenuCommand::RemoveScene: {
            const uint32_t sceneId = project.getSelectedSceneId();
            if (project.getSelectedScene() && !project.isAnyScenePlaying() &&
                project.getScenes().size() > 1) {
                project.checkUnsavedAndExecute(sceneId, [this, sceneId]() {
                    project.removeScene(sceneId);
                    project.saveProjectFile();
                });
            }
            break;
        }
        case AppMenuCommand::About:
            aboutWindow.open();
            break;
        case AppMenuCommand::DuplicateSelection:
            duplicateSelection();
            break;
        case AppMenuCommand::DeleteSelection:
            deleteSelection();
            break;
        case AppMenuCommand::Documentation:
        case AppMenuCommand::ReportIssue: {
            const char* url = action == AppMenuCommand::Documentation
                ? "https://docs.doriax.org/" : "https://github.com/doriaxengine/doriax/issues";
            auto openInShell = ImGui::GetPlatformIO().Platform_OpenInShellFn;
            if (!openInShell || !openInShell(ImGui::GetCurrentContext(), url)) {
                registerAlert("Open in Browser", std::string("Could not open your browser. Visit:\n") + url);
            }
            break;
        }
        case AppMenuCommand::KeyboardShortcuts: {
            std::string pluginShortcuts;
            for (const std::string& line : extensions.getShortcutLines()) {
                pluginShortcuts += (pluginShortcuts.empty() ? "\n\nPLUGINS\n" : "\n") + line;
            }
            registerAlert("Keyboard Shortcuts",
                "PROJECT AND EDITING\n"
                "Ctrl+K    Search\n"
                "Ctrl+O    Open project\n"
                "Ctrl+S    Save current scene or script\n"
                "Ctrl+Shift+S    Save all scenes, scripts, and project\n"
                "Ctrl+Z    Undo\n"
                "Ctrl+Shift+Z    Redo\n"
                "Ctrl+D    Duplicate selection\n"
                "Delete / Backspace    Delete selection\n"
                "F2    Rename selection\n\n"
                "PLAYBACK\n"
                "F5    Run current scene / Resume\n"
                "F6    Pause\n"
                "F7    Stop\n"
                "F8    Detach / attach camera\n"
                "F11    Full screen\n\n"
                "DEBUGGER\n"
                "Ctrl+F5    Debug current scene, in a window of its own\n"
                "F9    Toggle a breakpoint (code editor)\n"
                "F5 / F6 / F7    Continue / Pause / Stop\n"
                "F10    Step over\n"
                "F11 / Shift+F11    Step into / out\n\n"
                "SCENE VIEW\n"
                "Q    2D gizmo (2D scenes)\n"
                "W / E / R    Move / Rotate / Scale\n"
                "T    Toggle local / global transforms\n"
                "F / Home    Frame selection / all objects (3D)\n\n"
                "F1    Documentation" + pluginShortcuts,
                "While a running scene has the keyboard, only the playback keys stay with the editor. "
                "On macOS, menu shortcuts use Command instead of Ctrl.");
            break;
        }
    }
}

void editor::App::showImGuiMenuItems(const std::vector<PlatformMenuItem>& items){
    int index = 0;
    for (const PlatformMenuItem& item : items) {
        // items of the same label, as of two plugins, stay apart
        ImGui::PushID(index++);
        if (item.type == PlatformMenuItemType::Separator) {
            ImGui::Separator();
        } else if (item.type == PlatformMenuItemType::Submenu) {
            if (ImGui::BeginMenu(item.label.c_str(), item.enabled)) {
                showImGuiMenuItems(item.children);
                ImGui::EndMenu();
            }
        } else if (ImGui::MenuItem(
                       imguiMenuLabel(item),
                       item.shortcut.empty() ? nullptr : item.shortcut.c_str(),
                       item.checked, item.enabled)) {
            executeMenuCommand(item.command);
        }
        ImGui::PopID();
    }
}

void editor::App::showImGuiMenu(const PlatformMenuModel& menu){
    if (ImGui::BeginMainMenuBar()) {
        for (const PlatformMenuItem& topLevel : menu.menus) {
            if (ImGui::BeginMenu(topLevel.label.c_str(), topLevel.enabled)) {
                showImGuiMenuItems(topLevel.children);
                ImGui::EndMenu();
            }
        }
        ImGui::EndMainMenuBar();
    }
}

void editor::App::showMenu(){
    PlatformMenuModel menu = buildMenuModel();
    if (auto command = searchDialog.show(project, *resourcesWindow, *codeEditor, menu,
                                         static_cast<uint32_t>(AppMenuCommand::SearchEverywhere)))
        executeMenuCommand(*command);
    const float nativeMenuHeight = Backend::setMainMenu(
        menu, [this](const PlatformMenuCommand& command) {
            executeMenuCommand(command);
        });
    if (nativeMenuHeight < 0.0f)
        return;
    if (nativeMenuHeight > 0.0f) {
        const ImGuiWindowFlags flags = ImGuiWindowFlags_NoBackground |
            ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoSavedSettings |
            ImGuiWindowFlags_NoNav;
        ImGui::BeginViewportSideBar("##NativeMainMenuSpace", ImGui::GetMainViewport(),
                                    ImGuiDir_Up, nativeMenuHeight, flags);
        ImGui::End();
        return;
    }
    showImGuiMenu(menu);
}

namespace {
// Keep the spinner in the footer draw list so it can also animate between
// ImGui frames while the project is temporarily unsafe for widgets to read.
struct SceneSpinner {
    int frame = -1;
    int first = 0;
    ImVec2 center{};
    float angle = 0;

    void animate(ImDrawList* list) {
        if (frame != ImGui::GetFrameCount() || first + 4 > list->VtxBuffer.Size) return;
        const auto now = std::chrono::steady_clock::now().time_since_epoch();
        const float next = (std::chrono::duration_cast<std::chrono::milliseconds>(now).count() % 1000)
                         * (2.0f * IM_PI / 1000.0f);
        const float delta = next - angle;
        ImGui::ShadeVertsTransformPos(list, first, first + 4, center, std::cos(delta), std::sin(delta), center);
        angle = next;
    }

    void show() {
        const ImVec4 color(0.4f, 0.7f, 1.0f, 1.0f);
        ImDrawList* list = ImGui::GetWindowDrawList();
        first = list->VtxBuffer.Size;
        ImGui::TextColored(color, ICON_FA_SPINNER);
        if (list->VtxBuffer.Size == first + 4) {
            frame = ImGui::GetFrameCount();
            // Rotate the icon around the center of its glyph quad.
            center = ImLerp(list->VtxBuffer[first].pos, list->VtxBuffer[first + 2].pos, 0.5f);
            angle = 0;
            animate(list);
        }
        ImGui::SameLine(0, ImGui::CalcTextSize(" ").x);
        ImGui::TextColored(color, "Loading scene...");
    }
} sceneSpinner;
}

editor::App::SceneFrame editor::App::prepareSceneFrame(int width, int height) {
    if (!openingScene) return SceneFrame::Normal;

    // Reuse the last complete editor frame until entity creation finishes.
    // Drain input without replaying clicks or typed text on the new scene.
    ImGui::UpdateInputEvents(false);
    ImGuiIO& io = ImGui::GetIO();
    const ImVec2 mousePos = io.MousePos;
    io.ClearInputKeys();
    io.ClearInputMouse();
    io.MousePos = mousePos;
    SystemRender::executeQueue();

    // Fit the frozen layout to the current drawable until ImGui can lay
    // out the editor again. The next NewFrame replaces this draw data.
    ImDrawData* data = ImGui::GetDrawData();
    if (!data || width <= 0 || height <= 0 || data->DisplaySize.x <= 0 || data->DisplaySize.y <= 0) {
        return SceneFrame::Skip;
    }
    data->FramebufferScale = ImVec2(width / data->DisplaySize.x, height / data->DisplaySize.y);
    if (auto* footer = ImGui::FindWindowByName("##Footer")) {
        sceneSpinner.animate(footer->DrawList);
    }
    return SceneFrame::Replay;
}

void editor::App::showFooter(){
    ImGuiViewport* viewport = ImGui::GetMainViewport();
    if (!viewport) {
        return;
    }

    const float fontScale = 0.9f;
    const float footerHeight = (ImGui::GetTextLineHeight() * fontScale) + Theme::dpi(10.0f);
    ImGuiWindowFlags flags = ImGuiWindowFlags_NoDecoration |
                            ImGuiWindowFlags_NoMove |
                            ImGuiWindowFlags_NoDocking |
                            ImGuiWindowFlags_NoSavedSettings |
                            ImGuiWindowFlags_NoNav |
                            ImGuiWindowFlags_NoScrollbar |
                            ImGuiWindowFlags_NoFocusOnAppearing;

    // Position at the bottom of the main viewport
    ImGui::SetNextWindowViewport(viewport->ID);
    ImGui::SetNextWindowPos(ImVec2(viewport->Pos.x, viewport->Pos.y + viewport->Size.y - footerHeight));
    ImGui::SetNextWindowSize(ImVec2(viewport->Size.x, footerHeight));
    ImGui::SetNextWindowBgAlpha(1.0f);

    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, Theme::dpi(ImVec2(8.0f, 6.0f)));
    ImGui::PushStyleColor(ImGuiCol_WindowBg, ImGui::GetStyleColorVec4(ImGuiCol_Border));
    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.60f, 0.60f, 0.60f, 1.00f));

    if (ImGui::Begin("##Footer", nullptr, flags)) {
        ImGui::SetWindowFontScale(fontScale);

        const float fps = footerFramerate;
        const float deltaMs = footerDeltaMs;
        // the queue holds only the loads still waiting for a thread
        const size_t loadingResources = std::max(Engine::getQueuedResourceCount(), (size_t)ResourceProgress::getActiveBuildCount());
        SceneProject* selectedScene = project.getSelectedScene();
        const bool hasSelectedScene = selectedScene != nullptr;
        // of the scene, or of the one that runs with the debugger
        const ScenePlayState playState = project.getControlState(selectedScene);
        const bool isDebugging = project.isDebugging();
        const bool isPlaying = hasSelectedScene && playState == ScenePlayState::PLAYING;
        const bool isPaused = hasSelectedScene && playState == ScenePlayState::PAUSED;
        const bool isSaving = hasSelectedScene && playState == ScenePlayState::SAVING;
        const bool isLoading = hasSelectedScene && playState == ScenePlayState::LOADING;
        const bool isStopped = !hasSelectedScene || playState == ScenePlayState::STOPPED;
        const bool isCancelling = hasSelectedScene && playState == ScenePlayState::CANCELLING;
        const bool isAnySaving = project.isAnySceneSaving();
        const bool canPlayPause = hasSelectedScene && !isSaving && !isLoading && !isCancelling && (isPlaying || isPaused || (isStopped && !project.isAnyScenePlaying()));
        const bool canStop = hasSelectedScene && !isSaving && !isStopped && !isCancelling;
        const bool canDebug = hasSelectedScene && isStopped && !project.isAnyScenePlaying();
        const ImVec4 footerButtonHovered = ImVec4(1.0f, 1.0f, 1.0f, 0.08f);
        const ImVec4 footerButtonActive = ImVec4(1.0f, 1.0f, 1.0f, 0.14f);

        auto footerActionButton = [&](const char* label) -> bool {
            ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, footerButtonHovered);
            ImGui::PushStyleColor(ImGuiCol_ButtonActive, footerButtonActive);
            ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, Theme::dpi(ImVec2(6.0f, 1.0f)));
            ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 0.0f);

            bool pressed = ImGui::Button(label);

            ImGui::PopStyleVar(2);
            ImGui::PopStyleColor(3);

            return pressed;
        };

        showFooterGit();

        // Left side: Status
        bool statusShown = false;
        if (project.isOpeningScene()) {
            sceneSpinner.show();
            statusShown = true;
        } else if (project.isWaitingForPlugins()) {
            const std::vector<std::string> runs = extensions.getPlayRuns();
            std::string program = runs.empty() ? std::string("plugins") : runs.front();
            std::replace_if(program.begin(), program.end(), [](char c) { return c == '\n' || c == '\r' || c == '\t'; }, ' ');
            if (program.size() > 60) {
                // at the start of a character
                size_t cut = 57;
                while (cut > 0 && (static_cast<unsigned char>(program[cut]) & 0xC0) == 0x80) cut--;
                program = program.substr(0, cut) + "...";
            }
            ImGui::TextColored(ImVec4(0.4f, 0.7f, 1.0f, 1.0f), ICON_FA_SPINNER " Waiting for %s", program.c_str());
            statusShown = true;
        } else if (isDebugging) {
            if (isLoading) {
                ImGui::TextColored(ImVec4(0.4f, 0.7f, 1.0f, 1.0f), ICON_FA_SPINNER " Building to debug");
            } else if (isPaused) {
                ImGui::TextColored(ImVec4(0.8f, 0.8f, 0.4f, 1.0f), ICON_FA_PAUSE " Stopped in the debugger");
            } else {
                ImGui::TextColored(ImVec4(0.4f, 0.8f, 0.4f, 1.0f), ICON_FA_BUG " Debugging");
            }
            statusShown = true;
        } else if (isSaving || isAnySaving) {
            ImGui::TextColored(ImVec4(0.4f, 0.7f, 1.0f, 1.0f), ICON_FA_FLOPPY_DISK " Saving scene");
            statusShown = true;
        } else if (isLoading) {
            sceneSpinner.show();
            statusShown = true;
        } else if (isCancelling) {
            ImGui::TextColored(ImVec4(0.8f, 0.7f, 0.4f, 1.0f), ICON_FA_STOP " Stopping");
            statusShown = true;
        } else if (loadingResources > 0) {
            ImGui::Text(ICON_FA_SPINNER " Loading resources: %zu", loadingResources);
            statusShown = true;
        } else {
             if (selectedScene) {
                if (selectedScene->playState == ScenePlayState::PLAYING){
                    ImGui::TextColored(ImVec4(0.4f, 0.8f, 0.4f, 1.0f), ICON_FA_PLAY " Playing");
                    statusShown = true;
                } else if (selectedScene->playState == ScenePlayState::PAUSED){
                    ImGui::TextColored(ImVec4(0.8f, 0.8f, 0.4f, 1.0f), ICON_FA_PAUSE " Paused");
                    statusShown = true;
                }
             }
        }

        if (!statusShown) {
            ImGui::TextDisabled(ICON_FA_CHECK " Ready");
        }

        // Middle: Scene Info & Selection
        if (selectedScene) {
            ImGui::SameLine();
            ImGui::TextDisabled("|");
            ImGui::SameLine();
            ImGui::Text("Scene: %s", selectedScene->name.c_str());

            ImGui::SameLine();
            ImGui::TextDisabled("|");
            ImGui::SameLine();

            size_t selectionCount = selectedScene->selectedEntities.size();
            // entities of a child scene shown inline are selected through this scene
            for (uint32_t childId : project.getChildScenes(selectedScene->id)) {
                const SceneProject* childScene = project.getScene(childId);
                if (childScene && project.isInlineChildDrawn(selectedScene, childScene)) selectionCount += childScene->selectedEntities.size();
            }
            if (selectionCount == 0) {
                ImGui::TextDisabled("No Selection");
            } else if (selectionCount == 1) {
                ImGui::Text("Selected: 1 Entity");
            } else {
                ImGui::Text("Selected: %zu Entities", selectionCount);
            }

            ImGui::SameLine();
            ImGui::TextDisabled("|");
            ImGui::SameLine();

            ImGui::BeginDisabled(!canPlayPause);
            if (footerActionButton(isPlaying ? ICON_FA_PAUSE " Pause" : (isPaused ? ICON_FA_PLAY " Resume" : ICON_FA_PLAY " Play"))) {
                if (isPlaying) {
                    project.pause(selectedScene->id);
                } else if (isPaused) {
                    project.resume(selectedScene->id);
                } else {
                    project.start(selectedScene->id);
                }
            }
            ImGui::EndDisabled();

            ImGui::SameLine();
            ImGui::BeginDisabled(!canDebug);
            if (footerActionButton(ICON_FA_BUG " Debug")) {
                project.startDebug();
            }
            ImGui::SetItemTooltip("Runs the scene in a window of its own, with the debugger (Ctrl+F5)");
            ImGui::EndDisabled();

            ImGui::SameLine();
            ImGui::BeginDisabled(!canStop);
            if (footerActionButton(ICON_FA_STOP " Stop")) {
                project.stop(selectedScene->id);
            }
            ImGui::EndDisabled();
        }

        // Right side: Performance stats
        char fpsText[32];
        char msText[32];
        char drawText[48];
        char triText[48];
        sprintf(fpsText, ICON_FA_GAUGE_HIGH " %.1f FPS", fps);
        sprintf(msText, ICON_FA_CLOCK " %.2f ms", deltaMs);
        const Engine::FrameStats& frameStats = Engine::getFrameStats();
        sprintf(drawText, ICON_FA_CUBES " %u", frameStats.drawCalls);
        sprintf(triText, ICON_FA_DRAW_POLYGON " %llu", (unsigned long long)frameStats.triangles);

        // Calculate width to position at right
        float statsWidth = ImGui::CalcTextSize(fpsText).x + ImGui::CalcTextSize(msText).x
            + ImGui::CalcTextSize(drawText).x + ImGui::CalcTextSize(triText).x
            + 3.0f * (ImGui::CalcTextSize("|").x + 2.0f * ImGui::GetStyle().ItemSpacing.x);
        float statsStartX = ImGui::GetWindowContentRegionMax().x - statsWidth;
        if (statsStartX > ImGui::GetCursorPosX()) {
            ImGui::SameLine(statsStartX);
        } else {
            ImGui::SameLine();
        }

        ImGui::Text("%s", fpsText);
        ImGui::SameLine();
        ImGui::TextDisabled("|");
        ImGui::SameLine();
        ImGui::Text("%s", msText);
        ImGui::SameLine();
        ImGui::TextDisabled("|");
        ImGui::SameLine();
        ImGui::Text("%s", drawText);
        ImGui::SameLine();
        ImGui::TextDisabled("|");
        ImGui::SameLine();
        ImGui::Text("%s", triText);
    }
    ImGui::End();

    ImGui::PopStyleColor(2);
    ImGui::PopStyleVar();

    // Reserve space from the viewport work area so dockspace doesn't overlap
    viewport->WorkSize.y -= footerHeight;
}

// Branch and sync state at the far left, like VSCode's status bar
void editor::App::showFooterGit(){
    const GitStatus& git = gitMonitor.getStatus();
    if (!git.repository) {
        return;
    }

    const char* icon = ICON_FA_CODE_BRANCH;
    if (git.headType == GitHeadType::Tag) {
        icon = ICON_FA_TAG;
    } else if (git.headType == GitHeadType::Commit) {
        icon = ICON_FA_CODE_COMMIT;
    }

    // VSCode's marks: * changes, + staged changes, ! merge, rebase or conflicts
    std::string label = std::string(icon) + " " + git.head;
    if (git.unstaged > 0) label += "*";
    if (git.staged > 0) label += "+";
    if (git.operationInProgress) label += "!";

    ImGui::TextUnformatted(label.c_str());
    if (ImGui::BeginItemTooltip()) {
        ImGui::Text("%d staged, %d unstaged changes", git.staged, git.unstaged);
        if (!git.upstream.empty()) {
            ImGui::Text("Tracking %s", git.upstream.c_str());
        }
        if (git.operationInProgress) {
            ImGui::TextUnformatted("Unfinished merge, rebase or conflicts");
        }
        ImGui::EndTooltip();
    }

    if (git.ahead > 0 || git.behind > 0) {
        ImGui::SameLine();
        ImGui::Text(ICON_FA_ARROWS_ROTATE " %d" ICON_FA_ARROW_DOWN_LONG " %d" ICON_FA_ARROW_UP_LONG, git.behind, git.ahead);
        ImGui::SetItemTooltip("%d behind and %d ahead of %s", git.behind, git.ahead, git.upstream.c_str());
    }

    ImGui::SameLine();
    ImGui::TextDisabled("|");
    ImGui::SameLine();
}

void editor::App::showAlert(){
    if (alert.needShow) {
        ImGui::OpenPopup((alert.title + "##AlertModal").c_str());

        ImVec2 center = ImGui::GetMainViewport()->GetCenter();
        ImGui::SetNextWindowPos(center, ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));

        ImGuiWindowFlags flags = ImGuiWindowFlags_AlwaysAutoResize |
                                ImGuiWindowFlags_NoMove |
                                ImGuiWindowFlags_NoSavedSettings |
                                ImGuiWindowFlags_Modal;

        if (ImGui::BeginPopupModal((alert.title + "##AlertModal").c_str(), nullptr, flags)) {
            // an idle loop draws only when asked
            if (ImGui::IsWindowAppearing()) requestRedraw();
            // the agent opened another project before the user answered
            if (!alert.project.empty() && alert.project != project.getProjectPath()) {
                alert = {};
                ImGui::CloseCurrentPopup();
                ImGui::EndPopup();
                return;
            }
            ImGui::PushTextWrapPos(Theme::dpi(800.0f));
            ImGui::Text("%s", alert.message.c_str());
            ImGui::PopTextWrapPos();
            if (!alert.note.empty()) {
                ImGui::Spacing();
                ImGui::TextColored(Theme::Colors::WarningText, "%s", alert.note.c_str());
            }
            ImGui::Separator();

            if (alert.type == AlertType::Info) {
                // For info alerts, just show OK button
                ImGui::SetCursorPosX((ImGui::GetWindowSize().x - 120) * 0.5f);
                // not the Enter that brought the alert
                const bool enter = !ImGui::IsWindowAppearing() &&
                    (ImGui::IsKeyPressed(ImGuiKey_Enter, false) || ImGui::IsKeyPressed(ImGuiKey_KeypadEnter, false));
                if (UIUtils::cancelButton("OK", ImVec2(120, 0)) || enter) {
                    alert.needShow = false;
                    ImGui::CloseCurrentPopup();
                }
            } else if (alert.type == AlertType::Confirm) {
                // For confirmation alerts, show Yes and No buttons
                float windowWidth = ImGui::GetWindowSize().x;
                float buttonsWidth = 250; // Total width for both buttons and spacing
                ImGui::SetCursorPosX((windowWidth - buttonsWidth) * 0.5f);

                if (ImGui::Button("Yes", ImVec2(120, 0))) {
                    alert.needShow = false;
                    ImGui::CloseCurrentPopup();
                    if (alert.onYes) {
                        // a copy: the call may register the next alert over this one
                        const std::function<void()> callback = alert.onYes;
                        callback();
                    }
                }
                ImGui::SameLine();
                const bool no = UIUtils::cancelButton("No", ImVec2(120, 0));
                if (alert.focusNo) ImGui::SetItemDefaultFocus();
                if (no) {
                    alert.needShow = false;
                    ImGui::CloseCurrentPopup();
                    if (alert.onNo) {
                        // a copy: the call may register the next alert over this one
                        const std::function<void()> callback = alert.onNo;
                        callback();
                    }
                }
            } else if (alert.type == AlertType::ThreeButton) {
                // For three-button alerts, show Yes, No and Cancel buttons
                float windowWidth = ImGui::GetWindowSize().x;
                float buttonsWidth = 370; // Width for three buttons
                ImGui::SetCursorPosX((windowWidth - buttonsWidth) * 0.5f);

                if (ImGui::Button("Yes", ImVec2(120, 0))) {
                    alert.needShow = false;
                    ImGui::CloseCurrentPopup();
                    if (alert.onYes) {
                        // a copy: the call may register the next alert over this one
                        const std::function<void()> callback = alert.onYes;
                        callback();
                    }
                }
                ImGui::SameLine();
                if (ImGui::Button("No", ImVec2(120, 0))) {
                    alert.needShow = false;
                    ImGui::CloseCurrentPopup();
                    if (alert.onNo) {
                        // a copy: the call may register the next alert over this one
                        const std::function<void()> callback = alert.onNo;
                        callback();
                    }
                }
                ImGui::SameLine();
                if (UIUtils::cancelButton("Cancel", ImVec2(120, 0))) {
                    alert.needShow = false;
                    ImGui::CloseCurrentPopup();
                    if (alert.onCancel) {
                        // a copy: the call may register the next alert over this one
                        const std::function<void()> callback = alert.onCancel;
                        callback();
                    }
                }
            }
            ImGui::EndPopup();
            if (!alert.needShow) alert = {};
        }
    }
}

void editor::App::buildDockspace(bool resetLayout){
    // A reset forces every tab back to its default slot even if the ini has a
    // customized position saved for it (see dockTabWindow()).
    forceDockTabs = resetLayout;

    // Keep an existing layout (restored from the persisted ini) so the user's
    // customizations survive; only recover the scene node we dock tabs into.
    // A reset rebuilds the default skeleton from scratch instead.
    if (!resetLayout && ImGui::DockBuilderGetNode(dockspace_id) != nullptr) {
        dock_id_middle_top = getCentralDockId();
    } else {
        buildDefaultLayout();
        cappedDockSizes.clear();
        // Built from the current font size, so it needs no DPI correction.
        layoutUiScale = mainViewportScale();
        layoutScaleApplied = true;
    }

    dockProjectTabs();

    ImGui::DockBuilderFinish(dockspace_id);

    forceDockTabs = false;
}

// The ini stores dock sizes in absolute pixels and ImGui never converts them, so
// a layout saved at 100% stays narrow at 150% on every launch.
void editor::App::rescaleRestoredLayout(){
    if (layoutScaleApplied) return;

    // Nothing persisted: buildDefaultLayout() builds at the current scale below.
    ImGuiDockNode* root = ImGui::DockBuilderGetNode(dockspace_id);
    if (!root) return;

    const float currentScale = mainViewportScale();
    const float savedScale = sanitizeLayoutScale(layoutUiScale);
    layoutUiScale = currentScale;
    layoutScaleApplied = true;

    const float ratio = currentScale / savedScale;
    if (ratio > 0.99f && ratio < 1.01f) return;

    // The root node is pinned to the viewport, so only its descendants move.
    scaleDockChildren(root, ratio);
}

// SizeRef against a central node is read as an absolute size, so it has to grow
// with the text; siblings split by ratio stay proportional under the same factor.
void editor::App::scaleDockChildren(ImGuiDockNode* node, float ratio){
    const ImVec2 available = ImGui::GetMainViewport()->WorkSize;
    for (int i = 0; i < 2; i++) {
        ImGuiDockNode* child = node->ChildNodes[i];
        if (!child) continue;
        const ImVec2 sizeRef = child->SizeRef;
        child->Size = ImVec2(child->Size.x * ratio, child->Size.y * ratio);
        child->SizeRef = ImVec2(sizeRef.x * ratio, sizeRef.y * ratio);

        // Panels beside the scene only grow up to the caps, or the scene gets
        // squeezed out. One already past its cap keeps its size.
        if (holdsCentralNode(node->ChildNodes[i ^ 1]) && !holdsCentralNode(child)) {
            const int axis = node->SplitAxis;
            const float cap = available[axis] * (axis == ImGuiAxis_X ? sidePanelMaxShare : bottomPanelMaxShare);
            float uncapped = sizeRef[axis] * ratio;
            // Resume from the uncapped size unless the panel was resized (the ini keeps whole pixels).
            auto it = cappedDockSizes.find(child->ID);
            if (it != cappedDockSizes.end() && std::fabs(it->second.capped - sizeRef[axis]) < 1.0f) {
                uncapped = it->second.uncapped * ratio;
            }
            const float size = std::min(uncapped, std::max(sizeRef[axis], cap));
            child->Size[axis] = size;
            child->SizeRef[axis] = size;
            if (size < uncapped) {
                cappedDockSizes[child->ID] = { size, uncapped };
            } else {
                cappedDockSizes.erase(child->ID);
            }
        }
        scaleDockChildren(child, ratio);
    }
}

// The layout scale and the capped panel sizes are saved in the ini with the dock
// sizes they describe. Inis from older versions fall back to settings.yaml.
void editor::App::registerLayoutSettings(){
    ImGuiSettingsHandler handler;
    handler.TypeName = "DoriaxLayout";
    handler.TypeHash = ImHashStr("DoriaxLayout");
    handler.UserData = this;
    handler.ReadOpenFn = [](ImGuiContext*, ImGuiSettingsHandler*, const char*) -> void* {
        return reinterpret_cast<void*>(1);
    };
    handler.ReadLineFn = [](ImGuiContext*, ImGuiSettingsHandler* handler, void*, const char* line) {
        App* app = static_cast<App*>(handler->UserData);
        ImGuiID id;
        float scale, capped, uncapped;
        if (std::sscanf(line, "Scale=%f", &scale) == 1) {
            app->layoutUiScale = scale;
        } else if (std::sscanf(line, "Panel=0x%08X Capped=%f Uncapped=%f", &id, &capped, &uncapped) == 3) {
            app->cappedDockSizes[id] = { capped, uncapped };
        }
    };
    handler.WriteAllFn = [](ImGuiContext*, ImGuiSettingsHandler* handler, ImGuiTextBuffer* buf) {
        const App* app = static_cast<const App*>(handler->UserData);
        buf->appendf("[%s][Data]\n", handler->TypeName);
        buf->appendf("Scale=%g\n", sanitizeLayoutScale(app->layoutUiScale));
        for (const auto& [id, size] : app->cappedDockSizes) {
            buf->appendf("Panel=0x%08X Capped=%.1f Uncapped=%.1f\n", id, size.capped, size.uncapped);
        }
        buf->append("\n");
    };
    ImGui::AddSettingsHandler(&handler);
}

// A new UI scale resizes the docked panels along with the text.
void editor::App::applyUiScale(){
    const float uiScale = AppSettings::getUiScale();
    if (uiScale == Theme::uiScale()) return;

    // Until the layout is restored, rescaleRestoredLayout() takes care of it.
    if (layoutScaleApplied) {
        const float ratio = uiScale / Theme::uiScale();
        if (ImGuiDockNode* root = ImGui::DockBuilderGetNode(dockspace_id)) {
            scaleDockChildren(root, ratio);
        }
        layoutUiScale *= ratio;
    }
    Theme::setUiScale(uiScale);
}

void editor::App::buildDefaultLayout(){
    // WorkSize is what DockSpaceOverViewport() sizes the root node to, so the
    // caps below measure against the room the panels actually get.
    const ImVec2 viewport = ImGui::GetMainViewport()->WorkSize;
    ImGuiID dock_id_left, dock_id_left_top, dock_id_left_bottom, dock_id_right, dock_id_middle, dock_id_middle_bottom;
    // dock_id_middle_top is a member: dockTabWindow() reads it after this runs.

    ImGui::DockBuilderRemoveNode(dockspace_id);
    ImGui::DockBuilderAddNode(dockspace_id, ImGuiDockNodeFlags_DockSpace);
    ImGui::DockBuilderSetNodeSize(dockspace_id, viewport);

    // Sizes in font sizes hold the same text at any DPI, but can add up to more
    // than the window has, leaving a sibling with no room at all.
    auto preferredSize = [](float fontSizes, float available, float maxShare){
        return std::min(fontSizes * ImGui::GetFontSize(), available * maxShare);
    };

    // Structure on the left, Resources split off its bottom.
    ImGui::DockBuilderSplitNode(dockspace_id, ImGuiDir_Left, 0.0f, &dock_id_left, &dock_id_middle);
    ImGui::DockBuilderSetNodeSize(dock_id_left, ImVec2(preferredSize(14, viewport.x, sidePanelMaxShare), viewport.y));
    ImGui::DockBuilderDockWindow(Structure::WINDOW_NAME, dock_id_left);

    ImGui::DockBuilderSplitNode(dock_id_left, ImGuiDir_Down, 0.0f, &dock_id_left_bottom, &dock_id_left_top);
    ImGui::DockBuilderSetNodeSize(dock_id_left_bottom, ImVec2(viewport.x, preferredSize(50, viewport.y, 0.65f)));
    ImGui::DockBuilderDockWindow(ResourcesWindow::WINDOW_NAME, dock_id_left_bottom);

    // Properties on the right.
    ImGui::DockBuilderSplitNode(dock_id_middle, ImGuiDir_Right, 0.0f, &dock_id_right, &dock_id_middle);
    ImGui::DockBuilderSetNodeSize(dock_id_right, ImVec2(preferredSize(19, viewport.x, sidePanelMaxShare), viewport.y));
    ImGui::DockBuilderDockWindow(Properties::WINDOW_NAME, dock_id_right);
    ImGui::DockBuilderDockWindow(AiChatWindow::WINDOW_NAME, dock_id_right);

    auto stampPanelDockOrder = [](const char* windowName, short order) {
        ImGuiID windowId = ImHashStr(windowName);
        ImGuiWindowSettings* settings = ImGui::FindWindowSettingsByID(windowId);
        if (!settings) settings = ImGui::CreateNewWindowSettings(windowName);
        settings->DockOrder = order;
        if (ImGuiWindow* window = ImGui::FindWindowByName(windowName)) {
            window->DockOrder = order;
        }
    };
    stampPanelDockOrder(Properties::WINDOW_NAME, 0);
    stampPanelDockOrder(AiChatWindow::WINDOW_NAME, 1);

    // Output/Animation across the bottom; scenes fill the remaining centre.
    ImGui::DockBuilderSplitNode(dock_id_middle, ImGuiDir_Down, 0.0f, &dock_id_middle_bottom, &dock_id_middle_top);
    ImGui::DockBuilderSetNodeSize(dock_id_middle_bottom, ImVec2(viewport.x, preferredSize(10, viewport.y, bottomPanelMaxShare)));
    ImGui::DockBuilderDockWindow(OutputWindow::WINDOW_NAME, dock_id_middle_bottom);
    ImGui::DockBuilderDockWindow(AnimationWindow::WINDOW_NAME, dock_id_middle_bottom);

    // Mark the scene area as the central node. CentralNode is a saved flag, so it
    // persists in the ini and lets getCentralDockId() recover this node on the
    // next launch without rebuilding the layout.
    if (ImGuiDockNode* centerNode = ImGui::DockBuilderGetNode(dock_id_middle_top)) {
        centerNode->SetLocalFlags(centerNode->LocalFlags | ImGuiDockNodeFlags_CentralNode);
    }
}

void editor::App::dockProjectTabs(){
    // Re-open document tabs and dock scenes in their saved order. dockTabWindow()
    // leaves already-known windows where the ini put them (unless resetting).
    const std::vector<TabEntry>& tabs = project.getTabs();

    auto dockSceneTab = [&](const TabEntry& tab) {
        for (auto& sceneProject : project.getScenes()) {
            if (sceneProject.opened && sceneProject.filepath.string() == tab.filepath) {
                addNewSceneToDock(sceneProject.id);
                break;
            }
        }
    };

    auto dockCodeTab = [&](const TabEntry& tab) {
        fs::path fullPath = project.getProjectPath() / tab.filepath;
        if (fs::exists(fullPath)) {
            if (!codeEditor->isFileOpen(tab.filepath)) {
                codeEditor->openFile(tab.filepath);
            } else {
                dockTabWindow("###" + tab.filepath);
            }
        }
    };

    auto dockImageTab = [&](const TabEntry& tab) {
        fs::path fullPath = project.getProjectPath() / tab.filepath;
        if (fs::exists(fullPath)) {
            if (!imageViewerWindow->isFileOpen(tab.filepath)) {
                imageViewerWindow->openFile(tab.filepath, false);
            } else {
                dockTabWindow(ImageViewerWindow::getWindowId(tab.filepath));
            }
        }
    };

    auto dockGraphTab = [&](const TabEntry& tab) {
        fs::path fullPath = project.getProjectPath() / tab.filepath;
        if (fs::exists(fullPath)) {
            if (!graphEditorWindow->isFileOpen(tab.filepath)) {
                graphEditorWindow->openFile(tab.filepath, false);
            } else {
                dockTabWindow(GraphEditorWindow::getWindowId(tab.filepath));
            }
        }
    };

    auto dockOrphanScenes = [&]() {
        for (auto& sceneProject : project.getScenes()) {
            if (!sceneProject.opened) continue;
            if (!project.hasTab(TabType::SCENE, sceneProject.filepath.string())) {
                addNewSceneToDock(sceneProject.id);
            }
        }
    };

    if (forceDockTabs) {
        // Reset layout: scenes first, then code and image documents.
        for (const auto& tab : tabs) {
            if (tab.type == TabType::SCENE) dockSceneTab(tab);
        }
        dockOrphanScenes();
        for (const auto& tab : tabs) {
            if (tab.type == TabType::CODE_EDITOR) dockCodeTab(tab);
        }
        for (const auto& tab : tabs) {
            if (tab.type == TabType::IMAGE_VIEWER) dockImageTab(tab);
        }
        for (const auto& tab : tabs) {
            if (tab.type == TabType::GRAPH_EDITOR) dockGraphTab(tab);
        }
    } else {
        for (const auto& tab : tabs) {
            if (tab.type == TabType::SCENE) dockSceneTab(tab);
            else if (tab.type == TabType::CODE_EDITOR) dockCodeTab(tab);
            else if (tab.type == TabType::IMAGE_VIEWER) dockImageTab(tab);
            else if (tab.type == TabType::GRAPH_EDITOR) dockGraphTab(tab);
        }
        dockOrphanScenes();
    }

    // Make the saved tab list authoritative for tab ordering. Scene window ids
    // (###Scene<id>) are reassigned on every load, so the per-window DockOrder
    // ImGui keeps in its ini can't be matched back to a scene. Stamp a sequential
    // DockOrder onto each tab's window settings from project.tabs order so the
    // shared central node restores its tabs in the order the user left them
    // (captured live by captureTabOrder()). ImGui copies this onto the window's
    // DockOrder when it is created, and tabs appearing on the same frame are
    // sorted by it.
    short dockOrder = 0;
    auto stampDockOrder = [&](const std::string& windowName) {
        if (windowName.empty()) return;
        ImGuiID windowId = ImHashStr(windowName.c_str());
        ImGuiWindowSettings* settings = ImGui::FindWindowSettingsByID(windowId);
        if (!settings) settings = ImGui::CreateNewWindowSettings(windowName.c_str());
        settings->DockOrder = dockOrder;
        if (ImGuiWindow* window = ImGui::FindWindowByName(windowName.c_str())) {
            window->DockOrder = dockOrder;
        }
        dockOrder++;
    };

    if (forceDockTabs) {
        for (const auto& tab : tabs) {
            if (tab.type == TabType::SCENE) stampDockOrder(tabWindowName(tab));
        }
        for (auto& sceneProject : project.getScenes()) {
            if (!sceneProject.opened) continue;
            if (!project.hasTab(TabType::SCENE, sceneProject.filepath.string())) {
                stampDockOrder("###Scene" + std::to_string(sceneProject.id));
            }
        }
        for (const auto& tab : tabs) {
            if (tab.type == TabType::CODE_EDITOR) stampDockOrder(tabWindowName(tab));
        }
        for (const auto& tab : tabs) {
            if (tab.type == TabType::IMAGE_VIEWER) stampDockOrder(tabWindowName(tab));
        }
        for (const auto& tab : tabs) {
            if (tab.type == TabType::GRAPH_EDITOR) stampDockOrder(tabWindowName(tab));
        }
    } else {
        for (const auto& tab : tabs) {
            stampDockOrder(tabWindowName(tab));
        }
    }
}

std::string editor::App::tabWindowName(const TabEntry& tab) const {
    if (tab.type == TabType::SCENE) {
        for (const auto& sceneProject : project.getScenes()) {
            if (sceneProject.opened && sceneProject.filepath.string() == tab.filepath) {
                return "###Scene" + std::to_string(sceneProject.id);
            }
        }
        return {};
    }
    if (tab.type == TabType::IMAGE_VIEWER) {
        return ImageViewerWindow::getWindowId(tab.filepath);
    }
    if (tab.type == TabType::GRAPH_EDITOR) {
        return GraphEditorWindow::getWindowId(tab.filepath);
    }
    // CodeEditor docks its windows as "###<relative-filepath>" (see getWindowTitle()).
    return "###" + tab.filepath;
}

void editor::App::captureTabOrder() {
    // Mirror the live ImGui tab order back into project.tabs so a user's
    // drag-reordering of scene/code/image tabs survives a save and the next launch.
    // ImGui keeps each window's visual position in its DockNode as DockOrder;
    // we reorder the (filepath-keyed, stable) tab list to match. Reordering a
    // tab triggers no save on its own, so we persist the change ourselves,
    // debounced until the user stops dragging.
    std::vector<TabEntry>& tabs = project.getTabs();
    if (tabs.size() >= 2) {
        struct OrderedTab { TabEntry entry; int order; };
        std::vector<OrderedTab> ordered;
        ordered.reserve(tabs.size());
        for (const TabEntry& tab : tabs) {
            ImGuiWindow* window = ImGui::FindWindowByName(tabWindowName(tab).c_str());
            // Windows that aren't currently docked (DockOrder < 0) or not yet
            // instantiated keep their relative position via the stable sort.
            int order = (window && window->DockOrder >= 0) ? window->DockOrder
                                                           : std::numeric_limits<int>::max();
            ordered.push_back({tab, order});
        }

        std::stable_sort(ordered.begin(), ordered.end(),
            [](const OrderedTab& a, const OrderedTab& b){ return a.order < b.order; });

        bool changed = false;
        for (size_t i = 0; i < tabs.size(); ++i) {
            if (tabs[i].type != ordered[i].entry.type || tabs[i].filepath != ordered[i].entry.filepath) {
                tabs[i] = ordered[i].entry;
                changed = true;
            }
        }

        if (changed) {
            tabsOrderDirty = true;
            tabsOrderChangeTime = ImGui::GetTime();
        }
    }

    // Persist a short moment after the last reorder so a drag results in one
    // write rather than one per frame while the tab slides past its neighbours.
    if (tabsOrderDirty && ImGui::GetTime() - tabsOrderChangeTime > 0.75) {
        project.saveWorkspaceFile();
        tabsOrderDirty = false;
    }
}

void editor::App::dockTabWindow(const std::string& windowName, bool force){
    // Auto-dock only a window the layout ini has never seen, so we never override
    // a position the user chose (docked or intentionally floating). A layout reset
    // (forceDockTabs) and explicit user opens (force) snap the tab to the centre.
    if (force || forceDockTabs || !ImGui::FindWindowSettingsByID(ImHashStr(windowName.c_str()))) {
        dock_id_middle_top = getCentralDockId();
        ImGui::DockBuilderDockWindow(windowName.c_str(), dock_id_middle_top);
    }
}

ImGuiID editor::App::getCentralDockId(){
    // The scene area carries ImGuiDockNodeFlags_CentralNode (a saved flag, so it
    // survives in the ini). We scan for it rather than calling
    // DockBuilderGetCentralNode(), which reads root->CentralNode — only populated
    // once DockSpace() has processed the dockspace, not yet true on the first
    // frame after the layout is restored from the ini.
    ImGuiContext* ctx = ImGui::GetCurrentContext();
    for (const ImGuiStoragePair& pair : ctx->DockContext.Nodes.Data) {
        ImGuiDockNode* node = static_cast<ImGuiDockNode*>(pair.val_p);
        if (node && node->IsCentralNode() && ImGui::DockNodeGetRootNode(node)->ID == dockspace_id) {
            return node->ID;
        }
    }

    // No central node yet (e.g. a pre-existing ini without one): fall back to the
    // dockspace root so windows still attach somewhere sensible.
    return dockspace_id;
}

void editor::App::showStyleEditor(){
    ImGui::Begin("Dear ImGui Style Editor", nullptr);
    {
        // Get the current IO object to access display size
        ImGuiIO& io = ImGui::GetIO();
        ImVec2 windowSize = ImGui::GetWindowSize();

        // Calculate the centered position at the top
        float windowX = (io.DisplaySize.x - windowSize.x - 200) / 2;
        float windowY = 0.0f; // Top of the screen

        // Set the window position
        ImGui::SetWindowPos(ImVec2(windowX, windowY), ImGuiCond_Once);
        ImGui::SetWindowCollapsed(true, ImGuiCond_Once);

        ImGui::ShowStyleEditor();
    }
    ImGui::End();
}

ImFont* editor::App::getCodeFont() {
    return codeFont ? codeFont : ImGui::GetIO().Fonts->Fonts[0];
}

void editor::App::setup() {
    mainThreadId = std::this_thread::get_id();

    // Initialize application settings
    initializeSettings();

    ImGuiIO& io = ImGui::GetIO();

    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;  // Enable Keyboard Controls
    io.ConfigFlags |= ImGuiConfigFlags_DockingEnable;      // Enable Docking
    // Activate only where it works: on Wayland the backend can't reposition windows,
    // so the feature stays off this session until a restart forces the X11 backend.
    if (AppSettings::getMultiViewportEnabled() && !Backend::isRunningOnWayland())
        io.ConfigFlags |= ImGuiConfigFlags_ViewportsEnable;  // Multi-Viewport / Platform Windows (toggle in View menu)

    io.ConfigWindowsMoveFromTitleBarOnly = true;

#ifdef __linux__
    // the one of ImGui waits for the browser
    ImGui::GetPlatformIO().Platform_OpenInShellFn = [](ImGuiContext*, const char* path) {
        return ExternalEditor::launch({"xdg-open", path});
    };
#endif

    // Persist the docking layout next to settings.yaml at a stable absolute
    // path, so it survives restarts regardless of the working directory or
    // build type. (initializeSettings() above has already set the config dir.)
    layoutIniPath = (AppSettings::getConfigDirectory() / "editor_layout.ini").string();
    io.IniFilename = layoutIniPath.c_str();
    registerLayoutSettings();

    // Separate from the window scale: the layout keeps the scale it was built at,
    // while the window is measured on whichever monitor it closes on.
    layoutUiScale = AppSettings::getLayoutUiScale();

    io.Fonts->AddFontDefault();

    ImFontConfig config;
    config.MergeMode = true;
    config.FontDataOwnedByAtlas = false;
    // Merge size 0.0f: inherit the implicit reference size of AddFontDefault().
    // Since 1.92, merging with an explicit size into an implicit-ref-size font asserts,
    // and specifying GlyphMinAdvanceX (monospacing) requires a non-zero reference size,
    // so it is omitted here. The visible icon font is font1 below, which keeps monospacing.
    static const ImWchar icon_ranges[] = { ICON_MIN_FA, ICON_MAX_FA, 0 };
    io.Fonts->AddFontFromMemoryTTF(fa_solid_900_ttf, fa_solid_900_ttf_len, 0.0f, &config, icon_ranges);

    ImFontConfig config1;
    strcpy(config1.Name, "roboto-regular (16 px)");
    config1.FontDataOwnedByAtlas = false;
    config1.OversampleH = 2;
    config1.OversampleV = 2;
    config1.RasterizerMultiply = 1.5f;
    ImFont* font1 = io.Fonts->AddFontFromMemoryTTF(roboto_regular_ttf, roboto_regular_ttf_len, 16.0f, &config1);

    ImFontConfig config2;
    config2.MergeMode = true;
    config2.GlyphMinAdvanceX = 16.0f; // Use if you want to make the icon monospaced
    config2.FontDataOwnedByAtlas = false;
    static const ImWchar icon_ranges2[] = { ICON_MIN_FA, ICON_MAX_FA, 0 };
    io.Fonts->AddFontFromMemoryTTF(fa_solid_900_ttf, fa_solid_900_ttf_len, 16.0f, &config2, icon_ranges2);

    // Same Arabic subset the engine renders text with, so property fields and the scene
    // tree show Arabic instead of missing-glyph boxes. Since 1.92 the atlas loads glyphs
    // on demand, it only needs a font that carries them.
    ImFontConfig configArabic;
    configArabic.MergeMode = true;
    configArabic.FontDataOwnedByAtlas = false;
    //same rasterizer settings as the font it merges into, or Arabic comes out thinner
    //and fainter than the Latin beside it
    configArabic.OversampleH = 2;
    configArabic.OversampleV = 2;
    configArabic.RasterizerMultiply = 1.5f;
    io.Fonts->AddFontFromMemoryTTF(noto_sans_arabic_ttf, noto_sans_arabic_ttf_len, 16.0f, &configArabic);

    // CJK from the system fonts, too large to ship
    auto mergeCjkFonts = [&io](const ImFontConfig& rasterizer) {
        for (const SystemFonts::Font& cjk : SystemFonts::cjkFonts()) {
            ImFontConfig configCjk = rasterizer;
            configCjk.MergeMode = true;
            configCjk.FontDataOwnedByAtlas = false;
            configCjk.FontNo = cjk.faceIndex;
            io.Fonts->AddFontFromMemoryTTF(cjk.data, cjk.size, 16.0f, &configCjk);
        }
    };
    mergeCjkFonts(configArabic);

    ImFontConfig config3;
    strcpy(config3.Name, "jetbrains-mono-regular");
    config3.FontDataOwnedByAtlas = false;
    config3.OversampleH = 2;
    config3.OversampleV = 2;
    codeFont = io.Fonts->AddFontFromMemoryTTF(jetbrains_mono_regular_ttf, jetbrains_mono_regular_ttf_len, 16.0f, &config3);

    //scripts can hold Arabic string literals
    ImFontConfig configCodeArabic;
    configCodeArabic.MergeMode = true;
    configCodeArabic.FontDataOwnedByAtlas = false;
    configCodeArabic.OversampleH = 2;
    configCodeArabic.OversampleV = 2;
    io.Fonts->AddFontFromMemoryTTF(noto_sans_arabic_ttf, noto_sans_arabic_ttf_len, 16.0f, &configCodeArabic);
    mergeCjkFonts(configCodeArabic);

    io.FontDefault = font1;

    io.ConfigDragClickToInputText = true;

    //io.BackendFlags |= ImGuiBackendFlags_HasSetMousePos;

    //ImGui::StyleColorsDark();
    Theme::apply();

    // Fonts follow each viewport's monitor DPI. Style paddings are global, so
    // App::show() re-scales them from the main viewport when that DPI changes.
    io.ConfigDpiScaleFonts = true;
    io.ConfigDpiScaleViewports = true;

    float dpiScale = 1.0f;
    if (ImGui::GetPlatformIO().Monitors.Size > 0) {
        dpiScale = ImGui::GetPlatformIO().Monitors[0].DpiScale;
    }
    Theme::setUiScale(AppSettings::getUiScale());
    Theme::applyDpiScale(dpiScale);

    // the port belongs to the editor that has the project
    if (!instanceEnabled) {
        mcpServer->applySettings(AppSettings::getMcpSettings());
        const DebugAdapterSettings adapter = AppSettings::getDebugAdapterSettings();
        debugAdapterServer->apply(adapter.enabled, adapter.port);
    }
}

bool editor::App::canEditSelection(bool duplicate) {
    // Enabled items keep their native key equivalent, stealing it from a focused text field.
    if (ImGui::GetIO().WantTextInput) return false;
    if (lastFocusedWindow != LastFocusedWindow::AnySceneWindow || project.isAnyScenePlaying()) return false;
    const uint32_t sceneId = project.getSelectedSceneId();
    uint32_t targetSceneId = sceneId;
    const uint32_t propertiesSceneId = project.getSelectedSceneForProperties();
    if (!duplicate && propertiesSceneId != NULL_PROJECT_SCENE &&
        (propertiesSceneId == sceneId || project.hasChildScene(sceneId, propertiesSceneId))) {
        targetSceneId = propertiesSceneId;
    }
    SceneProject* scene = project.getScene(targetSceneId);
    if (!scene) return false;
    if (scene->sceneRender && (scene->sceneRender->getSelectedTileIndex() >= 0 ||
        (!duplicate && scene->sceneRender->getSelectedInstanceIndex() >= 0))) return true;
    if (!project.getSelectedEntities(targetSceneId).empty()) return true;
    return !duplicate && propertiesSceneId != NULL_PROJECT_SCENE && propertiesSceneId != sceneId &&
        project.hasChildScene(sceneId, propertiesSceneId);
}

void editor::App::deleteSelection() {
    if (!canEditSelection(false)) return;
    const uint32_t sceneId = project.getSelectedSceneId();
    uint32_t selectedSceneForProperties = project.getSelectedSceneForProperties();
    uint32_t targetSceneId = sceneId;
    if (selectedSceneForProperties != NULL_PROJECT_SCENE &&
        (selectedSceneForProperties == sceneId || project.hasChildScene(sceneId, selectedSceneForProperties))) {
        targetSceneId = selectedSceneForProperties;
    }

    // Check if a tile is selected — delete it instead of the entity
    SceneProject* sp = project.getScene(targetSceneId);
    const std::vector<Entity>& selectedEntities = project.getSelectedEntities(targetSceneId);
    CommandHistory* history = CommandHandle::get(sceneId);
    const size_t historyStart = history->getIndex();
    bool tileDeleted = false;
    bool instanceDeleted = false;
    std::vector<std::pair<Entity, int>> instancesToDelete;
    if (sp && sp->sceneRender) {
        int tileIdx = sp->sceneRender->getSelectedTileIndex();
        Entity tileEntity = sp->sceneRender->getSelectedTileEntity();
        if (tileIdx >= 0) {
            Command* deleteCmd = ProjectUtils::buildDeleteTileCmd(&project, targetSceneId, tileEntity, (unsigned int)tileIdx);
            if (deleteCmd) {
                history->addCommand(deleteCmd);
                sp->sceneRender->clearTileSelection();
                tileDeleted = true;
            }
        }

        if (!tileDeleted) {
            sp->sceneRender->syncInstanceSelection(selectedEntities);
            instancesToDelete = sp->sceneRender->getSelectedInstances();
            std::sort(instancesToDelete.begin(), instancesToDelete.end(), [](const std::pair<Entity, int>& a, const std::pair<Entity, int>& b){
                if (a.first != b.first) return a.first < b.first;
                return a.second > b.second;
            });
            for (const auto& instance : instancesToDelete) {
                Command* deleteCmd = ProjectUtils::buildDeleteInstanceCmd(&project, targetSceneId, instance.first, (unsigned int)instance.second);
                if (deleteCmd) {
                    history->addCommand(deleteCmd);
                    instanceDeleted = true;
                }
            }
            if (instanceDeleted) {
                sp->sceneRender->clearInstanceSelection();
            }
        }
    }
    if (!tileDeleted) {
        std::vector<Entity> entitiesToDelete;
        for (Entity entity : selectedEntities) {
            bool entityHasSelectedInstance = false;
            for (const auto& instance : instancesToDelete) {
                if (instance.first == entity) {
                    entityHasSelectedInstance = true;
                    break;
                }
            }
            if (!entityHasSelectedInstance) {
                entitiesToDelete.push_back(entity);
            }
        }
        if (!entitiesToDelete.empty()) {
            history->addCommandNoMerge(new DeleteEntityCmd(&project, targetSceneId, entitiesToDelete));
        } else if (!instanceDeleted) {
            if (selectedSceneForProperties != NULL_PROJECT_SCENE &&
                selectedSceneForProperties != sceneId &&
                project.hasChildScene(sceneId, selectedSceneForProperties)) {
                    history->addCommandNoMerge(new RemoveChildSceneCmd(&project, sceneId, selectedSceneForProperties));
            }
        }
    }

    if (history->getIndex() > historyStart + 1) {
        history->groupFrom(historyStart);
    }
}

void editor::App::duplicateSelection() {
    if (!canEditSelection(true)) return;
    const uint32_t sceneId = project.getSelectedSceneId();
    uint32_t targetSceneId = sceneId;
    SceneProject* sp = project.getScene(targetSceneId);
    bool tileDuplicated = false;
    if (sp && sp->sceneRender) {
        int tileIdx = sp->sceneRender->getSelectedTileIndex();
        Entity tileEntity = sp->sceneRender->getSelectedTileEntity();
        if (tileIdx >= 0) {
            Command* dupCmd = ProjectUtils::buildDuplicateTileCmd(&project, targetSceneId, tileEntity, (unsigned int)tileIdx);
            if (dupCmd) {
                CommandHandle::get(sceneId)->addCommand(dupCmd);
                TilemapComponent* tilemap = sp->scene->findComponent<TilemapComponent>(tileEntity);
                if (tilemap) {
                    sp->sceneRender->selectTile(tileEntity, (int)tilemap->numTiles - 1);
                }
                tileDuplicated = true;
            }
        }
    }
    if (!tileDuplicated) {
        const std::vector<Entity>& selectedEntities = project.getSelectedEntities(targetSceneId);
        if (!selectedEntities.empty()){
            CommandHandle::get(sceneId)->addCommandNoMerge(new DuplicateEntityCmd(&project, targetSceneId, selectedEntities));
        }
    }
}

void editor::App::show(){
    applyUiScale();

    float dpiScale = 1.0f;
    if (const ImGuiViewport* mainViewport = ImGui::GetMainViewport()) {
        dpiScale = mainViewport->DpiScale;
    }
    Theme::applyDpiScale(dpiScale);

    if (projectLoading || project.isAnyScenePlaying() || Engine::getQueuedResourceCount() > 0 || ResourceProgress::hasActiveBuilds()) {
        memoryTrimAt = ImGui::GetTime() + 3.0;
    } else if (memoryTrimAt > 0.0 && ImGui::GetTime() >= memoryTrimAt) {
        memoryTrimAt = 0.0;
        Util::releaseFreeMemory();
    }

    if (projectLoading) {
        if (isInitialized) {
            ImGui::DockSpace(dockspace_id, ImVec2(0.0f, 0.0f), ImGuiDockNodeFlags_KeepAliveOnly);
        }
        if (preparingExport) exportWindow.show();
        else if (!openingScene) loadingWindow->show();
        return;
    }

    // shader, image, scene and model files edited outside the editor, before a window draws them
    bool filesChanged = project.reloadChangedTextures();
    if (ImGui::GetTime() >= fileCheckAt) {
        fileCheckAt = ImGui::GetTime() + 1.0;
        for (const std::string& shader : ShaderBuilder::getChangedCustomShaders()) {
            project.invalidateCustomShader(shader);
            filesChanged = true;
        }
        filesChanged = imageViewerWindow->reloadChangedFiles() || filesChanged;
    }
    filesChanged = project.refreshChangedSceneFiles() || filesChanged;
    project.refreshModelFiles();
    // an idle loop draws only when asked
    if (filesChanged)
        requestFrame();

    // Scripts ran in engineRender, so drop what they destroyed before any window reads the selection
    for (SceneProject& sceneProject : project.getScenes()) {
        const bool running = sceneProject.playState == ScenePlayState::PLAYING || sceneProject.playState == ScenePlayState::PAUSED;
        if (running && sceneProject.scene) {
            project.deselectDestroyedEntities(&sceneProject);
        }
    }

    const bool popupOpen = ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel);
    if (!popupOpen) {
        if (resourcesWindow->isFocused() || spriteSheetWindow->isFocused()) {
            lastFocusedWindow = LastFocusedWindow::Resources;
        } else if (codeEditor->isFocused()) {
            lastFocusedWindow = LastFocusedWindow::Code;
        } else if (graphEditorWindow->isFocused()) {
            lastFocusedWindow = LastFocusedWindow::Graph;
        } else if (aiChatWindow->isFocused()) {
            lastFocusedWindow = LastFocusedWindow::AI;
        }else{
            lastFocusedWindow = LastFocusedWindow::AnySceneWindow;
        }
    }

    ImGuiIO& io = ImGui::GetIO();
    // keys of a played scene are not editor shortcuts
    const bool playKeys = sceneWindow->hasPlayKeys();
    bool isUndo = !playKeys && !io.WantTextInput && (io.KeyCtrl && ImGui::IsKeyPressed(ImGuiKey_Z) && !io.KeyShift);
    bool isRedo = !playKeys && !io.WantTextInput && ((io.KeyCtrl && ImGui::IsKeyPressed(ImGuiKey_Y)) || (io.KeyCtrl && ImGui::IsKeyPressed(ImGuiKey_Z) && io.KeyShift));

    // the loading window comes with each edit of a shader
    if (!popupOpen || loadingWindow->isOpen()) {
        if (!playKeys && ImGui::GetIO().KeyCtrl && ImGui::IsKeyPressed(ImGuiKey_S)) {
            if (ImGui::GetIO().KeyShift) {
                // Save scenes, scripts, and project configuration together.
                saveAllFunc();
            } else {
                saveFunc();
            }
        }
    }

    if (!popupOpen) {
        if (!playKeys && io.KeyCtrl && !io.KeyShift && !io.KeyAlt && ImGui::IsKeyPressed(ImGuiKey_K, false))
            searchDialog.open();

        if (!playKeys && ImGui::GetIO().KeyCtrl && ImGui::IsKeyPressed(ImGuiKey_O)) {
            // CTRL+O opens a project
            openProjectFunc();
        }

        // Play/Pause/Stop shortcuts
        {
            SceneProject* selectedScene = project.getSelectedScene();
            uint32_t selectedSceneId = project.getSelectedSceneId();
            bool hasSelectedScene = selectedScene != nullptr;
            // a scene that runs with the debugger shares these keys
            const ScenePlayState playState = project.getControlState(selectedScene);
            bool isPlaying = hasSelectedScene && playState == ScenePlayState::PLAYING;
            bool isPaused = hasSelectedScene && playState == ScenePlayState::PAUSED;
            bool isLoading = hasSelectedScene && playState == ScenePlayState::LOADING;

            // and a script stopped in it takes the step keys
            ScriptDebugger& debugger = project.getDebugger();
            const bool debugStopped = debugger.getState() == ScriptDebugger::State::STOPPED;
            if (debugStopped) {
                if (ImGui::IsKeyPressed(ImGuiKey_F10)) debugger.stepOver();
                if (ImGui::IsKeyPressed(ImGuiKey_F11)) ImGui::GetIO().KeyShift ? debugger.stepOut() : debugger.stepInto();
            }
            if (ImGui::IsKeyPressed(ImGuiKey_F5, false)) {
                if (isPaused) {
                    project.resume(selectedSceneId);
                } else if (ImGui::GetIO().KeyCtrl) {
                    executeMenuCommand({static_cast<uint32_t>(AppMenuCommand::DebugScene), {}});
                } else {
                    executeMenuCommand({static_cast<uint32_t>(AppMenuCommand::RunScene), {}});
                }
            }
            if (ImGui::IsKeyPressed(ImGuiKey_F6)) {
                if (isPlaying) {
                    project.pause(selectedSceneId);
                }
            }
            if (ImGui::IsKeyPressed(ImGuiKey_F7)) {
                if (isPlaying || isPaused || isLoading) {
                    project.stop(selectedSceneId);
                }
            }
            if (ImGui::IsKeyPressed(ImGuiKey_F8, false)) {
                project.toggleCameraDetached(selectedSceneId);
            }
            if (!debugStopped && ImGui::IsKeyPressed(ImGuiKey_F11, false)) {
                sceneWindow->toggleFullscreen(selectedSceneId);
            }
        }
        if (!playKeys && ImGui::IsKeyPressed(ImGuiKey_F1)) executeMenuCommand({static_cast<uint32_t>(AppMenuCommand::Documentation), {}});
        if (!playKeys) extensions.runShortcuts();
    }

    if (isDroppedExternalPaths) {
        isDroppedExternalPaths = false;
        if (ImGui::BeginDragDropSource(ImGuiDragDropFlags_SourceExtern)) {
            std::vector<char> payload = Util::encodeStringsPayload(droppedExternalPaths);
            ImGui::SetDragDropPayload("external_files", payload.data(), payload.size());
            ImGui::EndDragDropSource();
        }
    }

    if (!ImGui::IsAnyItemActive() && !ImGui::IsAnyItemFocused()){
        // space to keys events
    }

    // sheets are undone with the project files
    const bool projectFocused = resourcesWindow->isFocused() || spriteSheetWindow->isFocused();

    if (!popupOpen && !projectFocused && !codeEditor->isFocused() && !graphEditorWindow->isFocused() && !aiChatWindow->isFocused()){
        uint32_t sceneId = project.getSelectedSceneId();

        // Update the Undo and Redo button logic:
        if (isUndo) {
            CommandHandle::get(sceneId)->undo();
        }
        if (isRedo) {
            CommandHandle::get(sceneId)->redo();
        }

        if (ImGui::IsKeyPressed(ImGuiKey_Delete) || ImGui::IsKeyPressed(ImGuiKey_Backspace)) deleteSelection();

        if (io.KeyCtrl && ImGui::IsKeyPressed(ImGuiKey_D)) duplicateSelection();

        if (!playKeys && !io.WantTextInput && ImGui::IsKeyPressed(ImGuiKey_F2, false)) propertiesWindow->focusNameInput();
    }

    if (!popupOpen && graphEditorWindow->isFocused()) {
        if (isUndo) {
            graphEditorWindow->undoLastFocused();
        }
        if (isRedo) {
            graphEditorWindow->redoLastFocused();
        }
    }

    if (!popupOpen && projectFocused) {
        if (isUndo) {
            project.getProjectCommandHistory()->undo();
            resourcesWindow->refreshCurrentDirectory();
        }
        if (isRedo) {
            project.getProjectCommandHistory()->redo();
            resourcesWindow->refreshCurrentDirectory();
        }
    }

    dockspace_id = ImGui::GetID("MyDockspace");

    gitMonitor.update(project.getProjectPath(), project.hasVersionControlMetadata());

    showMenu();
    // Requests from panels and closing popups come after the footer. Wait
    // for a clean loading frame before freezing the editor for entity creation.
    sceneFrameReady = project.isOpeningScene() && !hasOpenDialog();
    showFooter();

    isInitialized = true;

    // Before DockSpaceOverViewport() below lays the restored sizes out.
    rescaleRestoredLayout();

    if (dockspaceNeedsRebuild || ImGui::DockBuilderGetNode(dockspace_id) == nullptr) {
        buildDockspace();
        dockspaceNeedsRebuild = false;
    }

    ImGui::DockSpaceOverViewport(dockspace_id, ImGui::GetMainViewport(), ImGuiDockNodeFlags_PassthruCentralNode);

    #ifdef SHOW_STYLE_WINDOW
    showStyleEditor();
    #endif

    showAlert();

    // two modals would close each other, the dialogs wait
    if (!isAlertOpen()) {
        sceneSaveDialog.show();
        projectSaveDialog.show();
        exportWindow.show();
        editorSettingsWindow.show();
        aboutWindow.show();
        projectSettingsWindow.show();
        bundlesWindow.show();
        scenesWindow.show();
    }

    if (!projectLoading && !pendingProjectChange) {
        extensions.update(&project, resourcesWindow);
        project.updatePluginWait();
        debugAdapterServer->update();
        extensions.drawWindows();

        // editor parts run once the user trusts the project; asked with no
        // other popup open, as two modals would hide each other
        const std::vector<std::string> waiting = hasOpenDialog() ? std::vector<std::string>() : extensions.takeTrustRequest();
        if (!waiting.empty()) {
            std::string names;
            for (const std::string& name : waiting) names += (names.empty() ? "" : ", ") + name;
            const std::filesystem::path projectPath = project.getProjectPath();
            registerConfirmAlert("Editor Extensions",
                "This project has editor extensions: " + names + ".\n\n"
                "They are Lua scripts, or C++ code the editor builds, that run in the editor with\n"
                "full access to this computer, as any program does. Run them only if you trust\n"
                "where the project came from.\n\n"
                "Run them now, and whenever this project opens?",
                [projectPath]() { AppSettings::setTrustedProject(projectPath, true); }, nullptr, true);
            // its Yes would trust this project, not the one open by then
            alert.project = projectPath;
        }
        if (project.waitsForMissingFiles() && !hasOpenDialog() && !extensions.isImporting()) project.reportMissingFiles();
    }

    if (!saveDialogInProgress && !sceneSaveDialog.isOpen() && !projectSaveDialog.isOpen() && !saveDialogQueue.empty()) {
        processNextSaveDialog();
    }

    structureWindow->show();
    resourcesWindow->show();
    imageViewerWindow->show();
    graphEditorWindow->show();
    outputWindow->show();
    debuggerWindow->show();
    animationWindow->show();
    terrainEditWindow->show();
    tilemapEditWindow->show();
    spriteSheetWindow->show();
    propertiesWindow->show();
    aiChatWindow->show();
    codeEditor->show();
    sceneWindow->show();

    loadingWindow->show();

    // Keep the persisted tab list in sync with the live tab order so a user's
    // drag-reordering of scene/code tabs is saved (and restored on next launch).
    captureTabOrder();

    // Closing a panel through its title-bar button changes the same state as the
    // View menu, so mirror the live state after all panels have rendered.
    persistPanelVisibilitySettings();
}

void editor::App::setLoadingPump(std::function<void(bool)> pump) {
    loadingPump = std::move(pump);
}

void editor::App::reportLoadingProgress(const std::string& status) {
    if (!isMainThread() || !projectLoading || pumpingLoading) return;
    if (!status.empty()) loadingStatus = status;
    if (!loadingPump) return;

    const auto now = std::chrono::steady_clock::now();
    if (lastLoadingFrame.time_since_epoch().count() != 0 &&
        now - lastLoadingFrame < std::chrono::milliseconds(33)) return;
    lastLoadingFrame = now;

    // Project loading stays on the main thread. Pump only native events and the
    // loading UI here; editor tasks must wait until the project is complete.
    pumpingLoading = true;
    try {
        loadingPump(Engine::isViewLoaded());
    } catch (...) {
        pumpingLoading = false;
        throw;
    }
    pumpingLoading = false;
}

static std::string jsonEscape(const std::string& text) {
    std::ostringstream out;
    for (unsigned char c : text) {
        switch (c) {
            case '"': out << "\\\""; break;
            case '\\': out << "\\\\"; break;
            case '\n': out << "\\n"; break;
            case '\r': out << "\\r"; break;
            case '\t': out << "\\t"; break;
            default:
                if (c < 0x20)
                    out << "\\u" << std::hex << std::setw(4) << std::setfill('0') << (int)c << std::dec;
                else
                    out << c;
        }
    }
    return out.str();
}

void editor::App::parseBenchmarkArgs(int argc, char** argv) {
    if (argc < 2 || std::strcmp(argv[1], "benchmark") != 0)
        return;

    benchmarkEnabled = true;
    auto requireValue = [&](int& index, const char* name) -> const char* {
        if (index + 1 >= argc) {
            failBenchmark(std::string("missing value for ") + name);
            return nullptr;
        }
        return argv[++index];
    };

    for (int i = 2; i < argc; i++) {
        const std::string arg = argv[i];
        if (arg == "-p" || arg == "--project") {
            if (const char* value = requireValue(i, "--project"))
                benchmarkProject = std::filesystem::absolute(value);
        } else if (arg == "-s" || arg == "--scene") {
            if (const char* value = requireValue(i, "--scene"))
                benchmarkScene = value;
        } else if (arg == "--frames") {
            if (const char* value = requireValue(i, "--frames"))
                benchmarkMeasureFrames = std::max(1, std::atoi(value));
        } else if (arg == "--warmup") {
            if (const char* value = requireValue(i, "--warmup"))
                benchmarkWarmupFrames = std::max(0, std::atoi(value));
        } else if (arg == "--mesh-lod") {
            if (const char* value = requireValue(i, "--mesh-lod"))
                benchmarkMeshLod = (std::strcmp(value, "off") != 0 && std::strcmp(value, "0") != 0) ? 1 : 0;
        } else if (arg == "--depth-prepass") {
            if (const char* value = requireValue(i, "--depth-prepass"))
                benchmarkDepthPrepass = (std::strcmp(value, "off") != 0 && std::strcmp(value, "0") != 0) ? 1 : 0;
        } else if (arg == "--name") {
            if (const char* value = requireValue(i, "--name"))
                benchmarkName = value;
        } else if (arg == "--out") {
            if (const char* value = requireValue(i, "--out"))
                benchmarkOut = value;
        } else if (arg == "-h" || arg == "--help") {
            continue;
        } else {
            failBenchmark("unknown argument '" + arg + "'");
            return;
        }
    }

    if (benchmarkProject.empty()) {
        failBenchmark("--project is required");
    }
}

// the project's start scene unless --scene names another; true once it is the selected one
bool editor::App::selectStartupScene(const std::string& scene, uint32_t& sceneId) {
    fs::path scenePath = scene;
    if (scenePath.is_relative())
        scenePath = project.getProjectPath() / scenePath;

    SceneProject* match = nullptr;
    for (SceneProject& sceneProject : project.getScenes()) {
        const bool wanted = scene.empty()
            ? sceneProject.id == project.getStartSceneId()
            : (sceneProject.name == scene || sceneProject.filepath.filename() == scene ||
               project.getProjectPath() / sceneProject.filepath == scenePath);
        if (wanted) {
            match = &sceneProject;
            break;
        }
    }
    if (!match)
        return false;

    sceneId = match->id;
    if (!match->opened)
        project.openScene(match->filepath, false);
    else
        project.setSelectedSceneId(sceneId);

    SceneProject* selected = project.getSelectedScene();
    return selected && selected->id == sceneId;
}

// checked by CommandLine::checkPlayArgs before the window opens
void editor::App::parseInstanceArgs(int argc, char** argv) {
    if (argc < 2 || std::strcmp(argv[1], "play") != 0)
        return;

    instanceEnabled = true;
    for (int i = 2; i + 1 < argc; i += 2) {
        const std::string arg = argv[i];
        if (arg == "-p" || arg == "--project") {
            instanceProject = std::filesystem::absolute(argv[i + 1]);
        } else {
            instanceScene = argv[i + 1];
        }
    }
}

// a second editor that plays the scene, to test multiplayer on one machine
void editor::App::runInstance() {
    SceneProject* selected = project.getSelectedScene();
    if (!selected)
        return;

    // by its file, two scenes may share a name
    const std::string scene = selected->filepath.empty() ? selected->name : FileUtils::pathToUtf8(selected->filepath);
    if (!ExternalEditor::launch({FileUtils::pathToUtf8(FileUtils::getExecutablePath()), "play",
            "--project", FileUtils::pathToUtf8(project.getProjectPath()), "--scene", scene}))
        Out::error("Failed to start another instance of the editor");
}

void editor::App::tickInstance() {
    SceneProject* selected = project.getScene(instanceSceneId);
    if (!selected || !selected->scene || !selected->sceneRender)
        return;

    if (!instanceStarted) {
        if (sceneWindow)
            sceneWindow->requestPlayFocus(instanceSceneId);
        project.start(instanceSceneId);
        instanceStarted = true;
    } else if (instanceRunning && selected->playState == ScenePlayState::STOPPED) {
        // stopped, there is nothing else for an instance to do
        exitRequested = true;
    } else if (selected->playState == ScenePlayState::PLAYING) {
        instanceRunning = true;
    }
}

void editor::App::failBenchmark(const std::string& message) {
    std::cerr << "benchmark: " << message << "\n";
    benchmarkFailed = true;
    exitRequested = true;
}

bool editor::App::consumeExitRequest() {
    const bool exit = exitRequested;
    exitRequested = false;
    return exit;
}

void editor::App::engineInit(int argc, char** argv) {
    parseBenchmarkArgs(argc, argv);
    parseInstanceArgs(argc, argv);
    if (argc == 3 && (std::strcmp(argv[1], "-p") == 0 || std::strcmp(argv[1], "--project") == 0)) {
        startupProject = std::filesystem::absolute(argv[2]);
    }
    reportLoadingProgress("Initializing engine...");
    Engine::systemInit(argc, argv, new editor::Platform(&project));

    Engine::pauseGameEvents(true);

    // Any edit/undo/redo flags its scene for redraw, so the loop can idle otherwise.
    CommandHistory::onSceneModified = [this](size_t sceneId, bool structural){
        if (SceneProject* sceneProject = project.getScene((uint32_t)sceneId)){
            sceneProject->needUpdateRender = true;
            // Only structural commands, so a gizmo drag doesn't rebuild the tree each frame.
            if (structural){
                sceneProject->structureVersion++;
            }
            for (const ChildSceneRef& childSceneRef : sceneProject->childScenes){
                SceneProject* childScene = project.getScene(childSceneRef.id);
                if (childScene && childScene->expandedInline && childScene->isModified){
                    childScene->inlineHistories.insert(sceneProject->id);
                }
            }
        }
    };

    ShaderPool::setShaderBuilder([this](doriax::ShaderKey shaderKey) -> doriax::ShaderBuildResult {
        static doriax::editor::ShaderBuilder builder;  // Make static to reuse
        return builder.buildShader(shaderKey, &project);
    });

    Engine::setAsyncLoading(true);
}

fs::path editor::App::startupProjectDirectory() const {
    fs::path path = benchmarkEnabled ? benchmarkProject : instanceEnabled ? instanceProject : startupProject;
    if (path.empty() && !benchmarkEnabled && !instanceEnabled)
        path = AppSettings::getLastProjectPath();
    return path.filename() == "project.yaml" ? path.parent_path() : path;
}

void editor::App::engineViewLoaded(){
    reportLoadingProgress("Initializing graphics...");
    // The full project is loaded after sg_setup, too late to size the staging buffers.
    if (Engine::getGraphicBackend() == GraphicBackend::VULKAN){
        const auto dir = startupProjectDirectory();
        std::error_code ec;
        if (!dir.empty() && fs::is_regular_file(dir / "project.yaml", ec)){
            try {
                const auto root = TextEncoding::loadYamlFile(dir / "project.yaml");
                Engine::setVulkanUploadBudgetMiB(root["vulkanUploadBudgetMiB"].as<int>(Engine::defaultVulkanUploadBudgetMiB));
            } catch (const std::exception& e) {
                Out::warning("Could not read Vulkan upload budget: %s", e.what());
            }
        }
    }
    Engine::systemViewLoaded();
}

void editor::App::loadStartupProject() {
    lastLoadingFrame = {};
    reportLoadingProgress("Loading project...");

    // a failed benchmark still runs one frame: the main loop exits on exitRequested, and
    // closing before the first frame would leave the render queue waiting on shutdown
    if (benchmarkEnabled) {
        if (exitRequested)
            return;

        const auto projectPath = startupProjectDirectory();

        if (!project.loadProject(projectPath, false)) {
            failBenchmark("failed to load project '" + benchmarkProject.string() + "'");
            return;
        }

        if (!selectStartupScene(benchmarkScene, benchmarkSceneId)) {
            failBenchmark(benchmarkScene.empty() ? "the project has no start scene" : "scene '" + benchmarkScene + "' is not in the project");
            return;
        }

        project.setVSyncEnabled(false);
        project.setPlayAspect(Vector2(0, 0));
        if (SceneProject* selected = project.getScene(benchmarkSceneId)) {
            selected->displaySettings.showGrid3D = false;
            selected->displaySettings.showOrigin = false;
            selected->displaySettings.hideSelectionOutline = true;
        }
        projectLoading = false;
        requestRedraw();
        return;
    }

    if (instanceEnabled) {
        if (exitRequested)
            return;

        const auto projectPath = startupProjectDirectory();

        if (!project.loadProject(projectPath, false) || !selectStartupScene(instanceScene, instanceSceneId)) {
            std::cerr << "play: failed to open the scene of '" << instanceProject.string() << "'\n";
            instanceFailed = true;
            exitRequested = true;
            return;
        }
        projectLoading = false;
        requestRedraw();
        return;
    }

    const auto lastProjectPath = startupProjectDirectory();

    std::error_code ec;
    if (!lastProjectPath.empty() && std::filesystem::exists(lastProjectPath, ec)) {
        if (project.loadProject(lastProjectPath)) {
            Out::info("Loaded last opened project: \"%s\"", lastProjectPath.string().c_str());
        } else {
            project.createTempProject("MyDoriaxProject");
        }
    } else {
        project.createTempProject("MyDoriaxProject");
        if (!startupProject.empty()) {
            Out::error("Project not found: \"%s\"", lastProjectPath.string().c_str());
        }
    }

    projectLoading = false;
    requestRedraw();
}

bool editor::App::requestProjectChange(std::function<void()> change) {
    if (projectLoading || pendingProjectChange || exportWindow.isRunning()) return false;
    pendingProjectChange = std::move(change);
    requestRedraw();
    return true;
}

void editor::App::enqueueSceneExport(std::function<void()> task) {
    if (!task) return;
    std::function<void()> wake;
    {
        std::lock_guard<std::mutex> lock(mainThreadTaskMutex);
        if (shuttingDown) return;
        pendingSceneExports.push(std::move(task));
        wake = wakeCallback;
    }
    if (wake) wake();
}

void editor::App::processProjectChange() {
    if (projectLoading) return;
    std::function<void()> exportScenes;
    {
        std::lock_guard<std::mutex> lock(mainThreadTaskMutex);
        if (!pendingSceneExports.empty()) {
            exportScenes = std::move(pendingSceneExports.front());
            pendingSceneExports.pop();
        }
    }
    if (exportScenes) {
        // Like opening a project, keep editor tasks and scene views out of the
        // temporary scenes. The loading pump draws just the export dialog.
        projectLoading = preparingExport = true;
        lastLoadingFrame = {};
        exportScenes();
        projectLoading = preparingExport = false;
        requestRedraw();
        return;
    }
    // Entity creation needs the main thread. Run it between ImGui frames so
    // Stream's progress callbacks can pump native events and the loading view.
    if (project.isOpeningScene() && sceneFrameReady && !pendingProjectChange && !exportWindow.isRunning() && !hasOpenDialog()) {
        projectLoading = openingScene = true;
        lastLoadingFrame = std::chrono::steady_clock::now();
        try {
            project.updateSceneOpen();
        } catch (const std::exception& e) {
            Out::error("Failed to open scene: %s", e.what());
            registerAlert("Error", "Failed to open scene file!");
        } catch (...) {
            Out::error("Unexpected error opening scene");
            registerAlert("Error", "Failed to open scene file!");
        }
        projectLoading = openingScene = false;
        if (!project.isOpeningScene()) requestRedraw();
        return;
    }
    if (!pendingProjectChange || exportWindow.isRunning()) return;
    auto change = std::move(pendingProjectChange);
    pendingProjectChange = nullptr;
    if (project.isAnyScenePlaying()) return;

    // Menu and dialog callbacks queue the change. Run it between frames so the
    // loading pump can draw without nesting ImGui frames or invalidating scene UI.
    projectLoading = true;
    lastLoadingFrame = {};
    Backend::setMainMenu({}, {});
    const fs::path previousPath = project.getProjectPath();
    try {
        reportLoadingProgress("Loading project...");
        change();
        // a save would break the one that failed halfway
        if (!project.isModelLoaded() && !project.loadProject(previousPath)) {
            project.createTempProject("MyDoriaxProject");
        }
    } catch (const std::exception& e) {
        Out::error("Failed to switch projects: %s", e.what());
        registerAlert("Error", "Failed to switch projects.");
    }
    projectLoading = false;
    requestRedraw();
}

void editor::App::engineRender(){
    if (projectLoading) {
        SystemRender::executeQueue();
        return;
    }

    processMainThreadTasks();
    project.refreshLinkedMaterials();
    project.refreshSpriteSheets();
    project.applyPendingRenames();
    project.updateGeneratedSources();
    project.dropBundleSources();
    renderedSceneThisFrame = false;
    const uint32_t selectedSceneId = project.getSelectedSceneId();

    // Redraw the selected scene only when it changed (needUpdateRender) or while a
    // continuous state (play/load/preview/thumbnail) is active, so the loop can idle.
    const bool thumbnailsPending = resourcesWindow && resourcesWindow->hasPendingThumbnailWork();

    // Drop targets preview a dragged resource directly, with no command to flag the scene.
    const ImGuiPayload* dragPayload = ImGui::GetDragDropPayload();
    const bool draggingResourceFile = dragPayload && dragPayload->IsDataType("resource_files");

    // Keep drawing a few frames after the last change so late async uploads and
    // shader builds still get presented.
    const int RENDER_SETTLE_FRAMES = 30;

    // Dirty when the frame starts: a scene drawn first, or inline in a parent, clears its flag
    // before a later viewport showing it looks.
    std::unordered_set<uint32_t> dirtyScenes;
    for (const SceneProject& sp : project.getScenes()) {
        if (sp.needUpdateRender) dirtyScenes.insert(sp.id);
    }

    auto sceneNeedsRender = [&](SceneProject& sp, bool isSelected) -> bool {
        bool active = sp.needUpdateRender || dirtyScenes.count(sp.id) > 0;
        bool gaugeAnimating = false;
        if (benchmarkEnabled) active = true;
        // A running play session must advance and redraw its simulation every frame.
        if (sp.playState == ScenePlayState::PLAYING) active = true;
        // A drag preview redraws until the settle frames cover its restore.
        if (draggingResourceFile) active = true;
        // Still loading a model or an image.
        auto isLoading = [](Scene* scene) {
            auto ms = scene->getSystem<MeshSystem>();
            if (ms && (ms->hasPendingAsyncModelLoads() || ms->hasPendingFoliageUpdates())) return true;
            // A parsed model still has per-mesh work that only runs while drawing.
            auto rs = scene->getSystem<RenderSystem>();
            if (rs && (!rs->isAllLoaded() || rs->hasPendingTextures())) return true;
            // isAllLoaded skips empty UIs, and an image builds its geometry only once its texture loads
            auto us = scene->getSystem<UISystem>();
            return us && us->hasPendingImages();
        };
        // An inline child scene is drawn with this one.
        for (const ChildSceneRef& childSceneRef : sp.childScenes) {
            const SceneProject* childScene = project.getScene(childSceneRef.id);
            if (childScene && project.isInlineChildDrawn(&sp, childScene)
                    && (childScene->needUpdateRender || dirtyScenes.count(childScene->id) > 0 || (isSelected && isLoading(childScene->scene)))) active = true;
        }
        if (isSelected && sp.scene && sp.sceneRender) {
            // Still loading, previewing a camera, or capturing a thumbnail.
            if (isLoading(sp.scene)) active = true;
            if (sp.sceneRender->isPreviewCameraActive()) active = true;
            gaugeAnimating = sp.sceneRender->getUILayer()->isCameraGaugeAnimating();
            if (thumbnailsPending) active = true;
            // Preview scenes (shape, material, direction) only draw inside systemDraw().
            if (Engine::hasScenesToExecuteOnce()) active = true;
        }

        if (active) {
            sp.renderSettleFrames = RENDER_SETTLE_FRAMES;
            return true;
        }
        if (gaugeAnimating) {
            if (sp.renderSettleFrames > 0) sp.renderSettleFrames--;
            return true;
        }
        if (sp.renderSettleFrames > 0) {
            sp.renderSettleFrames--;
            return true;
        }
        return false;
    };

    for (auto& sceneProject : project.getScenes()) {
        if (!sceneProject.opened) continue;
        if (!sceneProject.scene || !sceneProject.sceneRender) continue;
        if (sceneProject.playState == ScenePlayState::SAVING || sceneProject.playState == ScenePlayState::LOADING || sceneProject.playState == ScenePlayState::CANCELLING) continue;

        const bool isSelected = (sceneProject.id == selectedSceneId);

        auto meshSystem = sceneProject.scene->getSystem<MeshSystem>();
        bool hasPendingModelLoads = meshSystem && meshSystem->hasPendingAsyncModelLoads();

        // A tab hidden behind another has nothing to present, and drawing it makes
        // lastActivatedScene alternate between tabs. The selected one always draws.
        const bool hiddenTab = !sceneProject.isVisible && !isSelected
            && sceneProject.playState != ScenePlayState::PLAYING;
        if (hiddenTab || (hasPendingModelLoads && !sceneProject.needUpdateRender && !isSelected)) {
            if (hasPendingModelLoads) meshSystem->update(0);
            continue;
        }

        if (sceneNeedsRender(sceneProject, isSelected)){
            int width = sceneWindow->getWidth(sceneProject.id);
            int height = sceneWindow->getHeight(sceneProject.id);

            // Not laid out yet (background tab): nothing to draw, and activating it here
            // would thrash lastActivatedScene. Stays dirty until SceneWindow gives it a size.
            if (width == 0 || height == 0) continue;

            const bool playView = !project.isAnyScenePlaying() ||
                                  sceneProject.playState == ScenePlayState::PLAYING ||
                                  sceneProject.playState == ScenePlayState::PAUSED;
            SceneManager::setPlayView(playView);
            SceneRender* sceneRender = sceneProject.sceneRender;

            bool sceneChanged = false;

            // as the main scene it draws from its own camera, not from the one a parent showing it inline set
            if (sceneProject.playState == ScenePlayState::STOPPED && sceneProject.scene->getRenderCamera() != sceneProject.scene->getCamera()) {
                sceneProject.scene->setViewCamera(NULL_ENTITY);
            }

            // Collect loaded child scene layers (skip if playing — runtime manages its own layers)
            std::vector<Scene*> childLayers;
            for (const ChildSceneRef& childSceneRef : sceneProject.childScenes) {
                SceneProject* childScene = project.getScene(childSceneRef.id);
                if (childScene && project.isInlineChildDrawn(&sceneProject, childScene)) {
                    childLayers.push_back(childScene->scene);
                    // before it loads as a layer: its first update already needs this camera
                    project.syncInlineViewCamera(&sceneProject, childScene);
                }
            }
            sceneProject.sceneRender->setChildSceneLayers(childLayers);

            // activate() reloads this scene and every layer, so it runs only on a scene
            // change. Anything else needing it calls resetLastActivatedScene().
            if (lastActivatedScene != sceneProject.id){
                // Collected before activate(): it drops every engine layer, and a dropped
                // layer no longer counts as running, so this would come back empty.
                project.storeRuntimeScenes(lastActivatedScene);
                Scene* runtimeMainScene = nullptr;
                std::vector<Scene*> runtimeLayers = project.getRunningRuntimeLayers(sceneProject.id, runtimeMainScene);
                sceneProject.sceneRender->activate();

                if (runtimeMainScene) {
                    Engine::setScene(runtimeMainScene);
                }
                for (Scene* runtimeLayer : runtimeLayers) {
                    Engine::addSceneLayer(runtimeLayer);
                }

                lastActivatedScene = sceneProject.id;
                pendingResizeScene = sceneProject.id;
                sceneChanged = true;
                #ifdef _DEBUG
                printf("DEBUG: Activated scene %u\n", lastActivatedScene);
                #endif
            }

            if (pendingResizeScene == sceneProject.id && width != 0 && height != 0) {
                sceneChanged = true;
                pendingResizeScene = NULL_PROJECT_SCENE;
            }

            if (width != 0 && height != 0){
                sceneRender->setOverlayScale(sceneWindow->getOverlayScale(sceneProject.id));
                Framebuffer* framebuffer = Engine::getFramebuffer();
                const bool framebufferMismatch = !framebuffer
                    || !framebuffer->isCreated()
                    || framebuffer->getWidth() != static_cast<unsigned int>(width)
                    || framebuffer->getHeight() != static_cast<unsigned int>(height);

                if (Platform::setSizes(width, height) || sceneChanged || framebufferMismatch){
                    Engine::systemViewChanged();
                    sceneRender->updateSize(width, height);
                    sceneChanged = false;
                }

                // Update child scene render systems so their entities display correctly.
                // Only once loaded as a layer: one loaded inline during Play (or before the
                // reactivation after Stop) has no camera from Scene::load() yet.
                for (const ChildSceneRef& childSceneRef : sceneProject.childScenes) {
                    uint32_t childId = childSceneRef.id;
                    SceneProject* childScene = project.getScene(childId);
                    if (childScene && project.isInlineChildDrawn(&sceneProject, childScene) && Engine::isSceneRunning(childScene->scene)) {
                        // again, now that this view has its size
                        project.syncInlineViewCamera(&sceneProject, childScene);
                        if (childScene->sceneRender) {
                            childScene->sceneRender->hideAllGizmos();
                        }
                        childScene->scene->getSystem<MeshSystem>()->update(0);
                        childScene->scene->getSystem<UISystem>()->update(0);
                        childScene->scene->getSystem<RenderSystem>()->update(0);
                        childScene->needUpdateRender = false;
                    }
                }

                // to avoid delay when move objects with gizmo
                sceneRender->updateRenderSystem();

                std::vector<Entity> entities = project.getEntities(sceneProject.id);
                // overlays for the game's own entities too while detached
                if (sceneRender->isCameraDetached()){
                    std::vector<Entity> created = project.getPlayCreatedEntities(&sceneProject);
                    entities.insert(entities.end(), created.begin(), created.end());
                }

                sceneRender->setChildSelection(project.getViewEntities(sceneProject.id, true));

                //TODO: avoid calling every frame
                sceneRender->update(project.getSelectedEntities(sceneProject.id), entities, sceneProject.mainCamera, sceneProject.displaySettings);

                Engine::systemDraw();

                // of Play, when another tab draws too
                if (playView || !renderedSceneThisFrame){
                    footerFramerate = Engine::getFramerate();
                    footerDeltaMs = (float)(Engine::getDeltatime() * 1000.0);
                }

                resourcesWindow->processMaterialThumbnails();
                resourcesWindow->processModelThumbnails();

                // Only a real draw counts as activity, or the loop never idles.
                renderedSceneThisFrame = true;
                sceneProject.needUpdateRender = false;
            }
        }
    }

    SceneManager::setPlayView(true);

    // A frame resuming after an idle gap measures the gap, not a frame time.
    if (!renderedSceneThisFrame || !renderedScenePrevFrame){
        footerFramerate = 0.0f;
        footerDeltaMs = 0.0f;
    }
    renderedScenePrevFrame = renderedSceneThisFrame;
    if (benchmarkEnabled)
        tickBenchmark();
    if (instanceEnabled)
        tickInstance();
}

void editor::App::tickBenchmark() {
    if (exitRequested)
        return;

    SceneProject* selected = project.getScene(benchmarkSceneId);
    if (!selected || !selected->scene || !selected->sceneRender) {
        if (benchmarkWaitStart.time_since_epoch().count() == 0)
            benchmarkWaitStart = std::chrono::steady_clock::now();
        if (std::chrono::steady_clock::now() - benchmarkWaitStart > std::chrono::seconds(90)) {
            failBenchmark("timed out waiting for the scene to load");
        }
        return;
    }

    // the scene tab decides the selected scene, so bring it to front while another covers it
    if (sceneWindow && (!benchmarkCameraReady || !selected->isVisible))
        sceneWindow->requestPlayFocus(benchmarkSceneId);

    if (!benchmarkCameraReady) {
        Entity camera = selected->scene->getCamera();
        if (camera == NULL_ENTITY)
            camera = selected->mainCamera;
        if (selected->sceneRender->setPreviewCamera(camera))
            benchmarkCameraReady = true;
        if (benchmarkMeshLod >= 0)
            selected->scene->setMeshLodEnabled(benchmarkMeshLod != 0);
        if (benchmarkDepthPrepass >= 0)
            selected->scene->setDepthPrepassEnabled(benchmarkDepthPrepass != 0);
        selected->displaySettings.showGrid3D = false;
        selected->displaySettings.showOrigin = false;
        selected->displaySettings.hideSelectionOutline = true;
        selected->sceneRender->hideAllGizmos();
    }

    auto meshSystem = selected->scene->getSystem<MeshSystem>();
    auto renderSystem = selected->scene->getSystem<RenderSystem>();
    auto uiSystem = selected->scene->getSystem<UISystem>();
    const bool loading =
        Engine::getQueuedResourceCount() > 0 ||
        (meshSystem && (meshSystem->hasPendingAsyncModelLoads() || meshSystem->hasPendingFoliageUpdates())) ||
        (renderSystem && (!renderSystem->isAllLoaded() || renderSystem->hasPendingTextures() || renderSystem->hasPendingMeshLods())) ||
        (uiSystem && uiSystem->hasPendingImages());

    if (benchmarkPhase == 0) {
        if (benchmarkWaitStart.time_since_epoch().count() == 0)
            benchmarkWaitStart = std::chrono::steady_clock::now();
        if (loading) {
            if (std::chrono::steady_clock::now() - benchmarkWaitStart > std::chrono::seconds(90)) {
                std::cerr << "benchmark: timed out waiting for resources; measuring anyway\n";
                benchmarkPhase = 1;
                benchmarkPhaseFrames = 0;
            }
            return;
        }
        if (!renderedSceneThisFrame || sceneWindow->getWidth(selected->id) <= 0)
            return;
        benchmarkPhase = 1;
        benchmarkPhaseFrames = 0;
        return;
    }

    if (!renderedSceneThisFrame)
        return;

    if (benchmarkPhase == 1) {
        if (++benchmarkPhaseFrames >= benchmarkWarmupFrames) {
            benchmarkPhase = 2;
            benchmarkPhaseFrames = 0;
            benchmarkFps.clear();
            benchmarkDraws.clear();
            benchmarkInstances.clear();
            benchmarkTris.clear();
            benchmarkMeasureStart = std::chrono::steady_clock::now();
        }
        return;
    }

    if (benchmarkPhase == 2) {
        const Engine::FrameStats& stats = Engine::getFrameStats();
        benchmarkFps.push_back(Engine::getFramerate());
        benchmarkDraws.push_back(stats.drawCalls);
        benchmarkInstances.push_back(stats.instances);
        benchmarkTris.push_back(stats.triangles);
        if (static_cast<int>(benchmarkFps.size()) >= benchmarkMeasureFrames)
            finishBenchmark();
    }
}

void editor::App::finishBenchmark() {
    const double elapsed = std::chrono::duration<double>(
        std::chrono::steady_clock::now() - benchmarkMeasureStart).count();
    const size_t n = benchmarkFps.size();
    double avgFps = 0.0;
    double avgDraws = 0.0;
    double avgInstances = 0.0;
    double avgTris = 0.0;
    for (size_t i = 0; i < n; i++) {
        avgFps += benchmarkFps[i];
        avgDraws += benchmarkDraws[i];
        avgInstances += benchmarkInstances[i];
        avgTris += static_cast<double>(benchmarkTris[i]);
    }
    if (n > 0) {
        avgFps /= static_cast<double>(n);
        avgDraws /= static_cast<double>(n);
        avgInstances /= static_cast<double>(n);
        avgTris /= static_cast<double>(n);
    }

    float minFps = 0.0f;
    float maxFps = 0.0f;
    if (!benchmarkFps.empty()) {
        minFps = *std::min_element(benchmarkFps.begin(), benchmarkFps.end());
        maxFps = *std::max_element(benchmarkFps.begin(), benchmarkFps.end());
    }

    const double wallFps = (elapsed > 0.0 && n > 0) ? static_cast<double>(n) / elapsed : 0.0;

    SceneProject* selected = project.getScene(benchmarkSceneId);
    const int width = selected && sceneWindow ? sceneWindow->getWidth(selected->id) : 0;
    const int height = selected && sceneWindow ? sceneWindow->getHeight(selected->id) : 0;

    std::ostringstream json;
    json << std::fixed;
    json.precision(2);
    json << "{\n"
         << "  \"name\": \"" << jsonEscape(benchmarkName.empty() ? (selected ? selected->name : "scene") : benchmarkName) << "\",\n"
         << "  \"scene\": \"" << jsonEscape(selected ? selected->name : benchmarkScene) << "\",\n"
         << "  \"meshLod\": " << ((selected && selected->scene && selected->scene->isMeshLodEnabled()) ? "true" : "false") << ",\n"
         << "  \"depthPrepass\": " << ((selected && selected->scene && selected->scene->isDepthPrepassEnabled()) ? "true" : "false") << ",\n"
         << "  \"viewport\": [" << width << ", " << height << "],\n"
         << "  \"frames\": " << n << ",\n"
         << "  \"warmupFrames\": " << benchmarkWarmupFrames << ",\n"
         << "  \"elapsedSeconds\": " << elapsed << ",\n"
         << "  \"wallFps\": " << wallFps << ",\n"
         << "  \"avgFps\": " << avgFps << ",\n"
         << "  \"minFps\": " << minFps << ",\n"
         << "  \"maxFps\": " << maxFps << ",\n"
         << "  \"avgMs\": " << (wallFps > 0.0 ? 1000.0 / wallFps : 0.0) << ",\n"
         << "  \"avgDrawCalls\": " << avgDraws << ",\n"
         << "  \"avgInstances\": " << avgInstances << ",\n"
         << "  \"avgTriangles\": " << avgTris << "\n"
         << "}\n";

    const std::string text = json.str();
    std::cout << text;
    std::cout.flush();
    if (!benchmarkOut.empty()) {
        std::ofstream file(benchmarkOut);
        if (file)
            file << text;
        else
            failBenchmark("failed to write " + benchmarkOut.string());
    }

    benchmarkEnabled = false;
    exitRequested = true;
}

void editor::App::enqueueMainThreadTask(std::function<void()> task) {
    if (!task) return;
    std::function<void()> wake;
    {
        std::lock_guard<std::mutex> lock(mainThreadTaskMutex);
        mainThreadTasks.push(std::move(task));
        wake = wakeCallback;
    }
    // Wake an idle backend loop so cross-thread work runs promptly.
    if (wake) wake();
}

bool editor::App::hasPendingMainThreadTasks() {
    std::lock_guard<std::mutex> lock(mainThreadTaskMutex);
    return !mainThreadTasks.empty() || !pendingSceneExports.empty();
}

// Counts as activity, so the loop also keeps drawing for the idle delay past the
// last request: enough for ImGui to auto-resize a window whose content just grew.
void editor::App::requestRedraw() {
    redrawRequested = true;
}

bool editor::App::consumeRedrawRequest() {
    const bool requested = redrawRequested;
    redrawRequested = false;
    return requested;
}

void editor::App::requestFrame() {
    frameRequested = true;
}

bool editor::App::consumeFrameRequest() {
    const bool requested = frameRequested;
    frameRequested = false;
    return requested;
}

void editor::App::setWakeCallback(std::function<void()> cb) {
    {
        // Worker threads read it in enqueueMainThreadTask()
        std::lock_guard<std::mutex> lock(mainThreadTaskMutex);
        wakeCallback = cb;
    }
    // The AI service keeps its own copy, so nothing it holds points back here.
    if (aiChatWindow) aiChatWindow->setWakeCallback(std::move(cb));
}

void editor::App::setWindowFocused(bool focused) {
    windowFocused = focused;
    gitMonitor.setFocused(focused);
}

void editor::App::shutdownBackgroundWork() {
    project.cancelSceneOpen();
    {
        std::lock_guard<std::mutex> lock(mainThreadTaskMutex);
        shuttingDown = true;
        // Release the packaged task so the exporter cannot wait past shutdown.
        pendingSceneExports = {};
    }
    exportWindow.shutdown();
    extensions.closeProject();
    loadingPump = nullptr;
    pendingProjectChange = nullptr;
    // Before glfwTerminate/SDL_Quit, or a late reply posts to a dead window system.
    if (aiChatWindow) aiChatWindow->shutdown();
    if (mcpServer) mcpServer->shutdown();
    if (debugAdapterServer) debugAdapterServer->shutdown();
    gitMonitor.shutdown();
    std::lock_guard<std::mutex> lock(mainThreadTaskMutex);
    wakeCallback = nullptr;
}

void editor::App::engineViewDestroyed(){
    imageViewerWindow->closeAll();
    // Closing during project loading can leave uploads committed before any scene frame
    // consumes them. Drain that batch before shutdown waits to flush the queue.
    SystemRender::executeQueue();
    Engine::systemViewDestroyed();
}

void editor::App::engineShutdown(){
    Engine::systemShutdown();
}

void editor::App::addNewSceneToDock(uint32_t sceneId){
    if (isInitialized && (!projectLoading || openingScene)){
        const std::string windowName = "###Scene" + std::to_string(sceneId);
        const SceneProject* sceneProject = project.getScene(sceneId);
        const bool isUnsavedScene = sceneProject && sceneProject->filepath.empty();

        dockTabWindow(windowName, isUnsavedScene);
    }
}

void editor::App::clearSceneWindowState(uint32_t sceneId) {
    if (sceneWindow) {
        sceneWindow->clearSceneState(sceneId);
    }

    if (propertiesWindow) {
        propertiesWindow->clearSceneState(sceneId);
    }

    if (animationWindow) {
        animationWindow->clearSceneState(sceneId);
    }

    if (lastActivatedScene == sceneId) {
        resetLastActivatedScene();
    }
}

void editor::App::prepareForProjectSwitch() {
    // Progress can finish before the worker posts afterExport and resumes FBX imports.
    exportWindow.shutdown();
    debugAdapterServer->endSession();
    extensions.closeProject();
    // Queued saves are for the old project; each cancel opens the next dialog
    while (sceneSaveDialog.isOpen() || projectSaveDialog.isOpen()) {
        sceneSaveDialog.close();
        projectSaveDialog.close();
    }
    imageViewerWindow->closeAll();
    resourcesWindow->cancelThumbnailWork();
    // Thumbnail cancellation prevents new preview loads from being queued;
    // now quiesce any remaining scene/model jobs before pool cleanup.
    MeshSystem::cancelAllAsyncModelLoads();
    // Project deletes these scenes and framebuffers before another scene frame runs.
    Engine::removeAllScenes();
    Engine::setFramebuffer(nullptr);
    codeEditor->closeAll();
    graphEditorWindow->closeAll();
    outputWindow->clear();
    sceneWindow->resetProjectState();
    propertiesWindow->resetProjectState();
    terrainEditWindow->resetProjectState();
    tilemapEditWindow->resetProjectState();
    spriteSheetWindow->resetProjectState();
    dockspaceNeedsRebuild = true;
}

void editor::App::applySceneViewSize(uint32_t sceneId, bool playView) {
    if (!sceneWindow) {
        return;
    }

    sceneWindow->sizeView(sceneId, playView);
    const int width = sceneWindow->getWidth(sceneId);
    const int height = sceneWindow->getHeight(sceneId);
    if (width != 0 && height != 0) {
        Platform::setSizes(width, height);
    }
}

void editor::App::requestScenePlayFocus(uint32_t sceneId) {
    if (!isMainThread()) {
        enqueueMainThreadTask([this, sceneId]() {
            requestScenePlayFocus(sceneId);
        });
        return;
    }

    if (sceneWindow) {
        sceneWindow->requestPlayFocus(sceneId);
    }
}

void editor::App::addNewCodeWindowToDock(fs::path path, bool force){
    if (isInitialized && !projectLoading){
        dockTabWindow("###" + path.string(), force);
    }
}

void editor::App::addImageViewerWindowToDock(fs::path path, bool force){
    if (isInitialized && !projectLoading){
        dockTabWindow(ImageViewerWindow::getWindowId(path), force);
    }
}

void editor::App::addGraphEditorWindowToDock(fs::path path, bool force){
    if (isInitialized && !projectLoading){
        dockTabWindow(GraphEditorWindow::getWindowId(path), force);
    }
}

void editor::App::addSpriteSheetWindowToDock(bool force){
    if (isInitialized && !projectLoading){
        dockTabWindow(SpriteSheetWindow::WINDOW_ID, force);
    }
}

void editor::App::handleExternalDrop(const std::vector<std::string>& paths) {
    isDroppedExternalPaths = true;
    droppedExternalPaths = paths;
}

void editor::App::handleExternalDragEnter() {
    resourcesWindow->handleExternalDragEnter();
}

void editor::App::handleExternalDragLeave() {
    resourcesWindow->handleExternalDragLeave();
}

void editor::App::resetLastActivatedScene(){
    lastActivatedScene = NULL_PROJECT_SCENE;
    pendingResizeScene = NULL_PROJECT_SCENE;
}

bool editor::App::shouldSyncEngineApi() const {
    return !instanceEnabled;
}

bool editor::App::recordsRecentProjects() const {
    return !instanceEnabled;
}

bool editor::App::locksProjects() const {
    return !benchmarkEnabled && !instanceEnabled;
}

bool editor::App::isAlertOpen() const {
    return alert.needShow;
}

bool editor::App::hasOpenDialog() const {
    return alert.needShow || ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel);
}

void editor::App::updateResourcesPath(){
    std::filesystem::path currentProjectPath = project.getProjectPath().lexically_normal();
    bool projectPathChanged = lastResourcesProjectPath != currentProjectPath;

    if (isInitialized){
        if (projectPathChanged) {
            resourcesWindow->notifyProjectPathChange();
        } else {
            resourcesWindow->refreshCurrentDirectory();
        }
    }

    // Initial project loading happens before the Resources window is initialized,
    // but prepareForProjectSwitch() still suspends its worker.
    resourcesWindow->resumeThumbnailWork();

    lastResourcesProjectPath = currentProjectPath;
    resourcesWindow->cleanupThumbnails();
}

void editor::App::requestDockspaceRebuild() {
    dockspaceNeedsRebuild = true;
}

void editor::App::updateWindowTitle(const std::string& projectName) {
    Backend::updateWindowTitle(instanceEnabled ? projectName + " (instance)" : projectName);
}

void editor::App::stopTransientPreviews() {
    if (terrainEditWindow) {
        terrainEditWindow->endStroke();
        terrainEditWindow->updateFoliagePreview();
    }
    if (tilemapEditWindow) {
        tilemapEditWindow->cancelStroke();
    }
    if (propertiesWindow) {
        propertiesWindow->stopTransientPreviews();
    }
}

void editor::App::flushSceneMaterialWrites(uint32_t sceneId) {
    if (propertiesWindow) {
        propertiesWindow->flushDirtyMaterialsForScene(sceneId);
    }
}

void editor::App::reloadPlugins() {
    extensions.reload();
}

void editor::App::postPluginEvent(const std::string& event, const std::vector<std::string>& args) {
    extensions.post(event, args);
}

std::string editor::App::runPluginEvent(const std::string& event, const std::vector<std::string>& args) {
    // editor parts run on the main thread only, where they can answer
    if (isMainThread()) {
        return extensions.run(event, args);
    }
    extensions.post(event, args);
    return "";
}

std::vector<std::string> editor::App::getExportExclusions() const {
    return isMainThread() ? extensions.getExportExclusions() : std::vector<std::string>();
}

std::vector<std::string> editor::App::getPluginPlayRuns() const {
    return extensions.getPlayRuns();
}

void editor::App::cancelPluginPlayRuns() {
    extensions.cancelPlayRuns();
}

std::string editor::App::takePluginPlayStop() {
    return extensions.takePlayStop();
}

std::string editor::App::importPluginAssets() {
    return isMainThread() ? extensions.importForExport() : std::string();
}

void editor::App::saveAllCodeEditors() {
    if (codeEditor) {
        codeEditor->saveAll();
    }
    // logic graphs write their scripts on save
    if (graphEditorWindow) {
        graphEditorWindow->saveAll();
    }
}

void editor::App::registerAlert(std::string title, std::string message) {
    registerAlert(title, message, "");
}

void editor::App::registerAlert(std::string title, std::string message, std::string note) {
    alert.needShow = true;
    alert.title = title;
    alert.message = message;
    alert.note = note;
    alert.type = AlertType::Info;
    alert.onYes = nullptr;
    alert.onNo = nullptr;
    alert.project.clear();
}

void editor::App::registerOutsideAssetsAlert(const std::string& path) {
    registerAlert(
        "File outside the assets directory",
        "Only files inside \"" + project.getAssetsDir().generic_string() + "\" can be used.\n"
        "Move or copy it there and drop it again.",
        project.normalizeToProjectRelative(path).generic_string());
}

void editor::App::registerConfirmAlert(std::string title, std::string message, std::function<void()> onYes, std::function<void()> onNo, bool focusNo) {
    alert.needShow = true;
    alert.title = title;
    alert.message = message;
    alert.note.clear();
    alert.type = AlertType::Confirm;
    alert.onYes = onYes;
    alert.onNo = onNo;
    alert.focusNo = focusNo;
    alert.project.clear();
}

void editor::App::registerThreeButtonAlert(std::string title, std::string message, std::function<void()> onYes, std::function<void()> onNo, std::function<void()> onCancel) {
    alert.needShow = true;
    alert.title = title;
    alert.message = message;
    alert.note.clear();
    alert.type = AlertType::ThreeButton;
    alert.onYes = onYes;
    alert.onNo = onNo;
    alert.onCancel = onCancel;
    alert.project.clear();
}

void editor::App::registerSaveSceneDialog(uint32_t sceneId, std::function<void(bool)> callback) {
    // Add scene to the save dialog queue with callback
    SaveDialogQueueItem item = {SaveDialogType::Scene, sceneId, callback};
    saveDialogQueue.push(item);

    // If this is the only item in the queue, process it immediately
    if (saveDialogQueue.size() == 1 && !saveDialogInProgress && !sceneSaveDialog.isOpen() && !projectSaveDialog.isOpen()) {
        processNextSaveDialog();
    }
    // If queue has more items or another dialog is open, they'll be processed later
}

void editor::App::registerProjectSaveDialog(std::function<void(bool)> callback) {
    // Add project save to the dialog queue with callback
    SaveDialogQueueItem item = {SaveDialogType::Project, 0, callback};  // sceneId is unused for Project saves
    saveDialogQueue.push(item);

    // If this is the only item in the queue, process it immediately
    if (saveDialogQueue.size() == 1 && !saveDialogInProgress && !sceneSaveDialog.isOpen() && !projectSaveDialog.isOpen()) {
        processNextSaveDialog();
    }
    // If queue has more items or another dialog is open, they'll be processed later
}

std::filesystem::path editor::App::getUserCacheBaseDir() {
    // Cache the result to avoid repeated syscalls/env lookups
    static std::filesystem::path cached = []() -> std::filesystem::path {
    #if defined(_WIN32)
        // Ensure COM is initialized for SHGetKnownFolderPath
        // Using COINIT_APARTMENTTHREADED is safe for most GUI apps
        HRESULT hrInit = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
        // hrInit == S_OK means we initialized, RPC_E_CHANGED_MODE means already initialized differently (OK)
        // We don't call CoUninitialize here since we want COM available for the app lifetime

        PWSTR widePath = nullptr;
        if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &widePath)) && widePath) {
            std::filesystem::path p(widePath);
            CoTaskMemFree(widePath);
            return p; // e.g. C:\Users\<you>\AppData\Local
        }
        // Fallback to environment variable
        if (const char* localAppData = std::getenv("LOCALAPPDATA"); localAppData && *localAppData) {
            return std::filesystem::path(localAppData);
        }
        return std::filesystem::temp_directory_path();

    #elif defined(__APPLE__)
        // Conventional macOS cache location: ~/Library/Caches
        const char* home = std::getenv("HOME");
        if (home && *home) {
            return std::filesystem::path(home) / "Library" / "Caches";
        }
        return std::filesystem::temp_directory_path();

    #else
        // Linux / other Unix: XDG Base Dir spec
        // Prefer $XDG_CACHE_HOME, fallback to ~/.cache
        const char* xdg = std::getenv("XDG_CACHE_HOME");
        if (xdg && *xdg) {
            return std::filesystem::path(xdg);
        }
        const char* home = std::getenv("HOME");
        if (home && *home) {
            return std::filesystem::path(home) / ".cache";
        }
        return std::filesystem::temp_directory_path();
    #endif
    }();

    return cached;
}

std::filesystem::path editor::App::getUserShaderCacheDir(){
    // Bump on shader source changes. Generated builds read .sdat files directly
    // without the editor's source signature check. Keep the latest five entries.
    // v125: mesh particle draws reuse the full instance records.
    // v126: vertex shaders can reuse deformed vertices.
    // v127: clustered lighting shares light data across mesh draws.
    // v128: water, reflections, fog lamps and terrain shader files.
    // v129: Clustered Lighting and fog lamps need fewer registers.
    // v130: waters with an adaptive grid, ocean waves and surf.
    // v131: SSR Intensity above 1, fog on a water seen from inside.
    // v132: GTAO and shadow lookups on Direct3D 11, point sprites in flipped passes.
    // v133: ocean waves reflect the horizon without outlines.
    // v134: tall casters keep their shadows under a low directional light.
    // v135: the empty pixels of texts and images write no depth.
    // v136: GPU culling leaves out the instances that cannot shadow the view.
    // v137: the base of a terrain has a blending height.
    return App::getUserCacheBaseDir() / "doriax" / "shaders" / "v137";
}

void editor::App::pushTabNotificationStyle(){
    ImGui::PushStyleColor(ImGuiCol_Tab,        ImVec4(0.22f, 0.30f, 0.40f, 1.00f));
    ImGui::PushStyleColor(ImGuiCol_TabDimmed,   ImVec4(0.22f, 0.30f, 0.40f, 1.00f));
    ImGui::PushStyleColor(ImGuiCol_TabHovered,  ImVec4(0.26f, 0.35f, 0.46f, 1.00f));
}

void editor::App::popTabNotificationStyle(){
    ImGui::PopStyleColor(3);
}

editor::Project* editor::App::getProject(){
    return &project;
}

const editor::Project* editor::App::getProject() const{
    return &project;
}

editor::Properties* editor::App::getPropertiesWindow() const{
    return propertiesWindow;
}

editor::CodeEditor* editor::App::getCodeEditor() const{
    return codeEditor;
}

editor::ImageViewerWindow* editor::App::getImageViewerWindow() const{
    return imageViewerWindow;
}

editor::GraphEditorWindow* editor::App::getGraphEditorWindow() const{
    return graphEditorWindow;
}

editor::SpriteSheetWindow* editor::App::getSpriteSheetWindow() const{
    return spriteSheetWindow;
}

editor::ResourcesWindow* editor::App::getResourcesWindow() const{
    return resourcesWindow;
}

bool editor::App::popSaveDialogQueueItem() {
    if (saveDialogQueue.empty()) {
        Out::warning("Attempted to pop an empty save dialog queue.");
        return false;
    }

    saveDialogQueue.pop();
    return true;
}

editor::AnimationWindow* editor::App::getAnimationWindow() const{
    return animationWindow;
}

editor::TerrainEditWindow* editor::App::getTerrainEditWindow() const{
    return terrainEditWindow;
}

editor::ExtensionManager& editor::App::getExtensions(){
    return extensions;
}

editor::TilemapEditWindow* editor::App::getTilemapEditWindow() const{
    return tilemapEditWindow;
}

editor::Structure* editor::App::getStructureWindow() const{
    return structureWindow;
}

editor::AiChatWindow* editor::App::getAiChatWindow() const{
    return aiChatWindow;
}

editor::ai::McpServer* editor::App::getMcpServer() const{
    return mcpServer;
}

editor::DebugAdapterServer* editor::App::getDebugAdapterServer() const{
    return debugAdapterServer;
}

void editor::App::openEditorSettings(EditorSettingsWindow::Tab tab, bool expandAiChat){
    editorSettingsWindow.open(&project, tab, expandAiChat);
}

void editor::App::processNextSaveDialog() {
    // Check if there's anything to process and no dialogs are currently open
    if (saveDialogInProgress || saveDialogQueue.empty() || sceneSaveDialog.isOpen() || projectSaveDialog.isOpen()) {
        return;
    }

    // Get the next item from the queue
    SaveDialogQueueItem item = saveDialogQueue.front();
    // Store the callback to use it later
    std::function<void(bool)> completionCallback = item.callback;

    if (item.type == SaveDialogType::Scene) {
        // Process scene save dialog
        uint32_t sceneId = item.sceneId;
        SceneProject* sceneProject = project.getScene(sceneId);
        if (!sceneProject) {
            // Invalid scene, remove from queue and try next item
            popSaveDialogQueueItem();
            if (completionCallback) {
                completionCallback(false);
            }
            processNextSaveDialog();
            return;
        }

        // Set default filename
        std::string defaultName = sceneProject->name + ".scene";
        fs::path initialDirectory = project.getProjectPath();
        if (resourcesWindow) {
            fs::path resourcesPath = resourcesWindow->getCurrentPath();
            if (!resourcesPath.empty()) {
                initialDirectory = resourcesPath;
            }
        }

        saveDialogInProgress = true;

        // Open dialog for the current scene
        sceneSaveDialog.open(
            project.getProjectPath(),
            initialDirectory,
            defaultName,
            // Save callback
            [this, sceneId, completionCallback](const fs::path& fullPath) {
                bool saveStarted = false;
                SceneProject* sceneProject = project.getScene(sceneId);
                if (sceneProject) {
                    // Project validates the external path before creating directories
                    // or changing the scene's persisted filepath.
                    saveStarted = true;
                    project.saveSceneToPathAsync(sceneId, fullPath, [this, completionCallback](bool success) {
                        saveDialogInProgress = false;
                        popSaveDialogQueueItem();

                        if (completionCallback) {
                            completionCallback(success);
                        }

                        processNextSaveDialog();
                    });
                }

                if (!saveStarted) {
                    saveDialogInProgress = false;
                    popSaveDialogQueueItem();
                    if (completionCallback) {
                        completionCallback(false);
                    }
                    processNextSaveDialog();
                }
            },
            // Cancel callback
            [this, completionCallback]() {
                // Remove the current item from the queue without saving
                saveDialogInProgress = false;
                popSaveDialogQueueItem();

                if (completionCallback) {
                    completionCallback(false);
                }

                // Process the next item if available
                processNextSaveDialog();
            },
            [this, sceneId](const fs::path& fullPath) {
                const SceneProject* owner = project.findOtherSceneUsingFile(fullPath, sceneId);
                return owner ? owner->name : std::string();
            }
        );
    }
    else if (item.type == SaveDialogType::Project) {
        // Process project save dialog
        std::string defaultName = project.getName();
        if (defaultName.empty()) {
            defaultName = "MyProject";
        }

        saveDialogInProgress = true;

        projectSaveDialog.open(
            defaultName,
            // Save callback
            [this, completionCallback](const std::string& projectName, const fs::path& projectPath) {
                // Set the project name if provided
                if (!projectName.empty()) {
                    project.setName(projectName);
                }

                // Save the project to the selected path
                const bool saved = project.saveProjectToPath(projectPath);
                if (!saved) registerAlert("Save Failed", "The project could not be saved. Check its directory and try again.");

                // Remove this item from the queue
                saveDialogInProgress = false;
                popSaveDialogQueueItem();

                // Execute the completion callback if provided
                if (completionCallback) {
                    completionCallback(saved);
                }

                // Process the next item if available
                processNextSaveDialog();
            },
            // Cancel callback
            [this, completionCallback]() {
                // Remove the current item from the queue without saving
                saveDialogInProgress = false;
                popSaveDialogQueueItem();

                if (completionCallback) {
                    completionCallback(false);
                }

                // Process the next item if available
                processNextSaveDialog();
            }
        );
    }
}

void editor::App::processMainThreadTasks() {
    if (projectLoading) return;

    std::queue<std::function<void()>> tasks;
    {
        std::lock_guard<std::mutex> lock(mainThreadTaskMutex);
        std::swap(tasks, mainThreadTasks);
    }

    while (!tasks.empty()) {
        auto task = std::move(tasks.front());
        tasks.pop();
        if (task) task();
    }
}

bool editor::App::isMainThread() const {
    return std::this_thread::get_id() == mainThreadId;
}

void editor::App::initializeSettings() {
    AppSettings::initialize();

    // Next to settings.yaml, where a user can find it to report a crash.
    const std::filesystem::path logFile = AppSettings::getConfigDirectory() / "editor.log";
    Out::setLogFile(logFile);
    CrashHandler::install(logFile);

    applyPanelVisibilitySettings();
}

void editor::App::applyPanelVisibilitySettings() {
    const PanelVisibilitySettings visibility = AppSettings::getPanelVisibility();
    structureWindow->setOpen(visibility.structure);
    propertiesWindow->setOpen(visibility.properties);
    resourcesWindow->setOpen(visibility.resources);
    outputWindow->setOpen(visibility.output);
    animationWindow->setOpen(visibility.animation);
    terrainEditWindow->setOpen(visibility.terrain);
    tilemapEditWindow->setOpen(visibility.tilemap);
    aiChatWindow->setOpen(visibility.aiChat);
}

void editor::App::persistPanelVisibilitySettings() {
    PanelVisibilitySettings visibility;
    visibility.structure = structureWindow->isOpen();
    visibility.properties = propertiesWindow->isOpen();
    visibility.resources = resourcesWindow->isOpen();
    visibility.output = outputWindow->isOpen();
    visibility.animation = animationWindow->isOpen();
    visibility.terrain = terrainEditWindow->isOpen();
    visibility.tilemap = tilemapEditWindow->isOpen();
    visibility.aiChat = aiChatWindow->isOpen();

    if (visibility != AppSettings::getPanelVisibility()) {
        AppSettings::setPanelVisibility(visibility);
    }
}

int editor::App::getInitialWindowWidth(float uiScale) const {
    return scaleSavedWindowSize(AppSettings::getWindowWidth(), uiScale);
}

int editor::App::getInitialWindowHeight(float uiScale) const {
    return scaleSavedWindowSize(AppSettings::getWindowHeight(), uiScale);
}

bool editor::App::getInitialWindowMaximized() const {
    return AppSettings::getIsMaximized();
}

void editor::App::saveWindowSettings(int width, int height, bool maximized, float uiScale) {
    AppSettings::setWindowWidth(width);
    AppSettings::setWindowHeight(height);
    AppSettings::setIsMaximized(maximized);
    AppSettings::setWindowUiScale(sanitizeUiScale(uiScale));
    // The ini is written at the scale the layout has held all session, not the
    // monitor scale above, which is read fresh and may have changed since.
    if (layoutScaleApplied) {
        AppSettings::setLayoutUiScale(sanitizeLayoutScale(layoutUiScale));
    }
    AppSettings::saveSettings();
}

void editor::App::exit() {
    // Native close requests can arrive while idle. Draw any resulting prompt.
    requestRedraw();
    // Native close events also arrive while the export pumps its dialog.
    // Cancel first. A subsequent close follows the normal unsaved-work checks.
    if (preparingExport || exportWindow.isRunning()) {
        exportWindow.cancel();
        return;
    }
    if (openingScene) {
        // Check unsaved tabs after the loading pump returns.
        enqueueMainThreadTask([this]() { exit(); });
        return;
    }
    if (projectLoading) {
        Backend::closeWindow();
        return;
    }

    if (exportWindow.dismissProgress()) return;

    // Check if any modal popup is currently open (including ComponentAddDialog, ScriptCreateDialog, etc.)
    ImGuiWindow* modal = ImGui::GetTopMostAndVisiblePopupModal();
    if (modal != nullptr) {
        // A modal is open - close it first
        ImGui::CloseCurrentPopup();
        return;  // Don't proceed with exit yet, user needs to click close again
    }

    // Also check if the scene save dialog is specifically open
    if (sceneSaveDialog.isOpen()) {
        sceneSaveDialog.close();
        return;
    }

    if (project.isAnySceneSaving()) {
        registerAlert("Saving Scene", "Wait for the current scene save to finish before exiting.");
        return;
    }

    if (project.hasScenesUnsavedChanges() || codeEditor->hasUnsavedChanges() || graphEditorWindow->hasUnsavedChanges() || project.isTempUnsavedProject()) {
        registerThreeButtonAlert(
            "Unsaved Changes",
            "There are unsaved changes. Do you want to save them before exiting?",
            [this]() {
                // No agent edit may land after the save; a failed save brings the server back
                mcpServer->shutdown();
                debugAdapterServer->shutdown();
                saveAllFunc([this](bool success) {
                    if (success) {
                        closeWindow();
                    } else if (!instanceEnabled) {
                        mcpServer->applySettings(AppSettings::getMcpSettings());
                        const DebugAdapterSettings adapter = AppSettings::getDebugAdapterSettings();
                        debugAdapterServer->apply(adapter.enabled, adapter.port);
                    }
                });
            },
            [this]() {
                // No callback - just exit without saving
                closeWindow();
            },
            []() {
                // Cancel callback - do nothing, just close the dialog
            }
        );
    } else {
        // No unsaved changes, proceed with exit
        closeWindow();
    }
}

void editor::App::closeWindow(){
    // Agents must not change the project while it closes
    mcpServer->shutdown();
    debugAdapterServer->shutdown();

    // A moved camera, a different selected scene and a changed terrain brush live
    // only in the model until this runs, and nothing else asks for it. Also flushes
    // a tab reorder still sitting in captureTabOrder()'s debounce.
    if (!benchmarkEnabled && !instanceEnabled) {
        project.saveWorkspaceFile();
        tabsOrderDirty = false;
    }

    // Stop all playing scenes before shutdown to properly cleanup script instances
    for (auto& sceneProject : project.getScenes()) {
        if (sceneProject.playState == ScenePlayState::PLAYING || 
            sceneProject.playState == ScenePlayState::PAUSED ||
            sceneProject.playState == ScenePlayState::LOADING) {
            project.stop(sceneProject.id);
        }
    }

    project.waitForPlaySessionToFinish();
    // closed scenes take the renames of that Play
    project.applyPendingRenames();
    project.stopDebug();
    project.getDebugger().waitForEnd();

    project.clearTrash();

    editor::ShaderBuilder::requestShutdown();
    Backend::closeWindow();
}
