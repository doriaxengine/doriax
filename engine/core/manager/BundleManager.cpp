// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#include "BundleManager.h"
#include "Scene.h"
#include "Engine.h"
#include "EntityHandle.h"
#include "component/BundleComponent.h"
#include "subsystem/NetworkSystem.h"
#include "Log.h"
#ifdef DORIAX_LUA
#include "LuaBinding.h"
#endif

#include <algorithm>
#include <exception>
#include <unordered_set>

using namespace doriax;

std::vector<BundleManager::BundleEntry> BundleManager::entries;
#ifdef DORIAX_LUA
std::function<void(Scene*)> BundleManager::scriptStarter = LuaBinding::initializeLuaScripts;
std::function<void(Scene*, Entity)> BundleManager::scriptStopper = [](Scene* scene, Entity entity) {
    LuaBinding::cleanupLuaScripts(scene, entity);
};
#else
std::function<void(Scene*)> BundleManager::scriptStarter = [](Scene*) {};
std::function<void(Scene*, Entity)> BundleManager::scriptStopper = [](Scene*, Entity) {};
#endif
std::vector<std::pair<Scene*, Entity>> BundleManager::stoppingEntities;
std::vector<BundleManager::Preload> BundleManager::preloads;

namespace {

// seconds an instance has to take the files of its preload
constexpr double preloadHoldTime = 10.0;

// a branch is contiguous in the Transform array, up to findBranchLastIndex
std::vector<Entity> withDescendants(Scene* scene, const std::vector<Entity>& entities) {
    std::vector<Entity> result;
    std::unordered_set<Entity> added;
    auto transforms = scene->getComponentArray<Transform>();

    for (Entity entity : entities) {
        if (!added.insert(entity).second)
            continue;
        result.push_back(entity);

        if (!scene->isEntityCreated(entity) || !scene->findComponent<Transform>(entity))
            continue;
        const size_t last = scene->findBranchLastIndex(entity);
        for (size_t i = transforms->getIndex(entity) + 1; i <= last; i++) {
            Entity descendant = transforms->getEntity(i);
            if (added.insert(descendant).second)
                result.push_back(descendant);
        }
    }

    return result;
}

}

std::vector<BundleManager::BundleInstance>& BundleManager::getInstances() {
    // never freed, a static Scene can be destroyed after it
    static std::vector<BundleInstance>* instances = new std::vector<BundleInstance>();
    return *instances;
}

BundleManager::BundleEntry* BundleManager::findEntry(uint32_t id) {
    for (auto& entry : entries) {
        if (entry.id == id)
            return &entry;
    }
    return nullptr;
}

BundleManager::BundleEntry* BundleManager::findEntry(const std::string& name) {
    for (auto& entry : entries) {
        if (entry.name == name)
            return &entry;
    }
    return nullptr;
}

std::vector<BundleManager::BundleInstance>::iterator BundleManager::findInstance(Scene* scene, Entity rootEntity) {
    auto& instances = getInstances();
    return std::find_if(instances.begin(), instances.end(), [&](const BundleInstance& instance) {
        return instance.scene == scene && instance.rootEntity == rootEntity;
    });
}

void BundleManager::registerBundle(uint32_t id, const std::string& name, std::function<bool(Scene*, Entity)> factory, std::function<bool(Scene*, Entity, bool)> destroyer, std::function<ResourceList()> resources) {
    if (BundleEntry* entry = findEntry(id)) {
        entry->name = name;
        entry->factory = std::move(factory);
        entry->destroyer = std::move(destroyer);
        entry->resources = std::move(resources);
        return;
    }
    entries.push_back({id, name, std::move(factory), std::move(destroyer), std::move(resources)});
}

Entity BundleManager::createBundle(const std::string& name, Scene* scene) {
    return createBundle(name, scene, NULL_ENTITY);
}

Entity BundleManager::createBundle(uint32_t id, Scene* scene) {
    return instantiate(id, scene, NULL_ENTITY);
}

Entity BundleManager::createBundle(const std::string& name, Scene* scene, const std::string& parentName) {
    BundleEntry* entry = findEntry(name);
    if (!entry) {
        Log::error("BundleManager: bundle '%s' not found", name.c_str());
        return NULL_ENTITY;
    }
    return createBundle(entry->id, scene, parentName);
}

