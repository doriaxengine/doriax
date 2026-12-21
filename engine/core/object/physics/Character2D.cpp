// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#include "Character2D.h"

#include "subsystem/PhysicsSystem.h"
#include "util/Angle.h"

#include <algorithm>
#include <cmath>

using namespace doriax;

namespace{
    // NaN or infinity would stay in the character for good
    bool finiteInput(float value, const char* name){
        if (!std::isfinite(value)){
            Log::error("Character2D %s must be finite", name);
            return false;
        }
        return true;
    }

    bool finiteInput(Vector2 value, const char* name){
        return finiteInput(value.x, name) && finiteInput(value.y, name);
    }
}

Character2D::Character2D(Scene* scene, Entity entity): EntityHandle(scene, entity){
}

Character2D::~Character2D(){
}

Character2D::Character2D(const Character2D& rhs): EntityHandle(rhs){
}

Character2D& Character2D::operator=(const Character2D& rhs){
    EntityHandle::operator =(rhs);

    return *this;
}

void Character2D::checkCharacter(const Character2DComponent& character) const{
    if (!character.loaded){
        // a script's init runs before the scene's first step
        scene->getSystem<PhysicsSystem>()->loadCharacter2D(entity);

        if (!character.loaded){
            Log::error("Character2D is not loaded");
            throw std::runtime_error("Character2D is not loaded");
        }
    }
}

float Character2D::getPointsToMeterScale() const{
    return scene->getSystem<PhysicsSystem>()->getPointsToMeterScale2D();
}

void Character2D::load(){
    getComponent<Character2DComponent>().loaded = false;

    scene->getSystem<PhysicsSystem>()->loadCharacter2D(entity);
}

Vector2 Character2D::getMoveVelocity() const{
    return getComponent<Character2DComponent>().moveVelocity;
}

void Character2D::setMoveVelocity(Vector2 moveVelocity){
    if (!finiteInput(moveVelocity, "move velocity")) return;
    getComponent<Character2DComponent>().moveVelocity = moveVelocity;
}

void Character2D::jump(float speed){
    if (!finiteInput(speed, "jump speed")) return;
    Character2DComponent& character = getComponent<Character2DComponent>();

    character.jumpSpeed = speed;
    character.needJump = true;
}

Vector2 Character2D::getLinearVelocity() const{
    Character2DComponent& character = getComponent<Character2DComponent>();

    checkCharacter(character);
    float scale = getPointsToMeterScale();
    return Vector2(character.velocity.x * scale, character.velocity.y * scale);
}

void Character2D::setLinearVelocity(Vector2 linearVelocity){
    if (!finiteInput(linearVelocity, "linear velocity")) return;
    Character2DComponent& character = getComponent<Character2DComponent>();

    checkCharacter(character);
    scene->getSystem<PhysicsSystem>()->setCharacter2DVelocity(character, linearVelocity);
}

Vector2 Character2D::getPosition() const{
    Character2DComponent& character = getComponent<Character2DComponent>();

    checkCharacter(character);
    float scale = getPointsToMeterScale();
    return Vector2(character.position.x * scale, character.position.y * scale);
}

// one not loaded yet starts there
void Character2D::setPosition(Vector2 position){
    if (!finiteInput(position, "position")) return;
    Character2DComponent& character = getComponent<Character2DComponent>();

    scene->getSystem<PhysicsSystem>()->setCharacter2DPosition(entity, character, position);
}

Character2DGroundState Character2D::getGroundState() const{
    Character2DComponent& character = getComponent<Character2DComponent>();

    checkCharacter(character);
    return character.groundState;
}

bool Character2D::isOnGround() const{
    return getGroundState() == Character2DGroundState::ON_GROUND;
}

bool Character2D::isSupported() const{
    return getGroundState() != Character2DGroundState::IN_AIR;
}

Vector2 Character2D::getGroundNormal() const{
    Character2DComponent& character = getComponent<Character2DComponent>();

    checkCharacter(character);
    return Vector2(character.groundNormal.x, character.groundNormal.y);
}

Vector2 Character2D::getGroundVelocity() const{
    Character2DComponent& character = getComponent<Character2DComponent>();

    checkCharacter(character);
    float scale = getPointsToMeterScale();
    return Vector2(character.groundVelocity.x * scale, character.groundVelocity.y * scale);
}

Entity Character2D::getGroundEntity() const{
    Character2DComponent& character = getComponent<Character2DComponent>();

    checkCharacter(character);
    // a ground destroyed since the last step is gone already
    return b2Body_IsValid(character.groundBody) ? character.groundEntity : NULL_ENTITY;
}

bool Character2D::setShape(float height, float radius){
    Character2DComponent& character = getComponent<Character2DComponent>();

    return scene->getSystem<PhysicsSystem>()->setCharacter2DShape(entity, character, height, radius, true);
}

float Character2D::getHeight() const{
    return getComponent<Character2DComponent>().height;
}

float Character2D::getRadius() const{
    return getComponent<Character2DComponent>().radius;
}

float Character2D::getMaxSlopeAngle() const{
    return Angle::degToDefault(getComponent<Character2DComponent>().maxSlopeAngle);
}

void Character2D::setMaxSlopeAngle(float maxSlopeAngle){
    if (!finiteInput(maxSlopeAngle, "max slope angle")) return;
    getComponent<Character2DComponent>().maxSlopeAngle = Angle::defaultToDeg(maxSlopeAngle);
}

float Character2D::getStepDown() const{
    return getComponent<Character2DComponent>().stepDown;
}

void Character2D::setStepDown(float stepDown){
    if (!finiteInput(stepDown, "step down")) return;
    getComponent<Character2DComponent>().stepDown = std::max(stepDown, 0.0f);
}

float Character2D::getGravityFactor() const{
    return getComponent<Character2DComponent>().gravityFactor;
}

void Character2D::setGravityFactor(float gravityFactor){
    if (!finiteInput(gravityFactor, "gravity factor")) return;
    getComponent<Character2DComponent>().gravityFactor = gravityFactor;
}

float Character2D::getAirControl() const{
    return getComponent<Character2DComponent>().airControl;
}

void Character2D::setAirControl(float airControl){
    if (!finiteInput(airControl, "air control")) return;
    getComponent<Character2DComponent>().airControl = std::clamp(airControl, 0.0f, 1.0f);
}

bool Character2D::isKinematic() const{
    return getComponent<Character2DComponent>().kinematic;
}

void Character2D::setKinematic(bool kinematic){
    getComponent<Character2DComponent>().kinematic = kinematic;
}

void Character2D::setBitsFilter(uint16_t category, uint16_t mask){
    Character2DComponent& character = getComponent<Character2DComponent>();
    character.categoryBits = category;
    character.maskBits = mask;
}

uint16_t Character2D::getCategoryBitsFilter() const{
    return getComponent<Character2DComponent>().categoryBits;
}

void Character2D::setCategoryBitsFilter(uint16_t category){
    getComponent<Character2DComponent>().categoryBits = category;
}

uint16_t Character2D::getMaskBitsFilter() const{
    return getComponent<Character2DComponent>().maskBits;
}

void Character2D::setMaskBitsFilter(uint16_t mask){
    getComponent<Character2DComponent>().maskBits = mask;
}
