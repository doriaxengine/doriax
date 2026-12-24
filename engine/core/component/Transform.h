// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#ifndef TRANSFORM_H
#define TRANSFORM_H

#include "math/Vector3.h"
#include "math/Quaternion.h"
#include "math/Matrix4.h"
#include "ecs/Entity.h"
#include <cstdint>

#define DEFAULT_CULL_MASK 0xFFFFF // the 20 user layers

namespace doriax{

    struct DORIAX_API Transform{
        Vector3 position;
        Quaternion rotation;
        Vector3 scale = Vector3(1.0, 1.0, 1.0);

        Vector3 worldPosition;
        Quaternion worldRotation;
        Vector3 worldScale = Vector3(1.0, 1.0, 1.0);

        Matrix4 localMatrix;

        Matrix4 modelMatrix;
        Matrix4 normalMatrix;

        // internal use only, it depends of camera (same scene can have multiple cameras)
        Matrix4 modelViewProjectionMatrix;

        float distanceToCamera = 0;

        Quaternion billboardRotation;

        // from here on read for every entity in each frame, so kept together

        // cameras sharing one draw it; 0 follows the parent
        uint32_t layers = 0;
        // layers once followed, set by RenderSystem
        uint32_t layersInHierarchy = 1;

        Entity parent = NULL_ENTITY;

        bool visible = true;
        // visible and every ancestor visible, set by RenderSystem
        bool visibleInHierarchy = true;
        // was hidden in the last frame, set by RenderSystem
        bool appeared = false;

        bool billboard = false;
        bool fakeBillboard = false;
        bool cylindricalBillboard = false;

        bool needUpdate = true;
    };

}

#endif //TRANSFORM_H