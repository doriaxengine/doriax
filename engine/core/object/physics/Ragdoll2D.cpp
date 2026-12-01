// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#include "Ragdoll2D.h"

#include "subsystem/PhysicsSystem.h"

using namespace doriax;

Ragdoll2D::Ragdoll2D(Scene* scene, Entity entity): EntityHandle(scene, entity){
}

Ragdoll2D::~Ragdoll2D(){
}

Ragdoll2D::Ragdoll2D(const Ragdoll2D& rhs): EntityHandle(rhs){
}

Ragdoll2D& Ragdoll2D::operator=(const Ragdoll2D& rhs){
    EntityHandle::operator = (rhs);

    return *this;
}

void Ragdoll2D::checkRagdoll(const Ragdoll2DComponent& ragdoll) const{
    if (!ragdoll.loaded){
        // a script's init runs before the first step
        scene->getSystem<PhysicsSystem>()->loadRagdoll2D(entity);

        if (!ragdoll.loaded){
            Log::error("Ragdoll2D is not loaded");
            throw std::runtime_error("Ragdoll2D is not loaded");
        }
    }
}

Ragdoll2DPart* Ragdoll2D::findPart(Entity bone) const{
    Ragdoll2DComponent& ragdoll = getComponent<Ragdoll2DComponent>();
    for (Ragdoll2DPart& part : ragdoll.parts){
        if (part.entity == bone && b2Body_IsValid(part.body)){
            return &part;
        }
    }
    return NULL;
}

float Ragdoll2D::getPointsToMeterScale() const{
    return scene->getSystem<PhysicsSystem>()->getPointsToMeterScale2D();
}

void Ragdoll2D::load(){
    scene->getSystem<PhysicsSystem>()->loadRagdoll2D(entity);
}

void Ragdoll2D::generateParts(){
    generateParts(0.0f);
}

void Ragdoll2D::generateParts(float minBoneSize){
    Ragdoll2DComponent& ragdoll = getComponent<Ragdoll2DComponent>();

    scene->getSystem<PhysicsSystem>()->destroyRagdoll2D(ragdoll);
    ragdoll.parts = PhysicsSystem::generateRagdoll2DParts(scene, entity, minBoneSize);
    ragdoll.needReloadRagdoll = true;
}

size_t Ragdoll2D::getNumParts() const{
    return getComponent<Ragdoll2DComponent>().parts.size();
}

Entity Ragdoll2D::getPartBone(size_t part) const{
    Ragdoll2DComponent& ragdoll = getComponent<Ragdoll2DComponent>();

    checkRagdoll(ragdoll);
    return part < ragdoll.parts.size() ? ragdoll.parts[part].entity : NULL_ENTITY;
}

Ragdoll2DMode Ragdoll2D::getMode() const{
    return getComponent<Ragdoll2DComponent>().mode;
}

void Ragdoll2D::setMode(Ragdoll2DMode mode){
    Ragdoll2DComponent& ragdoll = getComponent<Ragdoll2DComponent>();

    if (ragdoll.mode != mode){
        ragdoll.mode = mode;
        ragdoll.needUpdateMode = true;
    }
}

bool Ragdoll2D::isPartKinematic(Entity bone) const{
    Ragdoll2DPart* part = findPart(bone);

    return part && part->kinematic;
}

void Ragdoll2D::setPartKinematic(Entity bone, bool kinematic){
    Ragdoll2DComponent& ragdoll = getComponent<Ragdoll2DComponent>();

    checkRagdoll(ragdoll);
    Ragdoll2DPart* part = findPart(bone);
    if (part && part->kinematic != kinematic){
        part->kinematic = kinematic;
        ragdoll.needUpdateMode = true;
    }
}

void Ragdoll2D::applyImpulse(const Vector2& impulse){
    applyImpulse(NULL_ENTITY, impulse);
}

void Ragdoll2D::applyImpulse(Entity bone, const Vector2& impulse){
    Ragdoll2DImpulse push;
    push.bone = bone;
    push.impulse = impulse;
    getComponent<Ragdoll2DComponent>().pendingImpulses.push_back(push);
}

void Ragdoll2D::applyImpulse(Entity bone, const Vector2& impulse, const Vector2& point){
    Ragdoll2DImpulse push;
    push.bone = bone;
    push.impulse = impulse;
    push.point = point;
    push.atPoint = true;
    getComponent<Ragdoll2DComponent>().pendingImpulses.push_back(push);
}

void Ragdoll2D::setLinearVelocity(const Vector2& linearVelocity){
    Ragdoll2DComponent& ragdoll = getComponent<Ragdoll2DComponent>();
    const float pointsToMeterScale = getPointsToMeterScale();

    checkRagdoll(ragdoll);
    for (Ragdoll2DPart& part : ragdoll.parts){
        if (b2Body_IsValid(part.body)){
            b2Body_SetLinearVelocity(part.body, {linearVelocity.x / pointsToMeterScale, linearVelocity.y / pointsToMeterScale});
        }
    }
}

