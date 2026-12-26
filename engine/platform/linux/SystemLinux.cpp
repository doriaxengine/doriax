// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#include "SystemLinux.h"

#include "DesktopPaths.h"
#include "LinuxInputRouter.h"
#include "WindowLinux.h"

#include <cstdlib>

#if defined(SOKOL_VULKAN)
#include "VulkanContext.h"
#endif

using namespace doriax;

SystemLinux::SystemLinux(LinuxInputRouter* router) : router(router) {
#ifndef DORIAX_ASSET_PATH
    std::error_code error;
    DesktopPaths::enterContentFolder(std::filesystem::read_symlink("/proc/self/exe", error));
#endif
}

int SystemLinux::getScreenWidth() {
    return WindowLinux::getWidth();
}

int SystemLinux::getScreenHeight() {
    return WindowLinux::getHeight();
}

int SystemLinux::getSampleCount() {
    return 1;
}

#if defined(SOKOL_VULKAN)
sg_environment SystemLinux::getSokolEnvironment() {
    return VulkanContext::environment();
}

sg_swapchain SystemLinux::getSokolSwapchain() {
    return VulkanContext::swapchain();
}
#endif

bool SystemLinux::isFullscreen() {
    return WindowLinux::isFullscreen();
}

void SystemLinux::requestFullscreen() {
    WindowLinux::requestFullscreen();
}

void SystemLinux::exitFullscreen() {
    WindowLinux::exitFullscreen();
}

bool SystemLinux::isWindowMaximized() {
    return WindowLinux::isMaximized();
}

void SystemLinux::maximizeWindow() {
    WindowLinux::maximize();
}

void SystemLinux::restoreWindow() {
    WindowLinux::restore();
}

void SystemLinux::setWindowSize(int width, int height) {
    WindowLinux::setSize(width, height);
}

bool SystemLinux::isWindowResizable() {
    return WindowLinux::isResizable();
}

void SystemLinux::setWindowResizable(bool resizable) {
    WindowLinux::setResizable(resizable);
}

void SystemLinux::setWindowTitle(const std::string& title) {
    WindowLinux::setTitle(title);
}

void SystemLinux::setClipboardText(const std::string& text) {
    WindowLinux::setClipboardText(text);
}

std::string SystemLinux::getClipboardText() {
    return WindowLinux::getClipboardText();
}

void SystemLinux::quit() {
    WindowLinux::quit();
}

void SystemLinux::setMouseCursor(CursorType type) {
    WindowLinux::setMouseCursor(type);
}

void SystemLinux::setMouseMode(MouseMode mode) {
    WindowLinux::setMouseMode(mode);
}

void SystemLinux::setMousePosition(float x, float y) {
    // The window warps the pointer; the router owns the position the engine
    // sees, which reports no motion of its own while captured.
    if (router) router->setMousePosition(x, y);
    WindowLinux::setMousePosition(x, y);
}

// An exported game ships its assets next to the executable, where the relative
// default is right. Running a project from outside the editor leaves the
// assets in the project directory instead, so the editor bakes absolute paths
// in through these macros (see Generator::getPlatformCMakeConfig).
std::string SystemLinux::getAssetPath() {
#ifdef DORIAX_ASSET_PATH
    return DORIAX_ASSET_PATH;
#else
    return "assets";
#endif
}

std::string SystemLinux::getUserDataPath() {
#ifdef DORIAX_USER_DATA_PATH
    return DORIAX_USER_DATA_PATH;
#else
    static const std::string path = [] {
        const char* data = std::getenv("XDG_DATA_HOME");
        const char* home = std::getenv("HOME");
        // a relative one is ignored, as in the XDG specification
        if (data && *data == '/') return DesktopPaths::makeUserDataFolder(data);
        return DesktopPaths::makeUserDataFolder(home && *home ? std::string(home) + "/.local/share" : "");
    }();
    return path;
#endif
}

std::string SystemLinux::getLuaPath() {
#ifdef DORIAX_LUA_PATH
    return DORIAX_LUA_PATH;
#else
    return "lua";
#endif
}

std::string SystemLinux::getShaderPath() {
#ifdef DORIAX_SHADER_PATH
    return DORIAX_SHADER_PATH;
#else
    return System::getShaderPath();
#endif
}

std::string SystemLinux::getImportPath() {
#ifdef DORIAX_IMPORT_PATH
    return DORIAX_IMPORT_PATH;
#else
    return System::getImportPath();
#endif
}
