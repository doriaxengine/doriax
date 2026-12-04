// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#ifndef COLLIDER3D_H
#define COLLIDER3D_H

#include "EntityHandle.h"
#include "math/Vector3.h"

namespace doriax{

    class Object;
    class Body3D;
    class Character3D;
    class Ragdoll3D;

    // a Body3D, a Character3D or a ragdoll part in the 3D world
    class DORIAX_API Collider3D: public EntityHandle{
    public:
        Collider3D(Scene* scene, Entity entity);

        Object getAttachedObject();

        // an entity with both is its body
        bool isBody3D() const;
        bool isCharacter3D() const;
        // a bone with a body of its model's ragdoll
        bool isRagdoll3D() const;

        Body3D getBody3D() const;
        Character3D getCharacter3D() const;
        Ragdoll3D getRagdoll3D() const;

        // pose at the last fixed step, cameras follow the transform
        Vector3 getPosition() const;
        Vector3 getLinearVelocity() const;
    };
}

#endif //COLLIDER3D_H
