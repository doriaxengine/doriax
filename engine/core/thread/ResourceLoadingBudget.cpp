// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#include "ResourceLoadingBudget.h"

#include "Engine.h"
#include "manager/SceneManager.h"
#include "render/SystemRender.h"

#include <algorithm>

using namespace doriax;

namespace{
    // automatic budget: a share of the frame, in seconds
    constexpr double frameShare = 0.25;
    constexpr double minBudget = 0.001;
    constexpr double maxBudget = 0.004;
    // while loadScene() loads a stack
    constexpr double loadingBudget = 0.012;
}

double ResourceLoadingBudget::used = 0.0;
double ResourceLoadingBudget::longest = 0.0;
double ResourceLoadingBudget::lastUsed = 0.0;
double ResourceLoadingBudget::lastLongest = 0.0;
double ResourceLoadingBudget::budget = maxBudget;
double ResourceLoadingBudget::frameTime = 1.0 / 60.0;
bool ResourceLoadingBudget::turnTaken = false;
int ResourceLoadingBudget::atOnce = 0;

ResourceLoadingBudget::Scope::Scope(): start(Engine::getSystemTime()){
}

ResourceLoadingBudget::Scope::~Scope(){
    if (!Engine::isAsyncThread()){
        const double time = Engine::getSystemTime() - start;
        used += time;
        longest = std::max(longest, time);
        turnTaken = turnTaken || atOnce == 0;
    }
}

ResourceLoadingBudget::AtOnce::AtOnce(bool active): active(active && !Engine::isAsyncThread()){
    if (this->active){
        atOnce++;
    }
}

ResourceLoadingBudget::AtOnce::~AtOnce(){
    if (active){
        atOnce--;
    }
}

void ResourceLoadingBudget::beginFrame(){
    lastUsed = used;
    lastLongest = longest;
    used = 0.0;
    longest = 0.0;
    turnTaken = false;
    // smoothed, a slow frame barely changes it
    frameTime += (Engine::getDeltatime() - frameTime) * 0.05;

    const double custom = Engine::getResourceLoadingBudget() / 1000.0;
    if (custom != 0.0){
        budget = custom;
    }else if (SceneManager::isLoading()){
        budget = loadingBudget;
    }else{
        budget = std::clamp(frameTime * frameShare, minBudget, maxBudget);
    }
}

bool ResourceLoadingBudget::canProcess(size_t uploadSize){
    // a worker only queues its work, a negative budget has no limit
    if (!Engine::isDeferredLoading() || Engine::isAsyncThread() || budget < 0.0 || atOnce > 0 || !turnTaken)
        return true;

    return used < budget && SystemRender::hasUploadRoom(uploadSize);
}

double ResourceLoadingBudget::getUsed(){
    return used;
}

double ResourceLoadingBudget::getLastUsed(){
    return lastUsed;
}

double ResourceLoadingBudget::getLastLongest(){
    return lastLongest;
}
