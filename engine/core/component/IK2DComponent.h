// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#ifndef IK2D_COMPONENT_H
#define IK2D_COMPONENT_H

#include "Engine.h"
#include "ecs/Entity.h"

namespace doriax{

    // on a chain's last bone, turns the chain so its tip reaches the target
    struct DORIAX_API IK2DComponent{
        Entity target = NULL_ENTITY;
        // bones turned, this one counted; two is solved exactly
        unsigned int chainLength = 2;
        // bends a two bone chain the other way
        bool flip = false;
        // 1 reaches the target, 0 keeps the pose
        float weight = 1.0f;
        // passes over a chain that is not two bones
        unsigned int iterations = 10;
    };

}

#endif //IK2D_COMPONENT_H
