// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#ifndef SOFTBODY3D_H
#define SOFTBODY3D_H

#ifndef DORIAX_PHYSICS_3D
#error "SoftBody3D needs 3D Physics, enabled in Project Settings > Build"
#endif

#include "EntityHandle.h"
#include "component/SoftBody3DComponent.h"

namespace doriax{

    class DORIAX_API SoftBody3D: public EntityHandle{
    protected:
        void checkSoftBody(const SoftBody3DComponent& softBody) const;

    public:
        SoftBody3D(Scene* scene, Entity entity);
        virtual ~SoftBody3D();

        SoftBody3D(const SoftBody3D& rhs);
        SoftBody3D& operator=(const SoftBody3D& rhs);

        JPH::BodyID getJoltBodyID() const;

        void load();

        // welded vertices, the indices pins take
        size_t getNumVertices() const;
        Vector3 getVertexPosition(size_t vertex) const;
        Vector3 getVertexVelocity(size_t vertex) const;

        // a pinned vertex follows the entity, or its skin
        bool isVertexPinned(size_t vertex) const;
        void setVertexPinned(size_t vertex, bool pinned);

        void applyImpulse(const Vector3& impulse);
        void applyImpulse(size_t vertex, const Vector3& impulse);

        bool isActive() const;
        void activate();

        float getMass() const;
        void setMass(float mass);

        float getStiffness() const;
        void setStiffness(float stiffness);

        float getBendStiffness() const;
        void setBendStiffness(float bendStiffness);

        float getPressure() const;
        void setPressure(float pressure);

        float getDamping() const;
        void setDamping(float damping);

        float getFriction() const;
        void setFriction(float friction);

        float getRestitution() const;
        void setRestitution(float restitution);

        float getGravityFactor() const;
        void setGravityFactor(float gravityFactor);

        // how much of the scene wind it feels, see Scene::setShaderParameter
        float getWindFactor() const;
        void setWindFactor(float windFactor);

        // a wind of its own in m/s, added to the scene's
        Vector3 getWindVelocity() const;
        void setWindVelocity(const Vector3& windVelocity);

        float getWindTurbulence() const;
        void setWindTurbulence(float windTurbulence);

        void setBitsFilter(uint16_t category, uint16_t mask);

        uint16_t getCategoryBitsFilter() const;
        void setCategoryBitsFilter(uint16_t category);

        uint16_t getMaskBitsFilter() const;
        void setMaskBitsFilter(uint16_t mask);

        float getVertexRadius() const;
        void setVertexRadius(float vertexRadius);

        unsigned int getIterations() const;
        void setIterations(unsigned int iterations);

        bool isTethers() const;
        void setTethers(bool tethers);

        float getMaxDistance() const;
        void setMaxDistance(float maxDistance);

        float getBackstopDistance() const;
        void setBackstopDistance(float backstopDistance);
    };
}

#endif //SOFTBODY3D_H
