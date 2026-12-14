// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#pragma once

#include "AppSettings.h"
#include "EditorExtension.h"
#include "extension-api/doriax_editor.h"

#include <future>

namespace doriax::editor {

    // An editor part in C or C++: a library the editor builds from its
    // sources and loads, which uses the editor through doriax_editor.h
    class NativeExtension : public EditorExtension {
    public:
        NativeExtension(ExtensionManager& manager, const std::string& plugin, const std::filesystem::path& dir,
                        const std::filesystem::path& projectPath);
        ~NativeExtension() override;

        void stop() override;
        std::string getSourcesState() const override;
        void update() override;
        bool isLoading() const override;
        const char* getKind() const override { return "native"; }

        static bool hasSources(const std::filesystem::path& dir);

        void enter();
        void leave();
        const char* answer(const std::string& error);

        std::string resultText;
        std::string messageText;

    protected:
        std::string load() override;

    private:
        struct Build {
            bool success = false;
            std::filesystem::path library;
        };

        std::filesystem::path projectPath;
        std::shared_ptr<CommandRunner> runner;
        std::future<Build> build;
        void* library = nullptr;
        std::filesystem::path libraryCopy;
        void (*stopFunction)() = nullptr;
        DoriaxEditorApi api;
        std::string answerText;
        int markerFrames = 0;

        std::filesystem::path getMarkerPath() const;
        void loadLibrary(const std::filesystem::path& built);
        void clearMarker();
        void unloadLibrary();
        static Build buildLibrary(std::string plugin, std::filesystem::path dir, std::filesystem::path projectPath,
                                  std::shared_ptr<CommandRunner> runner, LocalBuildSettings settings);
    };

}
