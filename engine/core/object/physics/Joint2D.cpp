// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#include "Joint2D.h"

#include "Scene.h"
#include "subsystem/PhysicsSystem.h"
#include "component/Joint2DComponent.h"

using namespace doriax;

Joint2D::Joint2D(Scene* scene): EntityHandle(scene){
    addComponent<Joint2DComponent>();
}

Joint2D::Joint2D(Scene* scene, Entity entity): EntityHandle(scene, entity){

}

Joint2D::~Joint2D(){

}

Joint2D::Joint2D(const Joint2D& rhs): EntityHandle(rhs){
    
}

Joint2D& Joint2D::operator=(const Joint2D& rhs){
    EntityHandle::operator =(rhs);

    return *this;
}

b2JointId Joint2D::getBox2DJoint() const{
    Joint2DComponent& joint = getComponent<Joint2DComponent>();

    return joint.joint;
}

void Joint2D::setDistanceJoint(Entity bodyA, Entity bodyB){
    Joint2DComponent& joint = getComponent<Joint2DComponent>();
    joint.type = Joint2DType::DISTANCE;
    joint.bodyA = bodyA;
    joint.bodyB = bodyB;
    joint.anchorA = Vector2::ZERO;
    joint.anchorB = Vector2::ZERO;
    joint.autoAnchors = true;
    joint.rope = false;
    joint.needUpdateJoint = !scene->getSystem<PhysicsSystem>()->loadDistanceJoint2D(entity, joint, bodyA, bodyB, Vector2::ZERO, Vector2::ZERO, true, false);
}

void Joint2D::setDistanceJoint(Entity bodyA, Entity bodyB, Vector2 worldAnchorOnBodyA, Vector2 worldAnchorOnBodyB, bool rope){
    Joint2DComponent& joint = getComponent<Joint2DComponent>();
    joint.type = Joint2DType::DISTANCE;
    joint.bodyA = bodyA;
    joint.bodyB = bodyB;
    joint.anchorA = worldAnchorOnBodyA;
    joint.anchorB = worldAnchorOnBodyB;
    joint.autoAnchors = false;
    joint.rope = rope;
    joint.needUpdateJoint = !scene->getSystem<PhysicsSystem>()->loadDistanceJoint2D(entity, joint, bodyA, bodyB, worldAnchorOnBodyA, worldAnchorOnBodyB, false, rope);
}

void Joint2D::setRevoluteJoint(Entity bodyA, Entity bodyB, Vector2 worldAnchor){
    Joint2DComponent& joint = getComponent<Joint2DComponent>();
    joint.type = Joint2DType::REVOLUTE;
    joint.bodyA = bodyA;
    joint.bodyB = bodyB;
    joint.anchorA = worldAnchor;
    joint.needUpdateJoint = !scene->getSystem<PhysicsSystem>()->loadRevoluteJoint2D(entity, joint, bodyA, bodyB, worldAnchor);
}

void Joint2D::setPrismaticJoint(Entity bodyA, Entity bodyB, Vector2 worldAnchor, Vector2 worldAxis){
    Joint2DComponent& joint = getComponent<Joint2DComponent>();
    joint.type = Joint2DType::PRISMATIC;
    joint.bodyA = bodyA;
    joint.bodyB = bodyB;
    joint.anchorA = worldAnchor;
    joint.axis = worldAxis;
    joint.needUpdateJoint = !scene->getSystem<PhysicsSystem>()->loadPrismaticJoint2D(entity, joint, bodyA, bodyB, worldAnchor, worldAxis);
}

void Joint2D::setMouseJoint(Entity bodyA, Entity bodyB, Vector2 target){
    Joint2DComponent& joint = getComponent<Joint2DComponent>();
    joint.type = Joint2DType::MOUSE;
    joint.bodyA = bodyA;
    joint.bodyB = bodyB;
    joint.target = target;
    joint.needUpdateJoint = !scene->getSystem<PhysicsSystem>()->loadMouseJoint2D(entity, joint, bodyA, bodyB, target);
}

