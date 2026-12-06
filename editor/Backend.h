// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#pragma once

#include "App.h"
#include "PlatformMenu.h"
#include "System.h"

#include <algorithm>

namespace doriax::editor{

    class Backend{
        private:
            static std::string title;

            static inline bool capturedBoundsActive = false;
            static inline ImVec2 capturedBoundsMin;
            static inline ImVec2 capturedBoundsMax;
            static inline ImGuiID capturedViewport = 0;
            static inline double capturedOverflowX = 0.0;
            static inline double capturedOverflowY = 0.0;
            static inline ImVec2 gameMousePos;
            static inline bool gameMousePosSet = false;
            static inline bool gameViewFocused = false;

        public:
            static int init(int argc, char **argv);

            static App& getApp();

            static void disableMouseCursor();
            static void enableMouseCursor();
            static void setMouseMode(MouseMode mode);
            // Temporarily hands the OS cursor back to the editor (visible + free) while a
            // play session is paused or loading, without discarding the game's requested
            // mouse mode. The mode is reapplied when the suspension is lifted (resume).
            // Driven from the main loop, also while a captured game view lacks focus.
            static void setMouseControlSuspended(bool suspended);
            static void setGameCursorInSceneRect(bool inSceneRect);

            // keeps a captured cursor inside the focused game view
            static void setCapturedMouseBounds(ImVec2 pos, ImVec2 size, ImGuiID viewport){
                capturedBoundsMin = pos;
                capturedBoundsMax = ImVec2(pos.x + size.x, pos.y + size.y);
                capturedViewport = viewport;
                capturedBoundsActive = size.x > 2.0f && size.y > 2.0f;
            }
            // the viewport a captured cursor stays in, 0 when none
            static ImGuiID getCapturedMouseViewport(){ return capturedBoundsActive ? capturedViewport : 0; }
            static void clearCapturedMouseBounds(){ capturedBoundsActive = false; }
            // resumes the game's last position, else starts at the cursor
            static void seedCapturedMouse(double x, double y){
                capturedOverflowX = gameMousePosSet ? capturedBoundsMin.x + gameMousePos.x - x : 0.0;
                capturedOverflowY = gameMousePosSet ? capturedBoundsMin.y + gameMousePos.y - y : 0.0;
            }
            static void clampCapturedMouse(double& x, double& y){
                if (!capturedBoundsActive) return;
                // one pixel in, so it still hovers the viewport
                const double cx = std::clamp(x, (double)capturedBoundsMin.x + 1.0, (double)capturedBoundsMax.x - 1.0);
                const double cy = std::clamp(y, (double)capturedBoundsMin.y + 1.0, (double)capturedBoundsMax.y - 1.0);
                capturedOverflowX += x - cx;
                capturedOverflowY += y - cy;
                x = cx;
                y = cy;
            }
            // motion held back at the edge, in io.MousePos units
            static ImVec2 getCapturedMouseOverflow(){
                return ImVec2((float)capturedOverflowX, (float)capturedOverflowY);
            }
            // relative to the game view, which may move
            static void setGameMousePos(ImVec2 pos){ gameMousePos = pos; gameMousePosSet = true; }
            static void clearGameMousePos(){ gameMousePosSet = false; }

            // the game view had focus on the last drawn frame
            static void setGameViewFocused(bool focused){ gameViewFocused = focused; }
            static bool isGameViewFocused(){ return gameViewFocused; }

            static void closeWindow();

            // True when the windowing platform can't reposition OS windows at runtime
            // (Wayland). In that case toggling multi-viewport needs an app restart to
            // take effect, since the backend is chosen at startup from the saved setting.
            static bool isRunningOnWayland();

            static ImVec2 sceneRenderScale(ImVec2 framebufferScale, float dpiScale);

            // Installs or updates the application menu. A positive result reserves
            // that much client space, a negative result means the menu lives in the
            // non-client area, and zero asks App to render its ImGui fallback.
            static float setMainMenu(const PlatformMenuModel& menu, PlatformMenuCallback callback);

            static ImTextureID getImGuiTexture(TextureRender* texture);

            // Vulkan and Metal keep the device and drawable in the backend,
            // GL uses System's defaults
            #if defined(SOKOL_VULKAN) || defined(SOKOL_METAL)
            static sg_environment getSokolEnvironment();
            static sg_swapchain getSokolSwapchain();
            #endif

            static void updateWindowTitle(const std::string& projectName);

            static void* getNFDWindowHandle();
    };

}

