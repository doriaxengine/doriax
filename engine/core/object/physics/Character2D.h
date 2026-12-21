// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#ifndef CHARACTER2D_H
#define CHARACTER2D_H

#ifndef DORIAX_PHYSICS_2D
#error "Character2D needs 2D Physics, enabled in Project Settings > Build"
#endif

#include "EntityHandle.h"
#include "math/Vector2.h"
#include "component/Character2DComponent.h"

namespace doriax{

    class DORIAX_API Character2D: public EntityHandle{
    protected:
        void checkCharacter(const Character2DComponent& character) const;

    public:
        Character2D(Scene* scene, Entity entity);
        virtual ~Character2D();

        Character2D(const Character2D& rhs);
        Character2D& operator=(const Character2D& rhs);

        float getPointsToMeterScale() const;

        // starts again from its Transform
        void load();

        // along the ground, kept until changed, points/s
        Vector2 getMoveVelocity() const;
        void setMoveVelocity(Vector2 moveVelocity);

        // leaves walkable ground at the next step, dropped when not on it
        void jump(float speed);

        // up from the ground, it leaves it
        Vector2 getLinearVelocity() const;
        void setLinearVelocity(Vector2 linearVelocity);

        // feet at the last fixed step, cameras follow the transform
        Vector2 getPosition() const;
        void setPosition(Vector2 position);

        Character2DGroundState getGroundState() const;
        bool isOnGround() const;
        // on the ground or on a slope too steep to walk
        bool isSupported() const;
        Vector2 getGroundNormal() const;
        Vector2 getGroundVelocity() const;
        Entity getGroundEntity() const;

        // keeps the feet, false when it does not fit, like under a low ceiling
        bool setShape(float height, float radius);
        float getHeight() const;
        float getRadius() const;

        float getMaxSlopeAngle() const;
        void setMaxSlopeAngle(float maxSlopeAngle);

        float getStepDown() const;
        void setStepDown(float stepDown);

        float getGravityFactor() const;
        void setGravityFactor(float gravityFactor);

        // 1 steers in the air as on the ground, 0 keeps the momentum
        float getAirControl() const;
        void setAirControl(float airControl);

        // a kinematic character only follows its Transform
        bool isKinematic() const;
        void setKinematic(bool kinematic);

        // collides where each one's category is in the other's mask
        void setBitsFilter(uint16_t category, uint16_t mask);

        uint16_t getCategoryBitsFilter() const;
        void setCategoryBitsFilter(uint16_t category);

        uint16_t getMaskBitsFilter() const;
        void setMaskBitsFilter(uint16_t mask);
    };
}

#endif //CHARACTER2D_H
