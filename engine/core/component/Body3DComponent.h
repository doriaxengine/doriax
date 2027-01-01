// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#ifndef BODY3D_COMPONENT_H
#define BODY3D_COMPONENT_H

#include "Engine.h"
#include "ecs/Entity.h"
#include "math/Quaternion.h"
#include "math/Vector3.h"
#include "util/HybridArray.h"
#include <cstdint>
#include <memory>
#include <vector>

#ifdef DORIAX_PHYSICS_3D
#include "Jolt/Jolt.h"
#include "Jolt/Physics/Body/Body.h"
#endif

namespace doriax{

    enum class Shape3DType{
        SPHERE,
        BOX,
        CAPSULE,
        TAPERED_CAPSULE,
        CYLINDER,
        CONVEX_HULL,
        MESH,
        HEIGHTFIELD
    };

    enum class Shape3DSource{
        NONE,
        RAW_VERTICES,
        RAW_MESH,
        ENTITY_MESH,
        ENTITY_HEIGHTFIELD
    };

    enum class Body3DMotionQuality{
        DISCRETE,
        LINEAR_CAST
    };

    enum class Shape3DBuildQuality{
        FAVOR_RUNTIME_PERFORMANCE,
        FAVOR_BUILD_SPEED
    };

    // Same bits as JPH::EAllowedDOFs, so the backend takes them with a plain cast.
    enum Body3DAllowedDOFFlags : uint8_t {
        Body3DAllowedDOF_TranslationX = 1 << 0,
        Body3DAllowedDOF_TranslationY = 1 << 1,
        Body3DAllowedDOF_TranslationZ = 1 << 2,
        Body3DAllowedDOF_RotationX    = 1 << 3,
        Body3DAllowedDOF_RotationY    = 1 << 4,
        Body3DAllowedDOF_RotationZ    = 1 << 5,
        Body3DAllowedDOF_All          = 0x3F
    };

    struct Shape3DMesh{
        std::vector<Vector3> vertices;
        std::vector<uint16_t> indices;
    };

    struct DORIAX_API Shape3D{
#ifdef DORIAX_PHYSICS_3D
        JPH::ShapeRefC shape = NULL;
#endif
        Vector3 position = Vector3::ZERO;
        Quaternion rotation = Quaternion::IDENTITY;

        Shape3DType type = Shape3DType::SPHERE;

        float width = 1.0f;
        float height = 1.0f;
        float depth = 1.0f;

        float radius = 1.0f;
        float halfHeight = 0.5f;
        float topRadius = 0.5f;
        float bottomRadius = 0.5f;
        // kg/m3: mass = scaled volume * density (radius-1 sphere is ~4189 kg).
        // Shape2D::density is area-based and defaults to 1.
        float density = 1000.0f;

        Shape3DSource source = Shape3DSource::NONE;
        Entity sourceEntity = NULL_ENTITY;
        unsigned int samplesSize = 0;
        unsigned int bitsPerSample = 8; // heightfield, 1 to 16
        Shape3DBuildQuality buildQuality = Shape3DBuildQuality::FAVOR_RUNTIME_PERFORMANCE; // mesh

        HybridArray<Vector3, MAX_SHAPE_VERTICES_3D> vertices;
        uint16_t numVertices = 0;
        HybridArray<uint16_t, MAX_SHAPE_INDICES_3D> indices;
        uint16_t numIndices = 0;
        // a raw mesh made by code that does not fit in the arrays
        std::shared_ptr<const Shape3DMesh> largeMesh;
    };

    struct Body3DComponent{
#ifdef DORIAX_PHYSICS_3D
        JPH::BodyID body;
        // of the last body, until the new one is made
        std::shared_ptr<JPH::BodyCreationSettings> keptSettings;
#endif

        HybridArray<Shape3D, MAX_SHAPES_3D> shapes;
        size_t numShapes = 0;

        bool needReloadBody = true;
        bool needUpdateShapes = true;

        bool overrideMassProperties = false;
        Vector3 solidBoxSize;
        float solidBoxDensity = 1000.0f; // kg/m3
        bool overrideCenterOfMass = false;
        Vector3 centerOfMass; // in the body, scaled like the shapes
        
        BodyType type = BodyType::STATIC;
        Body3DMotionQuality motionQuality = Body3DMotionQuality::DISCRETE;
        float gravityFactor = 1.0f;
        float friction = 0.2f;
        float restitution = 0.0f;
        float linearDamping = 0.05f;
        float angularDamping = 0.05f;
        float maxLinearVelocity = 500.0f; // m/s
        float maxAngularVelocity = 47.12389f; // rad/s, 7.5 turns a second
        // in Water: 1 is neutral, more floats, less sinks, 0 ignores the water
        float buoyancy = 0.0f;
        float waterDrag = 0.5f;
        float waterAngularDrag = 0.01f;
        uint8_t allowedDOFs = Body3DAllowedDOF_All;
        bool sensor = false;
        // what it is and what it collides with
        uint16_t categoryBits = 1;
        uint16_t maskBits = 0xFFFF;
        bool newBody = true;
        bool loggedWait = false; // the update loop retries it, a failure only logs once
        Vector3 loadedScale = Vector3::UNIT_SCALE;
        uint16_t loadedCategoryBits = 1;
        uint16_t loadedMaskBits = 0xFFFF;
        // kinematic, moving to its Transform with a velocity
        bool followingPosition = false;
        bool followingRotation = false;
        // linear velocity it keeps while only turning to its Transform
        Vector3 keptVelocity;
        // pose before the last step, drawn towards the current one
        Vector3 previousPosition;
        Quaternion previousRotation;
        // pose physics last wrote to the Transform
        Vector3 syncedPosition;
        Quaternion syncedRotation;
    };

}

#endif //BODY3D_COMPONENT_H
