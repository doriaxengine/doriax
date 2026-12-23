// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#ifndef HDRIMAGE_H
#define HDRIMAGE_H

#include "Export.h"
#include <cstddef>
#include <cstdint>

namespace doriax{

    // RGB9E5 pixels, with the 2.2 gamma of the other textures
    class DORIAX_API HDRImage{
    public:
        // a Radiance file, NULL when damaged; the pixels go to free()
        static uint32_t* decode(const unsigned char* bytes, size_t size, int& width, int& height);

        static uint32_t pack(const float color[3]); // linear
        static void unpack(uint32_t pixel, float color[3]);
        static void unpackRGBA(uint32_t pixel, unsigned char color[4]);
    };

}

#endif //HDRIMAGE_H
