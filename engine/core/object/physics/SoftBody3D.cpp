// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#include "SoftBody3D.h"

#include "subsystem/PhysicsSystem.h"
#include "util/JoltPhysicsAux.h"

#include <algorithm>

using namespace doriax;

SoftBody3D::SoftBody3D(Scene* scene, Entity entity): EntityHandle(scene, entity){
}

SoftBody3D::~SoftBody3D(){
}

SoftBody3D::SoftBody3D(const SoftBody3D& rhs): EntityHandle(rhs){
}

SoftBody3D& SoftBody3D::operator=(const SoftBody3D& rhs){
    EntityHandle::operator = (rhs);

    return *this;
}

void SoftBody3D::checkSoftBody(const SoftBody3DComponent& softBody) const{
    if (softBody.body.IsInvalid()){
        // a script's init runs before the first step
        scene->getSystem<PhysicsSystem>()->loadSoftBody3D(entity);

        if (softBody.body.IsInvalid()){
            Log::error("SoftBody3D is not loaded");
            throw std::runtime_error("SoftBody3D is not loaded");
        }
    }
}

JPH::BodyID SoftBody3D::getJoltBodyID() const{
    SoftBody3DComponent& softBody = getComponent<SoftBody3DComponent>();

    checkSoftBody(softBody);

    return softBody.body;
}

void SoftBody3D::load(){
    SoftBody3DComponent& softBody = getComponent<SoftBody3DComponent>();
    softBody.needReloadSoftBody = true;

    scene->getSystem<PhysicsSystem>()->loadSoftBody3D(entity);
}

size_t SoftBody3D::getNumVertices() const{
    std::vector<Vector3> positions;
    PhysicsSystem::getSoftBody3DVertices(scene, entity, positions);

    return positions.size();
}

Vector3 SoftBody3D::getVertexPosition(size_t vertex) const{
    std::vector<Vector3> positions;
    PhysicsSystem::getSoftBody3DVertices(scene, entity, positions);

    if (vertex < positions.size()){
        return positions[vertex];
    }else{
        Log::error("Cannot find vertex %zu of soft body", vertex);
    }

    return Vector3::ZERO;
}

Vector3 SoftBody3D::getVertexVelocity(size_t vertex) const{
    JPH::BodyLockRead lock(scene->getSystem<PhysicsSystem>()->getBodyLockInterface3D(), getJoltBodyID());
    if (lock.Succeeded()){
        const JPH::SoftBodyMotionProperties* motion = static_cast<const JPH::SoftBodyMotionProperties*>(lock.GetBody().GetMotionProperties());
        if (vertex < motion->GetVertices().size()){
            const JPH::Vec3 velocity = lock.GetBody().GetCenterOfMassTransform().Multiply3x3(motion->GetVertex((JPH::uint)vertex).mVelocity);

            return Vector3(velocity.GetX(), velocity.GetY(), velocity.GetZ());
        }else{
            Log::error("Cannot find vertex %zu of soft body", vertex);
        }
    }

    return Vector3::ZERO;
}

bool SoftBody3D::isVertexPinned(size_t vertex) const{
    const std::vector<uint32_t>& pinned = getComponent<SoftBody3DComponent>().pinnedVertices;

    return std::find(pinned.begin(), pinned.end(), (uint32_t)vertex) != pinned.end();
}

void SoftBody3D::setVertexPinned(size_t vertex, bool pinned){
    SoftBody3DComponent& softBody = getComponent<SoftBody3DComponent>();

    auto it = std::find(softBody.pinnedVertices.begin(), softBody.pinnedVertices.end(), (uint32_t)vertex);
    if (pinned && it == softBody.pinnedVertices.end()){
        softBody.pinnedVertices.push_back((uint32_t)vertex);
        softBody.needReloadSoftBody = true;
    }else if (!pinned && it != softBody.pinnedVertices.end()){
        softBody.pinnedVertices.erase(it);
        softBody.needReloadSoftBody = true;
    }
}

