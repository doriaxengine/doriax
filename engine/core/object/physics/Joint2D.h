// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#ifndef JOINT2D_H
#define JOINT2D_H

#include "EntityHandle.h"

namespace doriax{

    class DORIAX_API Joint2D: public EntityHandle{
    public:
        Joint2D(Scene* scene);
        Joint2D(Scene* scene, Entity entity);
        virtual ~Joint2D();

        Joint2D(const Joint2D& rhs);
        Joint2D& operator=(const Joint2D& rhs);

        b2JointId getBox2DJoint() const;

        void setDistanceJoint(Entity bodyA, Entity bodyB);
        void setDistanceJoint(Entity bodyA, Entity bodyB, Vector2 worldAnchorOnBodyA, Vector2 worldAnchorOnBodyB, bool rope);
        void setRevoluteJoint(Entity bodyA, Entity bodyB, Vector2 worldAnchor);
        void setPrismaticJoint(Entity bodyA, Entity bodyB, Vector2 worldAnchor, Vector2 worldAxis);
        //void setPulleyJoint(Entity bodyA, Entity bodyB, Vector2 groundAnchorA, Vector2 groundAnchorB, Vector2 worldAnchorOnBodyA, Vector2 worldAnchorOnBodyB, Vector2 worldAxis, float ratio);
        //void setGearJoint(Entity bodyA, Entity bodyB, Entity revoluteJoint, Entity prismaticJoint, float ratio);
        void setMouseJoint(Entity bodyA, Entity bodyB, Vector2 target);
        void setWheelJoint(Entity bodyA, Entity bodyB, Vector2 worldAnchor, Vector2 worldAxis);
        void setWeldJoint(Entity bodyA, Entity bodyB, Vector2 worldAnchor);
        //void setFrictionJoint(Entity bodyA, Entity bodyB, Vector2 worldAnchor);
        void setMotorJoint(Entity bodyA, Entity bodyB);

        Joint2DType getType();

        // revolute, prismatic and wheel only
        void setLimits(float limitsMin, float limitsMax);
        void setLimitsEnabled(bool limitsEnabled);
        bool isLimitsEnabled() const;
        float getLimitsMin() const;
        float getLimitsMax() const;

        void setMotorEnabled(bool motorEnabled);
        bool isMotorEnabled() const;

        void setMotorTargetVelocity(float velocity);
        float getMotorTargetVelocity() const;

        void setMotorMaxForce(float maxForce);
        float getMotorMaxForce() const;

        // revolute angle or prismatic position
        float getCurrentPosition() const;
    };
}

#endif //BODY2D_H