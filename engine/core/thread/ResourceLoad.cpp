// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#include "ResourceLoad.h"

#include "manager/SceneManager.h"

#include <stdexcept>

using namespace doriax;

namespace{
    std::atomic<uint64_t> nextBuildId{1};
    thread_local int backgroundDepth = 0;
}

ResourceLoadToken::ResourceLoadToken(): priority(getRequestPriority()), buildId(nextBuildId++){
}

void ResourceLoadToken::step(float progress) const{
    if (cancelled){
        throw std::runtime_error("Load cancelled");
    }
    ResourceProgress::updateProgress(buildId, progress);
}

TaskPriority ResourceLoadToken::getRequestPriority(){
    if (backgroundDepth > 0){
        return TaskPriority::Low;
    }

    return SceneManager::isLoading() ? TaskPriority::High : TaskPriority::Normal;
}

ResourceLoadToken::BackgroundScope::BackgroundScope(){
    backgroundDepth++;
}

ResourceLoadToken::BackgroundScope::~BackgroundScope(){
    backgroundDepth--;
}
