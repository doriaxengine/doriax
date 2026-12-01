// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#ifndef IK2D_COMPONENT_H
#define IK2D_COMPONENT_H

#include "Engine.h"
#include "ecs/Entity.h"
#include "math/Quaternion.h"
#include <vector>

namespace doriax{

    // a chain bone's rotation under the IK, each frame solves from it
    struct DORIAX_API IK2DPose{
        Entity bone = NULL_ENTITY;
        Quaternion base; // animated, edited or set by a script
        Quaternion solved; // what the IK wrote, to tell a new base from it
    };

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

        // runtime, tip first
        std::vector<IK2DPose> poses;
    };

}

#endif //IK2D_COMPONENT_H
