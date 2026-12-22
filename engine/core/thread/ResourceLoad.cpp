// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#include "ResourceLoad.h"

#include <stdexcept>

using namespace doriax;

namespace{
    std::atomic<uint64_t> nextBuildId{1};
}

ResourceLoadToken::ResourceLoadToken(): buildId(nextBuildId++){
}

void ResourceLoadToken::step(float progress) const{
    if (cancelled){
        throw std::runtime_error("Load cancelled");
    }
    ResourceProgress::updateProgress(buildId, progress);
}
