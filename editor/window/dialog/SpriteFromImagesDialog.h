// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#pragma once

#include <filesystem>
#include <functional>
#include <string>
#include <vector>
#include "imgui.h"

namespace doriax {
namespace editor {

class Project;

// separate images that become a sheet, its sprite and animation
class SpriteFromImagesDialog {
public:
    struct Result {
        std::string sheetPath;            // in the assets
        std::vector<std::string> images;  // in the assets, in frame order
        bool animation = true;
        int interval = 100;               // of each frame, in ms
        bool loop = true;
    };

private:
    struct Frame {
        std::string image;
        int width = 0;
        int height = 0;
    };

    bool m_isOpen = false;
    Project* m_project = nullptr;

    std::vector<Frame> m_frames;
    // of the largest image, which every frame takes
    int m_frameWidth = 1;
    int m_frameHeight = 1;

    char m_sheetPath[256] = "";
    bool m_animation = true;
    int m_interval = 100;
    bool m_loop = true;
    double m_previewStart = 0.0;

    std::function<void(const Result&)> m_onCreate;

    void drawPreview(float size);
    // empty when the sheet can be created there
    std::string getPathProblem(std::string& sheetPath) const;

public:
    SpriteFromImagesDialog() = default;
    ~SpriteFromImagesDialog() = default;

    // images and sheetPath are in the assets
    void open(Project* project, const std::vector<std::string>& images, const std::string& sheetPath,
              std::function<void(const Result&)> onCreate);

    void show();

    bool isOpen() const { return m_isOpen; }
};

} // namespace editor
} // namespace doriax
