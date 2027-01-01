// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#pragma once

#include <cstdlib>
#include <filesystem>
#include <memory>
#include <vector>

namespace doriax::editor {

    // The pictures the editor reads itself: WebP and what stb_image reads, 8 bits per channel
    class ImageFile {
    public:
        struct FreePixels { void operator()(unsigned char* pixels) const { std::free(pixels); } };
        using Pixels = std::unique_ptr<unsigned char, FreePixels>; // RGBA, null when damaged

        static Pixels load(const std::filesystem::path& path, int& width, int& height);
        static Pixels decode(const std::vector<unsigned char>& bytes, int& width, int& height);
        static bool getSize(const std::vector<unsigned char>& bytes, int& width, int& height);
        static std::vector<unsigned char> readBytes(const std::filesystem::path& path);
        static bool writePng(const std::filesystem::path& path, const unsigned char* pixels, int width, int height, int channels = 4);

        // The bytes of an image as a WebP, empty when it would not be smaller or
        // the engine would read it otherwise. Quality 100 keeps every pixel.
        static std::vector<unsigned char> toWebP(const std::vector<unsigned char>& bytes, int quality);
    };

}
