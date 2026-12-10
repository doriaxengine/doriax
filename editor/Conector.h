// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#pragma once

#include <filesystem>
#include <string>
#include "Scene.h"

namespace fs = std::filesystem;

namespace doriax::editor{

    class Conector{
    private:
        void* libHandle;
        fs::path loadedLibCopy;

        bool fileExists(const fs::path& path);
        void* loadSharedLibrary(const fs::path& libPath);
        void unloadSharedLibrary(void* libHandle);

    public:
        Conector();
        virtual ~Conector();

        bool connect(const fs::path& buildPath, std::string libName);
        void disconnect();

        void init(Scene* sceneProject);
        // The C++ plugins of the library
        void initPlugins();
        void cleanup(Scene* sceneProject);
        void cleanupEntity(Scene* scene, Entity entity);
        // a DBUTTON method of a C++ script
        void callScriptMethod(Scene* scene, Entity entity, size_t index, const std::string& name);

        bool isLibraryConnected() const;
    };

}