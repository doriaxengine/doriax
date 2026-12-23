// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#include "ResourceLoad.h"

#include "manager/SceneManager.h"

using namespace doriax;

namespace{
    std::atomic<uint64_t> nextBuildId{1};
    thread_local int backgroundDepth = 0;
}

ResourceLoadToken::ResourceLoadToken(): priority(getRequestPriority()), buildId(nextBuildId++){
}

bool ResourceLoadToken::step(float progress) const{
    if (cancelled){
        return false;
    }
    ResourceProgress::updateProgress(buildId, progress);
    return true;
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
