// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#ifndef CHARACTER2D_COMPONENT_H
#define CHARACTER2D_COMPONENT_H

#include "Engine.h"
#include "math/Vector2.h"
#include "math/Vector3.h"
#include "ecs/Entity.h"
#include <cstdint>

#ifdef DORIAX_PHYSICS_2D
#include "box2d/box2d.h"
#endif

namespace doriax{

    enum class Character2DGroundState{
        ON_GROUND,
        ON_STEEP_GROUND,
        IN_AIR
    };

    struct DORIAX_API Character2DComponent{
        // capsule standing on the entity origin, caps included, points
        float height = 64.0f;
        float radius = 16.0f;

        float maxSlopeAngle = 45.0f; // always degrees
        float stepDown = 16.0f; // points, 0 does not follow the ground down
        float gravityFactor = 1.0f;
        float airControl = 1.0f;
        // only follows its Transform, no gravity or movement of its own
        bool kinematic = false;
        // what it is and what it collides with
        uint16_t categoryBits = 1;
        uint16_t maskBits = 0xFFFF;
        // the filter its ground was last found with
        uint16_t loadedCategoryBits = 1;
        uint16_t loadedMaskBits = 0xFFFF;

        Vector2 moveVelocity = Vector2::ZERO; // points/s
        float jumpSpeed = 0.0f; // points/s
        bool needJump = false;

        bool loaded = false;
        // the ground found before its first step may miss bodies not built yet
        bool stepped = false;
        Character2DGroundState groundState = Character2DGroundState::IN_AIR;
        Entity groundEntity = NULL_ENTITY;
#ifdef DORIAX_PHYSICS_2D
        // state in Box2D meters, the feet in the world
        b2Vec2 position = b2Vec2_zero;
        b2Vec2 velocity = b2Vec2_zero;
        b2Vec2 groundNormal = b2Vec2_zero;
        b2Vec2 groundVelocity = b2Vec2_zero;
        b2BodyId groundBody = b2_nullBodyId;
        // the feet in the ground body frame
        b2Vec2 groundAnchor = b2Vec2_zero;
        // position before the last step, drawn towards the current one
        b2Vec2 previousPosition = b2Vec2_zero;
#endif
        // an entity it cannot move, reported once
        bool loggedInvalid = false;
        // position physics last wrote to the Transform
        Vector3 syncedPosition;
    };

}

#endif //CHARACTER2D_COMPONENT_H
