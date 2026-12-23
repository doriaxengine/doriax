// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#include "HDRImage.h"

#include <algorithm>
#include <climits>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

using namespace doriax;

namespace {

    const float GAMMA = 2.2f;
    const float MAX_VALUE = 65408.0f;
    const int EXPONENT_BIAS = 24; // for whole mantissas

    // a power is the one of the mantissa times the one of the exponent
    struct GammaTables{
        float encodedMantissa[2048];
        float encodedExponent[256];
        float linearMantissa[512];
        float linearExponent[32];
        float mantissaScale[32];

        GammaTables(){
            for (int i = 0; i < 2048; i++){
                encodedMantissa[i] = std::pow(1.0f + (i + 0.5f) / 2048.0f, 1.0f / GAMMA);
            }
            for (int i = 0; i < 256; i++){
                encodedExponent[i] = std::exp2((i - 127) / GAMMA);
            }
            for (int i = 0; i < 512; i++){
                linearMantissa[i] = std::pow((float)i, GAMMA);
            }
            for (int i = 0; i < 32; i++){
                linearExponent[i] = std::exp2((i - EXPONENT_BIAS) * GAMMA);
                mantissaScale[i] = std::exp2((float)(EXPONENT_BIAS - i));
            }
        }
    };

    const GammaTables& getTables(){
        static const GammaTables tables;
        return tables;
    }

    uint32_t getBits(float value){
        uint32_t bits;
        std::memcpy(&bits, &value, sizeof(bits));
        return bits;
    }

    float encodeGamma(const GammaTables& tables, float value){
        if (!(value > 0.0f))
            return 0.0f;

        const uint32_t bits = getBits(value);
        return std::min(tables.encodedMantissa[(bits >> 12) & 2047] * tables.encodedExponent[bits >> 23], MAX_VALUE);
    }

    // its four channels one after the other, which most files keep as runs
    bool readRow(const unsigned char*& at, const unsigned char* end, unsigned char* row, int width){
        const int count = width * 4;
        if (end - at < 4)
            return false;

        if (at[0] != 2 || at[1] != 2 || (at[2] << 8 | at[3]) != width){
            if (end - at < count)
                return false;
            for (int i = 0; i < count; i++){
                row[(i % 4) * width + i / 4] = *at++;
            }
            return true;
        }

        at += 4;
        for (int i = 0; i < count;){
            if (end - at < 2)
                return false;
            const bool run = *at > 128;
            const int length = run ? *at - 128 : *at;
            at++;
            if (length == 0 || length > width - i % width || (!run && end - at < length))
                return false;
            if (run){
                std::memset(row + i, *at, length);
            }else{
                std::memcpy(row + i, at, length);
            }
            at += run ? 1 : length;
            i += length;
        }
        return true;
    }

}

uint32_t* HDRImage::decode(const unsigned char* bytes, size_t size, int& width, int& height){
    // an empty line ends the header
    const std::string blank = "\n\n";
    const unsigned char* end = bytes + size;
    const unsigned char* at = std::search(bytes, end, blank.begin(), blank.end());
    if (std::string(bytes, at).find("FORMAT=32-bit_rle_rgbe") == std::string::npos || end - at < 2)
        return NULL;

    at += 2;
    const unsigned char* pixelsStart = std::find(at, end, '\n');
    if (pixelsStart == end || std::sscanf(std::string(at, pixelsStart).c_str(), "-Y %d +X %d", &height, &width) != 2)
        return NULL;
    if (width <= 0 || height <= 0 || (uint64_t)width * height > INT_MAX / sizeof(uint32_t))
        return NULL;

    uint32_t* pixels = (uint32_t*)malloc((size_t)width * height * sizeof(uint32_t));
    if (!pixels)
        return NULL;

    at = pixelsStart + 1;
    std::vector<unsigned char> row((size_t)width * 4);
    for (int y = 0; y < height; y++){
        if (!readRow(at, end, row.data(), width)){
            free(pixels);
            return NULL;
        }
        for (int x = 0; x < width; x++){
            const float scale = std::ldexp(1.0f, row[width * 3 + x] - 136);
            const float color[3] = {row[x] * scale, row[width + x] * scale, row[width * 2 + x] * scale};
            pixels[(size_t)y * width + x] = pack(color);
        }
    }

    return pixels;
}

uint32_t HDRImage::pack(const float color[3]){
    const GammaTables& tables = getTables();
    float encoded[3];
    for (int c = 0; c < 3; c++){
        encoded[c] = encodeGamma(tables, color[c]);
    }

    const float brightest = std::max({encoded[0], encoded[1], encoded[2]});
    int exponent = std::max((int)(getBits(brightest) >> 23) - 111, 0);
    if (brightest * tables.mantissaScale[exponent] + 0.5f >= 512.0f)
        exponent++;

    uint32_t pixel = (uint32_t)exponent << 27;
    for (int c = 0; c < 3; c++){
        pixel |= (uint32_t)(encoded[c] * tables.mantissaScale[exponent] + 0.5f) << (9 * c);
    }
    return pixel;
}

void HDRImage::unpack(uint32_t pixel, float color[3]){
    const GammaTables& tables = getTables();
    const float scale = tables.linearExponent[pixel >> 27];

    for (int c = 0; c < 3; c++){
        color[c] = tables.linearMantissa[(pixel >> (9 * c)) & 511] * scale;
    }
}

void HDRImage::unpackRGBA(uint32_t pixel, unsigned char color[4]){
    const float scale = std::ldexp(255.0f, (int)(pixel >> 27) - EXPONENT_BIAS);

    for (int c = 0; c < 3; c++){
        color[c] = (unsigned char)std::min(((pixel >> (9 * c)) & 511) * scale + 0.5f, 255.0f);
    }
    color[3] = 255;
}
