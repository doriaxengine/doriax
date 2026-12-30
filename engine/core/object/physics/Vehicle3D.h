// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#ifndef VEHICLE3D_H
#define VEHICLE3D_H

#ifndef DORIAX_PHYSICS_3D
#error "Vehicle3D needs 3D Physics, enabled in Project Settings > Build"
#endif

#include "EntityHandle.h"
#include "component/Vehicle3DComponent.h"

namespace doriax{

    // drives the Body3D of its entity on the wheels under it, forward is +Z
    class DORIAX_API Vehicle3D: public EntityHandle{
    protected:
        Vehicle3DAxle& getAxle(size_t axle) const;
        Vehicle3DComponent& getLoadedVehicle() const;
        const Vehicle3DWheel& getWheel(size_t wheel) const;

    public:
        Vehicle3D(Scene* scene, Entity entity);
        virtual ~Vehicle3D();

        Vehicle3D(const Vehicle3D& rhs);
        Vehicle3D& operator=(const Vehicle3D& rhs);

        // NULL with no dynamic body or no wheels
        JPH::VehicleConstraint* getJoltVehicle() const;

        // axles for the entities under it named as wheels, sized by their meshes
        bool findWheels();
        // either wheel can be NULL_ENTITY, returns its index
        size_t addAxle(Entity leftWheel, Entity rightWheel, float wheelRadius, float wheelWidth);
        void removeAxle(size_t axle);
        size_t getNumAxles() const;

        void setSteerAngle(size_t axle, float steerAngle);
        float getSteerAngle(size_t axle) const;

        void setDriven(size_t axle, bool driven);
        bool isDriven(size_t axle) const;

        void setHandbraked(size_t axle, bool handbraked);
        bool isHandbraked(size_t axle) const;

        void setAxleGrip(size_t axle, float grip);
        float getAxleGrip(size_t axle) const;

        void setWheelSize(size_t axle, float wheelRadius, float wheelWidth);
        // travel in m each way, frequency in Hz, a damping of 1 stops the bouncing at once
        void setSuspension(size_t axle, float travel, float frequency, float damping);

        // the driver: 1 is full, and to the right; a throttle below 0 brakes, then reverses
        float getThrottle() const;
        void setThrottle(float throttle);
        float getSteering() const;
        void setSteering(float steering);
        float getBrake() const;
        void setBrake(float brake);
        float getHandbrake() const;
        void setHandbrake(float handbrake);

        float getTopSpeed() const;
        void setTopSpeed(float topSpeed);
        float getAcceleration() const;
        void setAcceleration(float acceleration);
        float getBraking() const;
        void setBraking(float braking);
        int getGears() const;
        void setGears(int gears);
        float getGrip() const;
        void setGrip(float grip);
        float getSteerTime() const;
        void setSteerTime(float steerTime);
        float getBodyRoll() const;
        void setBodyRoll(float bodyRoll);
        float getAssist() const;
        void setAssist(float assist);

        // along the ground in m/s, below 0 goes back
        float getSpeed() const;
        // 0 is neutral, -1 reverse
        int getGear() const;
        float getRPM() const;
        bool isOnGround() const;

        // axle by axle, the left one first
        size_t getNumWheels() const;
        Entity getWheelEntity(size_t wheel) const;
        bool isWheelOnGround(size_t wheel) const;
        // 1 is the most it holds, past it the tire slides
        float getWheelSlip(size_t wheel) const;
        Entity getWheelGroundEntity(size_t wheel) const;
        Vector3 getWheelContactPosition(size_t wheel) const;
        Vector3 getWheelContactNormal(size_t wheel) const;
    };
}

#endif //VEHICLE3D_H
