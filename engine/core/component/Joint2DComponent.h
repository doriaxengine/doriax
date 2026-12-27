// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#ifndef JOINT2D_COMPONENT_H
#define JOINT2D_COMPONENT_H

#include "Engine.h"
#include "ecs/Entity.h"
#include "math/Vector2.h"
#ifdef DORIAX_PHYSICS_2D
#include "box2d/box2d.h"
#endif

namespace doriax{

    enum class Joint2DType{
        DISTANCE,
        REVOLUTE,
        PRISMATIC,
        //PULLEY,
        //GEAR,
        MOUSE,
        WHEEL,
        WELD,
        MOTOR
    };

    struct DORIAX_API Joint2DComponent{
#ifdef DORIAX_PHYSICS_2D
        b2JointId joint = b2_nullJointId;
        b2BodyId targetBody = b2_nullBodyId; // mouse joint target, a static body
#endif
        Joint2DType type = Joint2DType::DISTANCE;

        Entity bodyA = NULL_ENTITY;
        Entity bodyB = NULL_ENTITY;

        Vector2 anchorA = Vector2::ZERO;
        Vector2 anchorB = Vector2::ZERO;
        Vector2 axis = Vector2::ZERO;
        Vector2 target = Vector2::ZERO;

        // revolute, prismatic and wheel only
        bool limitsEnabled = false;
        float limitsMin = 0.0f;
        float limitsMax = 0.0f;
        bool motorEnabled = false;
        float motorTargetVelocity = 0.0f;
        float motorMaxForce = 0.0f; // 0 is no limit

        bool autoAnchors = true;
        bool rope = false;
        bool needUpdateJoint = true;
        bool needUpdateMotor = false; // limits too
        bool loggedWait = false; // the update loop retries it, a wait only logs once
    };

}

#endif //JOINT2D_COMPONENT_H
