// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#pragma once

#include "imgui.h"
#include "texture/Texture.h"
#include "util/SpriteSheet.h"

#include <filesystem>
#include <string>
#include <vector>

namespace doriax::editor {

    class Project;

    // Edits the images and the packing of a .sheet file
    class SpriteSheetWindow {
    public:
        static constexpr const char* WINDOW_NAME = "Sprite Sheet";

    private:
        Project* project;

        bool windowOpen = false;
        bool focused = false;
        bool focusRequested = false;

        std::string sheetPath; // in the assets, empty with no sheet open
        SpriteSheet sheet;     // as the file has it
        SpriteSheet edited;    // with the change a widget is making
        std::filesystem::file_time_type sheetTime;
        std::string loadError;

        Texture preview;
        std::string previewSource; // the pack the preview shows
        int hoveredFrame = -1;

        bool load();
        // Saves the edited sheet as one undo step
        void applyEdit();
        void addPaths(const std::vector<std::string>& paths);

        void drawSettings();
        void drawEntries(const PackedSheet* packed);
        void drawPreview(const PackedSheet* packed);

    public:
        explicit SpriteSheetWindow(Project* project);

        void open(const std::filesystem::path& path);
        void show();

        bool isOpen() const { return windowOpen; }
        bool isFocused() const { return focused; }
        void resetProjectState();
    };

}
