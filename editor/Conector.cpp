// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#include "Conector.h"

#include "editor/Out.h"
#include "Project.h"
#include "util/FileUtils.h"

#include <iostream>
#include <thread>
#include <chrono>
#include <atomic>
#include <system_error>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#else
#include <dlfcn.h>
#endif

using namespace doriax;

namespace {

// false when the library does not export it
template<typename... Args>
bool callLibraryFunction(void* libHandle, const char* name, Args... args) {
    using LibraryFunc = void (*)(Args...);
    #ifdef _WIN32
        LibraryFunc fn = reinterpret_cast<LibraryFunc>(GetProcAddress(static_cast<HMODULE>(libHandle), name));
        if (!fn) {
            editor::Out::error("Failed to find function '%s' in the library (Error code: %lu)", name, GetLastError());
            return false;
        }
    #else
        dlerror(); // clear any existing error
        LibraryFunc fn = reinterpret_cast<LibraryFunc>(dlsym(libHandle, name));
        const char* err = dlerror();
        if (err) {
            editor::Out::error("Failed to find function '%s' in the library (Error: %s)", name, err);
            return false;
        }
    #endif

    try {
        fn(args...);
    } catch (const std::exception& e) {
        editor::Out::error("Exception in %s(): %s", name, e.what());
    } catch (...) {
        editor::Out::error("Unknown exception in %s()", name);
    }
    return true;
}

}

editor::Conector::Conector(){
    libHandle = nullptr;
}

editor::Conector::~Conector(){
    disconnect();
}

bool editor::Conector::fileExists(const fs::path& path) {
    return std::filesystem::exists(path);
}

