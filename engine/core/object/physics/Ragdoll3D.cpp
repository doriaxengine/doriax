// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#include "Ragdoll3D.h"

#include "component/ModelComponent.h"
#include "subsystem/PhysicsSystem.h"
#include "util/JoltPhysicsAux.h"

#include <algorithm>

using namespace doriax;

// the joints of a built ragdoll take new motor settings at once
static void updateRagdollMotors(Ragdoll3DComponent& ragdoll){
    if (!ragdoll.ragdoll){
        return;
    }

    const float torque = ragdoll.motorMaxTorque > 0.0f ? ragdoll.motorMaxTorque : FLT_MAX;
    const JPH::MotorSettings motor(std::max(ragdoll.motorFrequency, 0.0f), std::max(ragdoll.motorDamping, 0.0f), FLT_MAX, torque);
    for (size_t c = 0; c < ragdoll.ragdoll->GetConstraintCount(); c++){
        JPH::TwoBodyConstraint* constraint = ragdoll.ragdoll->GetConstraint((int)c);
        if (constraint->GetSubType() == JPH::EConstraintSubType::SwingTwist){
            ((JPH::SwingTwistConstraint*)constraint)->GetSwingMotorSettings() = motor;
            ((JPH::SwingTwistConstraint*)constraint)->GetTwistMotorSettings() = motor;
        }
    }
}

Ragdoll3D::Ragdoll3D(Scene* scene, Entity entity): EntityHandle(scene, entity){
}

Ragdoll3D::~Ragdoll3D(){
}

Ragdoll3D::Ragdoll3D(const Ragdoll3D& rhs): EntityHandle(rhs){
}

Ragdoll3D& Ragdoll3D::operator=(const Ragdoll3D& rhs){
    EntityHandle::operator = (rhs);

    return *this;
}

void Ragdoll3D::checkRagdoll(const Ragdoll3DComponent& ragdoll) const{
    if (!ragdoll.ragdoll){
        // a script's init runs before the first step
        scene->getSystem<PhysicsSystem>()->loadRagdoll3D(entity);

        if (!ragdoll.ragdoll){
            Log::error("Ragdoll3D is not loaded");
            throw std::runtime_error("Ragdoll3D is not loaded");
        }
    }
}

JPH::BodyID Ragdoll3D::getPartBodyID(Entity bone) const{
    Ragdoll3DComponent& ragdoll = getComponent<Ragdoll3DComponent>();

    checkRagdoll(ragdoll);

    for (const Ragdoll3DPart& part : ragdoll.parts){
        if (part.entity == bone && part.body >= 0){
            return ragdollPartBodyID3D(ragdoll, part);
        }
    }

    Log::error("Ragdoll3D has no part on bone %u", bone);
    throw std::runtime_error("Ragdoll3D has no part on this bone");
}

JPH::Ragdoll* Ragdoll3D::getJoltRagdoll() const{
    Ragdoll3DComponent& ragdoll = getComponent<Ragdoll3DComponent>();

    checkRagdoll(ragdoll);

    return ragdoll.ragdoll;
}

void Ragdoll3D::load(){
    Ragdoll3DComponent& ragdoll = getComponent<Ragdoll3DComponent>();
    ragdoll.needReloadRagdoll = true;

    scene->getSystem<PhysicsSystem>()->loadRagdoll3D(entity);
}

void Ragdoll3D::generateParts(){
    generateParts(0.15f);
}

void Ragdoll3D::generateParts(float minBoneSize){
    std::vector<Ragdoll3DPart> parts = PhysicsSystem::generateRagdoll3DParts(scene, entity, minBoneSize);

    Ragdoll3DComponent& ragdoll = getComponent<Ragdoll3DComponent>();
    scene->getSystem<PhysicsSystem>()->destroyRagdoll3D(ragdoll);
    ragdoll.parts = parts;
    ragdoll.needReloadRagdoll = true;
}

size_t Ragdoll3D::getNumParts() const{
    return getComponent<Ragdoll3DComponent>().parts.size();
}

Entity Ragdoll3D::getPartBone(size_t part) const{
    Ragdoll3DComponent& ragdoll = getComponent<Ragdoll3DComponent>();
    ModelComponent* model = scene->findComponent<ModelComponent>(entity);

    if (part < ragdoll.parts.size() && model){
        auto bone = model->bonesNameMapping.find(ragdoll.parts[part].bone);
        if (bone != model->bonesNameMapping.end()){
            return bone->second;
        }
    }else{
        Log::error("Cannot find part %zu of ragdoll", part);
    }

    return NULL_ENTITY;
}

Ragdoll3DMode Ragdoll3D::getMode() const{
    return getComponent<Ragdoll3DComponent>().mode;
}

void Ragdoll3D::setMode(Ragdoll3DMode mode){
    scene->getSystem<PhysicsSystem>()->setRagdoll3DMode(getComponent<Ragdoll3DComponent>(), mode);
}

// a bone of this model, another one's of the same name is not
std::string Ragdoll3D::getBoneName(Entity bone) const{
    ModelComponent* model = scene->findComponent<ModelComponent>(entity);
    if (model){
        for (auto const& mapped : model->bonesNameMapping){
            if (mapped.second == bone){
                return mapped.first;
            }
        }
    }

    return std::string();
}

