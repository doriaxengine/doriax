// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#ifndef IK3D_COMPONENT_H
#define IK3D_COMPONENT_H

#include "Engine.h"
#include "ecs/Entity.h"
#include "math/Vector3.h"
#include <string>
#include <vector>

namespace doriax{

    enum class IK3DType{
        REACH, // turns the bones above the tip so it reaches the target
        LOOK_AT // turns the tip so its axis points at the target
    };

    // a bone chain under the entity, ending at its tip bone
    struct DORIAX_API IK3DChain{
        std::string bone;
        IK3DType type = IK3DType::REACH;
        Entity target = NULL_ENTITY;
        // the chain bends toward it, two bones only
        Entity pole = NULL_ENTITY;
        // bones turned above the tip; two is solved exactly
        unsigned int chainLength = 2;
        // 1 reaches the target, 0 keeps the pose
        float weight = 1.0f;
        // the tip takes the target's rotation, not keeping its own
        bool matchRotation = false;
        // LOOK_AT, in the tip's own space
        Vector3 axis = Vector3(0.0f, 0.0f, 1.0f);
        // passes over a chain that is not two bones
        unsigned int iterations = 10;

        // runtime
        Entity entity = NULL_ENTITY;
    };

    // on the entity its bones are under, often a model
    struct DORIAX_API IK3DComponent{
        std::vector<IK3DChain> chains;
    };

}

#endif //IK3D_COMPONENT_H
