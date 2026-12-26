// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#include "SystemWin.h"

#include "DesktopPaths.h"
#include "WinInputRouter.h"
#include "WindowWin.h"

#include <cstdlib>
#include <cstring>

#if defined(SOKOL_VULKAN)
#include "VulkanContext.h"
#elif defined(SOKOL_D3D11)
#include "D3D11Context.h"
#endif

using namespace doriax;

namespace {

    // Holds the clipboard, as scripts start before the game has its window
    HWND clipboardOwner() {
        static HWND owner = CreateWindowExW(0, L"STATIC", nullptr, 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, nullptr, nullptr);
        return owner;
    }

    // Clipboard viewers and histories hold it for a moment after each change
    bool openClipboard() {
        for (int attempt = 0; attempt < 10; attempt++) {
            if (OpenClipboard(clipboardOwner())) return true;
            Sleep(5);
        }
        return false;
    }

    std::filesystem::path executablePath() {
        std::wstring path(MAX_PATH, L'\0');
        DWORD length = 0;
        while ((length = GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()))) == path.size())
            path.resize(path.size() * 2);
        path.resize(length);
        return path;
    }

}

SystemWin::SystemWin(WinInputRouter* router) : router(router) {
#ifndef DORIAX_ASSET_PATH
    DesktopPaths::enterContentFolder(executablePath());
#endif
}

int SystemWin::getScreenWidth() {
    return WindowWin::getClientWidth();
}

int SystemWin::getScreenHeight() {
    return WindowWin::getClientHeight();
}

int SystemWin::getSampleCount() {
    return 1;
}

#if defined(SOKOL_VULKAN)
sg_environment SystemWin::getSokolEnvironment() {
    return VulkanContext::environment();
}

sg_swapchain SystemWin::getSokolSwapchain() {
    return VulkanContext::swapchain();
}
#elif defined(SOKOL_D3D11)
sg_environment SystemWin::getSokolEnvironment() {
    return D3D11Context::environment();
}

sg_swapchain SystemWin::getSokolSwapchain() {
    return D3D11Context::swapchain();
}
#endif

bool SystemWin::isFullscreen() {
    return WindowWin::isFullscreen();
}

void SystemWin::requestFullscreen() {
    WindowWin::requestFullscreen();
}

void SystemWin::exitFullscreen() {
    WindowWin::exitFullscreen();
}

bool SystemWin::isWindowMaximized() {
    return WindowWin::isMaximized();
}

void SystemWin::maximizeWindow() {
    WindowWin::maximize();
}

void SystemWin::restoreWindow() {
    WindowWin::restore();
}

void SystemWin::setWindowSize(int width, int height) {
    WindowWin::setSize(width, height);
}

bool SystemWin::isWindowResizable() {
    return WindowWin::isResizable();
}

void SystemWin::setWindowResizable(bool resizable) {
    WindowWin::setResizable(resizable);
}

void SystemWin::setWindowTitle(const std::string& title) {
    WindowWin::setTitle(title);
}

void SystemWin::setClipboardText(const std::string& text) {
    // other programs expect CRLF
    std::string lines;
    for (char c : text) {
        if (c == '\n') lines += '\r';
        if (c != '\r') lines += c;
    }
    const std::wstring wide = winUtf8ToWide(lines);

    if (!openClipboard()) return;
    EmptyClipboard();
    const size_t size = (wide.size() + 1) * sizeof(wchar_t);
    if (HGLOBAL memory = GlobalAlloc(GMEM_MOVEABLE, size)) {
        void* data = GlobalLock(memory);
        if (data) {
            std::memcpy(data, wide.c_str(), size);
            GlobalUnlock(memory);
        }
        // the clipboard owns it from here
        if (!data || !SetClipboardData(CF_UNICODETEXT, memory)) GlobalFree(memory);
    }
    CloseClipboard();
}

std::string SystemWin::getClipboardText() {
    if (!openClipboard()) return "";

    std::string text;
    if (HANDLE memory = GetClipboardData(CF_UNICODETEXT)) {
        if (const wchar_t* data = static_cast<const wchar_t*>(GlobalLock(memory))) {
            const int size = WideCharToMultiByte(CP_UTF8, 0, data, -1, nullptr, 0, nullptr, nullptr);
            if (size > 1) {
                text.resize(size - 1);
                WideCharToMultiByte(CP_UTF8, 0, data, -1, &text[0], size, nullptr, nullptr);
            }
            GlobalUnlock(memory);
        }
    }
    CloseClipboard();

    std::string lines;
    for (char c : text) {
        if (c != '\r') lines += c;
    }
    return lines;
}

void SystemWin::quit() {
    WindowWin::quit();
}

void SystemWin::setMouseCursor(CursorType type) {
    WindowWin::setMouseCursor(type);
}

void SystemWin::setMouseMode(MouseMode mode) {
    WindowWin::setMouseMode(mode);
}

void SystemWin::setMousePosition(float x, float y) {
    // The window warps the pointer; the router owns the position the engine
    // sees, which reports no motion of its own while captured.
    if (router) router->setMousePosition(x, y);
    WindowWin::setMousePosition(x, y);
}

// An exported game ships its assets next to the executable, where the relative
// default is right. Running a project from outside the editor leaves the
// assets in the project directory instead, so the editor bakes absolute paths
// in through these macros (see Generator::getPlatformCMakeConfig).
std::string SystemWin::getAssetPath() {
#ifdef DORIAX_ASSET_PATH
    return DORIAX_ASSET_PATH;
#else
    return "assets";
#endif
}

std::string SystemWin::getUserDataPath() {
#ifdef DORIAX_USER_DATA_PATH
    return DORIAX_USER_DATA_PATH;
#else
    static const std::string path = [] {
        const char* data = std::getenv("APPDATA");
        return DesktopPaths::makeUserDataFolder(data ? data : "");
    }();
    return path;
#endif
}

std::string SystemWin::getLuaPath() {
#ifdef DORIAX_LUA_PATH
    return DORIAX_LUA_PATH;
#else
    return "lua";
#endif
}

std::string SystemWin::getShaderPath() {
#ifdef DORIAX_SHADER_PATH
    return DORIAX_SHADER_PATH;
#else
    return System::getShaderPath();
#endif
}

std::string SystemWin::getImportPath() {
#ifdef DORIAX_IMPORT_PATH
    return DORIAX_IMPORT_PATH;
#else
    return System::getImportPath();
#endif
}
