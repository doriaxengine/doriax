// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#ifndef SKIN2D_COMPONENT_H
#define SKIN2D_COMPONENT_H

#include "Engine.h"
#include "ecs/Entity.h"
#include <string>
#include <vector>

namespace doriax{

    // how much a bone moves each point of the polygon
    struct DORIAX_API Skin2DBone{
        std::string bone;
        std::vector<float> weights;

        // runtime
        Entity entity = NULL_ENTITY;
    };

    // bends a mesh polygon with 2D bones, by their move from the rest pose
    struct DORIAX_API Skin2DComponent{
        // the entity the bones are under, the polygon is not under a bone
        Entity skeleton = NULL_ENTITY;
        std::vector<Skin2DBone> bones;

        bool needUpdateSkin = true;

        // runtime
        bool needUpdatePose = true;
    };

}

#endif //SKIN2D_COMPONENT_H
