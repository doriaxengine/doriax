// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#ifndef WEBPIMAGE_H
#define WEBPIMAGE_H

#include "Export.h"
#include <cstddef>

namespace doriax{

    class DORIAX_API WebPImage{
    public:
        // by the content, the name of the file does not count
        static bool isWebP(const unsigned char* bytes, size_t size);

        // RGBA pixels, NULL when damaged or animated; the pixels go to free()
        static unsigned char* decode(const unsigned char* bytes, size_t size, int& width, int& height);
    };

}

#endif //WEBPIMAGE_H
