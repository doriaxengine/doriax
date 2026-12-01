// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#ifndef RAGDOLL2D_COMPONENT_H
#define RAGDOLL2D_COMPONENT_H

#include "Engine.h"
#include "ecs/Entity.h"
#include "math/Quaternion.h"
#include "math/Vector2.h"
#include "math/Vector3.h"
#include <string>
#include <vector>

#ifdef DORIAX_PHYSICS_2D
#include "box2d/box2d.h"
#endif

namespace doriax{

    enum class Ragdoll2DMode{
        KINEMATIC, // follows the animation, pushing bodies
        DYNAMIC, // falls limp
        POWERED // falls, its joints driven to the animation
    };

    enum class Ragdoll2DShape{
        CAPSULE,
        BOX,
        CIRCLE
    };

    // a body on a bone, joined to its nearest parent's part
    struct DORIAX_API Ragdoll2DPart{
        std::string bone;
        Ragdoll2DShape shape = Ragdoll2DShape::CAPSULE;
        // in the bone frame, in points
        Vector2 position = Vector2(0.0f, 0.0f);
        float rotation = 0.0f; // degrees, capsule along X
        float radius = 8.0f;
        float halfLength = 24.0f;
        Vector2 size = Vector2(48.0f, 16.0f); // box
        // joint at the bone origin, degrees from the rest pose
        float lowerAngle = -45.0f;
        float upperAngle = 45.0f;
        // follows the animation in every mode
        bool kinematic = false;
    };

    // a part's body, kept apart so editing parts never loses it
    struct DORIAX_API Ragdoll2DBody{
        Entity entity = NULL_ENTITY;
        int part = -1; // the part it was built from
        int parent = -1; // the body it hangs from
#ifdef DORIAX_PHYSICS_2D
        b2BodyId body = b2_nullBodyId;
        b2JointId joint = b2_nullJointId;
#endif
        bool kinematic = false;
        // the pose physics wrote, to tell an animated one from it
        Vector3 syncedPosition;
        Quaternion syncedRotation;
        bool synced = false;
        // its local pose from the animation, under what physics writes
        Vector3 animatedPosition;
        Quaternion animatedRotation;
        // the animation or a script posed it since the frame began
        bool posed = false;
        // joint angle the animation asks for, radians from rest
        float targetAngle = 0.0f;
        // the one the joint has, so a change wakes it
        float jointTarget = 0.0f;
    };

    // a push on a bone that waits for a mode switch
    struct DORIAX_API Ragdoll2DImpulse{
        Entity bone = NULL_ENTITY;
        Vector2 impulse;
        Vector2 point;
        bool atPoint = false;
    };

    // on the entity its bones are under
    struct DORIAX_API Ragdoll2DComponent{
        std::vector<Ragdoll2DPart> parts;

        Ragdoll2DMode mode = Ragdoll2DMode::DYNAMIC;
        float mass = 70.0f; // kg, shared by area
        float friction = 0.5f;
        float restitution = 0.0f;
        float linearDamping = 0.05f;
        float angularDamping = 0.5f;
        float gravityScale = 1.0f;
        // POWERED joints
        float motorFrequency = 8.0f;
        float motorDamping = 1.0f;
        // torque its joints resist turning with, in N.m
        float jointFriction = 0.0f;
        // what its parts are and what they collide with, never each other
        uint16_t categoryBits = 1;
        uint16_t maskBits = 0xFFFF;

        bool needReloadRagdoll = true;
        bool needUpdateMode = false;

        // runtime
        bool loaded = false;
        std::vector<Ragdoll2DBody> bodies; // parents first
        std::vector<Ragdoll2DImpulse> pendingImpulses;
        Ragdoll2DMode loadedMode = Ragdoll2DMode::DYNAMIC;
        Vector2 loadedScale = Vector2(1.0f, 1.0f);
    };

}

#endif //RAGDOLL2D_COMPONENT_H