Vector2 Ragdoll2D::getLinearVelocity(Entity bone) const{
    checkRagdoll(getComponent<Ragdoll2DComponent>());
    Ragdoll2DPart* part = findPart(bone);
    if (!part){
        return Vector2(0.0f, 0.0f);
    }

    const float pointsToMeterScale = getPointsToMeterScale();
    const b2Vec2 velocity = b2Body_GetLinearVelocity(part->body);
    return Vector2(velocity.x * pointsToMeterScale, velocity.y * pointsToMeterScale);
}

Vector2 Ragdoll2D::getPosition(Entity bone) const{
    checkRagdoll(getComponent<Ragdoll2DComponent>());
    Ragdoll2DPart* part = findPart(bone);
    if (!part){
        return Vector2(0.0f, 0.0f);
    }

    const float pointsToMeterScale = getPointsToMeterScale();
    const b2Vec2 position = b2Body_GetPosition(part->body);
    return Vector2(position.x * pointsToMeterScale, position.y * pointsToMeterScale);
}

Vector2 Ragdoll2D::getRootPosition() const{
    Ragdoll2DComponent& ragdoll = getComponent<Ragdoll2DComponent>();

    checkRagdoll(ragdoll);
    return ragdoll.order.empty() ? Vector2(0.0f, 0.0f) : getPosition(ragdoll.parts[ragdoll.order[0]].entity);
}

float Ragdoll2D::getMass() const{
    return getComponent<Ragdoll2DComponent>().mass;
}

void Ragdoll2D::setMass(float mass){
    Ragdoll2DComponent& ragdoll = getComponent<Ragdoll2DComponent>();

    if (ragdoll.mass != mass){
        ragdoll.mass = mass;
        ragdoll.needReloadRagdoll = true;
    }
}

float Ragdoll2D::getFriction() const{
    return getComponent<Ragdoll2DComponent>().friction;
}

void Ragdoll2D::setFriction(float friction){
    Ragdoll2DComponent& ragdoll = getComponent<Ragdoll2DComponent>();

    if (ragdoll.friction != friction){
        ragdoll.friction = friction;
        ragdoll.needReloadRagdoll = true;
    }
}

float Ragdoll2D::getRestitution() const{
    return getComponent<Ragdoll2DComponent>().restitution;
}

void Ragdoll2D::setRestitution(float restitution){
    Ragdoll2DComponent& ragdoll = getComponent<Ragdoll2DComponent>();

    if (ragdoll.restitution != restitution){
        ragdoll.restitution = restitution;
        ragdoll.needReloadRagdoll = true;
    }
}

float Ragdoll2D::getGravityScale() const{
    return getComponent<Ragdoll2DComponent>().gravityScale;
}

void Ragdoll2D::setGravityScale(float gravityScale){
    Ragdoll2DComponent& ragdoll = getComponent<Ragdoll2DComponent>();

    ragdoll.gravityScale = gravityScale;
    for (Ragdoll2DPart& part : ragdoll.parts){
        if (b2Body_IsValid(part.body)){
            b2Body_SetGravityScale(part.body, gravityScale);
        }
    }
}

void Ragdoll2D::setBitsFilter(uint16_t category, uint16_t mask){
    Ragdoll2DComponent& ragdoll = getComponent<Ragdoll2DComponent>();

    if (ragdoll.categoryBits != category || ragdoll.maskBits != mask){
        ragdoll.categoryBits = category;
        ragdoll.maskBits = mask;
        ragdoll.needReloadRagdoll = true;
    }
}

uint16_t Ragdoll2D::getCategoryBitsFilter() const{
    return getComponent<Ragdoll2DComponent>().categoryBits;
}

void Ragdoll2D::setCategoryBitsFilter(uint16_t category){
    setBitsFilter(category, getComponent<Ragdoll2DComponent>().maskBits);
}

uint16_t Ragdoll2D::getMaskBitsFilter() const{
    return getComponent<Ragdoll2DComponent>().maskBits;
}

void Ragdoll2D::setMaskBitsFilter(uint16_t mask){
    setBitsFilter(getComponent<Ragdoll2DComponent>().categoryBits, mask);
}

float Ragdoll2D::getMotorFrequency() const{
    return getComponent<Ragdoll2DComponent>().motorFrequency;
}

void Ragdoll2D::setMotorFrequency(float motorFrequency){
    Ragdoll2DComponent& ragdoll = getComponent<Ragdoll2DComponent>();

    ragdoll.motorFrequency = motorFrequency;
    ragdoll.needUpdateMode = true;
}

float Ragdoll2D::getMotorDamping() const{
    return getComponent<Ragdoll2DComponent>().motorDamping;
}

void Ragdoll2D::setMotorDamping(float motorDamping){
    Ragdoll2DComponent& ragdoll = getComponent<Ragdoll2DComponent>();

    ragdoll.motorDamping = motorDamping;
    ragdoll.needUpdateMode = true;
}

float Ragdoll2D::getJointFriction() const{
    return getComponent<Ragdoll2DComponent>().jointFriction;
}

void Ragdoll2D::setJointFriction(float jointFriction){
    Ragdoll2DComponent& ragdoll = getComponent<Ragdoll2DComponent>();

    ragdoll.jointFriction = jointFriction;
    ragdoll.needUpdateMode = true;
}
