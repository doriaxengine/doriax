// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#include "ImageFile.h"

#include "texture/WebPImage.h"
#include "stb_image.h"
#include "webp/decode.h"
#include "stb_image_write.h"

#include <fstream>
#include <iterator>

using namespace doriax;

// read and written here, stb_image would not take every path on Windows
std::vector<unsigned char> editor::ImageFile::readBytes(const std::filesystem::path& path) {
    std::error_code ec;
    if (!std::filesystem::is_regular_file(path, ec)) return {}; // reading a folder throws
    std::ifstream stream(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>()};
}

editor::ImageFile::Pixels editor::ImageFile::load(const std::filesystem::path& path, int& width, int& height) {
    return decode(readBytes(path), width, height);
}

editor::ImageFile::Pixels editor::ImageFile::decode(const std::vector<unsigned char>& bytes, int& width, int& height) {
    if (WebPImage::isWebP(bytes.data(), bytes.size())) {
        return Pixels(WebPImage::decode(bytes.data(), bytes.size(), width, height));
    }
    return Pixels(stbi_load_from_memory(bytes.data(), static_cast<int>(bytes.size()), &width, &height, nullptr, 4));
}

bool editor::ImageFile::getSize(const std::vector<unsigned char>& bytes, int& width, int& height) {
    if (WebPImage::isWebP(bytes.data(), bytes.size())) {
        return WebPGetInfo(bytes.data(), bytes.size(), &width, &height) != 0;
    }
    return stbi_info_from_memory(bytes.data(), static_cast<int>(bytes.size()), &width, &height, nullptr) != 0;
}

bool editor::ImageFile::writePng(const std::filesystem::path& path, const unsigned char* pixels, int width, int height, int channels) {
    std::ofstream stream(path, std::ios::binary | std::ios::trunc);
    const auto append = [](void* context, void* data, int size) {
        static_cast<std::ofstream*>(context)->write(static_cast<const char*>(data), size);
    };
    return stream && stbi_write_png_to_func(append, &stream, width, height, channels, pixels, width * channels) && stream.flush();
}