// spread over the free vertices, like a push on the whole body
void SoftBody3D::applyImpulse(const Vector3& impulse){
    const JPH::BodyID id = getJoltBodyID();
    {
        JPH::BodyLockWrite lock(scene->getSystem<PhysicsSystem>()->getBodyLockInterface3D(), id);
        if (!lock.Succeeded()){
            return;
        }
        JPH::SoftBodyMotionProperties* motion = static_cast<JPH::SoftBodyMotionProperties*>(lock.GetBody().GetMotionProperties());
        float mass = 0.0f;
        for (const JPH::SoftBodyVertex& vertex : motion->GetVertices()){
            mass += vertex.mInvMass > 0.0f ? 1.0f / vertex.mInvMass : 0.0f;
        }
        if (mass <= 0.0f){
            return;
        }
        const JPH::Vec3 velocity = lock.GetBody().GetCenterOfMassTransform().Multiply3x3Transposed(JPH::Vec3(impulse.x, impulse.y, impulse.z)) / mass;
        for (JPH::SoftBodyVertex& vertex : motion->GetVertices()){
            if (vertex.mInvMass > 0.0f){
                vertex.mVelocity += velocity;
            }
        }
    }
    activate();
}

void SoftBody3D::applyImpulse(size_t vertex, const Vector3& impulse){
    const JPH::BodyID id = getJoltBodyID();
    {
        JPH::BodyLockWrite lock(scene->getSystem<PhysicsSystem>()->getBodyLockInterface3D(), id);
        if (!lock.Succeeded()){
            return;
        }
        JPH::SoftBodyMotionProperties* motion = static_cast<JPH::SoftBodyMotionProperties*>(lock.GetBody().GetMotionProperties());
        if (vertex < motion->GetVertices().size()){
            JPH::SoftBodyVertex& target = motion->GetVertex((JPH::uint)vertex);
            target.mVelocity += lock.GetBody().GetCenterOfMassTransform().Multiply3x3Transposed(JPH::Vec3(impulse.x, impulse.y, impulse.z)) * target.mInvMass;
        }else{
            Log::error("Cannot find vertex %zu of soft body", vertex);
            return;
        }
    }
    activate();
}

bool SoftBody3D::isActive() const{
    return scene->getSystem<PhysicsSystem>()->getBodyInterface3D().IsActive(getJoltBodyID());
}

void SoftBody3D::activate(){
    scene->getSystem<PhysicsSystem>()->getBodyInterface3D().ActivateBody(getJoltBodyID());
}

float SoftBody3D::getMass() const{
    return getComponent<SoftBody3DComponent>().mass;
}

void SoftBody3D::setMass(float mass){
    SoftBody3DComponent& softBody = getComponent<SoftBody3DComponent>();
    softBody.mass = mass;
    softBody.needReloadSoftBody = true;
}

float SoftBody3D::getStiffness() const{
    return getComponent<SoftBody3DComponent>().stiffness;
}

void SoftBody3D::setStiffness(float stiffness){
    SoftBody3DComponent& softBody = getComponent<SoftBody3DComponent>();
    softBody.stiffness = stiffness;
    softBody.needReloadSoftBody = true;
}

float SoftBody3D::getBendStiffness() const{
    return getComponent<SoftBody3DComponent>().bendStiffness;
}

void SoftBody3D::setBendStiffness(float bendStiffness){
    SoftBody3DComponent& softBody = getComponent<SoftBody3DComponent>();
    softBody.bendStiffness = bendStiffness;
    softBody.needReloadSoftBody = true;
}

float SoftBody3D::getPressure() const{
    return getComponent<SoftBody3DComponent>().pressure;
}

void SoftBody3D::setPressure(float pressure){
    getComponent<SoftBody3DComponent>().pressure = pressure;
}

float SoftBody3D::getDamping() const{
    return getComponent<SoftBody3DComponent>().damping;
}

void SoftBody3D::setDamping(float damping){
    getComponent<SoftBody3DComponent>().damping = damping;
}

float SoftBody3D::getFriction() const{
    return getComponent<SoftBody3DComponent>().friction;
}

