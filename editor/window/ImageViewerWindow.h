// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#pragma once

#include "imgui.h"
#include "texture/Texture.h"
#include "window/widget/ImageCanvas.h"

#include <cstdint>
#include <filesystem>
#include <string>
#include <unordered_map>
#include <vector>

namespace doriax::editor {

    class Project;

    class ImageViewerWindow {
    private:
        struct Instance {
            bool isOpen = true;
            bool focusRequested = false;

            std::filesystem::path filepath;
            std::filesystem::file_time_type writeTime;
            std::string loadError;
            Texture texture;
            ImageCanvas canvas;
        };

        Project* project;
        std::unordered_map<std::string, Instance> instances;
        std::vector<Texture> retiredTextures;
        uint64_t textureGeneration = 0;

        std::filesystem::path resolveFilepath(const std::filesystem::path& path) const;
        std::string toRelativePath(const std::filesystem::path& path) const;
        void loadImage(Instance& instance);
        void drawImage(Instance& instance);
        void retireTexture(Texture& texture);
        void releaseRetiredTextures();

    public:
        explicit ImageViewerWindow(Project* project);
        ~ImageViewerWindow();

        void openFile(const std::filesystem::path& path, bool dockToCentral = true);
        void closeFile(const std::filesystem::path& path);
        void closeAll();
        // images edited outside the editor, true when one was
        bool reloadChangedFiles();
        void show();

        bool isFileOpen(const std::filesystem::path& path) const;
        bool handleFileRename(const std::filesystem::path& oldPath, const std::filesystem::path& newPath);

        static std::string getWindowId(const std::filesystem::path& relativePath);
    };

}
