// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#pragma once

#include "imgui.h"
#include "texture/Texture.h"
#include "util/SpriteSheet.h"
#include "window/widget/ImageCanvas.h"

#include <filesystem>
#include <string>
#include <vector>

namespace doriax::editor {

    class Project;

    // Edits the images and the packing of a .sheet file
    class SpriteSheetWindow {
    public:
        static constexpr const char* WINDOW_NAME = "Sprite Sheet";
        static constexpr const char* WINDOW_ID = "###SpriteSheetWindow";

    private:
        Project* project;

        bool windowOpen = false;
        bool focused = false;
        bool focusRequested = false;

        std::string sheetPath; // in the assets
        SpriteSheet sheet;     // as the file has it
        SpriteSheet edited;    // with the change a widget makes
        uint64_t generation = 0; // of the import loaded
        std::string loadError;

        Texture preview;
        ImageCanvas canvas;
        // under the pointer: a folder row, a frame row, a packed frame
        int listHoverEntry = -1;
        std::string listHoverFrame;
        std::string previewHoverFrame;

        void load();
        // one undo step
        void applyEdit();
        void addPaths(const std::vector<std::string>& paths);

        void drawSettings();
        void drawEntries(const PackedSheet* packed);
        void drawPreview(const PackedSheet* packed);

    public:
        explicit SpriteSheetWindow(Project* project);

        void open(const std::filesystem::path& path);
        void handleFileRename(const std::filesystem::path& oldPath, const std::filesystem::path& newPath);
        void show();

        bool isOpen() const { return windowOpen; }
        bool isFocused() const { return focused; }
        void resetProjectState();
    };

}