void SoftBody3D::setFriction(float friction){
    getComponent<SoftBody3DComponent>().friction = friction;
}

float SoftBody3D::getRestitution() const{
    return getComponent<SoftBody3DComponent>().restitution;
}

void SoftBody3D::setRestitution(float restitution){
    getComponent<SoftBody3DComponent>().restitution = restitution;
}

float SoftBody3D::getGravityFactor() const{
    return getComponent<SoftBody3DComponent>().gravityFactor;
}

void SoftBody3D::setGravityFactor(float gravityFactor){
    getComponent<SoftBody3DComponent>().gravityFactor = gravityFactor;
}

float SoftBody3D::getWindFactor() const{
    return getComponent<SoftBody3DComponent>().windFactor;
}

void SoftBody3D::setWindFactor(float windFactor){
    getComponent<SoftBody3DComponent>().windFactor = windFactor;
}

Vector3 SoftBody3D::getWindVelocity() const{
    return getComponent<SoftBody3DComponent>().windVelocity;
}

void SoftBody3D::setWindVelocity(const Vector3& windVelocity){
    getComponent<SoftBody3DComponent>().windVelocity = windVelocity;
}

float SoftBody3D::getWindTurbulence() const{
    return getComponent<SoftBody3DComponent>().windTurbulence;
}

void SoftBody3D::setWindTurbulence(float windTurbulence){
    getComponent<SoftBody3DComponent>().windTurbulence = windTurbulence;
}

void SoftBody3D::setBitsFilter(uint16_t category, uint16_t mask){
    SoftBody3DComponent& softBody = getComponent<SoftBody3DComponent>();
    softBody.categoryBits = category;
    softBody.maskBits = mask;

    scene->getSystem<PhysicsSystem>()->applySoftBody3DFilter(softBody);
}

uint16_t SoftBody3D::getCategoryBitsFilter() const{
    return getComponent<SoftBody3DComponent>().categoryBits;
}

void SoftBody3D::setCategoryBitsFilter(uint16_t category){
    setBitsFilter(category, getComponent<SoftBody3DComponent>().maskBits);
}

uint16_t SoftBody3D::getMaskBitsFilter() const{
    return getComponent<SoftBody3DComponent>().maskBits;
}

void SoftBody3D::setMaskBitsFilter(uint16_t mask){
    setBitsFilter(getComponent<SoftBody3DComponent>().categoryBits, mask);
}

float SoftBody3D::getVertexRadius() const{
    return getComponent<SoftBody3DComponent>().vertexRadius;
}

void SoftBody3D::setVertexRadius(float vertexRadius){
    getComponent<SoftBody3DComponent>().vertexRadius = vertexRadius;
}

unsigned int SoftBody3D::getIterations() const{
    return getComponent<SoftBody3DComponent>().iterations;
}

void SoftBody3D::setIterations(unsigned int iterations){
    SoftBody3DComponent& softBody = getComponent<SoftBody3DComponent>();
    softBody.iterations = iterations;
    softBody.needReloadSoftBody = true;
}

bool SoftBody3D::isTethers() const{
    return getComponent<SoftBody3DComponent>().tethers;
}

void SoftBody3D::setTethers(bool tethers){
    SoftBody3DComponent& softBody = getComponent<SoftBody3DComponent>();
    softBody.tethers = tethers;
    softBody.needReloadSoftBody = true;
}

float SoftBody3D::getMaxDistance() const{
    return getComponent<SoftBody3DComponent>().maxDistance;
}

void SoftBody3D::setMaxDistance(float maxDistance){
    SoftBody3DComponent& softBody = getComponent<SoftBody3DComponent>();
    softBody.maxDistance = maxDistance;
    softBody.needReloadSoftBody = true;
}

float SoftBody3D::getBackstopDistance() const{
    return getComponent<SoftBody3DComponent>().backstopDistance;
}

void SoftBody3D::setBackstopDistance(float backstopDistance){
    SoftBody3DComponent& softBody = getComponent<SoftBody3DComponent>();
    softBody.backstopDistance = backstopDistance;
    softBody.needReloadSoftBody = true;
}
