// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#include "WebPImage.h"

#include <cstdlib>
#include <cstring>
#include "webp/decode.h"

using namespace doriax;

bool WebPImage::isWebP(const unsigned char* bytes, size_t size){
    return size >= 12 && std::memcmp(bytes, "RIFF", 4) == 0 && std::memcmp(bytes + 8, "WEBP", 4) == 0;
}

unsigned char* WebPImage::decode(const unsigned char* bytes, size_t size, int& width, int& height){
    if (!WebPGetInfo(bytes, size, &width, &height))
        return NULL;

    const size_t rowSize = (size_t)width * 4;
    unsigned char* pixels = (unsigned char*)malloc(rowSize * height);
    if (pixels && !WebPDecodeRGBAInto(bytes, size, pixels, rowSize * height, (int)rowSize)){
        free(pixels);
        return NULL;
    }
    return pixels;
}
