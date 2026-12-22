// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#include "ModelPool.h"
#include "MeshLodPool.h"
#include "ObjModelData.h"

#include "tiny_gltf.h"

#include <vector>

using namespace doriax;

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
    auto& shared = getMap()[id];

    if (shared.use_count() > 0){
        return shared;
    }

    shared = model;
    return shared;
}

uint64_t ModelPool::getBufferHash(const std::shared_ptr<tinygltf::Model>& model, int bufferView){
    // by owner, another model can get the address of one gone
    typedef std::map<std::weak_ptr<tinygltf::Model>, std::map<int, uint64_t>, std::owner_less<>> hashes_t;
    static hashes_t* models = new hashes_t();

    auto it = models->find(model);
    if (it == models->end()){
        for (auto old = models->begin(); old != models->end();){
            old = old->first.expired() ? models->erase(old) : std::next(old);
        }
        it = models->emplace(model, std::map<int, uint64_t>()).first;
    }

    uint64_t& hash = it->second[bufferView];
    if (hash == 0){
        const tinygltf::BufferView& view = model->bufferViews[bufferView];
        hash = MeshLodPool::hash(0, model->buffers[view.buffer].data.data() + view.byteOffset, view.byteLength);
    }

    return hash;
}

std::shared_ptr<ObjModelData> ModelPool::getObj(const std::string& id){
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
    auto& shared = getObjMap()[id];

    if (shared.use_count() > 0){
        return shared;
    }

    shared = model;
    return shared;
}

void ModelPool::removeGLTF(const std::string& id){
    if (getMap().count(id)){
        auto& shared = getMap()[id];
        if (shared.use_count() <= 1){
            getMap().erase(id);
        }
    }
}

void ModelPool::removeObj(const std::string& id){
    if (getObjMap().count(id)){
        auto& shared = getObjMap()[id];
        if (shared.use_count() <= 1){
            getObjMap().erase(id);
        }
    }
}

void ModelPool::invalidate(const std::string& id){
    getMap().erase(id);
    getObjMap().erase(id);
}

void ModelPool::clear(){
    getMap().clear();
    getObjMap().clear();
}

void ModelPool::clearUnused(){
    std::vector<std::string> gltfIds;
    gltfIds.reserve(getMap().size());
    for (const auto& [id, _] : getMap()) {
        gltfIds.push_back(id);
    }
    for (const auto& id : gltfIds) {
        removeGLTF(id);
    }

    std::vector<std::string> objIds;
    objIds.reserve(getObjMap().size());
    for (const auto& [id, _] : getObjMap()) {
        objIds.push_back(id);
    }
    for (const auto& id : objIds) {
        removeObj(id);
    }
}
