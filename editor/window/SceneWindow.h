// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#pragma once

#include "imgui.h"
#include "imgui_internal.h"
#include "Project.h"
#include "object/Camera.h"
#include "command/CommandHandle.h"
#include "command/type/ScenePropertyCmd.h"
#include "command/type/PropertyCmd.h"
#include "render/gizmo/ViewportGizmo.h"
#include "util/UIUtils.h"
#include "window/dialog/SpriteFromImagesDialog.h"
#include <unordered_map>
#include <set>

namespace doriax::editor {

    class CreateEntityCmd;

    enum class ScenePropertyType {
        CHECKBOX,
        DRAG_FLOAT,
        SLIDER_FLOAT,
        COLOR_RGB,
        COLOR_RGBA,
        COMBO
    };

    class SceneWindow {
    private:
        Project* project;
        bool windowFocused;

        bool mouseLeftDown = false;
        uint32_t mouseLeftSceneId = NULL_PROJECT_SCENE; // where the drag began
        bool mouseLeftOnSelection = false; // pressed inside the 2D selection box
        Vector2 mouseLeftStartPos;
        Vector2 mouseLeftDragPos;
        bool mouseLeftDraggedInside;

        std::map<uint32_t, bool> draggingMouse;
        std::map<uint32_t, bool> suppressLeftMouseUntilRelease;
        std::map<uint32_t, bool> subSelectionClickConsumesRelease;
        std::map<uint32_t, bool> resyncLookDelta;
        std::map<uint32_t, bool> lookActive;
        std::map<uint32_t, ImVec2> lookReturnPos;
        std::map<uint32_t, bool> focusCanvasOnNextFrame;
        // the child window each scene draws its view in
        std::map<uint32_t, ImGuiID> canvasWindowId;

        uint32_t fullscreenSceneId = NULL_PROJECT_SCENE;
        double fullscreenStartTime = 0.0;
        bool fullscreenBarVisible = false;
        // last valid pointer position in full screen
        ImVec2 fullscreenMousePos = ImVec2(0, 0);
        double fullscreenMouseTime = 0.0;

        // Engine keys sent down during play but not yet released, and the
        // scene the play session belongs to. Engine Input state is static,
        // so a missed key-up would stay pressed into the next play session.
        std::set<int> playPressedKeys;
        uint32_t playKeysSceneId = NULL_PROJECT_SCENE;
        // released when no view takes them in a frame
        bool playKeysClaimed = false;

        // Same for mouse buttons, which stop being forwarded as soon as the
        // pointer leaves the viewport, well before the button comes up.
        std::set<int> playPressedMouseButtons;
        uint32_t playMouseSceneId = NULL_PROJECT_SCENE;
        uint32_t playMouseInsideId = NULL_PROJECT_SCENE; // scene that got the mouse enter
        bool playMouseClaimed = false;
        ImVec2 playMousePos = ImVec2(0, 0);

        // last frame the play view had focus
        std::map<uint32_t, int> playFocusFrame;

        std::map<uint32_t, int> width;
        std::map<uint32_t, int> height;
        std::map<uint32_t, ImVec2> panelSize;
        std::map<uint32_t, ImVec2> framebufferScale;
        std::map<uint32_t, float> canvasDpiScale;

        std::map<uint32_t, bool> hasNotification;

        // Entity children hidden below a collapsed Structure node select an ancestor
        // when picked in the viewport. Each maps to its nearest collapsed ancestor.
        std::unordered_map<uint32_t, std::unordered_map<Entity, Entity>> structureSelectionParents;

        std::vector<uint32_t> closeSceneQueue;
        // closed while it ran or was saved
        uint32_t closeWhenStopped = NULL_PROJECT_SCENE;

        void handleCloseScene(uint32_t sceneId);
        void closeSceneInternal(uint32_t sceneId);
        // true while its view has the keyboard
        bool showCanvas(SceneProject& sceneProject, bool& gameCursorInSceneRect);
        void showFullscreenCanvas(SceneProject& sceneProject, bool& gameCursorInSceneRect);
        void showFullscreenBar(SceneProject& sceneProject, bool captured);
        void drawPlayAspectButton();
        ImVec2 fitPlayAspect(const ImVec2& panel) const;
        void exitFullscreen();
        void sceneEventHandler(SceneProject* sceneProject);
        void forwardPlayKeyboardInput(ImGuiIO& io, int mods);
        void releasePlayKeys(int mods);
        void releasePlayMouseButtons(int mods);
        void endLook(uint32_t sceneId);
        void handleResourceFileDragDrop(SceneProject* sceneProject);

        SpriteFromImagesDialog spriteFromImagesDialog;