void Joint2D::setWheelJoint(Entity bodyA, Entity bodyB, Vector2 worldAnchor, Vector2 worldAxis){
    Joint2DComponent& joint = getComponent<Joint2DComponent>();
    joint.type = Joint2DType::WHEEL;
    joint.bodyA = bodyA;
    joint.bodyB = bodyB;
    joint.anchorA = worldAnchor;
    joint.axis = worldAxis;
    joint.needUpdateJoint = !scene->getSystem<PhysicsSystem>()->loadWheelJoint2D(entity, joint, bodyA, bodyB, worldAnchor, worldAxis);
}

void Joint2D::setWeldJoint(Entity bodyA, Entity bodyB, Vector2 worldAnchor){
    Joint2DComponent& joint = getComponent<Joint2DComponent>();
    joint.type = Joint2DType::WELD;
    joint.bodyA = bodyA;
    joint.bodyB = bodyB;
    joint.anchorA = worldAnchor;
    joint.needUpdateJoint = !scene->getSystem<PhysicsSystem>()->loadWeldJoint2D(entity, joint, bodyA, bodyB, worldAnchor);
}

void Joint2D::setMotorJoint(Entity bodyA, Entity bodyB){
    Joint2DComponent& joint = getComponent<Joint2DComponent>();
    joint.type = Joint2DType::MOTOR;
    joint.bodyA = bodyA;
    joint.bodyB = bodyB;
    joint.needUpdateJoint = !scene->getSystem<PhysicsSystem>()->loadMotorJoint2D(entity, joint, bodyA, bodyB);
}

Joint2DType Joint2D::getType(){
    Joint2DComponent& joint = getComponent<Joint2DComponent>();

    return joint.type;
}

void Joint2D::setLimits(float limitsMin, float limitsMax){
    Joint2DComponent& joint = getComponent<Joint2DComponent>();
    joint.limitsEnabled = true;
    joint.limitsMin = limitsMin;
    joint.limitsMax = limitsMax;
    scene->getSystem<PhysicsSystem>()->updateJointMotor2D(joint);
}

void Joint2D::setLimitsEnabled(bool limitsEnabled){
    Joint2DComponent& joint = getComponent<Joint2DComponent>();
    joint.limitsEnabled = limitsEnabled;
    scene->getSystem<PhysicsSystem>()->updateJointMotor2D(joint);
}

bool Joint2D::isLimitsEnabled() const{
    Joint2DComponent& joint = getComponent<Joint2DComponent>();

    return joint.limitsEnabled;
}

float Joint2D::getLimitsMin() const{
    Joint2DComponent& joint = getComponent<Joint2DComponent>();

    return joint.limitsMin;
}

float Joint2D::getLimitsMax() const{
    Joint2DComponent& joint = getComponent<Joint2DComponent>();

    return joint.limitsMax;
}

void Joint2D::setMotorEnabled(bool motorEnabled){
    Joint2DComponent& joint = getComponent<Joint2DComponent>();
    joint.motorEnabled = motorEnabled;
    scene->getSystem<PhysicsSystem>()->updateJointMotor2D(joint);
}

bool Joint2D::isMotorEnabled() const{
    Joint2DComponent& joint = getComponent<Joint2DComponent>();

    return joint.motorEnabled;
}

void Joint2D::setMotorTargetVelocity(float velocity){
    Joint2DComponent& joint = getComponent<Joint2DComponent>();
    joint.motorTargetVelocity = velocity;
    scene->getSystem<PhysicsSystem>()->updateJointMotor2D(joint);
}

float Joint2D::getMotorTargetVelocity() const{
    Joint2DComponent& joint = getComponent<Joint2DComponent>();

    return joint.motorTargetVelocity;
}

void Joint2D::setMotorMaxForce(float maxForce){
    Joint2DComponent& joint = getComponent<Joint2DComponent>();
    joint.motorMaxForce = maxForce;
    scene->getSystem<PhysicsSystem>()->updateJointMotor2D(joint);
}

float Joint2D::getMotorMaxForce() const{
    Joint2DComponent& joint = getComponent<Joint2DComponent>();

    return joint.motorMaxForce;
}

float Joint2D::getCurrentPosition() const{
    Joint2DComponent& joint = getComponent<Joint2DComponent>();

    return scene->getSystem<PhysicsSystem>()->getJointPosition2D(joint);
}
