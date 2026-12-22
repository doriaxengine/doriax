// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#include "ResourcePreloader.h"

#include "Engine.h"
#include "subsystem/MeshSystem.h"
#include "pool/TexturePool.h"
#include "pool/TextureDataPool.h"
#include "pool/SoundPool.h"
#include "thread/ResourceLoad.h"

#include <algorithm>

using namespace doriax;

void ResourcePreloader::addFiles(ResourceList& list, const ResourceList& more){
    auto addFile = [](std::vector<std::string>& files, const std::string& file) {
        if (std::find(files.begin(), files.end(), file) == files.end()) {
            files.push_back(file);
        }
    };

    for (const Texture& texture : more.textures) {
        auto sameRender = [&texture](const Texture& other) { return other.getRenderId() == texture.getRenderId(); };
        if (std::none_of(list.textures.begin(), list.textures.end(), sameRender)) {
            list.textures.push_back(texture);
        }
    }
    for (const std::string& sound : more.sounds) {
        addFile(list.sounds, sound);
    }
    for (const std::string& model : more.models) {
        addFile(list.models, model);
    }
}

bool ResourcePreloader::isStarted() const{
    return started;
}

void ResourcePreloader::start(ResourceList resources){
    started = true;
    total = resources.textures.size() + resources.sounds.size() + resources.models.size();
    pending = std::move(resources);
}

bool ResourcePreloader::update(){
    // a synchronous load stalls this thread, so only one goes per frame
    const bool oneFile = !Engine::isAsyncLoading();
    // behind what the running scenes ask for
    ResourceLoadToken::BackgroundScope background;

    auto keep = [this](std::shared_ptr<void> data, std::function<void()> release) {
        if (!data) return;
        held.push_back(std::move(data));
        releases.push_back(std::move(release));
    };

    // true once a load ended, keeping what it loaded
    auto finished = [&keep](const auto& result, std::function<void()> release) {
        if (result.state == ResourceLoadState::Loading) return false;
        keep(result.data, std::move(release));
        return true;
    };

    for (auto it = pending.textures.begin(); it != pending.textures.end();) {
        const std::string id = it->getId();
        const std::string renderId = it->getRenderId();
        auto release = [id, renderId]() {
            TexturePool::remove(renderId);
            TextureDataPool::remove(id);
        };

        // on the GPU for a running scene, held so the switch does not free it
        if (std::shared_ptr<TextureRender> render = TexturePool::get(renderId)) {
            keep(render, release);
            it = pending.textures.erase(it);
            continue;
        }

        it = finished(it->load(), release) ? pending.textures.erase(it) : it + 1;
        if (oneFile) return false;
    }

    for (auto it = pending.sounds.begin(); it != pending.sounds.end();) {
        const std::string name = *it;
        auto release = [name]() { SoundPool::remove(name); };
        it = finished(SoundPool::loadFromFile(name, name), release) ? pending.sounds.erase(it) : it + 1;
        if (oneFile) return false;
    }

    for (auto it = pending.models.begin(); it != pending.models.end();) {
        std::shared_ptr<void> data;
        if (!MeshSystem::preloadModel(*it, data)) {
            ++it;
            continue;
        }

        const std::string file = *it;
        keep(data, [file]() { MeshSystem::releasePreloadedModel(file); });
        it = pending.models.erase(it);
    }

    return true;
}

float ResourcePreloader::getProgress() const{
    if (!started) return 0.0f;
    if (total == 0) return 1.0f;

    size_t remaining = pending.textures.size() + pending.sounds.size() + pending.models.size();
    return (float)(total - remaining) / (float)total;
}

void ResourcePreloader::release(){
    // loads in flight end unless a scene asks for them
    for (const Texture& texture : pending.textures) {
        TextureDataPool::release(texture.getId());
    }
    for (const std::string& sound : pending.sounds) {
        SoundPool::release(sound);
    }
    for (const std::string& model : pending.models) {
        MeshSystem::cancelPreloadModel(model);
    }
    pending = ResourceList();
    held.clear();
    for (const auto& release : releases) {
        release();
    }
    releases.clear();
}
