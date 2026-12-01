// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#include "IK2D.h"

using namespace doriax;

IK2D::IK2D(Scene* scene, Entity entity): EntityHandle(scene, entity){
}

IK2D::~IK2D(){
}

IK2D::IK2D(const IK2D& rhs): EntityHandle(rhs){
}

IK2D& IK2D::operator=(const IK2D& rhs){
    EntityHandle::operator = (rhs);

    return *this;
}

void IK2D::setTarget(Entity target){
    getComponent<IK2DComponent>().target = target;
}

Entity IK2D::getTarget() const{
    return getComponent<IK2DComponent>().target;
}

void IK2D::setChainLength(unsigned int chainLength){
    getComponent<IK2DComponent>().chainLength = chainLength;
}

unsigned int IK2D::getChainLength() const{
    return getComponent<IK2DComponent>().chainLength;
}

void IK2D::setFlip(bool flip){
    getComponent<IK2DComponent>().flip = flip;
}

bool IK2D::isFlip() const{
    return getComponent<IK2DComponent>().flip;
}

void IK2D::setWeight(float weight){
    getComponent<IK2DComponent>().weight = weight;
}

float IK2D::getWeight() const{
    return getComponent<IK2DComponent>().weight;
}

void IK2D::setIterations(unsigned int iterations){
    getComponent<IK2DComponent>().iterations = iterations;
}

unsigned int IK2D::getIterations() const{
    return getComponent<IK2DComponent>().iterations;
}
