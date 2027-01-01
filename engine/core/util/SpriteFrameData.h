// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#ifndef SPRITEFRAMEDATA_H
#define SPRITEFRAMEDATA_H

#include "math/Rect.h"

namespace doriax{

    struct SpriteFrameData{
        std::string name;
        Rect rect;
        // the part of the sprite a trimmed frame fills
        Rect region;

        // Rect() is a whole texture
        static SpriteFrameData none(){
            return {"", Rect(0, 0, 0, 0), Rect()};
        }

        bool operator==(const SpriteFrameData& other) const{
            return name == other.name && rect == other.rect && region == other.region;
        }

        bool operator!=(const SpriteFrameData& other) const{
            return !(*this == other);
        }
    };

}

#endif //SPRITEFRAMEDATA_H