// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#pragma once

#include "component/SpriteComponent.h"

#include <filesystem>
#include <map>
#include <string>
#include <vector>

namespace doriax::editor {

    // images a .sheet lists, packed into one texture
    struct SpriteSheet {
        struct Entry {
            std::string path;  // in the assets
            std::string name;  // file name when empty
            bool folder = false;
        };

        std::vector<Entry> entries;

        unsigned int padding = 2;
        unsigned int extrude = 1;
        unsigned int maxSize = 2048;  // a power of two
        bool powerOfTwo = false;
        bool trim = true;
        bool sameFrameSize = true;
        PivotPreset anchor = PivotPreset::BOTTOM_CENTER;
        bool exportImages = true;

        static bool isSheetFile(const std::filesystem::path& path);
        // the packed image textures name, and back
        static std::string getImagePath(const std::string& sheetPath);
        static std::string getSheetPath(const std::string& imagePath);
        static bool isSourceImage(const std::filesystem::path& path);
        // in pixels, false when the file is no image
        static bool getImageSize(const std::filesystem::path& path, int& width, int& height);
        static std::string getDefaultName(const std::string& path);
        // every sheet in the assets
        static std::vector<std::string> findAll(const std::filesystem::path& assetsRoot);

        // throws when the file is no sheet
        static SpriteSheet load(const std::filesystem::path& path);
        bool save(const std::filesystem::path& path) const;

        // the image entries, folders in file name order
        std::vector<Entry> resolve(const std::filesystem::path& assetsRoot, std::vector<std::string>* warnings = nullptr) const;
        bool hasImage(const std::string& path) const;
    };

    struct SheetFrame {
        std::string name;
        std::string image;  // in the assets
        Rect rect;    // in pixels
        Rect region;  // see SpriteFrameData
        unsigned int width = 0;  // before the trim
        unsigned int height = 0;
    };

    struct PackedSheet {
        std::string sourceId;
        unsigned int width = 0;
        unsigned int height = 0;
        std::vector<SheetFrame> frames;

        const SheetFrame* findFrame(const std::string& name) const;
        // every frame, as a component holds them; the ones before keep
        // their places, which animations count, empty if they left the sheet
        std::vector<SpriteFrameData> getSpriteFrames(const std::vector<SpriteFrameData>& before = {}) const;
        // the same names in the same places
        bool hasSameFrames(const PackedSheet& other) const;
        // old name to new, of the entries renamed since this packing;
        // not of one whose name another image has, which is not packed
        std::map<std::string, std::string> getRenamedFrames(const SpriteSheet& from, const SpriteSheet& to) const;
    };

    class SpriteSheetImporter {
    public:
        struct Result {
            bool success = false;
            bool written = false;  // the image changed
            std::string error;
            std::vector<std::string> warnings;
            PackedSheet packed;  // only its source id on failure
        };

        // changes with the sheet and its images, empty when unreadable;
        // powerOfTwo packs as Power of Two does, whatever the sheet says
        static std::string getSourceId(const std::filesystem::path& sheetPath, const std::filesystem::path& assetsRoot, bool powerOfTwo = false);

        // an image packed from the same source is kept unless forced
        static Result import(const std::filesystem::path& sheetPath, const std::filesystem::path& imagePath,
                             const std::filesystem::path& assetsRoot, bool force = false, bool powerOfTwo = false);

        static bool readPacked(const std::filesystem::path& imagePath, PackedSheet& packed);
        // what an import writes
        static std::vector<std::filesystem::path> getFiles(const std::filesystem::path& imagePath);
    };

    // "frame_2" before "frame_10", without case
    bool naturalLess(const std::string& a, const std::string& b);

    // as "walk" for "walk_01" and "walk_02"
    std::string getCommonName(const std::vector<std::string>& names);

}
