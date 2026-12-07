// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#ifndef SPRITEFRAMEDATA_H
#define SPRITEFRAMEDATA_H

#include "math/Rect.h"

namespace doriax{

    struct SpriteFrameData{
        std::string name;
        Rect rect;
        // part of the sprite a trimmed frame fills, 0-1 from the top left
        Rect region;
    };

}

#endif //SPRITEFRAMEDATA_H