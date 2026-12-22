// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#ifndef RESOURCELIST_H
#define RESOURCELIST_H

#include "texture/Texture.h"
#include <string>
#include <vector>

namespace doriax {

    // Files a scene or bundle loads, to preload them
    struct ResourceList {
        std::vector<Texture> textures;
        std::vector<std::string> sounds;
        std::vector<std::string> models;
    };

}

#endif //RESOURCELIST_H
