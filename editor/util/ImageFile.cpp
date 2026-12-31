// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#include "ImageFile.h"

#include "texture/WebPImage.h"
#include "stb_image.h"
#include "webp/decode.h"
#include "webp/encode.h"
#include "stb_image_write.h"

#include <algorithm>
#include <fstream>
#include <iterator>

using namespace doriax;

namespace {

    std::vector<unsigned char> encodeWebP(const unsigned char* pixels, int width, int height, int quality) {
        WebPConfig config;
        WebPPicture picture;
        if (!WebPConfigInit(&config) || !WebPPictureInit(&picture)) return {};
        if (quality >= 100) {
            WebPConfigLosslessPreset(&config, 4); // 6 takes twice the time for 0.4%
        } else {
            config.quality = static_cast<float>(quality);
        }
        // the color of transparent pixels shows on filtered edges
        config.exact = 1;

        WebPMemoryWriter writer;
        WebPMemoryWriterInit(&writer);
        picture.use_argb = 1;
        picture.width = width;
        picture.height = height;
        picture.writer = WebPMemoryWrite;
        picture.custom_ptr = &writer;
        std::vector<unsigned char> bytes;
        if (WebPPictureImportRGBA(&picture, pixels, width * 4) && WebPEncode(&config, &picture)) {
            bytes.assign(writer.mem, writer.mem + writer.size);
        }
        WebPPictureFree(&picture);
        WebPMemoryWriterClear(&writer);
        return bytes;
    }

}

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

std::vector<unsigned char> editor::ImageFile::toWebP(const std::vector<unsigned char>& bytes, int quality) {
    const int size = static_cast<int>(bytes.size());
    int width = 0;
    int height = 0;
    int channels = 0;
    // one channel or 16 bits are other texture formats
    if (!stbi_info_from_memory(bytes.data(), size, &width, &height, &channels) || channels == 1 ||
            stbi_is_16_bit_from_memory(bytes.data(), size) || std::max(width, height) > WEBP_MAX_DIMENSION) {
        return {};
    }
    const Pixels pixels = decode(bytes, width, height);
    if (!pixels) return {};

    std::vector<unsigned char> smallest = encodeWebP(pixels.get(), width, height, 100);
    if (quality < 100) {
        // flat art would lose its edges for little
        const size_t exact = smallest.empty() ? bytes.size() : std::min(smallest.size(), bytes.size());
        std::vector<unsigned char> lossy = encodeWebP(pixels.get(), width, height, quality);
        if (!lossy.empty() && lossy.size() * 3 <= exact * 2) smallest = std::move(lossy);
    }
    return smallest.size() < bytes.size() ? smallest : std::vector<unsigned char>();
}
