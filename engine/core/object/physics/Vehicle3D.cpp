// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#include "Vehicle3D.h"

#include "subsystem/PhysicsSystem.h"

using namespace doriax;

Vehicle3D::Vehicle3D(Scene* scene, Entity entity): EntityHandle(scene, entity){
}

Vehicle3D::~Vehicle3D(){
}

Vehicle3D::Vehicle3D(const Vehicle3D& rhs): EntityHandle(rhs){
}

Vehicle3D& Vehicle3D::operator=(const Vehicle3D& rhs){
    EntityHandle::operator = (rhs);

    return *this;
}

Vehicle3DAxle& Vehicle3D::getAxle(size_t axle) const{
    Vehicle3DComponent& vehicle = getComponent<Vehicle3DComponent>();
    if (axle >= vehicle.axles.size()){
        Log::error("Cannot find axle %zu of vehicle", axle);
        throw std::runtime_error("Cannot find axle");
    }

    return vehicle.axles[axle];
}

Vehicle3DComponent& Vehicle3D::getLoadedVehicle() const{
    Vehicle3DComponent& vehicle = getComponent<Vehicle3DComponent>();
    PhysicsSystem* physics = scene->getSystem<PhysicsSystem>().get();
    // a script's init runs before the first step
    if (!vehicle.vehicle && scene->findComponent<Body3DComponent>(entity)){
        physics->loadAndPlaceBody3D(entity);
    }
    physics->loadVehicle3D(entity);

    return vehicle;
}

const Vehicle3DWheel& Vehicle3D::getWheel(size_t wheel) const{
    Vehicle3DComponent& vehicle = getLoadedVehicle();
    if (wheel >= vehicle.wheels.size()){
        Log::error("Cannot find wheel %zu of vehicle", wheel);
        throw std::runtime_error("Cannot find wheel");
    }

    return vehicle.wheels[wheel];
}

JPH::VehicleConstraint* Vehicle3D::getJoltVehicle() const{
    return getLoadedVehicle().vehicle;
}

bool Vehicle3D::findWheels(){
    // measured at their rest, not steered
    scene->getSystem<PhysicsSystem>()->setVehicle3DWheels(entity, getComponent<Vehicle3DComponent>(), {});
    std::vector<Vehicle3DAxle> axles = PhysicsSystem::findVehicle3DAxles(scene, entity);
    if (axles.empty()){
        return false;
    }
    getComponent<Vehicle3DComponent>().axles = axles;

    return true;
}

size_t Vehicle3D::addAxle(Entity leftWheel, Entity rightWheel, float wheelRadius, float wheelWidth){
    Vehicle3DComponent& vehicle = getComponent<Vehicle3DComponent>();
    Vehicle3DAxle axle;
    axle.leftWheel = leftWheel;
    axle.rightWheel = rightWheel;
    axle.wheelRadius = wheelRadius;
    axle.wheelWidth = wheelWidth;
    vehicle.axles.push_back(axle);

    return vehicle.axles.size() - 1;
}

void Vehicle3D::removeAxle(size_t axle){
    getAxle(axle);
    Vehicle3DComponent& vehicle = getComponent<Vehicle3DComponent>();
    vehicle.axles.erase(vehicle.axles.begin() + axle);
}

size_t Vehicle3D::getNumAxles() const{
    return getComponent<Vehicle3DComponent>().axles.size();
}

void Vehicle3D::setSteerAngle(size_t axle, float steerAngle){
    getAxle(axle).steerAngle = steerAngle;
}

float Vehicle3D::getSteerAngle(size_t axle) const{
    return getAxle(axle).steerAngle;
}

void Vehicle3D::setDriven(size_t axle, bool driven){
    getAxle(axle).driven = driven;
}

bool Vehicle3D::isDriven(size_t axle) const{
    return getAxle(axle).driven;
}

void Vehicle3D::setHandbraked(size_t axle, bool handbraked){
    getAxle(axle).handbrake = handbraked;
}

bool Vehicle3D::isHandbraked(size_t axle) const{
    return getAxle(axle).handbrake;
}

void Vehicle3D::setAxleGrip(size_t axle, float grip){
    getAxle(axle).grip = grip;
}

float Vehicle3D::getAxleGrip(size_t axle) const{
    return getAxle(axle).grip;
}

void Vehicle3D::setWheelSize(size_t axle, float wheelRadius, float wheelWidth){
    getAxle(axle).wheelRadius = wheelRadius;
    getAxle(axle).wheelWidth = wheelWidth;
}