Entity BundleManager::createBundle(uint32_t id, Scene* scene, const std::string& parentName) {
    if (!scene) {
        Log::error("BundleManager: scene is null");
        return NULL_ENTITY;
    }
    Entity parent = scene->findEntity(parentName);
    if (parent == NULL_ENTITY) {
        Log::error("BundleManager: parent entity '%s' not found in the given scene", parentName.c_str());
        return NULL_ENTITY;
    }
    return instantiate(id, scene, parent);
}

Entity BundleManager::createBundle(const std::string& name, Scene* scene, Entity parent) {
    BundleEntry* entry = findEntry(name);
    if (!entry) {
        Log::error("BundleManager: bundle '%s' not found", name.c_str());
        return NULL_ENTITY;
    }
    return instantiate(entry->id, scene, parent);
}

Entity BundleManager::createBundle(uint32_t id, Scene* scene, Entity parent) {
    return instantiate(id, scene, parent);
}

Entity BundleManager::createBundle(const std::string& name, const EntityHandle& parent) {
    return createBundle(name, parent.getScene(), parent.getEntity());
}

Entity BundleManager::createBundle(uint32_t id, const EntityHandle& parent) {
    return instantiate(id, parent.getScene(), parent.getEntity());
}

Entity BundleManager::instantiate(uint32_t id, Scene* scene, Entity parent) {
    if (!scene) {
        Log::error("BundleManager: scene is null");
        return NULL_ENTITY;
    }
    if (parent != NULL_ENTITY && !scene->isEntityCreated(parent)) {
        Log::error("BundleManager: parent entity %u does not exist in the given scene", parent);
        return NULL_ENTITY;
    }

    BundleEntry* entry = findEntry(id);
    if (!entry) {
        Log::error("BundleManager: bundle id %u not found", id);
        return NULL_ENTITY;
    }

    return build(*entry, scene, NULL_ENTITY, parent);
}

// A given root is the scene's: a failed factory leaves it alone
Entity BundleManager::build(BundleEntry& entry, Scene* scene, Entity root, Entity parent) {
    const uint32_t id = entry.id;
    const bool ownsRoot = root == NULL_ENTITY;

    size_t record = 0;
    bool ok = false;
    try {
        // ended after the factory, which cannot throw out
        record = scene->beginEntityRecord();
        if (ownsRoot)
            root = scene->createEntity();
        ok = entry.factory && entry.factory(scene, root);
    } catch (const std::exception& e) {
        Log::error("BundleManager: factory for bundle id %u threw an exception: %s", id, e.what());
    } catch (...) {
        Log::error("BundleManager: factory for bundle id %u threw an exception", id);
    }

    std::vector<Entity> created = scene->endEntityRecord(record);

    if (!ok) {
        Log::error("BundleManager: factory failed for bundle id %u", id);
        rollbackBuild(scene, created);
        return NULL_ENTITY;
    }

    try {
        // after the factory, which is what gives the root its Transform
        if (parent != NULL_ENTITY)
            scene->addEntityChild(parent, root, false);

        BundleInstance instance;
        instance.rootEntity = root;
        instance.scene = scene;
        instance.bundleId = id;
        instance.ownsRoot = ownsRoot;
        instance.entities.push_back(root);
        for (Entity e : created) {
            if (e != root)
                instance.entities.push_back(e);
        }

        // world poses and boxes, as a scene's scripts get in init()
        scene->prepareScripts(instance.entities);

        getInstances().push_back(std::move(instance));

        // before init(), which may ask for the owner
        scene->getSystem<NetworkSystem>()->bundleCreated(root, id, ownsRoot, getInstances().back().entities);

        if (Preload* preload = findPreload(id))
            preload->releaseTime = Engine::getSystemTime() + preloadHoldTime;
    } catch (...) {
        Log::error("BundleManager: bundle id %u could not be registered", id);
        rollbackBuild(scene, created);
        return NULL_ENTITY;
    }

    // tracked first, init() can destroy it
    scriptStarter(scene);

    if (!scene->isEntityCreated(root))
        return NULL_ENTITY;
    return root;
}

