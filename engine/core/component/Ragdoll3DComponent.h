// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#ifndef RAGDOLL3D_COMPONENT_H
#define RAGDOLL3D_COMPONENT_H

#include "Engine.h"
#include "ecs/Entity.h"
#include "math/Quaternion.h"
#include "math/Vector3.h"
#include <string>
#include <vector>

#ifdef DORIAX_PHYSICS_3D
#include "Jolt/Jolt.h"
#include "Jolt/Physics/Ragdoll/Ragdoll.h"
#endif

namespace doriax{

    enum class Ragdoll3DMode{
        KINEMATIC, // follows the animation, pushing bodies
        DYNAMIC, // falls limp
        POWERED // falls, its joints driven to the animation
    };

    enum class Ragdoll3DShape{
        CAPSULE,
        BOX,
        SPHERE
    };

    // a body on a bone, joined to its nearest parent's part
    struct DORIAX_API Ragdoll3DPart{
        std::string bone;
        Ragdoll3DShape shape = Ragdoll3DShape::CAPSULE;
        // in the bone frame, in the model's units
        Vector3 position = Vector3::ZERO;
        Quaternion rotation = Quaternion::IDENTITY; // capsule along Y
        float radius = 0.05f;
        float halfHeight = 0.1f;
        Vector3 size = Vector3(0.1f, 0.1f, 0.1f); // box
        // swing twist joint at the bone origin, in degrees
        Vector3 twistAxis = Vector3(0.0f, 1.0f, 0.0f);
        Vector3 planeAxis = Vector3(1.0f, 0.0f, 0.0f);
        float normalHalfConeAngle = 45.0f;
        float planeHalfConeAngle = 45.0f;
        float twistMinAngle = -45.0f;
        float twistMaxAngle = 45.0f;
        // follows the animation in every mode
        bool kinematic = false;

        // runtime
        Entity entity = NULL_ENTITY;
        int parent = -1;
        int body = -1;
        // last two physics poses, the animated and the written one
        Vector3 previousPosition;
        Quaternion previousRotation;
        Vector3 currentPosition;
        Quaternion currentRotation;
        Vector3 targetPosition;
        Quaternion targetRotation;
        Vector3 syncedPosition;
        Quaternion syncedRotation;
        // the local pose under the written one, given back each frame
        Vector3 animatedPosition;
        Quaternion animatedRotation;
        bool synced = false;
    };

    // a push on a bone that waits for a mode switch
    struct DORIAX_API Ragdoll3DImpulse{
        Entity bone = NULL_ENTITY;
        Vector3 impulse;
        Vector3 point;
        bool atPoint = false;
    };

    struct DORIAX_API Ragdoll3DComponent{
#ifdef DORIAX_PHYSICS_3D
        JPH::Ragdoll* ragdoll = NULL;
#endif
        std::vector<Ragdoll3DPart> parts;

        Ragdoll3DMode mode = Ragdoll3DMode::DYNAMIC;
        float mass = 70.0f; // kg, shared by volume
        float friction = 0.5f;
        float restitution = 0.0f;
        float linearDamping = 0.05f;
        float angularDamping = 0.05f;
        float gravityFactor = 1.0f;
        // POWERED joints
        float motorFrequency = 20.0f;
        float motorDamping = 1.0f;
        float motorMaxTorque = 0.0f; // 0 is no limit
        // 1 shows the physics pose, 0 the animation
        float influence = 1.0f;
        // what its parts are and what they collide with
        uint16_t categoryBits = 1;
        uint16_t maskBits = 0xFFFF;

        bool needReloadRagdoll = true;
        bool needUpdateMode = false;
        bool loggedWait = false;

        // runtime
        std::vector<Entity> chain; // bones from the model down to the parts, parents first
        std::vector<int> chainParts; // part of each chain bone, or -1
        std::vector<Ragdoll3DImpulse> pendingImpulses;
        Ragdoll3DMode loadedMode = Ragdoll3DMode::DYNAMIC;
        Vector3 loadedScale = Vector3::UNIT_SCALE;
        uint16_t loadedCategoryBits = 1;
        uint16_t loadedMaskBits = 0xFFFF;
    };

}

#endif //RAGDOLL3D_COMPONENT_H
