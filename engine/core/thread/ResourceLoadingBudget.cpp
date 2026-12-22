// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#include "ResourceLoadingBudget.h"

#include "Engine.h"
#include "manager/SceneManager.h"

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
double ResourceLoadingBudget::budget = maxBudget;
double ResourceLoadingBudget::frameTime = 1.0 / 60.0;

ResourceLoadingBudget::Scope::Scope(): start(Engine::getSystemTime()){
}

ResourceLoadingBudget::Scope::~Scope(){
    if (!Engine::isAsyncThread()){
        used += Engine::getSystemTime() - start;
    }
}

void ResourceLoadingBudget::beginFrame(){
    used = 0.0;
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

bool ResourceLoadingBudget::canProcess(){
    // a worker only queues its work, a negative budget has no limit
    return !Engine::isDeferredLoading() || Engine::isAsyncThread() || budget < 0.0 || used < budget;
}