// A failed build leaves nothing: nested instances released, scripts stopped
void BundleManager::rollbackBuild(Scene* scene, const std::vector<Entity>& created) {
    auto& instances = getInstances();
    auto isCreated = [&](Entity entity) {
        return std::binary_search(created.begin(), created.end(), entity);
    };
    auto madeByBuild = [&](const BundleInstance& instance) {
        return instance.scene == scene && std::any_of(instance.entities.begin(), instance.entities.end(), isCreated);
    };

    const size_t stoppingCount = stoppingEntities.size();
    try {
        // one loaded on a root the scene made keeps that root
        for (auto it = std::find_if(instances.begin(), instances.end(), madeByBuild); it != instances.end();
                it = std::find_if(instances.begin(), instances.end(), madeByBuild)) {
            const Entity nestedRoot = it->rootEntity;
            release(scene, nestedRoot, !isCreated(nestedRoot));
        }

        for (Entity entity : created) {
            if (scene->isEntityCreated(entity)) {
                stoppingEntities.push_back({scene, entity});
                scriptStopper(scene, entity);
            }
        }
    } catch (...) {
        Log::error("BundleManager: a failed build could not stop all its scripts");
    }
    stoppingEntities.resize(std::min(stoppingEntities.size(), stoppingCount));
    instances.erase(std::remove_if(instances.begin(), instances.end(), madeByBuild), instances.end());

    for (auto it = created.rbegin(); it != created.rend(); ++it) {
        if (scene->isEntityCreated(*it))
            scene->destroyEntity(*it);
    }
}

bool BundleManager::destroyBundle(Scene* scene, Entity rootEntity) {
    return release(scene, rootEntity, false);
}

bool BundleManager::loadBundle(Scene* scene, Entity rootEntity) {
    BundleComponent* bundle = (scene && scene->isEntityCreated(rootEntity)) ? scene->findComponent<BundleComponent>(rootEntity) : nullptr;
    if (!bundle || !bundle->onDemand) {
        Log::error("BundleManager: entity %u is not an on-demand bundle instance", rootEntity);
        return false;
    }
    if (isBundleLoaded(scene, rootEntity))
        return true;

    // registered by its path without the extension
    std::string name = bundle->path.substr(0, bundle->path.rfind('.'));
    std::replace(name.begin(), name.end(), '\\', '/');
    BundleEntry* entry = findEntry(name);
    if (!entry) {
        Log::error("BundleManager: bundle '%s' not found", name.c_str());
        return false;
    }
    return build(*entry, scene, rootEntity, NULL_ENTITY) != NULL_ENTITY;
}

bool BundleManager::unloadBundle(Scene* scene, Entity rootEntity) {
    return findInstance(scene, rootEntity) != getInstances().end() && release(scene, rootEntity, true);
}

bool BundleManager::isBundleLoaded(Scene* scene, Entity rootEntity) {
    if (findInstance(scene, rootEntity) != getInstances().end())
        return true;
    // placed without onDemand, it came with its scene
    BundleComponent* bundle = (scene && scene->isEntityCreated(rootEntity)) ? scene->findComponent<BundleComponent>(rootEntity) : nullptr;
    return bundle && !bundle->onDemand;
}

BundleManager::Preload* BundleManager::findPreload(uint32_t id) {
    for (Preload& preload : preloads) {
        if (preload.id == id) return &preload;
    }
    return nullptr;
}

bool BundleManager::preloadBundle(const std::string& name) {
    uint32_t id = getBundleId(name);
    if (id == 0) {
        Log::error("BundleManager: bundle '%s' not found", name.c_str());
        return false;
    }

    return preloadBundle(id);
}

bool BundleManager::preloadBundle(uint32_t id) {
    BundleEntry* entry = findEntry(id);
    if (!entry) {
        Log::error("BundleManager: bundle id %u not found", id);
        return false;
    }

    if (!findPreload(id)) {
        Preload preload{id};
        preload.preloader.start(entry->resources ? entry->resources() : ResourceList());
        preloads.push_back(std::move(preload));
    }
    return true;
}

float BundleManager::getPreloadProgress(const std::string& name) {
    return getPreloadProgress(getBundleId(name));
}

float BundleManager::getPreloadProgress(uint32_t id) {
    Preload* preload = findPreload(id);
    return preload ? preload->preloader.getProgress() : 0.0f;
}

void BundleManager::cancelPreload(const std::string& name) {
    cancelPreload(getBundleId(name));
}

void BundleManager::cancelPreload(uint32_t id) {
    for (auto it = preloads.begin(); it != preloads.end(); ++it) {
        if (it->id == id) {
            it->preloader.release();
            preloads.erase(it);
            return;
        }
    }
}

