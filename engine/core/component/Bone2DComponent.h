// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#ifndef BONE2D_COMPONENT_H
#define BONE2D_COMPONENT_H

#include "Engine.h"
#include "math/Quaternion.h"
#include "math/Vector3.h"

namespace doriax{

    // a 2D skeleton bone, an entity pointing along its local +X
    struct DORIAX_API Bone2DComponent{
        float length = 64.0f;

        // bind pose, in the parent's frame
        Vector3 restPosition = Vector3::ZERO;
        Quaternion restRotation = Quaternion::IDENTITY;
        Vector3 restScale = Vector3::UNIT_SCALE;
        // a bone without one takes the pose it starts with
        bool hasRest = false;
    };

}

#endif //BONE2D_COMPONENT_H
