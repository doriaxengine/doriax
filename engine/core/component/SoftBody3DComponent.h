// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#ifndef SOFTBODY3D_COMPONENT_H
#define SOFTBODY3D_COMPONENT_H

#include "Engine.h"
#include "ecs/Entity.h"
#include "buffer/Attribute.h"
#include "math/Matrix4.h"
#include "math/Vector3.h"
#include "math/Vector4.h"
#include "render/Render.h"
#include <cstdint>
#include <memory>
#include <vector>

#ifdef DORIAX_PHYSICS_3D
#include "Jolt/Jolt.h"
#include "Jolt/Physics/Body/BodyID.h"
#endif

namespace doriax{

    // a mesh vertex attribute, in eBuffers or the mesh buffer (-1)
    struct SoftBody3DAttribute{
        int buffer = -1;
        Attribute attribute;
        bool used = false;
    };

    // vertices of one or more submeshes sharing a position attribute
    struct SoftBody3DRange{
        SoftBody3DAttribute position;
        SoftBody3DAttribute normal;
        SoftBody3DAttribute tangent;
        uint32_t first = 0;
        uint32_t count = 0;
    };

    // a copy of an external buffer, as models share their files
    struct SoftBody3DBufferCopy{
        int buffer = 0;
        unsigned char* original = NULL;
        BufferUsage usage = BufferUsage::IMMUTABLE;
        std::shared_ptr<std::vector<unsigned char>> data;
    };

    struct DORIAX_API SoftBody3DComponent{
#ifdef DORIAX_PHYSICS_3D
        JPH::BodyID body;
#endif
        float mass = 1.0f; // kg, shared by the free vertices
        float stiffness = 1.0f; // 1 keeps the edges, lower stretches
        float bendStiffness = 0.0f; // 0 folds freely
        float pressure = 0.0f; // inflates a closed mesh
        float damping = 0.1f;
        float friction = 0.5f;
        float restitution = 0.0f;
        float gravityFactor = 1.0f;
        float windFactor = 0.0f; // of the scene wind, Wind.velocity
        Vector3 windVelocity = Vector3::ZERO; // m/s, of its own
        float windTurbulence = 0.5f; // eddies, which make it flutter
        float vertexRadius = 0.01f;
        unsigned int iterations = 5;
        // keeps vertices within their rest distance of the pins
        bool tethers = true;
        // from the pose of the pins or the skin, 0 is no limit
        float maxDistance = 0.0f;
        // how far behind the skin a vertex can go, 0 is off
        float backstopDistance = 0.0f;
        // what it is and what it collides with
        uint16_t categoryBits = 1;
        uint16_t maskBits = 0xFFFF;

        std::vector<uint32_t> pinnedVertices; // welded vertices, see getVertices

        bool needReloadSoftBody = true;

        // runtime, rebuilt on load
        std::vector<SoftBody3DRange> ranges;
        std::vector<uint32_t> vertexMap; // welded vertex of each mesh vertex
        std::vector<uint32_t> faces; // welded vertices, three per face
        std::vector<Vector3> restNormals; // per mesh vertex
        std::vector<Vector4> restTangents;
        std::vector<Vector3> restFaceNormals; // per welded vertex
        std::vector<SoftBody3DBufferCopy> bufferCopies;
        std::vector<unsigned char> restBuffer; // the mesh buffer before the first write
        std::vector<Entity> joints; // the entity itself, or its skin
        std::vector<Matrix4> jointMatrices; // world, at the last step
        std::vector<Vector3> previousPositions; // world, before the last step
        std::vector<Vector3> positions; // world, after the last step
        float windPhase = 0.0f; // of the eddies
        Matrix4 loadedTransform;
        Vector3 loadedScale = Vector3::UNIT_SCALE;
        uint64_t loadedSignature = 0;
        uint16_t loadedCategoryBits = 1;
        uint16_t loadedMaskBits = 0xFFFF;
        bool hardSkin = false;
        bool written = false; // the mesh holds simulated vertices
        bool loggedWait = false;
        bool loggedLoose = false; // nothing holds its shape
    };

}

#endif //SOFTBODY3D_COMPONENT_H
