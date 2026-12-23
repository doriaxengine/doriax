// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#include "ModelPool.h"
#include "MeshLodPool.h"
#include "ObjModelData.h"

#include "tiny_gltf.h"

#include <mutex>

using namespace doriax;

namespace{
    // what all instances of a model share
    struct ModelCache {
        std::map<int, uint64_t> hashes;
        std::map<VertexRun, VertexBoxesRef> boxes;
    };

    // the editor's thumbnails load models on their own thread
    std::mutex& getCacheMutex(){
        static std::mutex* mutex = new std::mutex();
        return *mutex;
    }

    template<typename Models>
    void eraseUnused(Models& models){
        for (auto it = models.begin(); it != models.end();){
            it = it->second.use_count() <= 1 ? models.erase(it) : std::next(it);
        }
    }

    // with the mutex held
    ModelCache& getCache(const std::shared_ptr<tinygltf::Model>& model){
        // by owner, another model can get the address of one gone
        typedef std::map<std::weak_ptr<tinygltf::Model>, ModelCache, std::owner_less<>> caches_t;
        static caches_t* caches = new caches_t();

        auto it = caches->find(model);
        if (it == caches->end()){
            for (auto old = caches->begin(); old != caches->end();){
                old = old->first.expired() ? caches->erase(old) : std::next(old);
            }
            it = caches->emplace(model, ModelCache()).first;
        }

        return it->second;
    }

    // computed without the lock, it can take long
    template<typename Key, typename Value, typename Compute>
    Value getShared(const std::shared_ptr<tinygltf::Model>& model, std::map<Key, Value> ModelCache::* values, const Key& key, const Compute& compute){
        {
            std::lock_guard<std::mutex> lock(getCacheMutex());
            auto& known = getCache(model).*values;
            auto it = known.find(key);
            if (it != known.end()){
                return it->second;
            }
        }

        const Value value = compute();
        std::lock_guard<std::mutex> lock(getCacheMutex());
        (getCache(model).*values)[key] = value;
        return value;
    }
}

models_t& ModelPool::getMap(){
    //To prevent similar problem of static init fiasco but on deinitialization
    //https://isocpp.org/wiki/faq/ctors#static-init-order-on-first-use
    static models_t* map = new models_t();
    return *map;
}

obj_models_t& ModelPool::getObjMap(){
    static obj_models_t* map = new obj_models_t();
    return *map;
}

std::shared_ptr<tinygltf::Model> ModelPool::getGLTF(const std::string& id){
    std::lock_guard<std::mutex> lock(getCacheMutex());
    auto it = getMap().find(id);
    if (it == getMap().end()){
        return nullptr;
    }

    if (it->second.use_count() > 0){
        return it->second;
    }

    return nullptr;
}

std::shared_ptr<tinygltf::Model> ModelPool::addGLTF(const std::string& id, std::shared_ptr<tinygltf::Model> model){
    std::lock_guard<std::mutex> lock(getCacheMutex());
    auto& shared = getMap()[id];

    if (shared.use_count() > 0){
        return shared;
    }

    shared = model;
    return shared;
}

uint64_t ModelPool::getBufferHash(const std::shared_ptr<tinygltf::Model>& model, int bufferView){
    return getShared(model, &ModelCache::hashes, bufferView, [&](){
        const tinygltf::BufferView& view = model->bufferViews[bufferView];
        return MeshLodPool::hash(0, model->buffers[view.buffer].data.data() + view.byteOffset, view.byteLength);
    });
}

VertexBoxesRef ModelPool::getVertexBoxes(const std::shared_ptr<tinygltf::Model>& model, const VertexRun& run, const std::function<VertexBoxesRef()>& compute){
    return getShared(model, &ModelCache::boxes, run, compute);
}

std::shared_ptr<ObjModelData> ModelPool::getObj(const std::string& id){
    std::lock_guard<std::mutex> lock(getCacheMutex());
    auto it = getObjMap().find(id);
    if (it == getObjMap().end()){
        return nullptr;
    }

    if (it->second.use_count() > 0){
        return it->second;
    }

    return nullptr;
}

std::shared_ptr<ObjModelData> ModelPool::addObj(const std::string& id, std::shared_ptr<ObjModelData> model){
    std::lock_guard<std::mutex> lock(getCacheMutex());
    auto& shared = getObjMap()[id];

    if (shared.use_count() > 0){
        return shared;
    }

    shared = model;
    return shared;
}

std::set<std::string> ModelPool::getIds(){
    std::lock_guard<std::mutex> lock(getCacheMutex());
    std::set<std::string> ids;
    for (const auto& model : getMap()){
        if (model.second){
            ids.insert(model.first);
        }
    }
    for (const auto& model : getObjMap()){
        if (model.second){
            ids.insert(model.first);
        }
    }

    return ids;
}

void ModelPool::removeGLTF(const std::string& id){
    std::lock_guard<std::mutex> lock(getCacheMutex());
    if (getMap().count(id)){
        auto& shared = getMap()[id];
        if (shared.use_count() <= 1){
            getMap().erase(id);
        }
    }
}

void ModelPool::removeObj(const std::string& id){
    std::lock_guard<std::mutex> lock(getCacheMutex());
    if (getObjMap().count(id)){
        auto& shared = getObjMap()[id];
        if (shared.use_count() <= 1){
            getObjMap().erase(id);
        }
    }
}

void ModelPool::invalidate(const std::string& id){
    std::lock_guard<std::mutex> lock(getCacheMutex());
    getMap().erase(id);
    getObjMap().erase(id);
}

void ModelPool::clear(){
    std::lock_guard<std::mutex> lock(getCacheMutex());
    getMap().clear();
    getObjMap().clear();
}

void ModelPool::clearUnused(){
    std::lock_guard<std::mutex> lock(getCacheMutex());
    eraseUnused(getMap());
    eraseUnused(getObjMap());
}
