// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#ifndef VEHICLE3D_COMPONENT_H
#define VEHICLE3D_COMPONENT_H

#include "Engine.h"
#include "ecs/Entity.h"
#include "math/Quaternion.h"
#include "math/Vector3.h"
#include <vector>

#ifdef DORIAX_PHYSICS_3D
#include "Jolt/Jolt.h"
#include "Jolt/Physics/Vehicle/VehicleConstraint.h"
#endif

namespace doriax{

    // one or two wheels, entities under the vehicle, where they rest on flat ground
    struct DORIAX_API Vehicle3DAxle{
        Entity leftWheel = NULL_ENTITY;
        Entity rightWheel = NULL_ENTITY;
        // scaled like the body's shapes
        float wheelRadius = 0.35f;
        float wheelWidth = 0.25f;
        float steerAngle = 0.0f; // always degrees, below 0 turns the other way
        bool driven = false;
        bool handbrake = false;
        float grip = 1.0f; // of the vehicle's, less at the back drifts
        float suspensionTravel = 0.15f; // m, up and down from the rest
        float suspensionFrequency = 1.8f; // Hz, more is stiffer
        float suspensionDamping = 0.5f; // 1 stops the bouncing at once
    };

    // runtime, a wheel of the axles in use
    struct DORIAX_API Vehicle3DWheel{
        Entity entity = NULL_ENTITY;
        size_t axle = 0;
        // where it was placed, and its parent seen from the body
        Vector3 restPosition;
        Quaternion restRotation;
        Quaternion parentRotation;
        Vector3 parentUp; // 1 m up
        // as drawn last
        Vector3 position;
        Quaternion rotation;
        // in m up from the rest and in radians, before and after the last step
        float previousLift = 0.0f;
        float previousSteer = 0.0f;
        float previousSpin = 0.0f;
        float lift = 0.0f;
        float steer = 0.0f;
        float spin = 0.0f;

        Entity ground = NULL_ENTITY;
        Vector3 contactPosition;
        Vector3 contactNormal;
        float slip = 0.0f;
    };

    // drives the dynamic Body3D of its entity, forward is +Z
    struct DORIAX_API Vehicle3DComponent{
#ifdef DORIAX_PHYSICS_3D
        JPH::Ref<JPH::VehicleConstraint> vehicle;
#endif
        std::vector<Vehicle3DAxle> axles;

        float topSpeed = 40.0f; // m/s
        float acceleration = 6.0f; // m/s2, in the first gear
        float braking = 10.0f; // m/s2, as far as the tires hold
        int gears = 5; // 1 pulls the same at any speed
        float grip = 1.2f; // friction of the tires on the road
        float steerTime = 0.2f; // s, from straight to full lock
        float bodyRoll = 0.5f; // 1 leans as a real one, 0 stays level
        // 1 keeps it from sliding and tipping over, 0 leaves it all to the driver
        float assist = 1.0f;

        // driver
        float throttle = 0.0f; // below 0 brakes, then reverses
        float steering = 0.0f; // 1 is right
        float brake = 0.0f;
        float handbrake = 0.0f;

        // runtime
        std::vector<Vehicle3DWheel> wheels;
        float speed = 0.0f; // m/s, below 0 goes back
        float steer = 0.0f; // of the full lock
        int gear = 0;
        float shiftTime = 0.0f;
        float rpm = 0.0f;
        bool loggedWait = false;
    };

}

#endif //VEHICLE3D_COMPONENT_H