bool Ragdoll3D::isPartKinematic(Entity bone) const{
    const std::string name = getBoneName(bone);
    for (const Ragdoll3DPart& part : getComponent<Ragdoll3DComponent>().parts){
        if (!name.empty() && part.bone == name){
            return part.kinematic;
        }
    }

    return false;
}

void Ragdoll3D::setPartKinematic(Entity bone, bool kinematic){
    Ragdoll3DComponent& ragdoll = getComponent<Ragdoll3DComponent>();

    const std::string name = getBoneName(bone);
    for (Ragdoll3DPart& part : ragdoll.parts){
        if (!name.empty() && part.bone == name){
            part.kinematic = kinematic;
            scene->getSystem<PhysicsSystem>()->setRagdoll3DMode(ragdoll, ragdoll.mode);
            return;
        }
    }

    Log::error("Ragdoll3D has no part on bone %u", bone);
}

float Ragdoll3D::getInfluence() const{
    return getComponent<Ragdoll3DComponent>().influence;
}

void Ragdoll3D::setInfluence(float influence){
    getComponent<Ragdoll3DComponent>().influence = influence;
}

// the push the whole ragdoll takes, shared by its parts
void Ragdoll3D::applyImpulse(const Vector3& impulse){
    Ragdoll3DComponent& ragdoll = getComponent<Ragdoll3DComponent>();

    checkRagdoll(ragdoll);
    // parts still kinematic take it once the switch is done
    if (ragdoll.needUpdateMode){
        ragdoll.pendingImpulses.push_back({NULL_ENTITY, impulse, Vector3::ZERO, false});
        return;
    }
    // the body interface skips the locks a callback holds
    JPH::BodyInterface& bodyInterface = scene->getSystem<PhysicsSystem>()->getBodyInterface3D();
    const JPH::Vec3 velocity = JPH::Vec3(impulse.x, impulse.y, impulse.z) / std::max(ragdoll.mass, 0.001f);
    for (const JPH::BodyID& id : ragdoll.ragdoll->GetBodyIDs()){
        if (bodyInterface.GetMotionType(id) == JPH::EMotionType::Dynamic){
            bodyInterface.AddLinearVelocity(id, velocity);
        }
    }
}

void Ragdoll3D::applyImpulse(Entity bone, const Vector3& impulse){
    Ragdoll3DComponent& ragdoll = getComponent<Ragdoll3DComponent>();
    const JPH::BodyID id = getPartBodyID(bone);
    // a part still kinematic takes it once the switch is done
    if (ragdoll.needUpdateMode){
        ragdoll.pendingImpulses.push_back({bone, impulse, Vector3::ZERO, false});
        return;
    }
    scene->getSystem<PhysicsSystem>()->getBodyInterface3D().AddImpulse(id, JPH::Vec3(impulse.x, impulse.y, impulse.z));
}

void Ragdoll3D::applyImpulse(Entity bone, const Vector3& impulse, const Vector3& point){
    Ragdoll3DComponent& ragdoll = getComponent<Ragdoll3DComponent>();
    const JPH::BodyID id = getPartBodyID(bone);
    if (ragdoll.needUpdateMode){
        ragdoll.pendingImpulses.push_back({bone, impulse, point, true});
        return;
    }
    scene->getSystem<PhysicsSystem>()->getBodyInterface3D().AddImpulse(id, JPH::Vec3(impulse.x, impulse.y, impulse.z), JPH::RVec3(point.x, point.y, point.z));
}

void Ragdoll3D::setLinearVelocity(const Vector3& linearVelocity){
    JPH::BodyInterface& bodyInterface = scene->getSystem<PhysicsSystem>()->getBodyInterface3D();
    for (const JPH::BodyID& id : getJoltRagdoll()->GetBodyIDs()){
        bodyInterface.SetLinearVelocity(id, JPH::Vec3(linearVelocity.x, linearVelocity.y, linearVelocity.z));
    }
}

Vector3 Ragdoll3D::getLinearVelocity(Entity bone) const{
    JPH::Vec3 velocity = scene->getSystem<PhysicsSystem>()->getBodyInterface3D().GetLinearVelocity(getPartBodyID(bone));

    return Vector3(velocity.GetX(), velocity.GetY(), velocity.GetZ());
}

Vector3 Ragdoll3D::getPosition(Entity bone) const{
    JPH::RVec3 position = scene->getSystem<PhysicsSystem>()->getBodyInterface3D().GetPosition(getPartBodyID(bone));

    return Vector3(position.GetX(), position.GetY(), position.GetZ());
}

Vector3 Ragdoll3D::getRootPosition() const{
    JPH::RVec3 position = scene->getSystem<PhysicsSystem>()->getBodyInterface3D().GetPosition(getJoltRagdoll()->GetBodyID(0));

    return Vector3(position.GetX(), position.GetY(), position.GetZ());
}

