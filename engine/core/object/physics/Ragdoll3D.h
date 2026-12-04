// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#ifndef RAGDOLL3D_H
#define RAGDOLL3D_H

#ifndef DORIAX_PHYSICS_3D
#error "Ragdoll3D needs 3D Physics, enabled in Project Settings > Build"
#endif

#include "EntityHandle.h"
#include "component/Ragdoll3DComponent.h"

namespace doriax{

    class DORIAX_API Ragdoll3D: public EntityHandle{
    protected:
        void checkRagdoll(const Ragdoll3DComponent& ragdoll) const;
        JPH::BodyID getPartBodyID(Entity bone) const;
        std::string getBoneName(Entity bone) const;

    public:
        Ragdoll3D(Scene* scene, Entity entity);
        virtual ~Ragdoll3D();

        Ragdoll3D(const Ragdoll3D& rhs);
        Ragdoll3D& operator=(const Ragdoll3D& rhs);

        JPH::Ragdoll* getJoltRagdoll() const;

        void load();

        // parts fitted to the skin, bones under minBoneSize join parents
        void generateParts();
        void generateParts(float minBoneSize);

        size_t getNumParts() const;
        Entity getPartBone(size_t part) const;

        Ragdoll3DMode getMode() const;
        void setMode(Ragdoll3DMode mode);

        // a kinematic part follows the animation in every mode
        bool isPartKinematic(Entity bone) const;
        void setPartKinematic(Entity bone, bool kinematic);

        // 1 shows the physics pose, 0 the animation
        float getInfluence() const;
        void setInfluence(float influence);

        void applyImpulse(const Vector3& impulse);
        void applyImpulse(Entity bone, const Vector3& impulse);
        void applyImpulse(Entity bone, const Vector3& impulse, const Vector3& point);

        void setLinearVelocity(const Vector3& linearVelocity);
        Vector3 getLinearVelocity(Entity bone) const;
        // part at the last fixed step, cameras follow the bone's transform
        Vector3 getPosition(Entity bone) const;

        // first part at the last fixed step, cameras follow its bone
        Vector3 getRootPosition() const;

        bool isActive() const;
        void activate();

        float getMass() const;
        void setMass(float mass);

        float getFriction() const;
        void setFriction(float friction);

        float getRestitution() const;
        void setRestitution(float restitution);

        float getGravityFactor() const;
        void setGravityFactor(float gravityFactor);

        void setBitsFilter(uint16_t category, uint16_t mask);

        uint16_t getCategoryBitsFilter() const;
        void setCategoryBitsFilter(uint16_t category);

        uint16_t getMaskBitsFilter() const;
        void setMaskBitsFilter(uint16_t mask);

        float getMotorFrequency() const;
        void setMotorFrequency(float motorFrequency);

        float getMotorDamping() const;
        void setMotorDamping(float motorDamping);

        // 0 is no limit
        float getMotorMaxTorque() const;
        void setMotorMaxTorque(float motorMaxTorque);
    };
}

#endif //RAGDOLL3D_H