void Vehicle3D::setSuspension(size_t axle, float travel, float frequency, float damping){
    getAxle(axle).suspensionTravel = travel;
    getAxle(axle).suspensionFrequency = frequency;
    getAxle(axle).suspensionDamping = damping;
}

float Vehicle3D::getThrottle() const{
    return getComponent<Vehicle3DComponent>().throttle;
}

void Vehicle3D::setThrottle(float throttle){
    getComponent<Vehicle3DComponent>().throttle = throttle;
}

float Vehicle3D::getSteering() const{
    return getComponent<Vehicle3DComponent>().steering;
}

void Vehicle3D::setSteering(float steering){
    getComponent<Vehicle3DComponent>().steering = steering;
}

float Vehicle3D::getBrake() const{
    return getComponent<Vehicle3DComponent>().brake;
}

void Vehicle3D::setBrake(float brake){
    getComponent<Vehicle3DComponent>().brake = brake;
}

float Vehicle3D::getHandbrake() const{
    return getComponent<Vehicle3DComponent>().handbrake;
}

void Vehicle3D::setHandbrake(float handbrake){
    getComponent<Vehicle3DComponent>().handbrake = handbrake;
}

float Vehicle3D::getTopSpeed() const{
    return getComponent<Vehicle3DComponent>().topSpeed;
}

void Vehicle3D::setTopSpeed(float topSpeed){
    getComponent<Vehicle3DComponent>().topSpeed = topSpeed;
}

float Vehicle3D::getAcceleration() const{
    return getComponent<Vehicle3DComponent>().acceleration;
}

void Vehicle3D::setAcceleration(float acceleration){
    getComponent<Vehicle3DComponent>().acceleration = acceleration;
}

float Vehicle3D::getBraking() const{
    return getComponent<Vehicle3DComponent>().braking;
}

void Vehicle3D::setBraking(float braking){
    getComponent<Vehicle3DComponent>().braking = braking;
}

int Vehicle3D::getGears() const{
    return getComponent<Vehicle3DComponent>().gears;
}

void Vehicle3D::setGears(int gears){
    getComponent<Vehicle3DComponent>().gears = gears;
}

float Vehicle3D::getGrip() const{
    return getComponent<Vehicle3DComponent>().grip;
}

void Vehicle3D::setGrip(float grip){
    getComponent<Vehicle3DComponent>().grip = grip;
}

float Vehicle3D::getSteerTime() const{
    return getComponent<Vehicle3DComponent>().steerTime;
}

void Vehicle3D::setSteerTime(float steerTime){
    getComponent<Vehicle3DComponent>().steerTime = steerTime;
}

float Vehicle3D::getBodyRoll() const{
    return getComponent<Vehicle3DComponent>().bodyRoll;
}

void Vehicle3D::setBodyRoll(float bodyRoll){
    getComponent<Vehicle3DComponent>().bodyRoll = bodyRoll;
}

float Vehicle3D::getAssist() const{
    return getComponent<Vehicle3DComponent>().assist;
}

void Vehicle3D::setAssist(float assist){
    getComponent<Vehicle3DComponent>().assist = assist;
}

float Vehicle3D::getSpeed() const{
    return getComponent<Vehicle3DComponent>().speed;
}

int Vehicle3D::getGear() const{
    return getComponent<Vehicle3DComponent>().gear;
}

float Vehicle3D::getRPM() const{
    return getComponent<Vehicle3DComponent>().rpm;
}

bool Vehicle3D::isOnGround() const{
    for (const Vehicle3DWheel& wheel : getComponent<Vehicle3DComponent>().wheels){
        if (wheel.ground != NULL_ENTITY){
            return true;
        }
    }

    return false;
}

size_t Vehicle3D::getNumWheels() const{
    return getLoadedVehicle().wheels.size();
}

Entity Vehicle3D::getWheelEntity(size_t wheel) const{
    return getWheel(wheel).entity;
}

bool Vehicle3D::isWheelOnGround(size_t wheel) const{
    return getWheel(wheel).ground != NULL_ENTITY;
}

float Vehicle3D::getWheelSlip(size_t wheel) const{
    return getWheel(wheel).slip;
}

Entity Vehicle3D::getWheelGroundEntity(size_t wheel) const{
    return getWheel(wheel).ground;
}

Vector3 Vehicle3D::getWheelContactPosition(size_t wheel) const{
    return getWheel(wheel).contactPosition;
}

Vector3 Vehicle3D::getWheelContactNormal(size_t wheel) const{
    return getWheel(wheel).contactNormal;
}
