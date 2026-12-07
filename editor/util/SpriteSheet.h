// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#pragma once

#include "component/SpriteComponent.h"

#include <filesystem>
#include <string>
#include <vector>

namespace doriax::editor {

    // The images a .sheet file lists, which the editor packs into one texture
    struct SpriteSheet {
        struct Entry {
            std::string path;  // an image, or a folder of images, relative to the assets
            std::string name;  // frame name of an image, its file name when empty
            bool folder = false;
        };

        std::vector<Entry> entries;

        unsigned int padding = 2;  // empty pixels between frames
        unsigned int extrude = 1;  // border pixels repeated around each frame
        unsigned int maxSize = 2048;
        bool powerOfTwo = false;
        bool trim = true;  // transparent borders are left out
        // every frame takes the size of the largest image, placed by the anchor
        bool sameFrameSize = true;
        PivotPreset anchor = PivotPreset::BOTTOM_CENTER;
        bool exportImages = true;  // the listed images ship with an export

        static bool isSheetFile(const std::filesystem::path& path);
        // The packed image of a sheet, as textures name it, and back; empty when it is none
        static std::string getImagePath(const std::string& sheetPath);
        static std::string getSheetPath(const std::string& imagePath);
        static bool isSourceImage(const std::filesystem::path& path);

        // Throws when the file cannot be read as a sheet
        static SpriteSheet load(const std::filesystem::path& path);
        bool save(const std::filesystem::path& path) const;

        bool hasImage(const std::string& path) const;
        // The frame name an image gets by default
        static std::string getDefaultName(const std::string& path);
    };

    // A frame of a packed sheet
    struct SheetFrame {
        std::string name;
        std::string image;  // relative to the assets
        Rect rect;    // in pixels of the packed image
        Rect region;  // see SpriteFrameData
        unsigned int width = 0;  // of the frame before the trim
        unsigned int height = 0;
    };

    struct PackedSheet {
        std::string sourceId;  // what it was packed from, see SpriteSheetImporter
        unsigned int width = 0;
        unsigned int height = 0;
        std::vector<SheetFrame> frames;

        const SheetFrame* findFrame(const std::string& name) const;
    };

    // Packs a sheet into the image the engine loads, with its frame table beside it
    class SpriteSheetImporter {
    public:
        struct Result {
            bool success = false;
            std::string error;
            std::vector<std::string> warnings;
            PackedSheet packed; // only its source id when it failed
        };

        // Changes with the sheet settings, the images it lists and their contents.
        // Empty when the sheet cannot be read.
        static std::string getSourceId(const std::filesystem::path& sheetPath, const std::filesystem::path& assetsRoot);

        // An image packed from the same source is kept unless forced
        static Result import(const std::filesystem::path& sheetPath, const std::filesystem::path& imagePath,
                             const std::filesystem::path& assetsRoot, bool force = false);

        // The frame table saved with a packed image
        static bool readPacked(const std::filesystem::path& imagePath, PackedSheet& packed);
    };

    // "frame_2" before "frame_10", without case
    bool naturalLess(const std::string& a, const std::string& b);

    // What the names start with, as "walk" for "walk_01" and "walk_02"; empty when nothing
    std::string getCommonName(const std::vector<std::string>& names);

}
