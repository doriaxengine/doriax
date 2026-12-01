// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#include "Bone2D.h"

#include "component/Bone2DComponent.h"

using namespace doriax;

Bone2D::Bone2D(Scene* scene): Object(scene){
    addComponent<Bone2DComponent>();
}

Bone2D::Bone2D(Scene* scene, Entity entity): Object(scene, entity){
}

Bone2D::~Bone2D(){
}

void Bone2D::setLength(float length){
    getComponent<Bone2DComponent>().length = length;
}

float Bone2D::getLength() const{
    return getComponent<Bone2DComponent>().length;
}

void Bone2D::setRest(){
    Transform& transform = getComponent<Transform>();

    setRest(transform.position, transform.rotation, transform.scale);
}

void Bone2D::setRest(Vector3 position, Quaternion rotation, Vector3 scale){
    Bone2DComponent& bone = getComponent<Bone2DComponent>();

    bone.restPosition = position;
    bone.restRotation = rotation;
    bone.restScale = scale;
    bone.hasRest = true;
}

void Bone2D::resetToRest(){
    Bone2DComponent& bone = getComponent<Bone2DComponent>();
    if (!bone.hasRest){
        return;
    }

    setPosition(bone.restPosition);
    setRotation(bone.restRotation);
    setScale(bone.restScale);
}

Vector3 Bone2D::getRestPosition() const{
    return getComponent<Bone2DComponent>().restPosition;
}

Quaternion Bone2D::getRestRotation() const{
    return getComponent<Bone2DComponent>().restRotation;
}

Vector3 Bone2D::getRestScale() const{
    return getComponent<Bone2DComponent>().restScale;
}

Vector3 Bone2D::getWorldTip() const{
    return getComponent<Transform>().modelMatrix * Vector3(getComponent<Bone2DComponent>().length, 0.0f, 0.0f);
}
