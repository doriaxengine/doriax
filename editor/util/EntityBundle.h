// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#pragma once

#include <map>
#include <vector>
#include <memory>
#include <cstdint>
#include <algorithm>
#include <filesystem>
#include <optional>
#include <string>

#include "yaml-cpp/yaml.h"

#include "Scene.h"     // Entity, EntityRegistry, NULL_ENTITY
#include "Catalog.h"   // ComponentType

namespace doriax::editor {

class EntityBundle {
public:
    struct EntityMember {
        Entity localEntity;     // Entity in the scene
        Entity registryEntity;  // Corresponding entity in the shared registry
    };

    struct Instance {
        uint32_t instanceId;
        Entity rootEntity = NULL_ENTITY; // Root entity of this instance in the scene
        std::vector<EntityMember> members;
        std::map<Entity, ComponentMask> overrides; // overridden ComponentTypes per entity
    };

    // the file, read once while a scene loads or plays
    struct Source {
        YAML::Node node;
        std::string hash;
        std::filesystem::file_time_type time;
    };

    // sceneId → list of instances
    std::map<uint32_t, std::vector<Instance>> instances;

    std::unique_ptr<EntityRegistry> registry;
    std::vector<Entity> registryEntities;
    std::optional<Source> source;

    bool isModified = false;
    // loaded only while a file is renamed
    bool temporary = false;
    uint32_t nextInstanceId = 1;

    uint32_t getInstanceId(uint32_t sceneId, Entity entity) const;
    Entity getRegistryEntity(uint32_t sceneId, Entity entity) const;
    Entity getLocalEntity(uint32_t sceneId, uint32_t instanceId, Entity registryEntity) const;
    Entity getRootEntity(uint32_t sceneId, Entity entity) const;

    // Membership and instance access
    bool hasInstances(uint32_t sceneId) const;
    std::vector<Entity> getAllEntities(uint32_t sceneId, uint32_t instanceId) const;
    bool containsEntity(uint32_t sceneId, Entity entity) const;
    Instance* getInstance(uint32_t sceneId, Entity entity);
    const Instance* getInstance(uint32_t sceneId, Entity entity) const;
    Instance* getInstanceById(uint32_t sceneId, uint32_t instanceId);
    const Instance* getInstanceById(uint32_t sceneId, uint32_t instanceId) const;

    // Override management
    void setComponentOverride(uint32_t sceneId, Entity entity, ComponentType componentType);
    void clearComponentOverride(uint32_t sceneId, Entity entity, ComponentType componentType);
    bool hasComponentOverride(uint32_t sceneId, Entity entity, ComponentType componentType) const;
    // Bundle roots have no registry entity, so their components are local
    bool isComponentShared(uint32_t sceneId, Entity entity, ComponentType componentType) const;

};

} // namespace doriax::editor