void* editor::Conector::loadSharedLibrary(const fs::path& libPath) {
    #ifdef _WIN32
        // its folder first, for plugin DLLs; absolute, with backslashes
        std::error_code ec;
        fs::path nativePath = fs::absolute(libPath, ec);
        if (ec) nativePath = libPath;
        nativePath.make_preferred();
        HMODULE libHandle = LoadLibraryExW(nativePath.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
        if (!libHandle) {
            Out::error("Failed to load library: %s (Error code: %lu)", FileUtils::pathToUtf8(libPath).c_str(), GetLastError());
            return nullptr;
        }
        return libHandle;
    #else
        void* libHandle = dlopen(libPath.c_str(), RTLD_NOW | RTLD_LOCAL);
        if (!libHandle) {
            Out::error("Failed to load library: %s (Error: %s)", libPath.c_str(), dlerror());
            return nullptr;
        }
        return libHandle;
    #endif
}

void editor::Conector::unloadSharedLibrary(void* libHandle) {
    #ifdef _WIN32
        if (libHandle) {
            FreeLibrary(static_cast<HMODULE>(libHandle));
            std::cout << "Library unloaded successfully.\n";
        }
    #else
        if (libHandle) {
            dlclose(libHandle);
            std::cout << "Library unloaded successfully.\n";
        }
    #endif
}

bool editor::Conector::connect(const fs::path& buildPath, std::string libName){
    // Disconnect any existing connection first
    disconnect();

    std::string libPath = libName;
    #ifdef _WIN32
        libPath = libPath + ".dll";
    #elif defined(__APPLE__)
        libPath = libPath + ".dylib";
    #else
        libPath = libPath + ".so";
    #endif

    fs::path fullLibPath = buildPath / fs::path(libPath);
    if (!fileExists(fullLibPath)) {
        Out::error("Library file not found: %s", libPath.c_str());
        return false;
    }

    // Load a freshly-named COPY of the built library rather than the build
    // output directly. The dynamic loader identifies a library by its file
    // identity and dlclose()/FreeLibrary() are not guaranteed to unmap it, so
    // re-loading the same path after a rebuild can hand back the OLD code that
    // is still resident in the process (the reason a fresh rebuild only takes
    // effect after restarting the editor). On Windows LoadLibrary also keeps the
    // .dll locked, blocking the next build from overwriting it. A unique filename
    // per load forces the loader to map the new file every time.
    static std::atomic<unsigned long long> loadCounter{0};
    #ifdef _WIN32
        const std::string ext = ".dll";
    #elif defined(__APPLE__)
        const std::string ext = ".dylib";
    #else
        const std::string ext = ".so";
    #endif
    const std::string uniqueName = libName + "_" + std::to_string(loadCounter++) + "_" +
        std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + ext;

    // Stage the copy in the build dir, falling back to the system temp dir if
    // that is not writable (disk full, permissions, read-only mount, ...). We
    // deliberately never fall back to loading fullLibPath directly: that path is
    // identity-cached by the loader and would silently re-run stale code, the
    // exact "build succeeded, Play runs old code" bug this staging prevents.
    std::error_code ec;
    std::vector<fs::path> stagingDirs;
    stagingDirs.push_back(buildPath / "hotreload");
    fs::path tempBase = fs::temp_directory_path(ec);
    if (!ec && !tempBase.empty()) {
        stagingDirs.push_back(tempBase / "doriax_hotreload");
    }

    fs::path copyPath;
    for (const fs::path& dir : stagingDirs) {
        std::error_code dirEc;
        fs::create_directories(dir, dirEc);

        // Best-effort sweep of copies left behind by previous sessions/crashes.
        // Still-mapped files fail to remove and are simply skipped.
        for (const auto& entry : fs::directory_iterator(dir, dirEc)) {
            std::error_code rmEc;
            fs::remove(entry.path(), rmEc);
        }

        fs::path candidate = dir / uniqueName;
        std::error_code cpEc;
        fs::copy_file(fullLibPath, candidate, fs::copy_options::overwrite_existing, cpEc);
        if (!cpEc) {
            copyPath = candidate;
            break;
        }
        Out::warning("Could not stage hot-reload copy in %s (%s)", dir.string().c_str(), cpEc.message().c_str());
    }

    if (copyPath.empty()) {
        Out::error("Failed to stage a loadable copy of the script library; aborting to avoid running stale code");
        return false;
    }

    // Libraries of C++ plugins, which the library finds beside itself
    const fs::path pluginLibraries = buildPath / "plugin-bin";
    if (fs::is_directory(pluginLibraries, ec)) {
        for (const auto& entry : fs::directory_iterator(pluginLibraries, ec)) {
            std::error_code cpEc;
            if (entry.is_regular_file(cpEc)) {
                fs::copy_file(entry.path(), copyPath.parent_path() / entry.path().filename(), fs::copy_options::overwrite_existing, cpEc);
            }
        }
    }

    libHandle = loadSharedLibrary(copyPath);
    if (!libHandle) {
        std::error_code rmEc;
        fs::remove(copyPath, rmEc);
        return false;
    }

    loadedLibCopy = copyPath;
    Out::info("Successfully connected to library");
    return true;
}

void editor::Conector::disconnect(){
    if (libHandle) {
        unloadSharedLibrary(libHandle);
        libHandle = nullptr;

        Out::info("Disconnected from library successfully");
    }

    if (!loadedLibCopy.empty()) {
        // Safe to unlink even if the OS kept the library mapped: on POSIX the
        // inode outlives the directory entry, and on Windows this is best-effort.
        std::error_code ec;
        fs::remove(loadedLibCopy, ec);
        loadedLibCopy.clear();
    }
}

void editor::Conector::init(Scene* scene){
    if (!libHandle) {
        Out::error("Cannot execute: Not connected to library");
        return;
    }

    callLibraryFunction(libHandle, "initScripts", scene);
}

void editor::Conector::initPlugins(){
    if (libHandle) {
        callLibraryFunction(libHandle, "initPlugins");
    }
}

void editor::Conector::cleanup(Scene* scene){
    if (!libHandle) {
        Out::error("Cannot cleanup: Not connected to library");
        return;
    }

    if (!callLibraryFunction(libHandle, "cleanupScripts", scene)) {
        Out::warning("Cleanup function not found in library");
    }
}

void editor::Conector::cleanupEntity(Scene* scene, Entity entity){
    if (libHandle) {
        callLibraryFunction(libHandle, "cleanupEntityScripts", scene, entity);
    }
}

void editor::Conector::callScriptMethod(Scene* scene, Entity entity, size_t index, const std::string& name){
    if (libHandle) {
        callLibraryFunction(libHandle, "callScriptMethod", scene, entity, index, name.c_str());
    }
}

bool editor::Conector::isLibraryConnected() const {
    return libHandle != nullptr;
}