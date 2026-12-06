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
            static inline ImVec2 capturedBoundsMin{0.0f, 0.0f};
            static inline ImVec2 capturedBoundsMax{0.0f, 0.0f};
            static inline double capturedOverflowX = 0.0;
            static inline double capturedOverflowY = 0.0;
            static inline bool gameViewFocused = false;
            static inline bool appFocused = true;

        public:
            static int init(int argc, char **argv);

            static App& getApp();

            static void disableMouseCursor();
            static void enableMouseCursor();
            static void setMouseMode(MouseMode mode);
            // Temporarily hands the OS cursor back to the editor (visible + free) while a
            // play session is paused or loading, without discarding the game's requested
            // mouse mode. The mode is reapplied when the suspension is lifted (resume).
            // Driven from the main loop. Window focus is intentionally not a factor here:
            // Platform backends release a captured cursor on focus loss.
            static void setMouseControlSuspended(bool suspended);
            static void setGameCursorInSceneRect(bool inSceneRect);

            // While the game holds a captured cursor, the hidden virtual cursor is kept inside
            // the viewport that owns it, so a click can't land on (and focus) another panel.
            // SceneWindow sets the rect every frame it forwards input to the game;
            // EditorFrame clears it before drawing, so a viewport that stops claiming it frees the cursor.
            // Motion past the edge is not lost: it builds up in the overflow, which SceneWindow
            // adds back to the position it sends the game, so mouse-look keeps turning.
            static void setCapturedMouseBounds(ImVec2 min, ImVec2 max){
                capturedBoundsMin = min;
                capturedBoundsMax = max;
                capturedBoundsActive = max.x > min.x + 2.0f && max.y > min.y + 2.0f;
            }
            static void clearCapturedMouseBounds(){ capturedBoundsActive = false; }
            static void resetCapturedMouseOverflow(){ capturedOverflowX = capturedOverflowY = 0.0; }
            static void clampCapturedMouse(double& x, double& y){
                if (!capturedBoundsActive) return;
                // one pixel inside, so the clamped position still hit-tests as the viewport
                const double cx = std::clamp(x, (double)capturedBoundsMin.x + 1.0, (double)capturedBoundsMax.x - 1.0);
                const double cy = std::clamp(y, (double)capturedBoundsMin.y + 1.0, (double)capturedBoundsMax.y - 1.0);
                capturedOverflowX += x - cx;
                capturedOverflowY += y - cy;
                x = cx;
                y = cy;
            }
            // Total motion the clamp has held back, in the same units as io.MousePos
            static ImVec2 getCapturedMouseOverflow(){
                return ImVec2((float)capturedOverflowX, (float)capturedOverflowY);
            }

            // Whether the playing game viewport held ImGui focus on the last drawn frame.
            // Clicking another panel (or hiding the viewport tab) gives the cursor back to
            // the editor; clicking the viewport again reapplies the game's mouse mode.
            static void setGameViewFocused(bool focused){ gameViewFocused = focused; }
            static bool isGameViewFocused(){ return gameViewFocused; }

            // OS focus of the editor window. ImGui keeps its window focus across Alt-Tab,
            // so the game view checks this too: an unfocused editor gives the game no mouse.
            static void setAppFocused(bool focused){ appFocused = focused; }
            static bool isAppFocused(){ return appFocused; }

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