void BundleManager::updatePreloads() {
    for (size_t i = 0; i < preloads.size();) {
        if (!preloads[i].preloader.update()) return;

        const double releaseTime = preloads[i].releaseTime;
        if (releaseTime > 0.0 && Engine::getSystemTime() > releaseTime) {
            cancelPreload(preloads[i].id);
        } else {
            i++;
        }
    }
}

bool BundleManager::release(Scene* scene, Entity rootEntity, bool keepRoot) {
    auto& instances = getInstances();
    auto it = findInstance(scene, rootEntity);
    if (it == instances.end()) {
        Log::error("BundleManager: bundle instance with root %u not found in scene", rootEntity);
        return false;
    }

    // removed before any script runs, it can spawn or destroy too
    BundleInstance instance = std::move(*it);
    instances.erase(it);

    // a kept root keeps its scripts and the children its scene gave it
    if (keepRoot)
        instance.entities.erase(std::remove(instance.entities.begin(), instance.entities.end(), rootEntity), instance.entities.end());

    // what was parented under it goes too, a spawned bundle through its own destroy
    std::vector<Entity> entities = withDescendants(scene, instance.entities);
    while (entities.size() > instance.entities.size()) {
        auto child = std::find_if(instances.begin(), instances.end(), [&](const BundleInstance& other) {
            return other.scene == scene && std::find(entities.begin(), entities.end(), other.rootEntity) != entities.end();
        });
        if (child == instances.end())
            break;
        destroyBundle(scene, child->rootEntity);
        entities = withDescendants(scene, instance.entities);
    }

    const size_t stoppingCount = stoppingEntities.size();
    for (Entity entity : entities) {
        if (scene->isEntityCreated(entity)) {
            stoppingEntities.push_back({scene, entity});
            scriptStopper(scene, entity);
        }
    }

    bool result = true;
    BundleEntry* entry = findEntry(instance.bundleId);
    if (entry && entry->destroyer) {
        result = entry->destroyer(scene, rootEntity, keepRoot);
    } else {
        // children before parents, in one batch
        scene->destroyEntities(std::vector<Entity>(entities.rbegin(), entities.rend()));
    }

    stoppingEntities.resize(std::min(stoppingEntities.size(), stoppingCount));
    return result;
}

bool BundleManager::isStopping(Scene* scene, Entity entity) {
    return std::find(stoppingEntities.begin(), stoppingEntities.end(), std::make_pair(scene, entity)) != stoppingEntities.end();
}

void BundleManager::setScriptCallbacks(std::function<void(Scene*)> start, std::function<void(Scene*, Entity)> stop) {
    scriptStarter = std::move(start);
    scriptStopper = std::move(stop);
}

uint32_t BundleManager::getBundleId(const std::string& name) {
    BundleEntry* entry = findEntry(name);
    return entry ? entry->id : 0;
}

std::string BundleManager::getBundleName(uint32_t id) {
    BundleEntry* entry = findEntry(id);
    return entry ? entry->name : "";
}

std::vector<std::string> BundleManager::getBundleNames() {
    std::vector<std::string> names;
    names.reserve(entries.size());
    for (const auto& entry : entries)
        names.push_back(entry.name);
    return names;
}

int BundleManager::getBundleCount() {
    return (int)entries.size();
}

void BundleManager::destroyAllInstances(Scene* scene) {
    auto& instances = getInstances();
    std::vector<std::pair<Entity, bool>> roots;
    for (const auto& inst : instances) {
        if (inst.scene == scene)
            roots.push_back({inst.rootEntity, inst.ownsRoot});
    }
    for (const auto& [root, ownsRoot] : roots) {
        // a child is gone with its parent
        if (findInstance(scene, root) != instances.end())
            release(scene, root, !ownsRoot);
    }
}

void BundleManager::forgetInstances(Scene* scene) {
    auto& instances = getInstances();
    instances.erase(std::remove_if(instances.begin(), instances.end(), [scene](const BundleInstance& instance) {
        return instance.scene == scene;
    }), instances.end());
}

void BundleManager::clearAll() {
    for (Preload& preload : preloads) {
        preload.preloader.release();
    }
    preloads.clear();
    entries.clear();
    getInstances().clear();
    stoppingEntities.clear();
}
