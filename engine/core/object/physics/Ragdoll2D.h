// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#ifndef RAGDOLL2D_H
#define RAGDOLL2D_H

#include "EntityHandle.h"
#include "component/Ragdoll2DComponent.h"

namespace doriax{

    class DORIAX_API Ragdoll2D: public EntityHandle{
    protected:
        void checkRagdoll(const Ragdoll2DComponent& ragdoll) const;
        Ragdoll2DBody* findBody(Entity bone) const;
        Ragdoll2DPart* findPart(Entity bone) const;
        float getPointsToMeterScale() const;
        bool refuseChange() const;

    public:
        Ragdoll2D(Scene* scene, Entity entity);
        virtual ~Ragdoll2D();

        Ragdoll2D(const Ragdoll2D& rhs);
        Ragdoll2D& operator=(const Ragdoll2D& rhs);

        void load();

        // a capsule along each bone, bones under minBoneSize left out
        void generateParts();
        void generateParts(float minBoneSize);

        size_t getNumParts() const;
        Entity getPartBone(size_t part) const;

        Ragdoll2DMode getMode() const;
        void setMode(Ragdoll2DMode mode);

        // a kinematic part follows the animation in every mode
        bool isPartKinematic(Entity bone) const;
        void setPartKinematic(Entity bone, bool kinematic);

        // pushes wait for a mode that simulates
        void applyImpulse(const Vector2& impulse);
        void applyImpulse(Entity bone, const Vector2& impulse);
        void applyImpulse(Entity bone, const Vector2& impulse, const Vector2& point);

        void setLinearVelocity(const Vector2& linearVelocity);
        Vector2 getLinearVelocity(Entity bone) const;
        Vector2 getPosition(Entity bone) const;

        // of its first part, the pelvis of a character
        Vector2 getRootPosition() const;

        float getMass() const;
        void setMass(float mass);

        float getFriction() const;
        void setFriction(float friction);

        float getRestitution() const;
        void setRestitution(float restitution);

        float getGravityScale() const;
        void setGravityScale(float gravityScale);

        void setBitsFilter(uint16_t category, uint16_t mask);

        uint16_t getCategoryBitsFilter() const;
        void setCategoryBitsFilter(uint16_t category);

        uint16_t getMaskBitsFilter() const;
        void setMaskBitsFilter(uint16_t mask);

        float getMotorFrequency() const;
        void setMotorFrequency(float motorFrequency);

        float getMotorDamping() const;
        void setMotorDamping(float motorDamping);

        float getJointFriction() const;
        void setJointFriction(float jointFriction);
    };

}

#endif //RAGDOLL2D_H
