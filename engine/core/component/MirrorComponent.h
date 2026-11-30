// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#ifndef MIRROR_COMPONENT_H
#define MIRROR_COMPONENT_H

#include "math/Vector3.h"
#include "component/Transform.h"

namespace doriax{

    // Planar reflection: RenderSystem drives an internal RTT camera mirrored across the mesh plane.
    struct DORIAX_API MirrorComponent{
        Vector3 normal = Vector3(0, 0, 1); //local reflecting surface normal; +Z matches a Wall mesh
        uint32_t cullMask = DEFAULT_CULL_MASK; // layers it reflects
    };

}

#endif //MIRROR_COMPONENT_H