bool Ragdoll3D::isActive() const{
    JPH::Ragdoll* ragdoll = getJoltRagdoll();
    JPH::BodyInterface& body_interface = scene->getSystem<PhysicsSystem>()->getBodyInterface3D();
    for (const JPH::BodyID& id : ragdoll->GetBodyIDs()){
        if (body_interface.IsActive(id)){
            return true;
        }
    }

    return false;
}

void Ragdoll3D::activate(){
    JPH::Ragdoll* ragdoll = getJoltRagdoll();
    JPH::BodyInterface& body_interface = scene->getSystem<PhysicsSystem>()->getBodyInterface3D();
    for (const JPH::BodyID& id : ragdoll->GetBodyIDs()){
        body_interface.ActivateBody(id);
    }
}

float Ragdoll3D::getMass() const{
    return getComponent<Ragdoll3DComponent>().mass;
}

void Ragdoll3D::setMass(float mass){
    Ragdoll3DComponent& ragdoll = getComponent<Ragdoll3DComponent>();
    ragdoll.mass = mass;
    ragdoll.needReloadRagdoll = true;
}

float Ragdoll3D::getFriction() const{
    return getComponent<Ragdoll3DComponent>().friction;
}

void Ragdoll3D::setFriction(float friction){
    Ragdoll3DComponent& ragdoll = getComponent<Ragdoll3DComponent>();
    ragdoll.friction = friction;

    if (ragdoll.ragdoll){
        JPH::BodyInterface& body_interface = scene->getSystem<PhysicsSystem>()->getBodyInterface3D();
        for (const JPH::BodyID& id : ragdoll.ragdoll->GetBodyIDs()){
            body_interface.SetFriction(id, std::max(friction, 0.0f));
        }
    }
}

float Ragdoll3D::getRestitution() const{
    return getComponent<Ragdoll3DComponent>().restitution;
}

void Ragdoll3D::setRestitution(float restitution){
    Ragdoll3DComponent& ragdoll = getComponent<Ragdoll3DComponent>();
    ragdoll.restitution = restitution;

    if (ragdoll.ragdoll){
        JPH::BodyInterface& body_interface = scene->getSystem<PhysicsSystem>()->getBodyInterface3D();
        for (const JPH::BodyID& id : ragdoll.ragdoll->GetBodyIDs()){
            body_interface.SetRestitution(id, restitution);
        }
    }
}

float Ragdoll3D::getGravityFactor() const{
    return getComponent<Ragdoll3DComponent>().gravityFactor;
}

void Ragdoll3D::setGravityFactor(float gravityFactor){
    Ragdoll3DComponent& ragdoll = getComponent<Ragdoll3DComponent>();
    ragdoll.gravityFactor = gravityFactor;

    if (ragdoll.ragdoll){
        JPH::BodyInterface& body_interface = scene->getSystem<PhysicsSystem>()->getBodyInterface3D();
        for (const JPH::BodyID& id : ragdoll.ragdoll->GetBodyIDs()){
            body_interface.SetGravityFactor(id, gravityFactor);
        }
    }
}

void Ragdoll3D::setBitsFilter(uint16_t category, uint16_t mask){
    Ragdoll3DComponent& ragdoll = getComponent<Ragdoll3DComponent>();
    ragdoll.categoryBits = category;
    ragdoll.maskBits = mask;

    scene->getSystem<PhysicsSystem>()->applyRagdoll3DFilter(ragdoll);
}

uint16_t Ragdoll3D::getCategoryBitsFilter() const{
    return getComponent<Ragdoll3DComponent>().categoryBits;
}

void Ragdoll3D::setCategoryBitsFilter(uint16_t category){
    setBitsFilter(category, getComponent<Ragdoll3DComponent>().maskBits);
}

uint16_t Ragdoll3D::getMaskBitsFilter() const{
    return getComponent<Ragdoll3DComponent>().maskBits;
}

void Ragdoll3D::setMaskBitsFilter(uint16_t mask){
    setBitsFilter(getComponent<Ragdoll3DComponent>().categoryBits, mask);
}

float Ragdoll3D::getMotorFrequency() const{
    return getComponent<Ragdoll3DComponent>().motorFrequency;
}

void Ragdoll3D::setMotorFrequency(float motorFrequency){
    Ragdoll3DComponent& ragdoll = getComponent<Ragdoll3DComponent>();
    ragdoll.motorFrequency = motorFrequency;

    updateRagdollMotors(ragdoll);
}

float Ragdoll3D::getMotorDamping() const{
    return getComponent<Ragdoll3DComponent>().motorDamping;
}

void Ragdoll3D::setMotorDamping(float motorDamping){
    Ragdoll3DComponent& ragdoll = getComponent<Ragdoll3DComponent>();
    ragdoll.motorDamping = motorDamping;

    updateRagdollMotors(ragdoll);
}

float Ragdoll3D::getMotorMaxTorque() const{
    return getComponent<Ragdoll3DComponent>().motorMaxTorque;
}

void Ragdoll3D::setMotorMaxTorque(float motorMaxTorque){
    Ragdoll3DComponent& ragdoll = getComponent<Ragdoll3DComponent>();
    ragdoll.motorMaxTorque = motorMaxTorque;

    updateRagdollMotors(ragdoll);
}