        // images dropped on a 2D scene, before their sheet
        void openSpriteFromImages(SceneProject* sceneProject, const std::vector<std::string>& files, const Vector3& position);
        // the sheet, its sprite and its animation
        void createSpriteFromImages(uint32_t sceneId, const Vector3& position, const SpriteFromImagesDialog::Result& result);
        // every frame of a sheet; null when it cannot be packed
        CreateEntityCmd* createSheetSprite(SceneProject* sceneProject, const std::string& sheetPath, const Vector3& position);
        Vector3 getModelDropPosition(SceneProject* sceneProject, float x, float y, Entity hitEntity);
        void handleTileRectDragDrop(SceneProject* sceneProject);
        bool handleViewportGizmoClick(SceneProject* sceneProject, float canvasX, float canvasY, int canvasWidth, int canvasHeight);
        void snapCameraToDirection(Camera* camera, const Vector3& direction);
        void focusSceneWindow(const SceneProject& sceneProject) const;
        void requestOpenParentScene(uint32_t childSceneId, uint32_t parentSceneId);
        void drawParentSceneButton(const SceneProject& sceneProject);
        std::string getWindowTitle(const SceneProject& sceneProject) const;
        Entity resolveStructureSelection(uint32_t viewportSceneId, uint32_t sceneId, Entity entity) const;
        Entity findSelectableBone(const SceneProject* sceneProject, float x, float y) const;
        Entity findSelectableObjectByRay(uint32_t sceneId, float x, float y, uint32_t* outSceneId = nullptr, bool precise = false, int* outInstance = nullptr);
        bool selectObjectByRay(uint32_t sceneId, float x, float y, bool shiftPressed, bool precise = false);
        ImVec2 canvasFramebufferScale(uint32_t sceneId) const;
        ImVec2 canvasEngineScale(uint32_t sceneId) const;
        float canvasDpi(uint32_t sceneId) const;
        void toEngineCanvas(uint32_t sceneId, float& x, float& y) const;
        void toEditorCanvas(const SceneProject* sceneProject, float& x, float& y) const;
        ImVec2 getEditorCanvasSize(const SceneProject* sceneProject) const;

    public:
        SceneWindow(Project* project);

        void show();
        bool isFocused() const;
        void resetProjectState();
        void clearSceneState(uint32_t sceneId);
        void requestPlayFocus(uint32_t sceneId);
        void toggleFullscreen(uint32_t sceneId);
        bool isFullscreen() const;
        bool hasPlayKeys() const;
        void beginStructureVisibilityUpdate(uint32_t sceneId);
        void setStructureSelectionParent(uint32_t sceneId, Entity entity, Entity selectionParent);

        // Each entity comes with its scene: the one in view or an inline child that shares it
        void focusOnEntities(SceneProject* sceneProject, const std::vector<std::pair<Scene*, Entity>>& entities);
        bool viewThroughCamera(uint32_t sceneId, Entity cameraEntity);
        void stopViewingCamera(uint32_t sceneId);

        int getWidth(uint32_t sceneId) const;
        int getHeight(uint32_t sceneId) const;
        float getOverlayScale(uint32_t sceneId) const;
        // Sizes a scene's view for play or for editing, before the layout that shows it
        void sizeView(uint32_t sceneId, bool playView);

        template<typename T>
        void drawSceneProperty(SceneProject* sceneProject, const std::string& propertyName, const char* label, ScenePropertyType inputType, float minValue = 0.0f, float maxValue = 1.0f, float col2Size = -1.0f) {
            T value = doriax::editor::Catalog::getSceneProperty<T>(sceneProject->scene, propertyName);
            bool changed = false;

            Command* cmd = nullptr;

            ImGui::TableNextRow();
            ImGui::TableSetColumnIndex(0);
            ImGui::Text("%s", label);
            ImGui::TableSetColumnIndex(1);

            switch (inputType) {
                case ScenePropertyType::CHECKBOX:
                    if constexpr (std::is_same_v<T, bool>) {
                        changed = ImGui::Checkbox(("##" + propertyName).c_str(), &value);
                    }
                    break;
                case ScenePropertyType::DRAG_FLOAT:
                    if constexpr (std::is_same_v<T, float>) {
                        changed = UIUtils::dragFloat(("##" + propertyName).c_str(), &value, 0.01f);
                    } else if constexpr (std::is_same_v<T, Vector3>) {
                        changed = UIUtils::dragFloat3(("##" + propertyName).c_str(), (float*)&value.x);
                    } else if constexpr (std::is_same_v<T, Vector4>) {
                        changed = UIUtils::dragFloat4(("##" + propertyName).c_str(), (float*)&value.x);
                    }
                    break;
                case ScenePropertyType::SLIDER_FLOAT:
                    if constexpr (std::is_same_v<T, float>) {
                        ImGui::SetNextItemWidth(-1);
                        changed = UIUtils::sliderFloat(("##" + propertyName).c_str(), &value, minValue, maxValue);
                    }
                    break;
                case ScenePropertyType::COLOR_RGB:
                    if constexpr (std::is_same_v<T, Vector3>) {
                        changed = ImGui::ColorEdit3(("##" + propertyName).c_str(), (float*)&value.x, UIUtils::colorSwatchFlags);
                    }
                    break;
                case ScenePropertyType::COLOR_RGBA:
                    if constexpr (std::is_same_v<T, Vector4>) {
                        changed = ImGui::ColorEdit4(("##" + propertyName).c_str(), (float*)&value.x, UIUtils::colorSwatchFlags);
                    }
                    break;
                case ScenePropertyType::COMBO:
                    if constexpr (std::is_same_v<T, LightState>) {
                        const char* lightStateNames[] = { "Off", "On", "Auto" };
                        int currentItem = static_cast<int>(value);
                        changed = ImGui::Combo(("##" + propertyName).c_str(), &currentItem, lightStateNames, IM_ARRAYSIZE(lightStateNames));
                        if (changed) {
                            value = static_cast<LightState>(currentItem);
                        }
                    }
                    break;
            }

            if (changed) {
                cmd = new ScenePropertyCmd<T>(project, sceneProject->id, propertyName, value);
                CommandHandle::get(sceneProject->id)->addCommand(cmd);
            }

            if (ImGui::IsItemDeactivatedAfterEdit()) {
                if (cmd){
                    editor::Command::seal(cmd);
                    cmd = nullptr;
                }
            }
        }
    };
}
