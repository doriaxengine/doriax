// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#include "IK3D.h"

#include "Log.h"
#include <stdexcept>

using namespace doriax;

IK3D::IK3D(Scene* scene, Entity entity): EntityHandle(scene, entity){
}

IK3D::~IK3D(){
}

IK3D::IK3D(const IK3D& rhs): EntityHandle(rhs){
}

IK3D& IK3D::operator=(const IK3D& rhs){
    EntityHandle::operator = (rhs);

    return *this;
}

IK3DChain& IK3D::getChain(size_t chain) const{
    IK3DComponent& ik = getComponent<IK3DComponent>();
    if (chain >= ik.chains.size()){
        Log::error("IK3D has no chain %zu", chain);
        throw std::out_of_range("IK3D chain out of range");
    }
    return ik.chains[chain];
}

size_t IK3D::addChain(const std::string& bone, Entity target){
    return addChain(bone, target, 2);
}

size_t IK3D::addChain(const std::string& bone, Entity target, unsigned int chainLength){
    IK3DComponent& ik = getComponent<IK3DComponent>();
    IK3DChain chain;
    chain.bone = bone;
    chain.target = target;
    chain.chainLength = chainLength;
    ik.chains.push_back(chain);
    return ik.chains.size() - 1;
}

size_t IK3D::addLookAt(const std::string& bone, Entity target){
    size_t chain = addChain(bone, target);
    getChain(chain).type = IK3DType::LOOK_AT;
    return chain;
}

void IK3D::removeChain(size_t chain){
    getChain(chain);
    IK3DComponent& ik = getComponent<IK3DComponent>();
    ik.chains.erase(ik.chains.begin() + chain);
}

size_t IK3D::getNumChains() const{
    return getComponent<IK3DComponent>().chains.size();
}

int IK3D::findChain(const std::string& bone) const{
    const IK3DComponent& ik = getComponent<IK3DComponent>();
    for (size_t i = 0; i < ik.chains.size(); i++){
        if (ik.chains[i].bone == bone){
            return (int)i;
        }
    }
    return -1;
}

void IK3D::setBone(size_t chain, const std::string& bone){
    IK3DChain& ikChain = getChain(chain);
    ikChain.bone = bone;
    ikChain.entity = NULL_ENTITY;
}

std::string IK3D::getBone(size_t chain) const{
    return getChain(chain).bone;
}

void IK3D::setType(size_t chain, IK3DType type){
    getChain(chain).type = type;
}

IK3DType IK3D::getType(size_t chain) const{
    return getChain(chain).type;
}

void IK3D::setTarget(size_t chain, Entity target){
    getChain(chain).target = target;
}

Entity IK3D::getTarget(size_t chain) const{
    return getChain(chain).target;
}

void IK3D::setPole(size_t chain, Entity pole){
    getChain(chain).pole = pole;
}

Entity IK3D::getPole(size_t chain) const{
    return getChain(chain).pole;
}

void IK3D::setChainLength(size_t chain, unsigned int chainLength){
    getChain(chain).chainLength = chainLength;
}

unsigned int IK3D::getChainLength(size_t chain) const{
    return getChain(chain).chainLength;
}

void IK3D::setWeight(size_t chain, float weight){
    getChain(chain).weight = weight;
}

float IK3D::getWeight(size_t chain) const{
    return getChain(chain).weight;
}

void IK3D::setMatchRotation(size_t chain, bool matchRotation){
    getChain(chain).matchRotation = matchRotation;
}

bool IK3D::isMatchRotation(size_t chain) const{
    return getChain(chain).matchRotation;
}

void IK3D::setAxis(size_t chain, Vector3 axis){
    getChain(chain).axis = axis;
}

Vector3 IK3D::getAxis(size_t chain) const{
    return getChain(chain).axis;
}

void IK3D::setIterations(size_t chain, unsigned int iterations){
    getChain(chain).iterations = iterations;
}

unsigned int IK3D::getIterations(size_t chain) const{
    return getChain(chain).iterations;
}
