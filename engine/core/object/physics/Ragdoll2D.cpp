// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#include "Ragdoll2D.h"

#include "subsystem/PhysicsSystem.h"

using namespace doriax;

// pushes wait for a mode that simulates, the latest kept
static void queueImpulse(Ragdoll2DComponent& ragdoll, const Ragdoll2DImpulse& push){
    const size_t keep = 64;
    if (ragdoll.pendingImpulses.size() >= keep){
        ragdoll.pendingImpulses.erase(ragdoll.pendingImpulses.begin());
    }
    ragdoll.pendingImpulses.push_back(push);
}

// a part has one shape, locked while the world steps: the ragdoll is rebuilt after it then
template<typename F>
static void changeShapes(Scene* scene, Ragdoll2DComponent& ragdoll, F change){
    if (scene->getSystem<PhysicsSystem>()->isSteppingWorld2D()){
        ragdoll.needReloadRagdoll = true;
        return;
    }
    for (Ragdoll2DBody& body : ragdoll.bodies){
        b2ShapeId shape;
        if (b2Body_IsValid(body.body) && b2Body_GetShapes(body.body, &shape, 1) == 1){
            change(shape);
            // a ragdoll at rest sleeps and would not feel it
            b2Body_SetAwake(body.body, true);
        }
    }
}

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

Ragdoll2DBody* Ragdoll2D::findBody(Entity bone) const{
    for (Ragdoll2DBody& body : getComponent<Ragdoll2DComponent>().bodies){
        if (body.entity == bone && b2Body_IsValid(body.body)){
            return &body;
        }
    }
    return NULL;
}

// by its bone's name, so it is found before the ragdoll is built,
// and only for the bone of that name under this ragdoll
Ragdoll2DPart* Ragdoll2D::findPart(Entity bone) const{
    const std::string name = scene->getEntityName(bone);
    if (name.empty()){
        return NULL;
    }
    const Entity found = (name == scene->getEntityName(entity)) ? entity : scene->findEntity(name, entity);
    if (found != bone){
        return NULL;
    }
    for (Ragdoll2DPart& part : getComponent<Ragdoll2DComponent>().parts){
        if (part.bone == name){
            return &part;
        }
    }
    return NULL;
}

bool Ragdoll2D::refuseChange() const{
    if (scene->getSystem<PhysicsSystem>()->isSteppingWorld2D()){
        Log::error("Cannot change a 2D ragdoll while the physics world is stepping");
        return true;
    }
    return false;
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
    for (const Ragdoll2DBody& body : ragdoll.bodies){
        if (body.part == (int)part){
            return body.entity;
        }
    }
    return NULL_ENTITY;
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
    queueImpulse(getComponent<Ragdoll2DComponent>(), push);
}

void Ragdoll2D::applyImpulse(Entity bone, const Vector2& impulse, const Vector2& point){
    Ragdoll2DImpulse push;
    push.bone = bone;
    push.impulse = impulse;
    push.point = point;
    push.atPoint = true;
    queueImpulse(getComponent<Ragdoll2DComponent>(), push);
}

void Ragdoll2D::setLinearVelocity(const Vector2& linearVelocity){
    if (refuseChange()) return;

    Ragdoll2DComponent& ragdoll = getComponent<Ragdoll2DComponent>();
    const float pointsToMeterScale = getPointsToMeterScale();

    checkRagdoll(ragdoll);
    for (Ragdoll2DBody& body : ragdoll.bodies){
        if (b2Body_IsValid(body.body)){
            b2Body_SetLinearVelocity(body.body, {linearVelocity.x / pointsToMeterScale, linearVelocity.y / pointsToMeterScale});
        }
    }
}

Vector2 Ragdoll2D::getLinearVelocity(Entity bone) const{
    checkRagdoll(getComponent<Ragdoll2DComponent>());
    Ragdoll2DBody* body = findBody(bone);
    if (!body){
        return Vector2(0.0f, 0.0f);
    }

    const float pointsToMeterScale = getPointsToMeterScale();
    const b2Vec2 velocity = b2Body_GetLinearVelocity(body->body);
    return Vector2(velocity.x * pointsToMeterScale, velocity.y * pointsToMeterScale);
}

Vector2 Ragdoll2D::getPosition(Entity bone) const{
    checkRagdoll(getComponent<Ragdoll2DComponent>());
    Ragdoll2DBody* body = findBody(bone);
    if (!body){
        return Vector2(0.0f, 0.0f);
    }

    const float pointsToMeterScale = getPointsToMeterScale();
    const b2Vec2 position = b2Body_GetPosition(body->body);
    return Vector2(position.x * pointsToMeterScale, position.y * pointsToMeterScale);
}

Vector2 Ragdoll2D::getRootPosition() const{
    Ragdoll2DComponent& ragdoll = getComponent<Ragdoll2DComponent>();

    checkRagdoll(ragdoll);
    return ragdoll.bodies.empty() ? Vector2(0.0f, 0.0f) : getPosition(ragdoll.bodies[0].entity);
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
        changeShapes(scene, ragdoll, [&](b2ShapeId shape){
            b2Shape_SetFriction(shape, std::max(friction, 0.0f));
        });
    }
}

float Ragdoll2D::getRestitution() const{
    return getComponent<Ragdoll2DComponent>().restitution;
}

void Ragdoll2D::setRestitution(float restitution){
    Ragdoll2DComponent& ragdoll = getComponent<Ragdoll2DComponent>();

    if (ragdoll.restitution != restitution){
        ragdoll.restitution = restitution;
        changeShapes(scene, ragdoll, [&](b2ShapeId shape){
            b2Shape_SetRestitution(shape, std::max(restitution, 0.0f));
        });
    }
}

float Ragdoll2D::getGravityScale() const{
    return getComponent<Ragdoll2DComponent>().gravityScale;
}

void Ragdoll2D::setGravityScale(float gravityScale){
    if (refuseChange()) return;

    Ragdoll2DComponent& ragdoll = getComponent<Ragdoll2DComponent>();

    ragdoll.gravityScale = gravityScale;
    for (Ragdoll2DBody& body : ragdoll.bodies){
        if (b2Body_IsValid(body.body)){
            b2Body_SetGravityScale(body.body, gravityScale);
            // a ragdoll at rest sleeps and would not feel it
            b2Body_SetAwake(body.body, true);
        }
    }
}

void Ragdoll2D::setBitsFilter(uint16_t category, uint16_t mask){
    Ragdoll2DComponent& ragdoll = getComponent<Ragdoll2DComponent>();

    if (ragdoll.categoryBits != category || ragdoll.maskBits != mask){
        ragdoll.categoryBits = category;
        ragdoll.maskBits = mask;
        changeShapes(scene, ragdoll, [&](b2ShapeId shape){
            b2Filter filter = b2Shape_GetFilter(shape);
            filter.categoryBits = category;
            filter.maskBits = mask;
            b2Shape_SetFilter(shape, filter);
        });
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
