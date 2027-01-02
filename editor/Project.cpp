// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#include "Project.h"
#include "Factory.h"
#include "Workspace.h"

#include "EditorHost.h"
#include "Exporter.h"
#include "util/PluginImports.h"
#include "util/PluginScripts.h"
#include "util/FileUtils.h"
#include "util/FbxImporter.h"
#include "util/TextEncoding.h"
#include "window/CodeEditor.h"
#include "window/ImageViewerWindow.h"
#include "window/ResourcesWindow.h"
#include "window/GraphEditorWindow.h"
#include "window/SpriteSheetWindow.h"
#include "window/TerrainEditWindow.h"
#include "util/TerrainMapFileWriter.h"
#include "graph/Graph.h"

#include <cctype>
#include <cmath>
#include <fstream>
#include <sstream>
#include <system_error>
#include <chrono>
#include <unordered_set>
#include <algorithm>
#include <unordered_map>
#include <limits>
#include <optional>
#include <random>
#include <thread>

#include "render/SceneRender2D.h"
#include "render/SceneRender3D.h"

#include "lua.hpp"
#include "LuaBridge.h"
#include "LuaBridgeAddon.h"

#include "AppSettings.h"
#include "Out.h"
#include "service/NativePlugin.h"
#include "subsystem/MeshSystem.h"
#include "subsystem/NetworkSystem.h"
#include "subsystem/PhysicsSystem.h"
#include "subsystem/UISystem.h"
#include "util/RichText.h"
#include "command/CommandHandle.h"
#include "util/FileHash.h"
#include "thread/ThreadPoolManager.h"
#include "command/type/DeleteEntityCmd.h"
#include "command/type/CreateEntityCmd.h"
#include "command/type/MoveEntityOrderCmd.h"
#include "command/type/ModelLoadCmd.h"
#include "Stream.h"
#include "util/FileDialogs.h"
#include "util/SHA1.h"
#include "util/GraphicUtils.h"
#include "util/Angle.h"
#include "util/CameraTextureLink.h"
#include "util/ExternalEditor.h"
#include "LuaDebugger.h"
#include "util/ProjectUtils.h"
#include "util/Util.h"
#include "util/StringUtils.h"
#include "json.hpp"
#include "tiny_gltf.h"

#include "texture/Texture.h"
#include "io/FileData.h"
#include "Engine.h"
#include "pool/ModelPool.h"
#include "pool/ShaderPool.h"
#include "shader/ShaderBuilder.h"
#include "SceneManager.h"
#include "BundleManager.h"

using namespace doriax;

std::vector<Entity> editor::Project::getTopLevelEntities(const EntityRegistry* registry, const std::vector<Entity>& orderedEntities) {
    std::unordered_set<Entity> entitySet(orderedEntities.begin(), orderedEntities.end());
    std::vector<Entity> topLevelEntities;
    topLevelEntities.reserve(orderedEntities.size());

    for (Entity entity : orderedEntities) {
        if (registry->getSignature(entity).test(registry->getComponentId<Transform>())) {
            const Transform& transform = registry->getComponent<Transform>(entity);
            if (entitySet.find(transform.parent) != entitySet.end()) {
                continue;
            }
        }
        topLevelEntities.push_back(entity);
    }

    return topLevelEntities;
}

// lexically normal, without a trailing separator
static std::filesystem::path normalizeDir(const std::filesystem::path& dir) {
    const std::filesystem::path normal = dir.lexically_normal();
    return normal.has_filename() ? normal : normal.parent_path();
}

// Translate a local entity through the supplied map. Bundle-boundary remaps clear values
// outside the map; recovery remaps leave those unrelated values untouched.
static bool remapLocalEntity(Entity& value, const std::unordered_map<Entity, Entity>& entityMap, bool clearUnmapped) {
    if (value == NULL_ENTITY) {
        return false;
    }
    auto it = entityMap.find(value);
    if (it == entityMap.end() && !clearUnmapped) {
        return false;
    }
    Entity remapped = (it != entityMap.end()) ? it->second : NULL_ENTITY;
    if (remapped == value) {
        return false;
    }
    value = remapped;
    return true;
}

// Remap one entity-typed property in place. Cross-scene references are cleared only when
// crossing a bundle boundary; recovery leaves them untouched.
static bool remapEntityRef(EntityRegistry* registry, const editor::PropertyData& property, const std::unordered_map<Entity, Entity>& entityMap, bool clearUnmapped) {
    if (!property.ref) {
        return false;
    }
    if (property.type == editor::PropertyType::Texture) {
        // follows its camera; one from outside keeps its id
        Texture* texture = static_cast<Texture*>(property.ref);
        const Entity camera = editor::CameraTextureLink::parse(texture->getId());
        if (camera == NULL_ENTITY) {
            return false;
        }
        auto it = entityMap.find(camera);
        const bool mapped = it != entityMap.end() && registry->findComponent<CameraComponent>(it->second);
        const Entity shown = mapped ? it->second : camera;
        // bound to the camera it names here
        CameraComponent* component = registry->findComponent<CameraComponent>(shown);
        Framebuffer* target = component ? component->framebuffer : nullptr;
        if (shown == camera && texture->getFramebuffer() == target) {
            return false;
        }
        texture->setFramebuffer(target); // clears the id
        texture->setId(editor::CameraTextureLink::makeId(shown));
        return true;
    }
    if (property.type == editor::PropertyType::EntityReference) {
        EntityReference* ref = static_cast<EntityReference*>(property.ref);
        if (ref->sceneId != 0) {
            if (!clearUnmapped) {
                return false;
            }
            if (ref->entity == NULL_ENTITY) {
                ref->sceneId = 0;
                return false;
            }
            ref->entity = NULL_ENTITY;
            ref->sceneId = 0;
            return true;
        }
        return remapLocalEntity(ref->entity, entityMap, clearUnmapped);
    }
    if (property.type == editor::PropertyType::Entity) {
        return remapLocalEntity(*static_cast<Entity*>(property.ref), entityMap, clearUnmapped);
    }
    return false;
}

// A requested property matches its own name and, for an aggregate property such as
// "scripts", any indexed field expanded from it (e.g. "scripts[0].target"). This
// lets a whole-"scripts" update still reach the nested entity references it holds.
static bool propertyRequested(const std::string& propertyName, const std::vector<std::string>& requested) {
    for (const std::string& req : requested) {
        if (propertyName == req) {
            return true;
        }
        if (propertyName.size() > req.size() && propertyName.compare(0, req.size(), req) == 0) {
            char next = propertyName[req.size()];
            if (next == '[' || next == '.') {
                return true;
            }
        }
    }
    return false;
}

static bool scriptPropertyFloatEqual(float lhs, float rhs, bool useTolerance) {
    if (lhs == rhs) return true;
    if (std::isnan(lhs) || std::isnan(rhs)) return std::isnan(lhs) && std::isnan(rhs);
    return useTolerance && std::fabs(lhs - rhs) <= 1e-4f;
}

// A matching index only means both sides hold the same alternative, not that it is the
// one type asks for, so a leftover pair compares unequal instead of throwing
static bool scriptPropertyValuesEqual(ScriptPropertyType type, const ScriptPropertyValue& lhs, const ScriptPropertyValue& rhs, bool useTolerance = false) {
    if (lhs.index() != rhs.index()) {
        return false;
    }

    switch (type) {
        case ScriptPropertyType::Bool: {
            const bool* a = std::get_if<bool>(&lhs);
            const bool* b = std::get_if<bool>(&rhs);
            return a && b && *a == *b;
        }
        case ScriptPropertyType::Int: {
            const int* a = std::get_if<int>(&lhs);
            const int* b = std::get_if<int>(&rhs);
            return a && b && *a == *b;
        }
        case ScriptPropertyType::Float: {
            const float* a = std::get_if<float>(&lhs);
            const float* b = std::get_if<float>(&rhs);
            return a && b && scriptPropertyFloatEqual(*a, *b, false);
        }
        case ScriptPropertyType::String: {
            const std::string* a = std::get_if<std::string>(&lhs);
            const std::string* b = std::get_if<std::string>(&rhs);
            return a && b && *a == *b;
        }
        case ScriptPropertyType::Vector2: {
            const Vector2* a = std::get_if<Vector2>(&lhs);
            const Vector2* b = std::get_if<Vector2>(&rhs);
            return a && b &&
                scriptPropertyFloatEqual(a->x, b->x, useTolerance) &&
                scriptPropertyFloatEqual(a->y, b->y, useTolerance);
        }
        case ScriptPropertyType::Vector3:
        case ScriptPropertyType::Color3: {
            const Vector3* a = std::get_if<Vector3>(&lhs);
            const Vector3* b = std::get_if<Vector3>(&rhs);
            return a && b &&
                scriptPropertyFloatEqual(a->x, b->x, useTolerance) &&
                scriptPropertyFloatEqual(a->y, b->y, useTolerance) &&
                scriptPropertyFloatEqual(a->z, b->z, useTolerance);
        }
        case ScriptPropertyType::Vector4:
        case ScriptPropertyType::Color4: {
            const Vector4* a = std::get_if<Vector4>(&lhs);
            const Vector4* b = std::get_if<Vector4>(&rhs);
            return a && b &&
                scriptPropertyFloatEqual(a->x, b->x, useTolerance) &&
                scriptPropertyFloatEqual(a->y, b->y, useTolerance) &&
                scriptPropertyFloatEqual(a->z, b->z, useTolerance) &&
                scriptPropertyFloatEqual(a->w, b->w, useTolerance);
        }
        case ScriptPropertyType::EntityReference: {
            const EntityReference* a = std::get_if<EntityReference>(&lhs);
            const EntityReference* b = std::get_if<EntityReference>(&rhs);
            return a && b && a->entity == b->entity;
        }
        case ScriptPropertyType::Button:
            return true;
    }

    return false;
}

static bool mergeScriptProperties(std::vector<ScriptProperty>& properties, const std::vector<ScriptProperty>& parsedProperties) {
    bool hasChanges = properties.size() != parsedProperties.size();
    std::vector<ScriptProperty> mergedProperties;
    mergedProperties.reserve(parsedProperties.size());

    for (size_t parsedIndex = 0; parsedIndex < parsedProperties.size(); ++parsedIndex) {
        const ScriptProperty& parsedProp = parsedProperties[parsedIndex];
        auto currentIt = std::find_if(properties.begin(), properties.end(),
            [&](const ScriptProperty& current) { return current.name == parsedProp.name; });

        if (currentIt == properties.end()) {
            hasChanges = true;
            mergedProperties.push_back(parsedProp);
            continue;
        }

        const size_t currentIndex = static_cast<size_t>(currentIt - properties.begin());
        const bool sameType = currentIt->type == parsedProp.type;
        const bool defaultChanged = sameType &&
            !scriptPropertyValuesEqual(currentIt->type, currentIt->defaultValue, parsedProp.defaultValue);
        const bool updateValue = !sameType || (defaultChanged &&
            scriptPropertyValuesEqual(currentIt->type, currentIt->value, currentIt->defaultValue, true));

        if (currentIndex != parsedIndex ||
            currentIt->displayName != parsedProp.displayName ||
            !sameType ||
            currentIt->ptrTypeName != parsedProp.ptrTypeName ||
            currentIt->options != parsedProp.options ||
            currentIt->minimum != parsedProp.minimum || currentIt->maximum != parsedProp.maximum ||
            defaultChanged) {
            hasChanges = true;
        }

        ScriptProperty merged = *currentIt;
        merged.displayName = parsedProp.displayName;
        merged.type = parsedProp.type;
        merged.ptrTypeName = parsedProp.ptrTypeName;
        merged.options = parsedProp.options;
        merged.minimum = parsedProp.minimum;
        merged.maximum = parsedProp.maximum;
        merged.defaultValue = parsedProp.defaultValue;

        // an option taken out of the list
        if (updateValue || (!merged.options.empty() && !merged.isOption(merged.value))) {
            merged.value = parsedProp.defaultValue;
            hasChanges = true;
        }
        // and one its member can't hold
        const int* number = std::get_if<int>(&merged.value);
        if (number && merged.minimum < merged.maximum && (*number < merged.minimum || *number > merged.maximum)) {
            merged.value = std::clamp(*number, merged.minimum, merged.maximum);
            hasChanges = true;
        }

        mergedProperties.push_back(std::move(merged));
    }

    properties = std::move(mergedProperties);
    return hasChanges;
}

static std::vector<editor::ScriptPropertyInfo> toScriptPropertyInfos(const std::vector<ScriptProperty>& properties) {
    std::vector<editor::ScriptPropertyInfo> infos;
    infos.reserve(properties.size());

    for (const auto& prop : properties) {
        editor::ScriptPropertyInfo info;
        info.name = prop.name;
        info.isPtr = (prop.type == ScriptPropertyType::EntityReference) || !prop.ptrTypeName.empty();
        info.ptrTypeName = prop.ptrTypeName;
        info.isButton = (prop.type == ScriptPropertyType::Button);
        infos.push_back(std::move(info));
    }

    return infos;
}

// True when a component holds an entity reference pointing outside the bundle
// instance: a cross-scene reference, or a local entity that is not one of the
// instance's members. Such references cannot be shared through the registry.
static bool componentHasExternalEntityRef(EntityRegistry* registry, Entity entity, editor::ComponentType componentType, const std::unordered_set<Entity>& memberLocals) {
    // A model refers to the nodes its own load built, never to bundle members
    if (componentType == editor::ComponentType::ModelComponent) {
        return false;
    }

    for (auto& [propertyName, property] : editor::Catalog::findEntityProperties(registry, entity, componentType)) {
        if (!property.ref) {
            continue;
        }
        Entity target = NULL_ENTITY;
        if (property.type == editor::PropertyType::EntityReference) {
            EntityReference* ref = static_cast<EntityReference*>(property.ref);
            if (ref->sceneId != 0) {
                return true; // cross-scene reference
            }
            target = ref->entity;
        } else if (property.type == editor::PropertyType::Entity) {
            target = *static_cast<Entity*>(property.ref);
        } else {
            continue;
        }
        if (target != NULL_ENTITY && !memberLocals.count(target)) {
            return true;
        }
    }
    return false;
}

// A model keeps the nodes that are members, those of a file it had before are gone
static void removeMissingModelNodes(editor::EntityBundle& bundle) {
    std::unordered_map<Entity, Entity> members;
    for (Entity entity : bundle.registryEntities) {
        members[entity] = entity;
    }
    for (Entity entity : bundle.registryEntities) {
        if (ModelComponent* model = bundle.registry->findComponent<ModelComponent>(entity)) {
            editor::ProjectUtils::copyModelNodes(ModelComponent(*model), *model, members);
        }
    }
}

void editor::Project::remapEntityProperties(EntityRegistry* registry, const std::vector<Entity>& entities, const std::unordered_map<Entity, Entity>& entityMap, bool clearUnmapped) {
    if (!clearUnmapped && entityMap.empty()) {
        return;
    }
    for (Entity entity : entities) {
        for (ComponentType componentType : Catalog::findComponents(registry, entity)) {
            // a bundle's file can name nodes the model no longer has
            if (clearUnmapped && componentType == ComponentType::ModelComponent) {
                ModelComponent& model = registry->getComponent<ModelComponent>(entity);
                ProjectUtils::copyModelNodes(ModelComponent(model), model, entityMap);
                continue;
            }

            uint64_t updateFlags = 0;

            for (auto& [propertyName, property] : Catalog::findEntityProperties(registry, entity, componentType)) {
                if (remapEntityRef(registry, property, entityMap, clearUnmapped)) {
                    updateFlags |= property.updateFlags;
                }
            }

            if (updateFlags != 0) {
                Catalog::updateEntity(registry, entity, updateFlags);
            }
        }
    }
}

void editor::Project::remapEntityPropertiesInComponent(EntityRegistry* registry, Entity entity, ComponentType componentType, const std::vector<std::string>& properties, const std::unordered_map<Entity, Entity>& entityMap) {
    // The references of a model are its own loaded nodes
    if (componentType == ComponentType::ModelComponent) {
        return;
    }

    for (auto& [propertyName, property] : Catalog::findEntityProperties(registry, entity, componentType)) {
        // If specific properties were requested, only remap those.
        if (!properties.empty() && !propertyRequested(propertyName, properties)) {
            continue;
        }

        // a copied texture comes bound to the camera of the other side
        if (remapEntityRef(registry, property, entityMap, true) && property.type == PropertyType::Texture) {
            Catalog::updateEntity(registry, entity, property.updateFlags);
        }
    }
}

void editor::Project::overrideExternalRefComponents(EntityRegistry* scene, EntityBundle::Instance& instance) {
    std::unordered_set<Entity> memberLocals;
    for (const auto& member : instance.members) {
        memberLocals.insert(member.localEntity);
    }

    // An entity reference pointing outside the bundle is per-instance data that cannot
    // be shared through the registry. Promote each component that holds one to a
    // per-instance override so the value is kept on this instance and persisted.
    for (const auto& member : instance.members) {
        for (ComponentType componentType : Catalog::findComponents(scene, member.localEntity)) {
            if (componentHasExternalEntityRef(scene, member.localEntity, componentType, memberLocals)) {
                instance.overrides[member.localEntity] |= Catalog::componentTypeToMask(componentType);
            }
        }
    }
}

editor::Project::Project(){
    resetConfigs();
    debugger.setSourceMaps(&sourceMaps);

    // a logic graph or a plugin's script runs the Lua written from it
    LuaBinding::setScriptPathResolver([this](const std::string& path) -> std::optional<std::string> {
        const std::string problem = checkScriptOutput({ScriptType::LUA, path});
        if (!problem.empty()) {
            Out::error("%s", problem.c_str());
            return std::nullopt;
        }
        if (!Util::isLogicGraphFile(path) && !PluginScripts::isLua(path))
            return std::string();
        return FileUtils::pathToGenericUtf8(resolveLuaSource(FileUtils::pathFromUtf8(path)));
    });
}

fs::path editor::Project::normalizeToProjectRelative(const fs::path& path) const {
    if (path.empty()) {
        return {};
    }

    fs::path normalizedPath = path.lexically_normal();
    std::error_code ec;

    if (normalizedPath.is_absolute()) {
        fs::path relativePath = fs::relative(normalizedPath, projectPath, ec);
        if (!ec) {
            return relativePath.lexically_normal();
        }
    }

    return normalizedPath;
}

bool editor::Project::matchesRelativePath(const fs::path& relativeBase, const fs::path& currentPath) {
    if (relativeBase.empty() || currentPath.empty()) {
        return false;
    }

    const std::string relativeBaseStr = relativeBase.lexically_normal().generic_string();
    const std::string currentPathStr = currentPath.lexically_normal().generic_string();
    const std::string relativePrefix = relativeBaseStr + "/";

    return currentPathStr == relativeBaseStr ||
           (!relativeBaseStr.empty() && currentPathStr.rfind(relativePrefix, 0) == 0);
}

bool editor::Project::matchesRelativeString(const fs::path& relativeBase, const std::string& currentPath) {
    if (relativeBase.empty() || currentPath.empty()) {
        return false;
    }

    return matchesRelativePath(relativeBase, fs::path(currentPath));
}

std::vector<editor::ChildSceneRef>::iterator editor::Project::findChildScene(std::vector<ChildSceneRef>& childScenes, uint32_t childSceneId) {
    return std::find_if(childScenes.begin(), childScenes.end(),
        [childSceneId](const ChildSceneRef& childScene) {
            return childScene.id == childSceneId;
        });
}

std::vector<editor::ChildSceneRef>::const_iterator editor::Project::findChildScene(const std::vector<ChildSceneRef>& childScenes, uint32_t childSceneId) {
    return std::find_if(childScenes.begin(), childScenes.end(),
        [childSceneId](const ChildSceneRef& childScene) {
            return childScene.id == childSceneId;
        });
}

bool editor::Project::eraseChildSceneReference(std::vector<ChildSceneRef>& childScenes, uint32_t childSceneId) {
    auto it = std::remove_if(childScenes.begin(), childScenes.end(),
        [childSceneId](const ChildSceneRef& childScene) {
            return childScene.id == childSceneId;
        });
    if (it == childScenes.end()) {
        return false;
    }

    childScenes.erase(it, childScenes.end());
    return true;
}

bool editor::Project::remapRelativePath(const fs::path& oldRelative, const fs::path& newRelative,
                                        const fs::path& currentPath, fs::path& updatedPath) {
    if (oldRelative.empty() || newRelative.empty() || currentPath.empty()) {
        return false;
    }

    const std::string oldRelativeStr = oldRelative.lexically_normal().generic_string();
    const std::string currentPathStr = currentPath.lexically_normal().generic_string();
    const bool isExactMatch = (currentPathStr == oldRelativeStr);
    const bool isChildMatch = matchesRelativePath(oldRelative, currentPath) && !isExactMatch;

    if (!isExactMatch && !isChildMatch) {
        return false;
    }

    std::string updated = newRelative.generic_string();
    if (isChildMatch) {
        updated += currentPathStr.substr(oldRelativeStr.size());
    }

    updatedPath = fs::path(updated).lexically_normal();
    return true;
}

bool editor::Project::remapRelativeString(const fs::path& oldRelative, const fs::path& newRelative,
                                          const std::string& currentPath, std::string& updatedPath) {
    fs::path updated;
    if (!remapRelativePath(oldRelative, newRelative, fs::path(currentPath), updated)) {
        return false;
    }

    updatedPath = updated.generic_string();
    return true;
}

// a logic graph or a plugin's script, also of one that is off, names its class
static std::string movedClassName(const std::string& className, const std::string& from, const std::string& to) {
    auto nameOf = [](const std::string& path) { return editor::Factory::toIdentifier(fs::path(path).stem().string()); };
    return !editor::Util::isScriptFile(to) && className == nameOf(from) ? nameOf(to) : className;
}

bool editor::Project::remapScriptEntryPaths(ScriptEntry& scriptEntry, const fs::path& oldRelative,
                                            const fs::path& newRelative) {
    bool changed = false;

    if (!scriptEntry.path.empty()) {
        std::string updatedPath;
        if (remapRelativeString(oldRelative, newRelative, scriptEntry.path, updatedPath)) {
            scriptEntry.className = movedClassName(scriptEntry.className, scriptEntry.path, updatedPath);
            scriptEntry.path = updatedPath;
            changed = true;
        }
    }

    if (!scriptEntry.headerPath.empty()) {
        std::string updatedHeaderPath;
        if (remapRelativeString(oldRelative, newRelative, scriptEntry.headerPath, updatedHeaderPath)) {
            scriptEntry.headerPath = updatedHeaderPath;
            changed = true;
        }
    }

    return changed;
}

bool editor::Project::remapScriptPathsInRegistry(EntityRegistry* registry, const fs::path& oldPath,
                                                 const fs::path& newPath) {
    if (!registry) {
        return false;
    }

    const fs::path oldRelative = normalizeToProjectRelative(oldPath);
    const fs::path newRelative = normalizeToProjectRelative(newPath);
    const fs::path oldLuaRelative = normalizeToLuaRelative(oldPath);
    const fs::path newLuaRelative = normalizeToLuaRelative(newPath);

    auto scriptsArray = registry->getComponentArray<ScriptComponent>();
    bool changed = false;

    for (size_t i = 0; i < scriptsArray->size(); ++i) {
        ScriptComponent& scriptComponent = scriptsArray->getComponentFromIndex(i);
        for (auto& scriptEntry : scriptComponent.scripts) {
            const bool isLua = scriptEntry.type == ScriptType::LUA;
            changed |= remapScriptEntryPaths(scriptEntry,
                                             isLua ? oldLuaRelative : oldRelative,
                                             isLua ? newLuaRelative : newRelative);
        }
    }

    return changed;
}

bool editor::Project::cleanupScriptPathsInRegistry(EntityRegistry* registry, const fs::path& deletedPath) {
    if (!registry) {
        return false;
    }

    const fs::path deletedRelative = normalizeToProjectRelative(deletedPath);
    const fs::path deletedLuaRelative = normalizeToLuaRelative(deletedPath);

    auto scriptsArray = registry->getComponentArray<ScriptComponent>();
    bool changed = false;

    for (size_t i = 0; i < scriptsArray->size(); ++i) {
        ScriptComponent& scriptComponent = scriptsArray->getComponentFromIndex(i);
        const size_t originalSize = scriptComponent.scripts.size();

        scriptComponent.scripts.erase(
            std::remove_if(scriptComponent.scripts.begin(), scriptComponent.scripts.end(),
                [&deletedRelative, &deletedLuaRelative](const ScriptEntry& scriptEntry) {
                    if (scriptEntry.type == ScriptType::LUA) {
                        return matchesRelativeString(deletedLuaRelative, scriptEntry.path);
                    }
                    return matchesRelativeString(deletedRelative, scriptEntry.path) ||
                           matchesRelativeString(deletedRelative, scriptEntry.headerPath);
                }),
            scriptComponent.scripts.end());

        changed |= (scriptComponent.scripts.size() != originalSize);
    }

    return changed;
}

static bool transformTexturePaths(Texture& texture, const std::function<bool(std::string&)>& transform) {
    // Framebuffer and camera-linked textures carry an id instead of a file path.
    if (texture.isFramebuffer()) {
        return false;
    }

    // Per-face paths only exist on cubemaps, incomplete ones included
    bool hasFacePaths = false;
    for (size_t face = 1; face < 6; face++) {
        if (!texture.getPath(face).empty()) {
            hasFacePaths = true;
            break;
        }
    }

    if (hasFacePaths) {
        bool changed = false;
        for (size_t face = 0; face < 6; face++) {
            std::string path = texture.getPath(face);
            if (path.empty() || !transform(path)) {
                continue;
            }
            // One missing face leaves the whole cubemap unloadable
            if (path.empty()) {
                texture = Texture();
                return true;
            }
            texture.setCubePath(face, path);
            changed = true;
        }

        return changed;
    }

    std::string path = texture.getPath(0);
    if (path.empty() || !transform(path)) {
        return false;
    }

    // setPath("") would instead leave the texture waiting for a load that cannot happen
    if (path.empty()) {
        texture = Texture();
        return true;
    }

    if (texture.isCubeMap()) {
        // Single-file cubemap: setPath() would turn it into a 2D texture.
        texture.setCubeMap(path);
        return true;
    }

    const float svgScale = texture.getSvgScale();
    texture.setPath(path);
    texture.setSvgScale(svgScale);

    return true;
}

// What a walk over scene and bundle textures notes, for the
// undo of a deleted file
namespace {
    enum class TextureWalk { Plain, Record, Count, Restore };
    TextureWalk textureWalk = TextureWalk::Plain;
    size_t textureWalkIndex = 0;
    editor::Project::ClearedTextures* textureWalkRecord = nullptr;
    const editor::Project::ClearedTextures* textureWalkRestore = nullptr;
}

static bool visitTexturePaths(Texture& texture, const std::function<bool(std::string&)>& transform) {
    const size_t index = textureWalkIndex++;
    if (textureWalk == TextureWalk::Count) {
        return false;
    }
    if (textureWalk == TextureWalk::Restore) {
        for (const auto& [place, saved] : textureWalkRestore->textures) {
            // only one left empty: a newer choice stays
            if (place == index && !texture.isFramebuffer() && texture.getPath().empty()) {
                texture = saved;
                return true;
            }
        }
        return false;
    }

    Texture updated(texture);
    if (!transformTexturePaths(updated, transform)) {
        return false;
    }
    if (textureWalk == TextureWalk::Record && updated.getPath().empty()) {
        textureWalkRecord->textures.emplace_back(index, texture);
    }

    // Renders keep drawing the old GPU texture until the new one exists, so the new path loads
    // before the old texture is released. Kept in the pool, it would show for a reused name.
    if (TexturePool::get(texture.getRenderId())) {
        const bool asyncLoading = Engine::isAsyncLoading();
        Engine::setAsyncLoading(false);
        updated.getRender();
        Engine::setAsyncLoading(asyncLoading);
    }

    texture.destroy();
    texture = updated;
    return true;
}

// the value of [tag=value], and the text before close
// a tag value is written with quotes only when it needs them,
// so an undo gives the same text; one with a quote stays
static bool visitTagValues(std::string& text, const std::string& tag, const std::string& close, const std::function<bool(std::string&)>& visit) {
    bool changed = false;
    const bool image = tag == "img";
    auto visitRange = [&](size_t begin, size_t end, bool inTag, bool quoted) {
        std::string value = text.substr(begin, end - begin);
        // [img=16] is a size, and the name comes before [/img]
        if (value.empty() || (inTag && image && RichText::isImageSize(value)) || !visit(value)) {
            return;
        }
        const size_t from = quoted ? begin - 1 : begin;
        const size_t to = quoted ? end + 1 : end;
        std::string written = inTag ? RichText::quoteTagValue(value) : value;
        // a name that would read as a size goes before [/img] too
        const size_t tagEnd = text.find(']', to);
        if (inTag && image && (written.empty() || RichText::isImageSize(value)) && tagEnd != std::string::npos) {
            const std::string options = text.substr(to, tagEnd - to);
            text.replace(from - 1, tagEnd + 1 - (from - 1), options + "]" + value + "[/img]");
            changed = true;
            return;
        }
        if (written.empty()) {
            return;
        }
        text.replace(from, to - from, written);
        changed = true;
    };

    const std::string open = "[" + tag + "=";
    for (size_t start = text.find(open); start != std::string::npos; start = text.find(open, start + 1)) {
        const bool quoted = text.compare(start + open.size(), 1, "\"") == 0;
        const size_t begin = start + open.size() + (quoted ? 1 : 0);
        const size_t end = text.find_first_of(quoted ? "\"" : "] ", begin);
        if (end != std::string::npos) {
            visitRange(begin, end, true, quoted);
        }
    }
    for (size_t end = close.empty() ? std::string::npos : text.find(close); end != std::string::npos; end = text.find(close, end + close.size())) {
        const size_t begin = end > 0 ? text.rfind(']', end - 1) : std::string::npos;
        if (begin != std::string::npos) {
            const size_t size = text.size();
            visitRange(begin + 1, end, false, false);
            end += text.size() - size;
        }
    }
    return changed;
}

bool editor::Project::visitAssetPathsInRegistry(EntityRegistry* registry, const std::function<bool(std::string&)>& transform) {
    if (!registry) {
        return false;
    }

    bool changed = false;

    auto visitComponents = [&](auto* componentArray, auto&& visitComponent) {
        for (size_t i = 0; i < componentArray->size(); i++) {
            visitComponent(componentArray->getComponentFromIndex(i));
        }
    };

    visitComponents(registry->getComponentArray<MeshComponent>(), [&](MeshComponent& mesh) {
        for (unsigned int s = 0; s < mesh.numSubmeshes; s++) {
            Material& material = mesh.submeshes[s].material;
            bool submeshChanged = visitTexturePaths(material.baseColorTexture, transform);
            submeshChanged |= visitTexturePaths(material.emissiveTexture, transform);
            submeshChanged |= visitTexturePaths(material.metallicRoughnessTexture, transform);
            submeshChanged |= visitTexturePaths(material.occlusionTexture, transform);
            submeshChanged |= visitTexturePaths(material.normalTexture, transform);
            for (auto& texture : material.shaderTextures) {
                submeshChanged |= visitTexturePaths(texture.second, transform);
            }

            if (submeshChanged) {
                mesh.submeshes[s].needUpdateTexture = true;
                changed = true;
            }
        }
    });
    if (changed) {
        Catalog::updateSpriteBatches(registry);
    }

    visitComponents(registry->getComponentArray<UIComponent>(), [&](UIComponent& ui) {
        bool textureChanged = visitTexturePaths(ui.texture, transform);
        for (auto& texture : ui.shaderTextures) {
            textureChanged |= visitTexturePaths(texture.second, transform);
        }
        if (textureChanged) {
            ui.needUpdateTexture = true;
            changed = true;
        }
    });

    visitComponents(registry->getComponentArray<ButtonComponent>(), [&](ButtonComponent& button) {
        bool buttonChanged = visitTexturePaths(button.textureNormal, transform);
        buttonChanged |= visitTexturePaths(button.textureHovered, transform);
        buttonChanged |= visitTexturePaths(button.texturePressed, transform);
        buttonChanged |= visitTexturePaths(button.textureDisabled, transform);

        if (buttonChanged) {
            button.needUpdateButton = true;
            changed = true;
        }
    });

    visitComponents(registry->getComponentArray<SkyComponent>(), [&](SkyComponent& sky) {
        bool textureChanged = visitTexturePaths(sky.texture, transform);
        for (auto& texture : sky.shaderTextures) {
            textureChanged |= visitTexturePaths(texture.second, transform);
        }
        if (textureChanged) {
            sky.needUpdateTexture = true;
            changed = true;
        }
    });

    visitComponents(registry->getComponentArray<WaterComponent>(), [&](WaterComponent& water) {
        bool textureChanged = visitTexturePaths(water.normalTexture, transform);
        textureChanged |= visitTexturePaths(water.foamTexture, transform);
        for (auto& texture : water.shaderTextures) {
            textureChanged |= visitTexturePaths(texture.second, transform);
        }
        if (textureChanged) {
            water.needUpdateTexture = true;
            water.needReload = true;
            changed = true;
        }
    });

    visitComponents(registry->getComponentArray<TerrainComponent>(), [&](TerrainComponent& terrain) {
        bool heightMapChanged = visitTexturePaths(terrain.heightMap, transform);
        bool terrainChanged = heightMapChanged;
        terrainChanged |= visitTexturePaths(terrain.materialMap, transform);
        for (Texture& blendMap : terrain.blendMaps) {
            terrainChanged |= visitTexturePaths(blendMap, transform);
        }
        for (TerrainSurfaceLayer& layer : terrain.surfaceLayers) {
            forEachTerrainLayerTexture(layer, [&](Texture& texture) {
                terrainChanged |= visitTexturePaths(texture, transform);
            });
        }

        for (TerrainFoliageLayer& layer : terrain.foliageLayers) {
            bool layerChanged = visitTexturePaths(layer.densityMap, transform);
            layerChanged |= !layer.meshPath.empty() && transform(layer.meshPath);
            if (layerChanged) {
                terrain.needUpdateFoliage = true;
                changed = true;
            }
        }

        // The node tree and the physics heightfield are built from the map, so they follow it
        if (heightMapChanged) {
            terrain.heightMapLoaded = false;
            terrain.needUpdateTerrain = true;
            terrain.needUpdateFoliage = true;
        }

        if (terrainChanged) {
            terrain.needUpdateTexture = true;
            changed = true;
        }
    });

    visitComponents(registry->getComponentArray<LightComponent>(), [&](LightComponent& light) {
        if (visitTexturePaths(light.spotMask, transform)) {
            light.needUpdateShadowCamera = true;
            changed = true;
        }
    });

    visitComponents(registry->getComponentArray<PointsComponent>(), [&](PointsComponent& points) {
        bool textureChanged = visitTexturePaths(points.texture, transform);
        for (auto& texture : points.shaderTextures) {
            textureChanged |= visitTexturePaths(texture.second, transform);
        }
        if (textureChanged) {
            points.needUpdateTexture = true;
            changed = true;
        }
    });

    visitComponents(registry->getComponentArray<LinesComponent>(), [&](LinesComponent& lines) {
        bool textureChanged = false;
        for (auto& texture : lines.shaderTextures) {
            textureChanged |= visitTexturePaths(texture.second, transform);
        }
        if (textureChanged) {
            lines.needReload = true;
            changed = true;
        }
    });

    // the textures of a scene's post-process passes
    if (Scene* scene = dynamic_cast<Scene*>(registry)) {
        std::vector<PostProcessPass> passes = scene->getPostProcessPasses();
        bool passChanged = false;
        for (PostProcessPass& pass : passes) {
            for (auto& texture : pass.textures) {
                passChanged |= visitTexturePaths(texture.second, transform);
            }
        }
        if (passChanged) {
            scene->setPostProcessPasses(passes);
            changed = true;
        }
    }

    visitComponents(registry->getComponentArray<ReflectionProbeComponent>(), [&](ReflectionProbeComponent& probe) {
        if (visitTexturePaths(probe.texture, transform)) {
            probe.needUpdate = true;
            changed = true;
        }
    });

    visitComponents(registry->getComponentArray<ModelComponent>(), [&](ModelComponent& model) {
        if (!model.filename.empty() && transform(model.filename)) {
            model.needUpdateModel = true;
            changed = true;
        }
    });

    visitComponents(registry->getComponentArray<SoundComponent>(), [&](SoundComponent& sound) {
        if (!sound.filename.empty() && transform(sound.filename)) {
            sound.loaded = false;
            sound.loadFailed = false;
            sound.needUpdate = true;
            changed = true;
        }
    });

    visitComponents(registry->getComponentArray<TextComponent>(), [&](TextComponent& text) {
        bool fontChanged = false;
        for (std::string& font : text.font) {
            fontChanged |= !font.empty() && transform(font);
        }
        if (text.rich.has()) {
            TextRichData& rich = text.rich.edit();
            for (std::string* font : {&rich.boldFont, &rich.italicFont, &rich.boldItalicFont}) {
                fontChanged |= !font->empty() && transform(*font);
            }
        }
        fontChanged |= text.richText && visitTagValues(text.text, "font", "", transform);
        if (fontChanged) {
            text.needReloadAtlas = true;
            changed = true;
        }

        bool iconChanged = text.rich.has() && visitTexturePaths(text.rich.edit().iconTexture, transform);
        // without extension it is the name of an icon
        iconChanged |= text.richText && visitTagValues(text.text, "img", "[/img]", [&](std::string& image) {
            return image.find('.') != std::string::npos && transform(image);
        });
        if (iconChanged) {
            if (text.rich.has()) text.rich.edit().imageTextures.clear();
            text.needUpdateText = true;
            changed = true;
        }
    });

    return changed;
}

ResourceList editor::Project::collectSceneResources(uint32_t sceneId, EntityRegistry* registry) {
    // a nested bundle loads with the one holding it
    auto isOnDemand = [&](Entity root) {
        const BundleComponent* bundle = registry->findComponent<BundleComponent>(root);
        return bundle && bundle->onDemand && findEntityBundlePathFor(sceneId, root) == fs::path(bundle->path);
    };

    std::unordered_set<Entity> skipped;
    auto transforms = registry->getComponentArray<Transform>();
    // parents come before their children
    for (size_t i = 0; i < transforms->size(); i++) {
        const Entity parent = transforms->getComponentFromIndex(i).parent;
        if (parent != NULL_ENTITY && (skipped.count(parent) || isOnDemand(parent))) {
            skipped.insert(transforms->getEntity(i));
        }
    }

    return collectResourcesInRegistry(registry, skipped);
}

ResourceList editor::Project::collectBundleResources(const std::map<fs::path, EntityBundle>& bundles, const fs::path& bundlePath) {
    ResourceList resources;
    std::vector<fs::path> paths = {bundlePath};
    // grows with the bundles nested in each one
    for (size_t i = 0; i < paths.size(); i++) {
        auto it = bundles.find(paths[i]);
        if (it == bundles.end() || !it->second.registry) {
            continue;
        }
        EntityRegistry* registry = it->second.registry.get();
        ResourcePreloader::addFiles(resources, collectResourcesInRegistry(registry));

        auto nested = registry->getComponentArray<BundleComponent>();
        for (size_t n = 0; n < nested->size(); n++) {
            const fs::path path = nested->getComponentFromIndex(n).path;
            if (!path.empty() && std::find(paths.begin(), paths.end(), path) == paths.end()) {
                paths.push_back(path);
            }
        }
    }

    return resources;
}

ResourceList editor::Project::collectResourcesInRegistry(EntityRegistry* registry, const std::unordered_set<Entity>& skipped) {
    ResourceList resources;
    if (!registry) {
        return resources;
    }

    // alphaBorderAuto is part of the pool id, so it is set like the system drawing it does
    auto addTexture = [&resources](const Texture& texture, bool alphaBorderAuto, bool tiled = false) {
        if (texture.getPath(0).empty() || texture.isFramebuffer()) {
            return;
        }

        Texture file(texture);
        if (alphaBorderAuto) {
            file.setAlphaBorderAuto(true);
        }
        // the copy a terrain or a water draws its maps with
        if (tiled) {
            file.setMinFilter(getTerrainMinFilter(file.getMinFilter()));
        }

        auto sameRender = [&file](const Texture& other) { return other.getRenderId() == file.getRenderId(); };
        if (std::none_of(resources.textures.begin(), resources.textures.end(), sameRender)) {
            resources.textures.push_back(file);
        }
    };

    auto addFile = [](std::vector<std::string>& files, const std::string& file) {
        if (!file.empty() && std::find(files.begin(), files.end(), file) == files.end()) {
            files.push_back(file);
        }
    };

    auto visitComponents = [&](auto* componentArray, auto&& visitComponent) {
        for (size_t i = 0; i < componentArray->size(); i++) {
            if (skipped.count(componentArray->getEntity(i))) {
                continue;
            }
            visitComponent(componentArray->getComponentFromIndex(i));
        }
    };

    auto meshes = registry->getComponentArray<MeshComponent>();
    for (size_t i = 0; i < meshes->size(); i++) {
        if (skipped.count(meshes->getEntity(i))) {
            continue;
        }
        MeshComponent& mesh = meshes->getComponentFromIndex(i);
        Signature signature = registry->getSignature(meshes->getEntity(i));
        // see RenderSystem::loadMesh
        bool bordered = signature.test(registry->getComponentId<SpriteComponent>()) ||
                        signature.test(registry->getComponentId<TilemapComponent>()) ||
                        signature.test(registry->getComponentId<MeshPolygonComponent>());
        const bool terrain = signature.test(registry->getComponentId<TerrainComponent>());

        for (unsigned int s = 0; s < mesh.numSubmeshes; s++) {
            Material& material = mesh.submeshes[s].material;
            addTexture(material.baseColorTexture, bordered, terrain);
            addTexture(material.emissiveTexture, false, terrain);
            addTexture(material.metallicRoughnessTexture, false, terrain);
            addTexture(material.occlusionTexture, false, terrain);
            addTexture(material.normalTexture, false, terrain);
            for (auto& texture : material.shaderTextures) {
                addTexture(texture.second, false);
            }
        }
    }

    visitComponents(registry->getComponentArray<UIComponent>(), [&](UIComponent& ui) {
        addTexture(ui.texture, true);
        for (auto& texture : ui.shaderTextures) {
            addTexture(texture.second, false);
        }
    });

    visitComponents(registry->getComponentArray<ButtonComponent>(), [&](ButtonComponent& button) {
        addTexture(button.textureNormal, true);
        addTexture(button.textureHovered, true);
        addTexture(button.texturePressed, true);
        addTexture(button.textureDisabled, true);
    });

    visitComponents(registry->getComponentArray<SkyComponent>(), [&](SkyComponent& sky) {
        addTexture(sky.texture, false);
        for (auto& texture : sky.shaderTextures) {
            addTexture(texture.second, false);
        }
    });

    visitComponents(registry->getComponentArray<WaterComponent>(), [&](WaterComponent& water) {
        addTexture(water.normalTexture, false, true);
        addTexture(water.foamTexture, false, true);
        for (auto& texture : water.shaderTextures) {
            addTexture(texture.second, false);
        }
    });

    visitComponents(registry->getComponentArray<TerrainComponent>(), [&](TerrainComponent& terrain) {
        // Match the terrain renderer before deduplicating against ordinary color textures.
        if (!terrain.heightMap.isFramebuffer() && !terrain.heightMap.getPath().empty()) {
            Texture heightMap = terrain.heightMap;
            heightMap.setHeightMapMode(true);
            heightMap.setWrapU(TextureWrap::CLAMP_TO_EDGE);
            heightMap.setWrapV(TextureWrap::CLAMP_TO_EDGE);
            addTexture(heightMap, false);
        }
        addTexture(terrain.materialMap, false);
        for (Texture& blendMap : terrain.blendMaps) {
            addTexture(blendMap, false);
        }
        for (TerrainSurfaceLayer& layer : terrain.surfaceLayers) {
            forEachTerrainLayerTexture(layer, [&](Texture& texture) {
                addTexture(texture, false);
            });
        }
        for (TerrainFoliageLayer& layer : terrain.foliageLayers) {
            addTexture(layer.densityMap, false);
            addFile(resources.models, layer.meshPath);
        }
    });

    visitComponents(registry->getComponentArray<LightComponent>(), [&](LightComponent& light) {
        addTexture(light.spotMask, false);
    });

    visitComponents(registry->getComponentArray<PointsComponent>(), [&](PointsComponent& points) {
        addTexture(points.texture, true);
        for (auto& texture : points.shaderTextures) {
            addTexture(texture.second, false);
        }
    });

    visitComponents(registry->getComponentArray<LinesComponent>(), [&](LinesComponent& lines) {
        for (auto& texture : lines.shaderTextures) {
            addTexture(texture.second, false);
        }
    });

    if (Scene* scene = dynamic_cast<Scene*>(registry)) {
        for (const PostProcessPass& pass : scene->getPostProcessPasses()) {
            for (const auto& texture : pass.textures) {
                addTexture(texture.second, false);
            }
        }
    }

    visitComponents(registry->getComponentArray<ReflectionProbeComponent>(), [&](ReflectionProbeComponent& probe) {
        addTexture(probe.texture, false);
    });

    visitComponents(registry->getComponentArray<ModelComponent>(), [&](ModelComponent& model) {
        addFile(resources.models, model.filename);
    });

    // a streamed sound reads its file quickly, it is not preloaded
    visitComponents(registry->getComponentArray<SoundComponent>(), [&](SoundComponent& sound) {
        if (!sound.streaming) {
            addFile(resources.sounds, sound.filename);
        }
    });

    visitComponents(registry->getComponentArray<TextComponent>(), [&](TextComponent& text) {
        addTexture(text.rich->iconTexture, true);
        for (const Texture& texture : text.rich->imageTextures) {
            addTexture(texture, true);
        }
    });

    return resources;
}

bool editor::Project::visitLuaPathsInRegistry(EntityRegistry* registry, const std::function<bool(std::string&)>& transform) {
    if (!registry) {
        return false;
    }

    auto scriptsArray = registry->getComponentArray<ScriptComponent>();
    bool changed = false;

    for (size_t i = 0; i < scriptsArray->size(); i++) {
        ScriptComponent& scriptComponent = scriptsArray->getComponentFromIndex(i);
        for (auto& scriptEntry : scriptComponent.scripts) {
            if (scriptEntry.type != ScriptType::LUA) {
                continue;
            }
            changed |= transform(scriptEntry.path);
        }
    }

    return changed;
}

bool editor::Project::detachChildSceneFromParents(uint32_t childSceneId, const std::set<uint32_t>& skippedSceneIds) {
    bool changed = false;

    for (auto& sceneProject : scenes) {
        if (sceneProject.id == childSceneId || skippedSceneIds.find(sceneProject.id) != skippedSceneIds.end()) {
            continue;
        }

        if (!eraseChildSceneReference(sceneProject.childScenes, childSceneId)) {
            continue;
        }

        if (sceneProject.scene) {
            sceneProject.needUpdateRender = true;
            sceneProject.isModified = true;
        }

        changed = true;
    }

    if (changed) {
        // Dropped an inline child, so the Engine layers need rebuilding.
        editor::getEditorHost().resetLastActivatedScene();
    }

    return changed;
}

bool editor::Project::removeMissingChildSceneReferences(SceneProject& sceneProject) {
    bool changed = false;

    for (auto it = sceneProject.childScenes.begin(); it != sceneProject.childScenes.end();) {
        uint32_t childSceneId = it->id;
        if (getScene(childSceneId)) {
            ++it;
            continue;
        }

        Out::warning("Scene '%s' references missing child scene ID %u. Removing child scene reference.",
            sceneProject.name.c_str(), childSceneId);
        it = sceneProject.childScenes.erase(it);
        changed = true;
    }

    if (changed && sceneProject.scene) {
        sceneProject.needUpdateRender = true;
        sceneProject.isModified = true;
    }

    return changed;
}

void editor::Project::linkMaterialFile(uint32_t sceneId, Entity entity, unsigned int submeshIndex, const std::string& filePath) {
    MaterialLinkKey key{sceneId, entity, submeshIndex};
    MaterialLinkEntry entry;
    entry.filePath = fs::path(filePath).lexically_normal().generic_string();

    fs::path absolutePath = projectPath / entry.filePath;
    std::error_code ec;
    entry.lastWriteTime = fs::last_write_time(absolutePath, ec);

    materialFileLinks[key] = entry;
}

bool editor::Project::isMaterialFileLinked(uint32_t sceneId, Entity entity, unsigned int submeshIndex) const {
    auto it = materialFileLinks.find(MaterialLinkKey{sceneId, entity, submeshIndex});
    return it != materialFileLinks.end() && !it->second.missing;
}

std::string editor::Project::getMaterialFilePath(uint32_t sceneId, Entity entity, unsigned int submeshIndex) const {
    auto it = materialFileLinks.find(MaterialLinkKey{sceneId, entity, submeshIndex});
    if (it != materialFileLinks.end() && !it->second.missing) {
        return it->second.filePath;
    }
    return {};
}

void editor::Project::unlinkMaterialFile(uint32_t sceneId, Entity entity, unsigned int submeshIndex) {
    materialFileLinks.erase(MaterialLinkKey{sceneId, entity, submeshIndex});
}

void editor::Project::unlinkAllMaterialFiles(uint32_t sceneId, Entity entity) {
    for (auto it = materialFileLinks.begin(); it != materialFileLinks.end();) {
        if (std::get<0>(it->first) == sceneId && std::get<1>(it->first) == entity) {
            it = materialFileLinks.erase(it);
        } else {
            ++it;
        }
    }
}

void editor::Project::unlinkAllMaterialFiles(uint32_t sceneId) {
    for (auto it = materialFileLinks.begin(); it != materialFileLinks.end();) {
        if (std::get<0>(it->first) == sceneId) {
            it = materialFileLinks.erase(it);
        } else {
            ++it;
        }
    }
}

void editor::Project::markReferencedSceneIdsPersisted(EntityRegistry* registry) {
    if (!registry) {
        return;
    }

    auto scriptsArray = registry->getComponentArray<ScriptComponent>();
    for (size_t i = 0; i < scriptsArray->size(); i++) {
        ScriptComponent& scriptComponent = scriptsArray->getComponentFromIndex(i);
        for (const auto& scriptEntry : scriptComponent.scripts) {
            for (const auto& property : scriptEntry.properties) {
                const EntityReference* ref = std::get_if<EntityReference>(&property.value);
                if (!ref || ref->sceneId == NULL_PROJECT_SCENE) {
                    continue;
                }
                if (SceneProject* referenced = getScene(ref->sceneId)) {
                    referenced->transientId = false;
                }
            }
        }
    }
}

bool editor::Project::clearEntityReferencesInScene(SceneProject& sceneProject, uint32_t sceneId) {
    if (!sceneProject.scene) {
        return false;
    }

    bool changed = false;
    auto scriptsArray = sceneProject.scene->getComponentArray<ScriptComponent>();
    for (size_t i = 0; i < scriptsArray->size(); i++) {
        ScriptComponent& scriptComponent = scriptsArray->getComponentFromIndex(i);
        for (auto& scriptEntry : scriptComponent.scripts) {
            for (auto& property : scriptEntry.properties) {
                EntityReference* ref = std::get_if<EntityReference>(&property.value);
                if (!ref || ref->sceneId != sceneId) {
                    continue;
                }
                *ref = EntityReference{NULL_ENTITY, 0};
                changed = true;
            }
        }
    }

    return changed;
}

void editor::Project::purgeReferencesToScene(uint32_t sceneId) {
    bool detached = false;

    for (auto& sceneProject : scenes) {
        if (sceneProject.id == sceneId) {
            continue;
        }

        bool unlinkedChild = eraseChildSceneReference(sceneProject.childScenes, sceneId);
        bool changed = clearEntityReferencesInScene(sceneProject, sceneId) || unlinkedChild;
        detached = detached || unlinkedChild;

        if (!changed) {
            continue;
        }

        sceneProject.isModified = true;
        if (sceneProject.scene) {
            sceneProject.needUpdateRender = true;
        }

        // A redo would otherwise reconnect whatever scene inherits the id
        CommandHandle::remove(sceneProject.id);

        Out::warning("Scene '%s' referenced the discarded scene, references and history cleared", sceneProject.name.c_str());
    }

    if (detached) {
        // Dropped an inline child, so the Engine layers need rebuilding.
        editor::getEditorHost().resetLastActivatedScene();
    }
}

// Scene and bundle text, read around the paths of a move
namespace {

    // the root a key's paths are relative to
    enum class PathRoot { ASSETS, PROJECT, LUA, MATERIAL };

    // a moved path as one root names it
    struct PathForm {
        PathRoot root;
        fs::path from;
        fs::path to;
    };

    using RemapPath = std::function<bool(std::string&, PathRoot)>;

    // the UTF-8 length at i, 0 when invalid
    size_t utf8Length(const std::string& text, size_t i) {
        const unsigned char c = text[i];
        if (c < 0x80) return 1;
        size_t length = 0;
        if (c >= 0xC2 && c <= 0xDF) length = 2;
        else if (c >= 0xE0 && c <= 0xEF) length = 3;
        else if (c >= 0xF0 && c <= 0xF4) length = 4;
        if (length == 0 || i + length > text.size()) return 0;
        for (size_t k = 1; k < length; k++) {
            if (((unsigned char)text[i + k] & 0xC0) != 0x80) return 0;
        }
        // overlong forms and surrogates
        const unsigned char d = text[i + 1];
        if ((c == 0xE0 && d < 0xA0) || (c == 0xED && d >= 0xA0) || (c == 0xF0 && d < 0x90) || (c == 0xF4 && d > 0x8F)) return 0;
        return length;
    }

    // written as is by yaml-cpp, so a search finds it
    bool isPathText(const std::string& path) {
        if (path.empty()) return false;
        for (size_t i = 0; i < path.size(); ) {
            const unsigned char c = path[i];
            const size_t length = utf8Length(path, i);
            if (length == 0 || c < 0x20 || c == 0x7f || c == '"' || c == '\\') return false;
            // quotes escape these
            if ((c == 0xC2 && (unsigned char)path[i + 1] <= 0xA0) || path.compare(i, 3, "\xEF\xBB\xBF") == 0) return false;
            i += length;
        }
        return true;
    }

    // as yaml-cpp writes: no tabs, CR, BOM, blanks or comments
    bool isEmittedText(const std::string& text) {
        if (text.empty() || text[0] == '\n' || text.find("\n\n") != std::string::npos || text.find("\xEF\xBB\xBF") != std::string::npos)
            return false;
        bool indent = true;
        for (size_t i = 0; i < text.size(); ) {
            const unsigned char c = text[i];
            const size_t length = utf8Length(text, i);
            if (length == 0 || (c < 0x20 && c != '\n') || (indent && c == '#')) return false;
            if (c != ' ') indent = (c == '\n');
            i += length;
        }
        return true;
    }

    // a value as yaml-cpp writes it, empty on failure
    std::string emitScalar(const std::string& value, bool flow) {
        YAML::Emitter out;
        if (flow) {
            out << YAML::Flow << YAML::BeginSeq << value << YAML::EndSeq;
        } else {
            out << YAML::BeginMap << YAML::Key << "k" << YAML::Value << value << YAML::EndMap;
        }
        const std::string written = out.good() ? out.c_str() : "";
        if (flow) return written.size() > 2 ? written.substr(1, written.size() - 2) : std::string();
        return written.size() > 3 ? written.substr(3) : std::string();
    }

    bool decodeQuoted(const std::string& encoded, std::string& value) {
        value.clear();
        for (size_t i = 0; i < encoded.size(); i++) {
            if (encoded[i] != '\\') {
                value += encoded[i];
                continue;
            }
            if (++i >= encoded.size()) return false;
            switch (encoded[i]) {
                case '\\': value += '\\'; break;
                case '"': value += '"'; break;
                case '/': value += '/'; break;
                case 'n': value += '\n'; break;
                case 't': value += '\t'; break;
                case 'r': value += '\r'; break;
                case 'b': value += '\b'; break;
                case 'f': value += '\f'; break;
                case '0': value += '\0'; break;
                case 'a': value += '\a'; break;
                case 'e': value += '\x1b'; break;
                case 'v': value += '\v'; break;
                case ' ': value += ' '; break;
                case 'x': case 'u': case 'U': {
                    const size_t digits = encoded[i] == 'x' ? 2 : (encoded[i] == 'u' ? 4 : 8);
                    if (i + digits >= encoded.size()) return false;
                    uint32_t codepoint = 0;
                    for (size_t d = 1; d <= digits; d++) {
                        const char h = encoded[i + d];
                        if (!std::isxdigit((unsigned char)h)) return false;
                        codepoint = codepoint * 16 + (uint32_t)(std::isdigit((unsigned char)h) ? h - '0' : std::tolower((unsigned char)h) - 'a' + 10);
                    }
                    value += StringUtils::toUTF8(codepoint);
                    i += digits;
                    break;
                }
                default:
                    return false;
            }
        }
        return true;
    }

    // a block line: indent, "- " marks, key and value
    struct YamlLine {
        size_t start = 0;
        size_t end = 0;
        size_t indent = 0;
        size_t keyColumn = 0;
        size_t valueStart = 0;
        bool hasKey = false;
        std::string key;
    };

    YamlLine readYamlLine(const std::string& text, size_t start) {
        YamlLine line;
        line.start = start;
        line.end = text.find('\n', start);
        if (line.end == std::string::npos) line.end = text.size();

        size_t i = start;
        while (i < line.end && text[i] == ' ') i++;
        line.indent = i - start;
        while (i + 1 < line.end && text[i] == '-' && text[i + 1] == ' ') {
            i += 2;
            while (i < line.end && text[i] == ' ') i++;
        }
        line.keyColumn = i - start;
        line.valueStart = i;
        if (i < line.end && std::string("\"'[{").find(text[i]) == std::string::npos) {
            for (size_t j = i; j < line.end; j++) {
                if (text[j] == ':' && (j + 1 == line.end || text[j + 1] == ' ')) {
                    line.hasKey = true;
                    line.key = text.substr(i, j - i);
                    line.valueStart = std::min(j + 2, line.end);
                    break;
                }
            }
        }
        return line;
    }

    // the line before a line start, which must not be 0
    YamlLine previousYamlLine(const std::string& text, size_t start) {
        const size_t newline = (start >= 2) ? text.rfind('\n', start - 2) : std::string::npos;
        return readYamlLine(text, (newline == std::string::npos) ? 0 : newline + 1);
    }

    // the line of a sibling key
    bool findSibling(const std::string& text, const YamlLine& line, const std::string& key, YamlLine& sibling) {
        auto isKey = [&](const YamlLine& other) {
            return other.hasKey && other.keyColumn == line.keyColumn && other.key == key;
        };
        // after it, past what is nested, to the end of the map
        for (size_t start = line.end + 1; start < text.size(); ) {
            const YamlLine next = readYamlLine(text, start);
            if (next.indent < line.keyColumn) break;
            if (next.indent == line.keyColumn && isKey(next)) {
                sibling = next;
                return true;
            }
            start = next.end + 1;
        }
        // before it, back to the "- " line the map starts on
        for (size_t start = line.start; line.indent == line.keyColumn && start > 0; ) {
            const YamlLine previous = previousYamlLine(text, start);
            start = previous.start;
            if (previous.indent <= line.keyColumn && isKey(previous)) {
                sibling = previous;
                return true;
            }
            if (previous.indent < line.keyColumn) break;
        }
        return false;
    }

    // its value, empty without one
    std::string siblingValue(const std::string& text, const YamlLine& line, const std::string& key) {
        YamlLine sibling;
        if (!findSibling(text, line, key, sibling)) return "";
        // others may write it in quotes or with a comment
        const std::string value = text.substr(sibling.valueStart, sibling.end - sibling.valueStart);
        try {
            return YAML::Load(value).Scalar();
        } catch (const YAML::Exception&) {
            return value;
        }
    }

    enum class ScalarFind { FOUND, KEY, UNREADABLE };

    // a scalar token as written, with its quotes
    struct Scalar {
        size_t begin = 0;
        size_t end = 0;
        bool quoted = false;
        bool flow = false;
    };

    // the scalar of a line around pos, as yaml-cpp writes it
    ScalarFind findScalar(const std::string& text, const YamlLine& line, size_t pos, Scalar& scalar) {
        const size_t value = line.valueStart;
        if (pos < value) return ScalarFind::KEY;
        if (value >= line.end) return ScalarFind::UNREADABLE;

        auto closingQuote = [&](size_t open) {
            for (size_t j = open + 1; j < line.end; j++) {
                if (text[j] == '\\') j++;
                else if (text[j] == '"') return j;
            }
            return std::string::npos;
        };

        const char first = text[value];
        if (first == '"') {
            const size_t close = closingQuote(value);
            if (close == std::string::npos || close + 1 != line.end) return ScalarFind::UNREADABLE;
            scalar = {value, line.end, true, false};
            return ScalarFind::FOUND;
        }
        if (first == '[') {
            // [item, item] up to the end of the line
            bool found = false;
            size_t j = value + 1;
            while (j < line.end && text[j] != ']') {
                if (text[j] == '[' || text[j] == '{' || text[j] == ' ') return ScalarFind::UNREADABLE;
                Scalar item{j, 0, text[j] == '"', true};
                if (item.quoted) {
                    const size_t close = closingQuote(j);
                    if (close == std::string::npos) return ScalarFind::UNREADABLE;
                    item.end = close + 1;
                } else {
                    item.end = text.find_first_of(",]", j);
                    if (item.end == std::string::npos || item.end >= line.end) return ScalarFind::UNREADABLE;
                }
                if (pos >= item.begin && pos < item.end) {
                    scalar = item;
                    found = true;
                }
                j = item.end;
                if (j < line.end && text[j] == ',') {
                    if (j + 1 >= line.end || text[j + 1] != ' ') return ScalarFind::UNREADABLE;
                    j += 2;
                }
            }
            if (j + 1 != line.end) return ScalarFind::UNREADABLE;
            return found ? ScalarFind::FOUND : ScalarFind::UNREADABLE;
        }
        if (std::string("{'|>&*!%@`").find(first) != std::string::npos) return ScalarFind::UNREADABLE;

        // plain, unless a deeper line after it continues it
        const size_t next = line.end + 1;
        if (next < text.size() && text.find_first_not_of(' ', next) > next + line.keyColumn) return ScalarFind::UNREADABLE;
        scalar = {value, line.end, false, false};
        return ScalarFind::FOUND;
    }

    // a key or value as is: no mark, comment or space around it
    bool isPlainScalar(const std::string& scalar) {
        static const std::string marks = " #!&*?%@`|>'\"{}[],";
        return !scalar.empty() && marks.find(scalar[0]) == std::string::npos && scalar.back() != ' ' && scalar.find(" #") == std::string::npos;
    }

    // a line as yaml-cpp writes it: quotes only where needed, no comments, nothing that goes on
    bool isEmittedLine(const std::string& text, const YamlLine& line) {
        const std::string value = text.substr(line.valueStart, line.end - line.valueStart);
        if (value == "{}" || value == "[]") return true;
        if (!line.hasKey && line.keyColumn == line.indent) return value.empty();
        if (line.hasKey && !isPlainScalar(line.key)) return false;
        if (value.empty()) return true;
        if (value[0] == '[') return value.back() == ']' && value.find_first_of("{'#") == std::string::npos;

        Scalar scalar;
        if (findScalar(text, line, line.valueStart, scalar) != ScalarFind::FOUND) return false;
        std::string decoded;
        if (scalar.quoted) return decodeQuoted(value.substr(1, value.size() - 2), decoded) && emitScalar(decoded, false) == value;
        return isPlainScalar(value);
    }

    // keys above a line, nearest first, up to its components;
    // readable is cleared at one that yaml-cpp writes otherwise
    std::vector<std::string> parentKeys(const std::string& text, const YamlLine& line, bool& readable) {
        std::vector<std::string> keys;
        size_t column = line.keyColumn;
        size_t start = line.start;
        while (start > 0 && column > 0) {
            const YamlLine previous = previousYamlLine(text, start);
            start = previous.start;
            if (previous.keyColumn >= column) continue;
            readable = readable && isEmittedLine(text, previous);
            if (previous.hasKey) {
                keys.push_back(previous.key);
                if (previous.key == "components") break;
                column = previous.keyColumn;
            }
        }
        return keys;
    }

    // what a node holds, each value on its line
    void emitBlocks(YAML::Emitter& out, const YAML::Node& node) {
        if (node.IsMap()) {
            out << YAML::BeginMap;
            for (const auto& entry : node) {
                out << YAML::Key << entry.first.Scalar() << YAML::Value;
                emitBlocks(out, entry.second);
            }
            out << YAML::EndMap;
        } else if (node.IsSequence()) {
            out << YAML::BeginSeq;
            for (const auto& item : node) emitBlocks(out, item);
            out << YAML::EndSeq;
        } else {
            out << node.Scalar();
        }
    }

    // the keys whose values name files, as loaded scenes remap
    bool isPathKey(const std::string& key) {
        static const std::set<std::string> keys = {"path", "paths", "headerPath", "filename", "font", "boldFont",
            "italicFont", "boldItalicFont", "meshPath", "name", "text"};
        return keys.count(key) > 0;
    }

    // the root of a path key's value, as loaded scenes: not
    // script values, tracks or bundles
    bool findPathRoot(const std::string& text, const YamlLine& line, const std::vector<std::string>& parents, PathRoot& root) {
        const std::string parent = parents.empty() ? std::string() : parents[0];
        auto above = [&](const char* key) { return std::find(parents.begin(), parents.end(), key) != parents.end(); };
        if (above("properties")) return false;
        if (line.key == "name") {
            root = PathRoot::MATERIAL;
            return parent == "material";
        }
        if (line.key == "text") return siblingValue(text, line, "richText") == "true";
        if (parent == "scripts" || parent == "cppScripts") {
            const std::string type = siblingValue(text, line, "type");
            root = (parent == "scripts" && (type == "lua" || type == "script_lua")) ? PathRoot::LUA : PathRoot::PROJECT;
            return line.key == "path" || line.key == "headerPath";
        }
        if (line.key == "headerPath" || parent == "bundle") return false;
        return line.key != "path" || !above("animationTracksMapping");
    }

    // the files that scene or bundle text names, each with its root
    void visitFilesInText(std::string text, const std::function<void(const std::string&, PathRoot)>& visit) {
        bool emitted = isEmittedText(text);
        for (size_t start = 0; emitted && start < text.size(); ) {
            const YamlLine line = readYamlLine(text, start);
            emitted = isEmittedLine(text, line);
            start = line.end + 1;
        }
        if (!emitted) {
            YAML::Emitter blocks;
            emitBlocks(blocks, YAML::Load(text));
            text = blocks.c_str();
        }
        // the keys over a line, as parentKeys is slow for all of them
        std::vector<YamlLine> above;
        for (size_t start = 0; start < text.size(); ) {
            const YamlLine line = readYamlLine(text, start);
            start = line.end + 1;
            while (!above.empty() && above.back().keyColumn >= line.keyColumn) above.pop_back();
            if (line.hasKey) above.push_back(line);
            // an item of a list is a value of its key
            const bool item = line.keyColumn > line.indent;
            if (above.empty() || (!line.hasKey && !item) || line.valueStart >= line.end) continue;
            const YamlLine& owner = above.back();
            const bool shader = owner.key == "shader" || owner.key.find("Shader") != std::string::npos;
            if (!shader && !isPathKey(owner.key)) continue;

            std::vector<std::string> parents;
            for (auto it = above.rbegin() + 1; it != above.rend(); ++it) {
                parents.push_back(it->key);
                if (it->key == "components") break;
            }
            const std::string parent = parents.empty() ? std::string() : parents[0];
            // the shaders that were drawn, as saved
            if (parent == "shaderKeys") continue;
            PathRoot root = PathRoot::ASSETS;
            if (shader || (owner.key == "path" && parent == "bundle")) root = PathRoot::PROJECT;
            else if (!findPathRoot(text, owner, parents, root)) continue;

            const std::string written = text.substr(line.valueStart, line.end - line.valueStart);
            std::vector<std::string> values = {written};
            if (written[0] == '"' || written[0] == '[') {
                const YAML::Node node = YAML::Load(written);
                values = node.IsSequence() ? node.as<std::vector<std::string>>() : std::vector<std::string>{node.Scalar()};
            }
            for (std::string& value : values) {
                if (owner.key == "text") {
                    visitTagValues(value, "font", "", [&](std::string& font) { visit(font, root); return false; });
                    visitTagValues(value, "img", "[/img]", [&](std::string& image) {
                        if (image.find('.') != std::string::npos) visit(image, root);
                        return false;
                    });
                    continue;
                }
                if (shader && (!editor::Util::isShaderFile(value) || editor::ProjectUtils::isEngineShader(value))) continue;
                if (owner.key == "name" && !editor::Util::isMaterialFile(value)) continue;
                // what old versions wrote: 'a\b.lua' on Windows, "a.svg?svgScale=2"
                if (parent == "scripts" || parent == "cppScripts") std::replace(value.begin(), value.end(), '\\', '/');
                visit(TextureData::parseSvgScalePath(value), root);
            }
        }
    }

    // a move in scene or bundle text, false if it can't read it
    bool rewritePathsInText(std::string& text, const std::string& name, const RemapPath& remap) {
        if (!isEmittedText(text)) {
            return false;
        }

        struct Edit {
            size_t begin;
            size_t end;
            std::string replacement;
        };
        std::vector<Edit> edits;
        bool readable = true;

        // where to search again after the name at pos
        auto visit = [&](size_t pos) -> size_t {
            const size_t newline = (pos > 0) ? text.rfind('\n', pos - 1) : std::string::npos;
            const YamlLine line = readYamlLine(text, (newline == std::string::npos) ? 0 : newline + 1);
            if (!isEmittedLine(text, line)) {
                readable = false;
                return line.end;
            }
            if (!line.hasKey) {
                // yaml-cpp writes lists of paths in flow style
                const std::vector<std::string> parents = parentKeys(text, line, readable);
                if (!parents.empty() && isPathKey(parents[0])) readable = false;
                return line.end;
            }
            if (!isPathKey(line.key)) {
                return line.end;
            }

            Scalar scalar;
            const ScalarFind found = findScalar(text, line, pos, scalar);
            if (found == ScalarFind::KEY) {
                return line.valueStart;
            }
            const std::string token = text.substr(scalar.begin, scalar.end - scalar.begin);
            std::string value = token;
            // what yaml-cpp writes plain reads back the same
            if (found == ScalarFind::UNREADABLE ||
                    (scalar.quoted ? !decodeQuoted(token.substr(1, token.size() - 2), value) : emitScalar(value, scalar.flow) != token)) {
                readable = false;
                return line.end;
            }

            std::vector<std::string> parents;
            auto rootOf = [&](PathRoot& root) {
                parents = parentKeys(text, line, readable);
                return findPathRoot(text, line, parents, root);
            };

            std::string updated = value;
            bool changed = false;
            if (line.key == "text") {
                // as visitAssetPathsInRegistry does for a loaded text
                auto remapAsset = [&](std::string& path) { return remap(path, PathRoot::ASSETS); };
                changed = visitTagValues(updated, "font", "", remapAsset);
                // without an extension it is the name of an icon
                changed = visitTagValues(updated, "img", "[/img]", [&](std::string& image) {
                    return image.find('.') != std::string::npos && remapAsset(image);
                }) || changed;
                PathRoot root = PathRoot::ASSETS;
                changed = changed && rootOf(root);
            } else {
                // any root first, as most values name nothing moved
                std::vector<PathRoot> roots = {PathRoot::ASSETS};
                if (line.key == "name") roots = {PathRoot::MATERIAL};
                if (line.key == "path" || line.key == "headerPath") roots = {PathRoot::ASSETS, PathRoot::PROJECT, PathRoot::LUA};
                const bool named = std::any_of(roots.begin(), roots.end(), [&](PathRoot root) {
                    std::string probe = value;
                    return remap(probe, root);
                });
                PathRoot root = roots.front();
                changed = named && rootOf(root) && remap(updated, root);
            }
            if (!changed) {
                return scalar.end;
            }

            // as yaml-cpp writes it, so a load would write the same
            const std::string replacement = emitScalar(updated, scalar.flow);
            if (replacement.empty() || (scalar.quoted && emitScalar(value, scalar.flow) != token)) {
                readable = false;
                return scalar.end;
            }
            edits.push_back({scalar.begin, scalar.end, replacement});

            YamlLine classLine;
            const bool script = !parents.empty() && (parents[0] == "scripts" || parents[0] == "cppScripts");
            if (script && line.key == "path" && findSibling(text, line, "className", classLine)) {
                const std::string className = siblingValue(text, line, "className");
                const std::string moved = movedClassName(className, value, updated);
                if (moved != className) {
                    readable = readable && isEmittedLine(text, classLine);
                    edits.push_back({classLine.valueStart, classLine.end, emitScalar(moved, false)});
                }
            }
            return scalar.end;
        };

        for (size_t pos = text.find(name); pos != std::string::npos; ) {
            const size_t next = visit(pos);
            if (!readable) return false;
            pos = text.find(name, next);
        }

        std::sort(edits.begin(), edits.end(), [](const Edit& a, const Edit& b) { return a.begin < b.begin; });
        for (auto it = edits.rbegin(); it != edits.rend(); ++it) {
            text.replace(it->begin, it->end - it->begin, it->replacement);
        }
        return true;
    }

    // the root lines of a key and what is under them
    std::string withoutRootKeys(const std::string& text, const std::vector<std::string>& keys) {
        std::string kept;
        bool skipping = false;
        size_t pos = 0;
        while (pos < text.size()) {
            size_t end = text.find('\n', pos);
            if (end == std::string::npos) end = text.size();
            if (end > pos && text[pos] != ' ' && text[pos] != '-') {
                skipping = std::any_of(keys.begin(), keys.end(), [&](const std::string& key) {
                    return text.compare(pos, key.size() + 1, key + ":") == 0;
                });
            }
            if (!skipping) kept.append(text, pos, end - pos).push_back('\n');
            pos = end + 1;
        }
        while (!kept.empty() && kept.back() == '\n') kept.pop_back();
        return kept;
    }

    // the items of a root list
    std::vector<std::string> rootList(const std::string& text, const std::string& key) {
        std::vector<std::string> items;
        const std::string head = key + ":\n";
        size_t pos = head.size();
        if (text.compare(0, head.size(), head) != 0) {
            const size_t at = text.find("\n" + head);
            if (at == std::string::npos) return items;
            pos = at + 1 + head.size();
        }
        while (pos < text.size() && text.compare(pos, 4, "  - ") == 0) {
            size_t end = text.find('\n', pos);
            if (end == std::string::npos) end = text.size();
            std::string item = text.substr(pos + 4, end - pos - 4);
            std::string decoded;
            if (item.size() >= 2 && item.front() == '"' && decodeQuoted(item.substr(1, item.size() - 2), decoded)) item = decoded;
            items.push_back(item);
            pos = end + 1;
        }
        return items;
    }

    // the last name of a path, in every path naming it
    std::string movedName(const fs::path& path) {
        fs::path normal = path.lexically_normal();
        if (normal.filename().empty()) normal = normal.parent_path();
        return editor::FileUtils::pathToUtf8(normal.filename());
    }

    // the moved path from the assets, project and Lua roots
    std::vector<PathForm> pathForms(const editor::Project& project, const fs::path& from, const fs::path& to) {
        std::vector<PathForm> forms;
        auto add = [&](PathRoot root, const fs::path& oldRelative, const fs::path& newRelative) {
            if (!oldRelative.empty() && !newRelative.empty() && !oldRelative.is_absolute() && !newRelative.is_absolute()) {
                forms.push_back({root, oldRelative, newRelative});
            }
        };
        if (project.isInsideAssetsPath(from)) {
            add(PathRoot::ASSETS, project.normalizeToAssetsRelative(from), project.normalizeToAssetsRelative(to));
        }
        add(PathRoot::PROJECT, project.normalizeToProjectRelative(from), project.normalizeToProjectRelative(to));
        add(PathRoot::LUA, project.normalizeToLuaRelative(from), project.normalizeToLuaRelative(to));
        return forms;
    }

    // the value of a root key
    std::string rootValue(const std::string& text, const std::string& key) {
        const std::string head = key + ": ";
        size_t pos = head.size();
        if (text.compare(0, head.size(), head) != 0) {
            const size_t at = text.find("\n" + head);
            if (at == std::string::npos) return "";
            pos = at + 1 + head.size();
        }
        const size_t end = text.find('\n', pos);
        std::string value = text.substr(pos, (end == std::string::npos ? text.size() : end) - pos);
        if (value == "\"\"") value.clear();
        return value;
    }

}

void editor::Project::remapFilePaths(const std::filesystem::path& from, const std::filesystem::path& to, bool isDir) {
    const std::string extension = from.extension().string();
    // bundles first: a material change saves them in place
    if (isDir || Util::isBundleFile(extension)) remapEntityBundleFilePath(from, to);
    if (isDir || Util::isMaterialFile(extension)) remapMaterialFilePath(from, to);
    if (isDir || Util::isSceneFile(extension)) remapSceneFilePath(from, to);
    // of any file, it may be the script of a plugin that is off
    remapScriptFilePath(from, to);
    debugger.renameSourceBreakpoints(SourceMaps::sourceKey(getProjectPath() / from), SourceMaps::sourceKey(getProjectPath() / to));
    if (isDir || Util::isAssetFile(extension) || SpriteSheet::isSheetFile(from) || SpriteSheet::isSheetFile(to) ||
            isPluginImportSource(from) || isPluginImportSource(to)) {
        remapAssetFilePath(from, to);
    }
    if (isDir || Util::isShaderFile(extension)) remapShaderFilePath(from, to);
    // open tabs follow the move
    remapWindowFilePath(from, to);

    // the maps folder setting follows its folder
    const fs::path maps = normalizeDir(getTerrainMapsPath());
    const fs::path source = normalizeDir(from);
    if (isDir && FileUtils::isWithin(maps, source)){
        const fs::path inside = maps.lexically_relative(source);
        const fs::path moved = normalizeToAssetsRelative(inside == "." ? to : to / inside);
        if (checkTerrainMapsDir(moved, assetsDir).empty()){
            setTerrainMapsDir(moved);
            saveProjectFile();
        }
    }

    if (remapSettingsFiles(from, to)) saveProjectFile();
}

bool editor::Project::remapSettingsFiles(const std::filesystem::path& from, const std::filesystem::path& to) {
    const fs::path oldRelative = normalizeToProjectRelative(from);
    const fs::path newRelative = normalizeToProjectRelative(to);

    bool changed = false;
    for (fs::path* file : {&windowIcon, &loadingSettings.splash.logo, &webProjectSettings.favicon, &webProjectSettings.customHtmlShell,
            &macOSProjectSettings.icon, &iosProjectSettings.icon, &androidProjectSettings.launcherIcon,
            &androidProjectSettings.adaptiveIconForeground, &androidProjectSettings.adaptiveIconBackground}){
        changed |= remapRelativePath(oldRelative, newRelative, *file, *file);
    }
    return changed;
}

bool editor::Project::canRewriteClosedFiles(const std::vector<std::pair<std::filesystem::path, std::filesystem::path>>& moves) const {
    std::set<std::string> sheetImages;
    bool sheetsRead = false;
    auto inSheet = [&](const fs::path& image) {
        if (!sheetsRead) {
            sheetsRead = true;
            for (const std::string& sheetPath : SpriteSheet::findAll(getAssetsPath())) {
                try {
                    for (const SpriteSheet::Entry& entry : SpriteSheet::load(resolveAssetPath(FileUtils::pathFromUtf8(sheetPath))).resolve(getAssetsPath())) {
                        sheetImages.insert(entry.path);
                    }
                } catch (const std::exception&) {
                    continue;
                }
            }
        }
        return sheetImages.count(FileUtils::pathToGenericUtf8(normalizeToAssetsRelative(image))) > 0;
    };

    for (const auto& [from, to] : moves) {
        // leaving the assets clears it; a name must be searchable
        if (isInsideAssetsPath(from) != isInsideAssetsPath(to) || !isPathText(movedName(from))) {
            return false;
        }

        std::error_code ec;
        std::vector<fs::path> files;
        if (fs::is_directory(from, ec)) {
            for (fs::recursive_directory_iterator it(from, ec), end; !ec && it != end; it.increment(ec)) {
                if (it->is_regular_file(ec)) files.push_back(it->path());
            }
            if (ec) return false;
        } else {
            files.push_back(from);
        }
        // only a load renames these: bundle instances, sheet frames,
        // shader keys, logic graph scripts, plugin imports
        for (const fs::path& file : files) {
            const std::string extension = file.extension().string();
            if (Util::isBundleFile(extension) || SpriteSheet::isSheetFile(file) || Util::isShaderFile(extension) ||
                    Util::isLogicGraphFile(extension) || (SpriteSheet::isSourceImage(file) && inSheet(file)) || isPluginImportSource(file)) {
                return false;
            }
        }
    }
    return !moves.empty();
}

void editor::Project::loadTemporaryScene(size_t index, const std::filesystem::path& file) {
    std::set<fs::path> loaded;
    for (const auto& [bundlePath, bundle] : entityBundles) {
        loaded.insert(bundlePath);
    }
    // a scene in a moved folder is read from its new place
    const fs::path filepath = scenes[index].filepath;
    scenes[index].filepath = file;
    const bool read = loadScene(file, false, false);
    scenes[index].filepath = filepath;
    if (read && scenes[index].scene) {
        scenes[index].temporary = true;
    }
    // with the bundles it brought
    for (auto& [bundlePath, bundle] : entityBundles) {
        if (!loaded.count(bundlePath)) bundle.temporary = true;
    }
}

void editor::Project::rewriteClosedFiles(const std::filesystem::path& from, const std::filesystem::path& to, bool canLoad) {
    const std::vector<PathForm> forms = pathForms(*this, from, to);
    const std::string name = movedName(from);
    if (forms.empty() || name.empty()) {
        return;
    }
    // as loaded scenes remap: a root per key, materials by file
    const RemapPath remap = [&](std::string& value, PathRoot root) {
        if (root == PathRoot::MATERIAL && !Util::isMaterialFile(fs::path(value).extension().string())) {
            return false;
        }
        const PathRoot formRoot = (root == PathRoot::MATERIAL) ? PathRoot::PROJECT : root;
        for (const PathForm& form : forms) {
            std::string updated;
            if (form.root == formRoot && remapRelativeString(form.from, form.to, value, updated)) {
                value = updated;
                return true;
            }
        }
        return false;
    };
    auto readText = [&](const fs::path& file, bool* found = nullptr) {
        std::ifstream stream(getProjectPath() / file, std::ios::binary);
        if (found) *found = stream.is_open();
        return std::string(std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>());
    };
    // after Play nothing loads: an odd file keeps the old path
    const std::string movedPath = FileUtils::pathToGenericUtf8(normalizeToProjectRelative(from));
    auto keepsPath = [&](const char* kind, const fs::path& file) {
        Out::warning("%s '%s' keeps the old path of %s, as its text is not as the editor writes it", kind, FileUtils::pathToUtf8(file).c_str(), movedPath.c_str());
    };

    // its generated source is made again, as a missing one
    const fs::path generatedPath = Generator::getGeneratedPath(getProjectInternalPath());
    auto invalidateSource = [&](const SceneProject& sceneProject) {
        std::error_code ec;
        fs::remove(generatedPath / (Factory::sceneToFileName(sceneProject.id, sceneProject.name) + ".cpp"), ec);
    };
    // bundles first, written before a scene load reads them
    struct Rewritten {
        std::string before;
        std::string after;
    };
    std::map<std::string, Rewritten> bundleTexts;
    for (const fs::path& bundlePath : findBundleFiles()) {
        if (entityBundles.count(bundlePath)) continue;
        const std::string text = readText(bundlePath);
        if (text.find(name) == std::string::npos) continue;
        std::string updated = text;
        if (!rewritePathsInText(updated, name, remap)) {
            // what is loaded follows the move
            if (!canLoad) keepsPath("Bundle", bundlePath);
            else if (loadBundleFile(bundlePath)) entityBundles[bundlePath].temporary = true;
            continue;
        }
        if (updated == text) continue;
        if (!FileUtils::writeFileReplacing(getProjectPath() / bundlePath, updated)) {
            Out::error("Failed to write bundle file: %s", FileUtils::pathToUtf8(bundlePath).c_str());
            continue;
        }
        bundleTexts[FileUtils::pathToGenericUtf8(bundlePath)] = {text, updated};
    }

    // as hashShaderKeySources, from the files
    auto keysHash = [&](const std::string& text, bool after) {
        std::string sources = SHA1::hash(withoutRootKeys(text, {"shaderKeys", "shaderKeysHash"}));
        for (const std::string& bundlePath : rootList(text, "bundles")) {
            auto rewritten = bundleTexts.find(bundlePath);
            bool found = true;
            std::string bundle = (rewritten != bundleTexts.end()) ? (after ? rewritten->second.after : rewritten->second.before) : readText(FileUtils::pathFromUtf8(bundlePath), &found);
            while (!bundle.empty() && bundle.back() == '\n') bundle.pop_back(); // its emitted nodes have none
            sources += "\n" + bundlePath + " " + (found ? SHA1::hash(bundle) : std::string());
        }
        return SHA1::hash(sources);
    };

    const fs::path projectFrom = normalizeToProjectRelative(from);
    const fs::path projectTo = normalizeToProjectRelative(to);
    bool scriptsChanged = false;
    for (size_t i = 0; i < scenes.size(); i++) {
        if (scenes[i].scene || scenes[i].filepath.empty()) continue;
        // a scene in a moved folder is there now
        fs::path file = scenes[i].filepath;
        fs::path movedFile;
        if (remapRelativePath(projectFrom, projectTo, scenes[i].filepath, movedFile)) file = movedFile;

        const std::string text = readText(file);
        const std::vector<std::string> bundles = rootList(text, "bundles");
        const bool bundleChanged = std::any_of(bundles.begin(), bundles.end(), [&](const std::string& path) { return bundleTexts.count(path) > 0; });
        const bool hasPath = text.find(name) != std::string::npos;
        if (!hasPath && !bundleChanged) continue;

        std::string updated = text;
        if (hasPath && !rewritePathsInText(updated, name, remap)) {
            if (!canLoad) keepsPath("Scene", file);
            else loadTemporaryScene(i, file);
            continue;
        }
        // its bundles build it too
        if (bundleChanged) {
            invalidateSource(scenes[i]);
        }
        // complete keys stay so: a moved file changes no shader
        const std::string storedHash = rootValue(text, "shaderKeysHash");
        if (!storedHash.empty() && storedHash == keysHash(text, false)) {
            const std::string line = "\nshaderKeysHash: " + storedHash;
            const size_t at = updated.find(line);
            if (at != std::string::npos) updated.replace(at + 17, storedHash.size(), keysHash(updated, true));
        }
        if (updated == text) continue;
        if (!FileUtils::writeFileReplacing(getProjectPath() / file, updated)) {
            Out::error("Failed to write scene file: %s", FileUtils::pathToUtf8(file).c_str());
            continue;
        }
        invalidateSource(scenes[i]);
        // what the generator reads of a closed scene
        for (SceneScriptSource& script : scenes[i].cppScripts) {
            const std::string oldPath = FileUtils::pathToGenericUtf8(script.path);
            for (fs::path* path : {&script.path, &script.headerPath}) {
                std::string value = FileUtils::pathToGenericUtf8(*path);
                if (!value.empty() && remap(value, PathRoot::PROJECT)) {
                    *path = FileUtils::pathFromUtf8(value);
                    scriptsChanged = true;
                }
            }
            script.className = movedClassName(script.className, oldPath, FileUtils::pathToGenericUtf8(script.path));
        }
    }
    if (scriptsChanged) {
        configureGenerator();
    }
}

void editor::Project::addPendingRename(const std::filesystem::path& from, const std::filesystem::path& to) {
    // an undo in the same Play takes back the move before it
    if (!pendingRenames.empty() && pendingRenames.back().sheetPath.empty() && pendingRenames.back().from == to && pendingRenames.back().to == from) {
        pendingRenames.pop_back();
        return;
    }
    pendingRenames.push_back({from, to, "", {}});
}

void editor::Project::addPendingFrameRename(const std::string& sheetPath, const std::map<std::string, std::string>& renamed) {
    if (!renamed.empty()) {
        pendingRenames.push_back({{}, {}, sheetPath, renamed});
    }
}

void editor::Project::applyPendingRenames() {
    if (pendingRenames.empty() || isAnyScenePlaying()) {
        return;
    }
    std::vector<PendingRename> renames;
    renames.swap(pendingRenames);
    // open scenes took them during Play, closed ones now
    for (const PendingRename& rename : renames) {
        try {
            if (rename.sheetPath.empty()) {
                rewriteClosedFiles(rename.from, rename.to, false);
                continue;
            }
            const fs::path sheetFile = resolveAssetPath(FileUtils::pathFromUtf8(rename.sheetPath));
            ClosedSceneRename closedScenes(this, {{sheetFile, sheetFile}});
            renameSheetFrames(rename.sheetPath, rename.frames, true);
        } catch (const std::exception& e) {
            Out::error("Closed scenes were not updated: %s", e.what());
        }
    }
}

void editor::Project::loadClosedScenes(std::vector<std::filesystem::path> files) {
    // an image gives its name to the frames of sheets, so these count as renamed
    const size_t numFiles = files.size();
    for (size_t i = 0; i < numFiles; i++) {
        const std::vector<fs::path> sheets = findSheetsWithImage(files[i]);
        files.insert(files.end(), sheets.begin(), sheets.end());
    }

    // the name is in every path, from the project, the assets or the Lua folder
    std::vector<std::string> names;
    for (const fs::path& file : files) {
        names.push_back(movedName(file));
    }
    auto namesOne = [&](const fs::path& filepath) {
        std::ifstream stream(getProjectPath() / filepath, std::ios::binary);
        const std::string text{std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>()};
        return std::any_of(names.begin(), names.end(), [&](const std::string& name) {
            return !name.empty() && text.find(name) != std::string::npos;
        });
    };

    for (const fs::path& bundlePath : findBundleFiles()) {
        if (!entityBundles.count(bundlePath) && namesOne(bundlePath) && loadBundleFile(bundlePath)) {
            entityBundles[bundlePath].temporary = true;
        }
    }

    for (size_t i = 0; i < scenes.size(); i++) {
        if (!scenes[i].scene && !scenes[i].filepath.empty() && namesOne(scenes[i].filepath)) {
            loadTemporaryScene(i, scenes[i].filepath);
        }
    }
}

void editor::Project::saveClosedScenes() {
    bool saved = false;
    for (SceneProject& sceneProject : scenes) {
        if (!sceneProject.temporary || !sceneProject.scene) {
            continue;
        }
        if (sceneProject.isModified && saveSceneFile(&sceneProject, sceneProject.filepath, false)) {
            writeSceneSource(&sceneProject);
            saved = true;
        }

        deleteSceneProject(&sceneProject);
        sceneProject.isModified = false;
        sceneProject.temporary = false;
        unlinkAllMaterialFiles(sceneProject.id);
        for (auto& [bundlePath, bundle] : entityBundles) {
            bundle.instances.erase(sceneProject.id);
        }
    }
    if (saved) {
        configureGenerator();
    }

    // only what the rename loaded goes away, under the name it has now
    for (auto it = entityBundles.begin(); it != entityBundles.end(); ) {
        EntityBundle& bundle = it->second;
        const bool unload = bundle.temporary && bundle.instances.empty() && !isStandaloneBundle(it->first);
        bundle.temporary = false;
        if (unload && bundle.isModified) {
            saveEntityBundleToDisk(it->first);
        }
        it = unload ? entityBundles.erase(it) : std::next(it);
    }
}

std::vector<std::filesystem::path> editor::Project::findSheetsWithImage(const std::filesystem::path& image) const {
    std::vector<fs::path> sheets;
    if (!SpriteSheet::isSourceImage(image)) {
        return sheets;
    }

    const std::string imagePath = FileUtils::pathToGenericUtf8(normalizeToAssetsRelative(image));
    for (const std::string& sheetPath : SpriteSheet::findAll(getAssetsPath())) {
        const fs::path sheetFile = resolveAssetPath(FileUtils::pathFromUtf8(sheetPath));
        try {
            for (const SpriteSheet::Entry& entry : SpriteSheet::load(sheetFile).resolve(getAssetsPath())) {
                if (entry.path == imagePath) {
                    sheets.push_back(sheetFile);
                    break;
                }
            }
        } catch (const std::exception&) {
            continue;
        }
    }
    return sheets;
}

editor::ClosedSceneRename::ClosedSceneRename(Project* project, const std::vector<std::pair<std::filesystem::path, std::filesystem::path>>& moves)
    : project(project) {
    if (!project || moves.empty()) {
        return;
    }
    // queued map writes would go to the old paths
    TerrainMapFileWriter::get().flushAll();
    // nothing loads during Play: text moves wait for Stop
    if (project->isAnyScenePlaying()) {
        mode = Mode::LATER;
        for (const auto& move : moves) {
            if (project->canRewriteClosedFiles({move})) {
                later.push_back(move.first);
            } else {
                Out::warning("Scenes that are not open keep the old path of %s: undo the rename and make it again after Stop",
                    FileUtils::pathToUtf8(move.first.filename()).c_str());
            }
        }
    } else if (project->canRewriteClosedFiles(moves)) {
        mode = Mode::TEXT;
    } else {
        mode = Mode::LOAD;
        std::vector<std::filesystem::path> files;
        for (const auto& [from, to] : moves) {
            files.push_back(from);
            files.push_back(to);
        }
        project->loadClosedScenes(files);
    }
}

void editor::ClosedSceneRename::moved(const std::filesystem::path& from, const std::filesystem::path& to) {
    TerrainMapFileWriter::get().moved(from, to);
    if (mode == Mode::LATER && std::find(later.begin(), later.end(), from) != later.end()) {
        project->addPendingRename(from, to);
    } else if (mode == Mode::TEXT) {
        project->rewriteClosedFiles(from, to, true);
    }
}

editor::ClosedSceneRename::~ClosedSceneRename() {
    if (mode != Mode::TEXT && mode != Mode::LOAD) {
        return;
    }
    try {
        project->saveClosedScenes();
    } catch (const std::exception& e) {
        Out::error("Closed scenes were not updated: %s", e.what());
    }
}

void editor::Project::remapMaterialFilePath(const std::filesystem::path& oldPath, const std::filesystem::path& newPath) {
    if (projectPath.empty()) {
        return;
    }

    fs::path oldRelative = normalizeToProjectRelative(oldPath);
    fs::path newRelative = normalizeToProjectRelative(newPath);

    if (oldRelative.empty() || newRelative.empty()) {
        return;
    }

    std::vector<std::pair<MaterialLinkKey, MaterialLinkEntry>> remappedEntries;

    for (auto it = materialFileLinks.begin(); it != materialFileLinks.end();) {
        std::string updatedFilePath;
        if (!remapRelativeString(oldRelative, newRelative, it->second.filePath, updatedFilePath)) {
            ++it;
            continue;
        }

        MaterialLinkEntry updatedEntry = it->second;
        const std::string oldFilePath = updatedEntry.filePath;
        updatedEntry.filePath = updatedFilePath;

        std::error_code ec;
        updatedEntry.lastWriteTime = fs::last_write_time(projectPath / updatedEntry.filePath, ec);

        const MaterialLinkKey key = it->first;
        const uint32_t sceneId = std::get<0>(key);
        const Entity entity = std::get<1>(key);
        const unsigned int submeshIndex = std::get<2>(key);

        SceneProject* sceneProject = getScene(sceneId);
        if (sceneProject && sceneProject->scene) {
            MeshComponent* mesh = sceneProject->scene->findComponent<MeshComponent>(entity);
            if (mesh && submeshIndex < mesh->numSubmeshes) {
                Material& material = mesh->submeshes[submeshIndex].material;
                std::string updatedMaterialName;
                if (remapRelativeString(oldRelative, newRelative, material.name, updatedMaterialName)) {
                    material.name = updatedMaterialName;
                    mesh->submeshes[submeshIndex].needUpdateTexture = true;
                    Catalog::updateSpriteBatch(sceneProject->scene, entity);
                    sceneProject->needUpdateRender = true;
                    sceneProject->isModified = true;
                }
            }
        }

        remappedEntries.emplace_back(key, updatedEntry);
        it = materialFileLinks.erase(it);
    }

    for (auto& [key, entry] : remappedEntries) {
        materialFileLinks[key] = entry;
    }

    applyBundleMaterialChange([&](std::string& name) {
        std::string updated;
        if (!remapRelativeString(oldRelative, newRelative, name, updated)) {
            return false;
        }
        name = updated;
        return true;
    });
}

// scenes take the links of an instance from its bundle
void editor::Project::applyBundleMaterialChange(const std::function<bool(std::string&)>& transform) {
    for (auto& [bundlePath, bundle] : entityBundles) {
        if (!bundle.registry) {
            continue;
        }

        bool changed = false;
        auto meshes = bundle.registry->getComponentArray<MeshComponent>();
        for (size_t i = 0; i < meshes->size(); i++) {
            MeshComponent& mesh = meshes->getComponentFromIndex(i);
            for (unsigned int s = 0; s < mesh.numSubmeshes; s++) {
                std::string& name = mesh.submeshes[s].material.name;
                changed |= !name.empty() && transform(name);
            }
        }
        if (changed) {
            bundle.isModified = true;
            saveEntityBundleToDisk(bundlePath);
        }
    }
}

void editor::Project::remapSceneFilePath(const std::filesystem::path& oldPath, const std::filesystem::path& newPath) {
    if (projectPath.empty()) {
        return;
    }

    fs::path oldRelative = normalizeToProjectRelative(oldPath);
    fs::path newRelative = normalizeToProjectRelative(newPath);

    if (oldRelative.empty() || newRelative.empty()) {
        return;
    }

    bool changed = false;

    for (auto& sceneProject : scenes) {
        if (sceneProject.filepath.empty()) {
            continue;
        }

        fs::path updatedPath;
        if (remapRelativePath(oldRelative, newRelative, sceneProject.filepath, updatedPath)) {
            std::string oldStr = sceneProject.filepath.string();
            sceneProject.filepath = updatedPath;
            // Update corresponding tab entry
            for (auto& tab : tabs) {
                if (tab.type == TabType::SCENE && tab.filepath == oldStr) {
                    tab.filepath = updatedPath.string();
                }
            }
            changed = true;
        }
    }

    if (changed) {
        saveProject();
    }
}

void editor::Project::remapEntityBundleFilePath(const std::filesystem::path& oldPath, const std::filesystem::path& newPath) {
    if (projectPath.empty()) {
        return;
    }

    fs::path oldRelative = normalizeToProjectRelative(oldPath);
    fs::path newRelative = normalizeToProjectRelative(newPath);

    if (oldRelative.empty() || newRelative.empty()) {
        return;
    }

    std::vector<std::pair<fs::path, EntityBundle>> remappedBundles;
    std::unordered_set<uint32_t> affectedSceneIds;

    for (auto it = entityBundles.begin(); it != entityBundles.end();) {
        fs::path updatedPath;
        if (!remapRelativePath(oldRelative, newRelative, it->first, updatedPath)) {
            ++it;
            continue;
        }

        EntityBundle updatedBundle = std::move(it->second);
        for (const auto& [sceneId, instances] : updatedBundle.instances) {
            if (!instances.empty()) {
                affectedSceneIds.insert(sceneId);
            }
        }
        // the hash of the version each scene holds follows the name
        for (SceneProject& sceneProject : scenes) {
            auto hash = sceneProject.bundleHashes.find(it->first.generic_string());
            if (hash != sceneProject.bundleHashes.end()) {
                sceneProject.bundleHashes[updatedPath.generic_string()] = hash->second;
                sceneProject.bundleHashes.erase(it->first.generic_string());
            }
        }

        remappedBundles.emplace_back(updatedPath, std::move(updatedBundle));
        it = entityBundles.erase(it);
    }

    for (auto& [filepath, bundle] : remappedBundles) {
        entityBundles.emplace(std::move(filepath), std::move(bundle));
    }

    bool changed = !remappedBundles.empty();

    bool standaloneChanged = false;
    for (fs::path& bundlePath : standaloneBundles) {
        fs::path updatedPath;
        if (remapRelativePath(oldRelative, newRelative, bundlePath, updatedPath)) {
            bundlePath = updatedPath;
            standaloneChanged = true;
        }
    }

    if (standaloneChanged) {
        saveProject();
    }

    for (auto& sceneProject : scenes) {
        if (!sceneProject.scene) {
            continue;
        }

        bool sceneBundleChanged = false;
        auto bundleArray = sceneProject.scene->getComponentArray<BundleComponent>();
        for (size_t i = 0; i < bundleArray->size(); ++i) {
            BundleComponent& bundleComp = bundleArray->getComponentFromIndex(i);
            std::string updatedPath;
            if (remapRelativeString(oldRelative, newRelative, bundleComp.path, updatedPath)) {
                bundleComp.path = updatedPath;
                sceneProject.isModified = true;
                changed = true;
                sceneBundleChanged = true;
            }
        }

        if (sceneBundleChanged) {
            updateSceneBundles(&sceneProject);
        }
    }

    for (uint32_t sceneId : affectedSceneIds) {
        if (SceneProject* sceneProject = getScene(sceneId)) {
            sceneProject->isModified = true;
            if (sceneProject->scene) {
                updateSceneBundles(sceneProject);
            }
        }
    }
}

void editor::Project::remapScriptFilePath(const std::filesystem::path& oldPath, const std::filesystem::path& newPath) {
    if (projectPath.empty() || oldPath.empty() || newPath.empty()) {
        return;
    }

    // scripts of renamed logic graphs are written again
    if (Util::isLogicGraphFile(oldPath.string()) || oldPath.extension().empty()) {
        ProjectUtils::removeLogicScript(this, oldPath);
    }
    removeScriptOutput(oldPath);

    // breakpoints go with the files, open in an editor or not
    debugger.renameBreakpoints(FileUtils::pathToGenericUtf8(normalizeToLuaRelative(oldPath)), FileUtils::pathToGenericUtf8(normalizeToLuaRelative(newPath)));
    debugger.renameBreakpoints(NativeDebugger::sourceName(getProjectPath() / oldPath), NativeDebugger::sourceName(getProjectPath() / newPath), true);

    for (auto& sceneProject : scenes) {
        if (!sceneProject.scene) {
            continue;
        }

        if (remapScriptPathsInRegistry(sceneProject.scene, oldPath, newPath)) {
            sceneProject.isModified = true;
            updateSceneCppScripts(&sceneProject);
        }
    }

    for (auto& [bundlePath, bundle] : entityBundles) {
        if (!remapScriptPathsInRegistry(bundle.registry.get(), oldPath, newPath)) {
            continue;
        }
        bundle.isModified = true;
        saveEntityBundleToDisk(bundlePath);
    }
}

void editor::Project::cleanupMaterialFilePath(const std::filesystem::path& deletedPath) {
    if (projectPath.empty()) {
        return;
    }

    fs::path deletedRelative = normalizeToProjectRelative(deletedPath);
    if (deletedRelative.empty()) {
        return;
    }

    for (auto it = materialFileLinks.begin(); it != materialFileLinks.end();) {
        if (matchesRelativeString(deletedRelative, it->second.filePath)) {
            it = materialFileLinks.erase(it);
        } else {
            ++it;
        }
    }

    for (auto& sceneProject : scenes) {
        if (!sceneProject.scene) {
            continue;
        }

        auto meshes = sceneProject.scene->getComponentArray<MeshComponent>();
        bool sceneChanged = false;

        for (size_t i = 0; i < meshes->size(); ++i) {
            Entity entity = meshes->getEntity(i);
            MeshComponent& mesh = meshes->getComponentFromIndex(i);

            for (unsigned int submeshIndex = 0; submeshIndex < mesh.numSubmeshes; ++submeshIndex) {
                Material& material = mesh.submeshes[submeshIndex].material;
                if (!matchesRelativeString(deletedRelative, material.name)) {
                    continue;
                }

                material.name.clear();
                mesh.submeshes[submeshIndex].needUpdateTexture = true;
                Catalog::updateSpriteBatch(sceneProject.scene, entity);
                sceneProject.needUpdateRender = true;
                sceneProject.isModified = true;
                sceneChanged = true;

                unlinkMaterialFile(sceneProject.id, entity, submeshIndex);
            }
        }

        if (sceneChanged) {
            sceneProject.needUpdateRender = true;
        }
    }

    applyBundleMaterialChange([&](std::string& name) {
        if (!matchesRelativeString(deletedRelative, name)) {
            return false;
        }
        name.clear();
        return true;
    });
}

void editor::Project::cleanupSceneFilePath(const std::filesystem::path& deletedPath) {
    if (projectPath.empty()) {
        return;
    }

    fs::path deletedRelative = normalizeToProjectRelative(deletedPath);
    if (deletedRelative.empty()) {
        return;
    }

    // A scene kept listed while its file was missing has no SceneProject for the
    // Scenes dialog to offer, so deleting the file is the only way to drop it.
    bool changed = clearUnresolvedScene(deletedRelative);

    std::vector<uint32_t> scenesToRemove;
    std::set<uint32_t> removedChildSceneIds;

    for (auto& sceneProject : scenes) {
        if (sceneProject.filepath.empty()) {
            continue;
        }

        if (matchesRelativePath(deletedRelative, sceneProject.filepath)) {
            removedChildSceneIds.insert(sceneProject.id);
            if (sceneProject.opened) {
                sceneProject.filepath.clear();
                sceneProject.isModified = true;
                sceneProject.needUpdateRender = true;
            } else {
                scenesToRemove.push_back(sceneProject.id);
            }
            changed = true;
        }
    }

    for (uint32_t childSceneId : removedChildSceneIds) {
        if (detachChildSceneFromParents(childSceneId, removedChildSceneIds)) {
            changed = true;
        }
    }

    for (uint32_t sceneId : scenesToRemove) {
        auto it = std::find_if(scenes.begin(), scenes.end(),
            [sceneId](const SceneProject& s) { return s.id == sceneId; });
        if (it != scenes.end()) {
            deleteSceneProject(&(*it));
            forgetSceneEdits(&(*it));
            cleanupEntityBundlesForScene(sceneId);
            removeTab(TabType::SCENE, it->filepath.string());
            markParentScenesNeedUpdate(sceneId);
            editor::getEditorHost().clearSceneWindowState(sceneId);
            scenes.erase(it);
            scenesRevision++;
        }
    }

    if (changed) {
        saveProject();
    }
}

void editor::Project::cleanupEntityBundleFilePath(const std::filesystem::path& deletedPath) {
    if (projectPath.empty()) {
        return;
    }

    fs::path deletedRelative = normalizeToProjectRelative(deletedPath);
    if (deletedRelative.empty()) {
        return;
    }

    std::vector<fs::path> bundlesToRemove;

    for (const auto& [filepath, bundle] : entityBundles) {
        if (matchesRelativePath(deletedRelative, filepath)) {
            bundlesToRemove.push_back(filepath);
        }
    }

    bool changed = !bundlesToRemove.empty();
    std::unordered_set<uint32_t> affectedSceneIds;

    const size_t listedBefore = standaloneBundles.size();
    standaloneBundles.erase(
        std::remove_if(standaloneBundles.begin(), standaloneBundles.end(),
            [&](const fs::path& bundlePath) { return matchesRelativePath(deletedRelative, bundlePath); }),
        standaloneBundles.end());
    if (standaloneBundles.size() != listedBefore) {
        saveProject();
    }

    for (const auto& bundlePath : bundlesToRemove) {
        EntityBundle* bundle = getEntityBundle(bundlePath);
        if (!bundle) {
            continue;
        }

        std::vector<std::pair<uint32_t, std::pair<Entity, std::vector<Entity>>>> instancesToRemove;
        for (const auto& [sceneId, instances] : bundle->instances) {
            affectedSceneIds.insert(sceneId);
            for (const auto& instance : instances) {
                std::vector<Entity> memberEntities;
                memberEntities.reserve(instance.members.size());

                for (const auto& member : instance.members) {
                    if (member.localEntity != NULL_ENTITY) {
                        memberEntities.push_back(member.localEntity);
                    }
                }

                instancesToRemove.emplace_back(sceneId, std::make_pair(instance.rootEntity, std::move(memberEntities)));
            }
        }

        for (const auto& [sceneId, rootAndMembers] : instancesToRemove) {
            unimportEntityBundle(sceneId, bundlePath, rootAndMembers.first, rootAndMembers.second);
        }

        removeEntityBundle(bundlePath);
    }

    for (uint32_t sceneId : affectedSceneIds) {
        if (SceneProject* sceneProject = getScene(sceneId)) {
            sceneProject->isModified = true;
            if (sceneProject->scene) {
                updateSceneBundles(sceneProject);
            }
        }
    }
}

void editor::Project::cleanupScriptFilePath(const std::filesystem::path& deletedPath) {
    if (projectPath.empty() || deletedPath.empty()) {
        return;
    }

    if (Util::isLogicGraphFile(deletedPath.string()) || deletedPath.extension().empty()) {
        ProjectUtils::removeLogicScript(this, deletedPath);
    }
    removeScriptOutput(deletedPath);

    for (auto& sceneProject : scenes) {
        if (!sceneProject.scene) {
            continue;
        }

        if (cleanupScriptPathsInRegistry(sceneProject.scene, deletedPath)) {
            sceneProject.isModified = true;
            updateSceneCppScripts(&sceneProject);
        }
    }

    for (auto& [bundlePath, bundle] : entityBundles) {
        if (!cleanupScriptPathsInRegistry(bundle.registry.get(), deletedPath)) {
            continue;
        }
        bundle.isModified = true;
        saveEntityBundleToDisk(bundlePath);
    }
}

void editor::Project::applyAssetPathChange(const std::function<bool(std::string&)>& transform) {
    for (auto& sceneProject : scenes) {
        if (!sceneProject.scene || !visitAssetPathsInRegistry(sceneProject.scene, transform)) {
            continue;
        }

        sceneProject.isModified = true;
        sceneProject.needUpdateRender = true;
    }

    for (auto& [bundlePath, bundle] : entityBundles) {
        if (!bundle.registry || !visitAssetPathsInRegistry(bundle.registry.get(), transform)) {
            continue;
        }

        bundle.isModified = true;
        saveEntityBundleToDisk(bundlePath);
    }

    visitAssetPathsInMaterialFiles(transform);
    visitAssetPathsInSheetFiles(transform);
}

void editor::Project::remapAssetFilePath(const std::filesystem::path& oldPath, const std::filesystem::path& newPath) {
    if (projectPath.empty()) {
        return;
    }

    // A file that left the assets directory cannot be referenced, so it counts as deleted
    if (!isInsideAssetsPath(newPath)) {
        cleanupAssetFilePath(oldPath);
        return;
    }

    fs::path oldRelative = normalizeToAssetsRelative(oldPath);
    fs::path newRelative = normalizeToAssetsRelative(newPath);

    if (oldRelative.empty() || newRelative.empty()) {
        return;
    }

    moveSheetImports(oldRelative, newRelative);

    // textures name the image a sheet is packed into
    const bool oldSheet = SpriteSheet::isSheetFile(oldRelative);
    const bool newSheet = SpriteSheet::isSheetFile(newRelative);
    const bool sheet = oldSheet && newSheet;
    // a sheet again, as after an undo, for the textures that wait
    if (newSheet && !oldSheet) {
        importSpriteSheet(FileUtils::pathToGenericUtf8(newRelative));
    }
    const fs::path oldImage = FileUtils::pathFromUtf8(SpriteSheet::getImagePath(FileUtils::pathToGenericUtf8(oldRelative)));
    const fs::path newImage = FileUtils::pathFromUtf8(SpriteSheet::getImagePath(FileUtils::pathToGenericUtf8(newRelative)));

    const auto imports = getPluginImportRenames(oldRelative, newRelative);

    auto remap = [&](std::string& assetPath) -> bool {
        std::string updated;
        if (!remapRelativeString(oldRelative, newRelative, assetPath, updated) &&
                !(sheet && remapRelativeString(oldImage, newImage, assetPath, updated)) &&
                std::none_of(imports.begin(), imports.end(), [&](const auto& made) {
                    return remapRelativeString(made.first, made.second, assetPath, updated);
                })) {
            return false;
        }
        assetPath = updated;
        return true;
    };
    applyAssetPathChange(remap);

    // the fonts and images of named styles, as of texts
    std::map<std::string, std::string> styles = textStyles;
    bool stylesChanged = false;
    for (auto& [name, tags] : styles) {
        stylesChanged = visitTagValues(tags, "font", "", remap) || stylesChanged;
        stylesChanged = visitTagValues(tags, "img", "[/img]", [&](std::string& image) {
            return image.find('.') != std::string::npos && remap(image);
        }) || stylesChanged;
    }
    if (stylesChanged) {
        setTextStyles(styles);
        saveProject();
    }

    renameSheetImage(FileUtils::pathToGenericUtf8(oldRelative), FileUtils::pathToGenericUtf8(newRelative));
}

bool editor::Project::isPluginImportSource(const std::filesystem::path& path) const {
    const fs::path relative = normalizeToAssetsRelative(path);
    return !relative.empty() && PluginImports::read(projectPath).imports.count(FileUtils::pathToGenericUtf8(relative)) > 0;
}

std::vector<std::pair<fs::path, fs::path>> editor::Project::getPluginImportRenames(const fs::path& oldRelative, const fs::path& newRelative) const {
    std::vector<std::pair<fs::path, fs::path>> renames;
    const PluginImports::Record record = PluginImports::read(projectPath);
    // under either name: the scan may have followed it already
    for (const fs::path& named : {oldRelative, newRelative}) {
        const auto found = record.imports.find(FileUtils::pathToGenericUtf8(named));
        if (found == record.imports.end()) continue;
        const std::string name = FileUtils::pathToUtf8(named.filename());
        for (const std::string& file : found->second.files) {
            if (file.compare(0, name.size(), name) != 0) continue;
            const std::string suffix = file.substr(name.size());
            renames.emplace_back(oldRelative.parent_path() / FileUtils::pathFromUtf8(FileUtils::pathToUtf8(oldRelative.filename()) + suffix),
                                 newRelative.parent_path() / FileUtils::pathFromUtf8(FileUtils::pathToUtf8(newRelative.filename()) + suffix));
        }
        break;
    }
    return renames;
}

void editor::Project::restoreClearedTextures(const ClearedTextures& cleared) {
    if (cleared.textures.empty()) {
        return;
    }
    const auto untouched = [](std::string&) { return false; };
    // the same walk as when cleared, or the places mean nothing
    textureWalk = TextureWalk::Count;
    textureWalkIndex = 0;
    applyAssetPathChange(untouched);
    const bool same = textureWalkIndex == cleared.visited;
    textureWalk = TextureWalk::Plain;
    if (!same) {
        Out::warning("The scenes changed since the file was deleted, so what used it was not set again");
        return;
    }

    textureWalk = TextureWalk::Restore;
    textureWalkIndex = 0;
    textureWalkRestore = &cleared;
    applyAssetPathChange(untouched);
    textureWalk = TextureWalk::Plain;
    textureWalkRestore = nullptr;
}

void editor::Project::cleanupAssetFilePath(const std::filesystem::path& deletedPath, ClearedTextures* cleared) {
    if (projectPath.empty()) {
        return;
    }

    fs::path deletedRelative = normalizeToAssetsRelative(deletedPath);
    if (deletedRelative.empty()) {
        return;
    }

    moveSheetImports(deletedRelative, {});

    // textures name the image a sheet is packed into
    const bool sheet = SpriteSheet::isSheetFile(deletedRelative);
    const fs::path deletedImage = FileUtils::pathFromUtf8(SpriteSheet::getImagePath(FileUtils::pathToGenericUtf8(deletedRelative)));

    const auto imports = getPluginImportRenames(deletedRelative, deletedRelative);

    if (cleared) {
        textureWalk = TextureWalk::Record;
        textureWalkRecord = cleared;
    }
    textureWalkIndex = 0;
    applyAssetPathChange([&](std::string& assetPath) -> bool {
        if (!matchesRelativeString(deletedRelative, assetPath) &&
                !(sheet && matchesRelativeString(deletedImage, assetPath)) &&
                std::none_of(imports.begin(), imports.end(), [&](const auto& made) { return matchesRelativeString(made.first, assetPath); })) {
            return false;
        }
        assetPath.clear();
        return true;
    });
    if (cleared) {
        cleared->visited = textureWalkIndex;
        textureWalk = TextureWalk::Plain;
        textureWalkRecord = nullptr;
    }
}

void editor::Project::applyCustomShaderPathChange(const std::function<bool(std::string&)>& transform) {
    // transforms a registry's shader paths, reloading what changed
    auto applyToRegistry = [&](EntityRegistry* registry) -> bool {
        bool changed = false;
        auto applyToArray = [&](auto arr, auto shaderField) {
            for (size_t i = 0; i < arr->size(); ++i) {
                std::string& shader = arr->getComponentFromIndex(i).*shaderField;
                if (!shader.empty() && transform(shader)) {
                    Catalog::updateEntity(registry, arr->getEntity(i), UpdateFlags_Shader_Reload);
                    changed = true;
                }
            }
        };
        applyToArray(registry->getComponentArray<UIComponent>(), &UIComponent::shader);
        applyToArray(registry->getComponentArray<PointsComponent>(), &PointsComponent::shader);
        applyToArray(registry->getComponentArray<LinesComponent>(), &LinesComponent::shader);
        applyToArray(registry->getComponentArray<SkyComponent>(), &SkyComponent::shader);
        applyToArray(registry->getComponentArray<WaterComponent>(), &WaterComponent::shader);

        auto meshes = registry->getComponentArray<MeshComponent>();
        for (size_t i = 0; i < meshes->size(); ++i) {
            MeshComponent& mesh = meshes->getComponentFromIndex(i);
            bool meshChanged = false;
            for (unsigned int s = 0; s < mesh.numSubmeshes; s++) {
                std::string& shader = mesh.submeshes[s].material.shader;
                if (!shader.empty() && transform(shader))
                    meshChanged = true;
            }
            if (meshChanged) {
                Catalog::updateEntity(registry, meshes->getEntity(i), UpdateFlags_Shader_Reload);
                changed = true;
            }
        }

        auto terrains = registry->getComponentArray<TerrainComponent>();
        for (size_t i = 0; i < terrains->size(); ++i) {
            TerrainComponent& terrain = terrains->getComponentFromIndex(i);
            for (TerrainFoliageLayer& layer : terrain.foliageLayers) {
                if (!layer.shader.empty() && transform(layer.shader)) {
                    terrain.needUpdateFoliage = true;
                    changed = true;
                }
            }
        }
        return changed;
    };

    // scene default shaders and post-process passes
    auto applyToScene = [&](Scene* scene) -> bool {
        bool changed = false;
        for (ShaderType type : {ShaderType::MESH, ShaderType::UI, ShaderType::SKYBOX, ShaderType::POINTS, ShaderType::LINES, ShaderType::WATER}) {
            std::string defaultShader = scene->getDefaultCustomShader(type);
            if (!defaultShader.empty() && transform(defaultShader)) {
                scene->setDefaultCustomShader(type, defaultShader);
                changed = true;
            }
        }
        std::vector<PostProcessPass> passes = scene->getPostProcessPasses();
        bool passChanged = false;
        for (PostProcessPass& pass : passes)
            passChanged = (!pass.shader.empty() && transform(pass.shader)) || passChanged;
        if (passChanged)
            scene->setPostProcessPasses(passes);
        return changed || passChanged;
    };

    for (auto& sceneProject : scenes) {
        if (!sceneProject.scene) {
            continue;
        }
        bool changed = applyToRegistry(sceneProject.scene);
        changed |= applyToScene(sceneProject.scene);
        if (changed) {
            sceneProject.isModified = true;
            sceneProject.needUpdateRender = true;
        }
    }

    for (auto& [bundlePath, bundle] : entityBundles) {
        if (!bundle.registry) {
            continue;
        }
        if (applyToRegistry(bundle.registry.get())) {
            bundle.isModified = true;
            saveEntityBundleToDisk(bundlePath);
        }
    }

    visitMaterialFiles([&](Material& material) {
        return !material.shader.empty() && transform(material.shader);
    });
}

void editor::Project::remapShaderFilePath(const std::filesystem::path& oldPath, const std::filesystem::path& newPath) {
    if (projectPath.empty()) {
        return;
    }

    fs::path oldRelative = normalizeToProjectRelative(oldPath);
    fs::path newRelative = normalizeToProjectRelative(newPath);

    if (oldRelative.empty() || newRelative.empty()) {
        return;
    }

    // a directory rename remaps the files inside it too
    applyCustomShaderPathChange([&](std::string& path) -> bool {
        std::string updated;
        if (!remapRelativeString(oldRelative, newRelative, path, updated))
            return false;
        path = updated;
        return true;
    });
    // a graph, or a folder that may hold graphs
    std::error_code ec;
    if (fs::is_directory(projectPath / newRelative, ec) || Util::isShaderGraphFile(oldRelative.string()))
        remapSubgraphFunctions(oldRelative, newRelative);
}

void editor::Project::remapWindowFilePath(const std::filesystem::path& oldPath, const std::filesystem::path& newPath) {
    // a folder takes the tabs of its files
    std::vector<std::pair<fs::path, fs::path>> moves = {{oldPath, newPath}};
    const fs::path oldRelative = normalizeToProjectRelative(oldPath);
    const fs::path newRelative = normalizeToProjectRelative(newPath);
    for (const TabEntry& tab : tabs) {
        fs::path updated;
        if (remapRelativePath(oldRelative, newRelative, tab.filepath, updated) && updated != newRelative)
            moves.push_back({projectPath / tab.filepath, projectPath / updated});
    }

    for (const auto& [from, to] : moves) {
        if (CodeEditor* codeEditor = editor::getEditorHost().getCodeEditor())
            codeEditor->handleFileRename(from, to);
        if (ImageViewerWindow* imageViewer = editor::getEditorHost().getImageViewerWindow())
            imageViewer->handleFileRename(from, to);
        if (GraphEditorWindow* graphEditor = editor::getEditorHost().getGraphEditorWindow())
            graphEditor->handleFileRename(from, to);
        if (SpriteSheetWindow* spriteSheet = editor::getEditorHost().getSpriteSheetWindow())
            spriteSheet->handleFileRename(from, to);
    }
}

// Subgraph nodes name their function by path, in the graph files
void editor::Project::remapSubgraphFunctions(const fs::path& oldRelative, const fs::path& newRelative) {
    auto remap = [&](GraphDocument& graph) {
        bool changed = false;
        for (GraphNode& node : graph.nodes) {
            auto file = node.settings.find("file");
            std::string updated;
            if (node.type == "utility/subgraph" && file != node.settings.end() && remapRelativeString(oldRelative, newRelative, file->second.text, updated)) {
                file->second = GraphValue(updated);
                changed = true;
            }
        }
        return changed;
    };

    GraphEditorWindow* graphEditor = editor::getEditorHost().getGraphEditorWindow();
    std::error_code ec;
    for (auto it = fs::recursive_directory_iterator(projectPath, fs::directory_options::skip_permission_denied, ec);
            !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
        const std::string name = it->path().filename().string();
        if (name.rfind(".", 0) == 0 || (name == "build" && it->is_directory(ec))) {
            if (it->is_directory(ec))
                it.disable_recursion_pending();
            continue;
        }
        // edited graphs too, their edits may be discarded
        if (it->path().extension() != ".shader")
            continue;
        std::ifstream in(it->path(), std::ios::binary);
        std::stringstream text;
        text << in.rdbuf();
        in.close();
        GraphDocument graph;
        std::string error;
        if (!graph.read(text.str(), error) || !remap(graph))
            continue;
        std::ofstream out(it->path(), std::ios::binary | std::ios::trunc);
        out << graph.write();
    }
    if (graphEditor)
        graphEditor->remapOpenGraphs(remap);
}

void editor::Project::cleanupShaderFilePath(const std::filesystem::path& deletedPath) {
    if (projectPath.empty()) {
        return;
    }

    fs::path deletedRelative = normalizeToProjectRelative(deletedPath);
    if (deletedRelative.empty()) {
        return;
    }

    // a deleted file falls back to the built-in shader
    applyCustomShaderPathChange([&](std::string& path) -> bool {
        if (!matchesRelativeString(deletedRelative, path))
            return false;
        path.clear();
        return true;
    });
}

void editor::Project::noteSceneFile(SceneProject* sceneProject) {
    if (!sceneProject || sceneProject->filepath.empty()) {
        return;
    }
    const fs::path fullPath = getProjectPath() / sceneProject->filepath;
    std::error_code ec;
    sceneProject->fileTime = fs::last_write_time(fullPath, ec);
    sceneProject->pendingFileTime = sceneProject->fileTime;
    sceneProject->fileHash = hashFile(fullPath);
    // a save leaves nothing to ask about
    sceneProject->reload = SceneReload::NONE;
}

bool editor::Project::isSceneFileChanged(const SceneProject& sceneProject) const {
    if (sceneProject.reload != SceneReload::NONE) {
        return true;
    }
    if (sceneProject.filepath.empty() || sceneProject.fileHash.empty()) {
        return false;
    }
    const std::string hash = hashFile(getProjectPath() / sceneProject.filepath);
    return !hash.empty() && hash != sceneProject.fileHash;
}

void editor::Project::askSceneOverwrite(const SceneProject& sceneProject, std::function<void()> onYes, std::function<void()> onNo) {
    editor::getEditorHost().registerConfirmAlert(
        "Scene changed on disk",
        "'" + sceneProject.name + "' was changed outside the editor.\nSave over it and lose that change?",
        [this, askedProject = projectPath, filepath = sceneProject.filepath, onYes, onNo]() {
            // another project may be open by now
            SceneProject* scene = (projectPath == askedProject) ? getScene(findSceneByPath(filepath)) : nullptr;
            if (scene) {
                noteSceneFile(scene);
                onYes();
            } else if (onNo) {
                onNo();
            }
        },
        onNo, true
    );
}

// A file mid-write or broken is no scene to load yet
static bool readsAsScene(const fs::path& path) {
    try {
        const YAML::Node node = editor::TextEncoding::loadYamlFile(path);
        return node.IsMap() && node["scene"].IsMap();
    } catch (const std::exception&) {
        return false;
    }
}

bool editor::Project::refreshChangedSceneFiles() {
    // Play restores its scenes on stop, a reload would fight it
    if (projectPath.empty() || isAnyScenePlaying() || isAnySceneLoading() || isSceneTypeChanging()) {
        return false;
    }

    auto now = std::chrono::steady_clock::now();
    if (std::chrono::duration<double>(now - lastSceneFileCheckTime).count() >= sceneFileCheckIntervalSec) {
        lastSceneFileCheckTime = now;
        checkSceneFiles();
    }

    std::vector<uint32_t> reloads;
    for (SceneProject& sceneProject : scenes) {
        if (sceneProject.reload == SceneReload::NOW) {
            sceneProject.reload = SceneReload::NONE;
            reloads.push_back(sceneProject.id);
        }
    }
    for (uint32_t sceneId : reloads) {
        reloadSceneFromFile(sceneId);
    }

    // One question at a time, never over another dialog
    const bool asked = !editor::getEditorHost().hasOpenDialog() && askSceneReload();
    return asked || !reloads.empty();
}

void editor::Project::checkSceneFiles() {
    for (SceneProject& sceneProject : scenes) {
        const bool loaded = sceneProject.scene && (sceneProject.opened || sceneProject.expandedInline);
        const bool reopen = sceneProject.reopenTab || sceneProject.reopenInline;
        if (sceneProject.filepath.empty() || sceneProject.fileHash.empty() || !(loaded || reopen)) {
            continue;
        }
        const fs::path fullPath = getProjectPath() / sceneProject.filepath;
        std::error_code ec;
        const fs::file_time_type time = fs::last_write_time(fullPath, ec);
        if (ec || time == sceneProject.fileTime) {
            continue;
        }
        // One more check before acting, so a writer has finished
        if (time != sceneProject.pendingFileTime) {
            sceneProject.pendingFileTime = time;
            continue;
        }
        const std::string hash = hashFile(fullPath);
        if (hash.empty()) {
            continue;
        }
        sceneProject.fileTime = time;
        if (hash == sceneProject.fileHash) {
            continue;
        }
        if (!readsAsScene(fullPath)) {
            Out::warning("Scene file changed on disk but does not read as a scene: %s", FileUtils::pathToGenericUtf8(sceneProject.filepath).c_str());
            continue;
        }
        sceneProject.fileHash = hash;
        const bool unsaved = loaded && hasLocalUnsavedChanges(sceneProject.id);
        sceneProject.reload = unsaved ? SceneReload::ASK : SceneReload::NOW;
    }
}

bool editor::Project::askSceneReload() {
    for (SceneProject& sceneProject : scenes) {
        if (sceneProject.reload != SceneReload::ASK) {
            continue;
        }
        // closed since, it reads the new file when opened
        if (!sceneProject.scene || !(sceneProject.opened || sceneProject.expandedInline)) {
            sceneProject.reload = SceneReload::NONE;
            continue;
        }
        if (!hasLocalUnsavedChanges(sceneProject.id)) {
            sceneProject.reload = SceneReload::NOW;
            continue;
        }
        sceneProject.reload = SceneReload::ASKED;
        const auto answer = [this, askedProject = projectPath, filepath = sceneProject.filepath](SceneReload reload) {
            // another project may be open by now
            SceneProject* scene = (projectPath == askedProject) ? getScene(findSceneByPath(filepath)) : nullptr;
            // or saved over it
            if (scene && scene->reload == SceneReload::ASKED) {
                scene->reload = reload;
            }
        };
        editor::getEditorHost().registerConfirmAlert(
            "Scene changed on disk",
            "'" + sceneProject.name + "' was changed outside the editor and has unsaved changes here.\nReload it from disk and lose them?",
            [answer]() { answer(SceneReload::NOW); },
            [answer]() { answer(SceneReload::NONE); }, true
        );
        return true;
    }
    return false;
}

void editor::Project::reloadSceneFromFile(uint32_t sceneId) {
    SceneProject* sceneProject = getScene(sceneId);
    if (!sceneProject) {
        return;
    }
    const bool tab = sceneProject->opened || sceneProject->reopenTab;
    const bool inlineView = sceneProject->expandedInline || sceneProject->reopenInline;
    if (!tab && !inlineView) {
        return;
    }

    const fs::path filepath = sceneProject->filepath;
    const std::string oldName = sceneProject->name;
    const uint32_t wasSelected = selectedScene;

    // a stroke or preview may hold the old scene
    editor::getEditorHost().stopTransientPreviews();
    if (sceneProject->opened) {
        closeScene(sceneId, true);
    } else if (sceneProject->scene) {
        unloadChildSceneInline(sceneId);
    }

    bool loaded = !tab || loadScene(filepath, true, false, true);
    // by path, the file may hold another id
    SceneProject* reloaded = nullptr;
    for (SceneProject& scene : scenes) {
        if (scene.filepath == filepath) {
            reloaded = &scene;
        }
    }
    if (!reloaded) {
        return;
    }
    if (loaded && inlineView) {
        loaded = loadChildSceneInline(reloaded->id);
    }
    const uint32_t loadedId = reloaded->id;
    reloaded->reopenTab = tab && !reloaded->opened;
    reloaded->reopenInline = inlineView && !reloaded->expandedInline;

    if (wasSelected != sceneId && getScene(wasSelected)) {
        setSelectedSceneId(wasSelected);
    } else if (wasSelected == sceneId && !reloaded->opened) {
        // A closed scene cannot stay selected
        uint32_t next = NULL_PROJECT_SCENE;
        for (const SceneProject& other : scenes) {
            if (other.opened && other.scene) {
                next = other.id;
                break;
            }
        }
        setSelectedSceneId(next);
        // with its window in front
        editor::getEditorHost().requestScenePlayFocus(next);
    }

    if (loadedId != sceneId) {
        Out::warning("Scene '%s' has a new id in its file, references to the old id may need to be set again.", reloaded->name.c_str());
        unlinkAllMaterialFiles(sceneId);
        if (startSceneId == sceneId) {
            startSceneId = loadedId;
        }
        if (loadingSettings.sceneId == sceneId) {
            loadingSettings.sceneId = loadedId;
        }
    }
    if (!loaded) {
        return;
    }

    // its generated source is made again, as a missing one
    generator.clearSceneSource(sceneId, oldName, getProjectInternalPath());
    generator.clearSceneSource(loadedId, reloaded->name, getProjectInternalPath());
    generatedSourcesDirty.store(true);
    Out::info("Scene reloaded, its file changed on disk: %s", FileUtils::pathToGenericUtf8(filepath).c_str());
}

void editor::Project::refreshLinkedMaterials(bool force) {
    if (materialFileLinks.empty()) {
        return;
    }

    // Throttle: only check every materialRefreshIntervalSec seconds
    auto now = std::chrono::steady_clock::now();
    double elapsed = std::chrono::duration<double>(now - lastMaterialRefreshTime).count();
    if (!force && elapsed < materialRefreshIntervalSec) {
        return;
    }
    lastMaterialRefreshTime = now;

    if (projectPath.empty() || !fs::exists(projectPath)) {
        materialFileLinks.clear();
        return;
    }

    // Collect changed files and stale entries
    struct ChangedFile {
        std::string filePath;
        Material updatedMaterial;
    };
    std::unordered_map<std::string, ChangedFile> changedFiles;
    std::vector<MaterialLinkKey> staleKeys;

    for (auto& [key, linkEntry] : materialFileLinks) {
        uint32_t keySceneId = std::get<0>(key);
        Entity keyEntity = std::get<1>(key);
        unsigned int keySubmeshIndex = std::get<2>(key);

        // Find the scene
        SceneProject* sceneProject = nullptr;
        for (auto& sp : scenes) {
            if (sp.id == keySceneId) {
                sceneProject = &sp;
                break;
            }
        }
        if (!sceneProject || !sceneProject->scene) {
            staleKeys.push_back(key);
            continue;
        }

        MeshComponent* mesh = sceneProject->scene->findComponent<MeshComponent>(keyEntity);
        if (!mesh || keySubmeshIndex >= mesh->numSubmeshes) {
            staleKeys.push_back(key);
            continue;
        }

        // If the material name no longer matches the linked file (e.g. after undo), remove the link
        std::string currentName = fs::path(mesh->submeshes[keySubmeshIndex].material.name).lexically_normal().generic_string();
        if (currentName != linkEntry.filePath) {
            staleKeys.push_back(key);
            continue;
        }

        fs::path absolutePath = projectPath / linkEntry.filePath;
        std::error_code ec;
        linkEntry.missing = !fs::exists(absolutePath, ec);
        if (linkEntry.missing) {
            continue;
        }

        auto writeTime = fs::last_write_time(absolutePath, ec);
        if (ec) {
            continue;
        }

        if (writeTime != linkEntry.lastWriteTime) {
            linkEntry.lastWriteTime = writeTime;

            // Only load the file once per unique path
            if (changedFiles.find(linkEntry.filePath) == changedFiles.end()) {
                try {
                    YAML::Node materialNode = TextEncoding::loadYamlFile(absolutePath);
                    Material updatedMaterial = Stream::decodeMaterial(materialNode);
                    updatedMaterial.name = linkEntry.filePath;
                    changedFiles[linkEntry.filePath] = {linkEntry.filePath, updatedMaterial};
                } catch (const std::exception& e) {
                    Out::error("Error reloading linked material file '%s': %s", absolutePath.string().c_str(), e.what());
                }
            }
        }
    }

    // Remove stale entries
    for (const auto& key : staleKeys) {
        materialFileLinks.erase(key);
    }

    // Apply changes
    for (auto& [key, linkEntry] : materialFileLinks) {
        uint32_t keySceneId = std::get<0>(key);
        Entity keyEntity = std::get<1>(key);
        unsigned int keySubmeshIndex = std::get<2>(key);

        auto changedIt = changedFiles.find(linkEntry.filePath);
        if (changedIt == changedFiles.end()) {
            continue;
        }

        SceneProject* sceneProject = nullptr;
        for (auto& sp : scenes) {
            if (sp.id == keySceneId) {
                sceneProject = &sp;
                break;
            }
        }
        if (!sceneProject || !sceneProject->scene) {
            continue;
        }

        MeshComponent* mesh = sceneProject->scene->findComponent<MeshComponent>(keyEntity);
        if (!mesh || keySubmeshIndex >= mesh->numSubmeshes) {
            continue;
        }

        const Material& updatedMaterial = changedIt->second.updatedMaterial;
        if (mesh->submeshes[keySubmeshIndex].material != updatedMaterial) {
            mesh->submeshes[keySubmeshIndex].material = updatedMaterial;
            mesh->submeshes[keySubmeshIndex].needUpdateTexture = true;
            Catalog::updateSpriteBatch(sceneProject->scene, keyEntity);
            sceneProject->needUpdateRender = true;
            sceneProject->isModified = true;
        }
    }
}

// Imports an FBX when its .glb is missing or stale, or always when forced; without canReplace only
// a missing one is created. False when there is no .glb to load.
static bool importFbx(const fs::path& fbxPath, const fs::path& glbPath, const fs::path& assetsRoot, bool force, bool canReplace, bool& written) {
    written = false;
    const std::string fbxName = editor::FileUtils::pathToUtf8(fbxPath.filename());

    const editor::FbxImporter::State state = editor::FbxImporter::getState(fbxPath, glbPath, assetsRoot);
    if (state == editor::FbxImporter::State::UpToDate && !force) {
        return true;
    }
    if (!canReplace && state != editor::FbxImporter::State::Missing) {
        if (force) {
            editor::Out::warning("Cannot reimport %s while a project export is running", fbxName.c_str());
        }
        return true;
    }

    editor::Out::info("Importing %s", fbxName.c_str());
    const editor::FbxImporter::Result result = editor::FbxImporter::import(fbxPath, glbPath, assetsRoot, force);
    for (const std::string& warning : result.warnings) {
        editor::Out::warning("%s: %s", fbxName.c_str(), warning.c_str());
    }
    if (!result.success) {
        editor::Out::error("Cannot import %s: %s", fbxName.c_str(), result.error.c_str());
        // A stale import still loads
        return state != editor::FbxImporter::State::Missing;
    }
    written = true;
    return true;
}

fs::path editor::Project::getImportedModelPath(const fs::path& fbxPath) const {
    return FileUtils::pathFromUtf8(MeshSystem::getImportedModelPath(FileUtils::pathToUtf8(fbxPath)));
}

bool editor::Project::importFbxModel(const fs::path& fbxPath, bool force) {
    // The import mirrors the assets directory
    if (!isInsideAssetsPath(fbxPath)) {
        Out::error("Cannot import %s: it is outside the project assets", FileUtils::pathToUtf8(fbxPath.filename()).c_str());
        return false;
    }
    std::lock_guard<std::mutex> callLock(fbxImportCallMutex);
    bool exported;
    {
        std::lock_guard<std::mutex> lock(fbxImportMutex);
        exported = exportedImports.count(fbxPath.lexically_normal()) > 0;
    }
    bool written = false;
    const bool loadable = importFbx(fbxPath, getImportedModelPath(fbxPath), getAssetsPath(), force, !exported, written);
    if (written) {
        queueModelReload(fbxPath);
    }
    return loadable;
}

bool editor::Project::prepareModelFile(const std::string& modelPath) {
    return !FbxImporter::isFbxFile(modelPath) || importFbxModel(resolveAssetPath(FileUtils::pathFromUtf8(modelPath)));
}

std::map<std::string, editor::Project::ModelFile> editor::Project::collectModelFiles() const {
    std::set<std::string> filenames = ModelPool::getIds();
    // one that failed to load is in no pool, and loads once its file is there or mended
    for (const SceneProject& sceneProject : scenes) {
        if (!sceneProject.scene) {
            continue;
        }
        auto models = sceneProject.scene->getComponentArray<ModelComponent>();
        for (size_t i = 0; i < models->size(); i++) {
            const ModelComponent& model = models->getComponentFromIndex(i);
            if (!model.filename.empty() && !model.needUpdateModel && !model.gltfModel && !model.objModel) {
                filenames.insert(MeshSystem::getModelFilenameKey(model.filename));
            }
        }
    }

    std::map<std::string, ModelFile> models;
    for (const std::string& filename : filenames) {
        if (FbxImporter::isFbxFile(filename)) {
            continue;
        }
        std::shared_ptr<const void> model = ModelPool::getGLTF(filename);
        if (!model) {
            model = ModelPool::getObj(filename);
        }
        auto known = modelFiles.find(filename);
        if (known != modelFiles.end() && known->second.model.lock() == model) {
            models[filename] = known->second;
            continue;
        }
        ModelFile& file = models[filename];
        file.model = model;
        for (const std::string& path : MeshSystem::getModelSourceFiles(filename)) {
            file.hashes.emplace(path, "");
        }
    }
    return models;
}

void editor::Project::checkModelFiles(std::map<std::string, ModelFile>& models, bool now) {
    for (auto& [filename, file] : models) {
        std::map<std::string, std::string> hashes = file.hashes;
        bool writing = false;
        for (auto& [path, hash] : hashes) {
            const fs::path source = FileUtils::pathFromUtf8(path);
            std::error_code ec;
            const fs::file_time_type time = fs::last_write_time(source, ec);
            if (file.known && !now && !ec && FileUtils::isBeingWritten(time)) {
                writing = true;
                break;
            }
            hash = hashFile(source);
        }

        if (!file.known) {
            file.known = true;
            file.hashes = std::move(hashes);
            continue;
        }
        if (writing || hashes == file.hashes) {
            continue;
        }
        // gone, or being replaced
        if (hashes[filename].empty()) {
            file.broken = false;
            continue;
        }

        std::vector<std::string> sources;
        auto swap = MeshSystem::parseModelFile(filename, &sources);
        file.broken = !swap;
        // a broken file keeps the model, or the change before it
        if (swap) {
            file.swap = std::move(swap);
            file.hashes.clear();
            for (const std::string& path : sources) {
                auto read = hashes.find(path);
                file.hashes[path] = read != hashes.end() ? read->second : hashFile(FileUtils::pathFromUtf8(path));
            }
        } else {
            file.hashes = std::move(hashes);
        }
    }
}

void editor::Project::takeModelFileScan(ModelFileScan&& scan) {
    for (const auto& [fbxPath, failure] : scan.failedImports) {
        failedFbxImports[fbxPath] = failure;
    }
    modelFiles = std::move(scan.models);
    for (const auto& [filename, file] : modelFiles) {
        if (file.swap) {
            queueModelReload(FileUtils::pathFromUtf8(filename));
        }
    }
}

void editor::Project::checkModelFilesNow() {
    if (modelFileScan.valid()) {
        takeModelFileScan(modelFileScan.get());
    }
    ModelFileScan scan;
    scan.models = collectModelFiles();
    checkModelFiles(scan.models, true);
    takeModelFileScan(std::move(scan));
}

void editor::Project::queueModelReload(const fs::path& modelPath) {
    std::lock_guard<std::mutex> lock(fbxImportMutex);
    modelReloads.insert(modelPath.lexically_normal());
}

bool editor::Project::reloadModelFile(const fs::path& modelPath, bool synchronous) {
    const std::string filename = FileUtils::pathToUtf8(modelPath);
    const std::string key = MeshSystem::getModelFilenameKey(filename);
    const bool fbx = FbxImporter::isFbxFile(modelPath);
    const fs::path glbPath = getImportedModelPath(modelPath);
    // an FBX has no entry, the loads read its import
    auto changed = modelFiles.find(key);
    if (!fbx && (changed == modelFiles.end() || !changed->second.swap)) {
        return true;
    }

    // A parsed model of another file or import reloads to keep its part arrangement, unloaded ones read the
    // new file anyway. A load in flight would put the old file back in the pool, so the reload waits.
    std::vector<std::pair<SceneProject*, std::vector<Entity>>> reloads;
    for (SceneProject& sceneProject : scenes) {
        if (!sceneProject.scene) {
            continue;
        }
        std::shared_ptr<MeshSystem> meshSystem = sceneProject.scene->getSystem<MeshSystem>();
        const std::unordered_set<Entity> sceneEntities(sceneProject.entities.begin(), sceneProject.entities.end());
        std::vector<Entity> users;
        auto models = sceneProject.scene->getComponentArray<ModelComponent>();
        for (size_t i = 0; i < models->size(); i++) {
            const ModelComponent& model = models->getComponentFromIndex(i);
            const Entity entity = models->getEntity(i);
            if (model.filename.empty() || MeshSystem::getModelFilenameKey(model.filename) != key) {
                continue;
            }
            if (meshSystem->isAsyncModelLoadPending(entity, model.filename)) {
                return false;
            }
            const bool outdated = fbx ? model.gltfModel && !FbxImporter::isCurrentImport(*model.gltfModel, glbPath)
                                      : model.gltfModel || model.objModel;
            if (outdated && sceneEntities.count(entity)) {
                users.push_back(entity);
            }
        }
        reloads.emplace_back(&sceneProject, users);
    }

    std::shared_ptr<void> swapped; // destroying the old models drops an unused one from the pool
    if (fbx) {
        MeshSystem::invalidateModelFile(filename);
    } else {
        // known by the hashes it was read with, so a change made since is found
        swapped = changed->second.swap();
        changed->second.model = swapped;
        changed->second.swap = nullptr;
    }
    const bool wasAsync = Engine::isAsyncLoading();
    if (synchronous) {
        Engine::setAsyncLoading(false);
    }
    const auto movedBundleParts = std::make_shared<ModelLoadCmd::BundleParts>();
    for (const auto& [sceneProject, users] : reloads) {
        std::shared_ptr<MeshSystem> meshSystem = sceneProject->scene->getSystem<MeshSystem>();
        meshSystem->reloadFoliageMesh(filename);
        meshSystem->retryFailedModelLoads(filename);
        sceneProject->needUpdateRender = true;

        for (Entity entity : users) {
            const ModelComponent& model = sceneProject->scene->getComponent<ModelComponent>(entity);
            ModelLoadCmd* reload = new ModelLoadCmd(this, sceneProject->id, entity, model.filename, model.mergeStaticMeshes);
            reload->setMovedBundleParts(movedBundleParts);
            CommandHandle::get(sceneProject->id)->addCommandNoMerge(reload);
        }
    }
    Engine::setAsyncLoading(wasAsync);
    // one drawn since the change may show the old model
    if (ResourcesWindow* resources = editor::getEditorHost().getResourcesWindow()) {
        resources->requestThumbnailGeneration(modelPath, true);
    }
    // an idle loop draws only when asked
    editor::getEditorHost().requestFrame();
    return true;
}

fs::path editor::Project::applyModelReloads(bool synchronous) {
    std::set<fs::path> reloads;
    {
        std::lock_guard<std::mutex> lock(fbxImportMutex);
        reloads.swap(modelReloads);
    }
    fs::path waiting;
    for (const fs::path& modelPath : reloads) {
        if (!reloadModelFile(modelPath, synchronous)) {
            queueModelReload(modelPath);
            waiting = modelPath;
        }
    }
    return waiting;
}

bool editor::Project::importFbxModels() {
    bool loadable = true;
    std::error_code ec;
    for (fs::recursive_directory_iterator it(getAssetsPath(), fs::directory_options::skip_permission_denied, ec), end;
         !ec && it != end; it.increment(ec)) {
        if (!FileUtils::isNarrowPath(it->path())) {
            continue;
        }
        // Hidden and build directories hold no assets
        const std::string name = it->path().filename().string();
        if (it->is_directory(ec) && (name.empty() || name[0] == '.' || name == "build")) {
            it.disable_recursion_pending();
            continue;
        }
        if (FbxImporter::isFbxFile(it->path()) && it->is_regular_file(ec) && !importFbxModel(it->path())) {
            loadable = false;
        }
    }
    return loadable;
}

bool editor::Project::areFbxImportsPaused() const {
    return fbxImportsPaused;
}

void editor::Project::setFbxImportsPaused(bool paused) {
    fbxImportsPaused = paused;
    if (!paused) {
        std::lock_guard<std::mutex> lock(fbxImportMutex);
        exportedImports.clear();
    }
}

bool editor::Project::flushModelReloads(std::string& error) {
    if (isAnyModelLoading()) {
        error = "Cannot export: a model is still loading. Export again once it finishes.";
        return false;
    }
    checkModelFilesNow();
    for (const auto& [filename, file] : modelFiles) {
        if (file.broken) {
            error = "Cannot export: " + FileUtils::pathToUtf8(FileUtils::pathFromUtf8(filename).filename()) + " cannot be read";
            return false;
        }
    }
    // An import started before the pause queues its reload when it returns
    {
        std::lock_guard<std::mutex> callLock(fbxImportCallMutex);
    }

    const fs::path waiting = applyModelReloads(true);
    if (!waiting.empty()) {
        error = "Cannot export: " + FileUtils::pathToUtf8(waiting.filename()) + " is still loading. Export again once it finishes.";
        return false;
    }
    return true;
}

std::map<fs::path, std::vector<const editor::SceneProject*>> editor::Project::collectSceneModelFiles() const {
    auto fbxPathOf = [this](const std::string& filename) -> fs::path {
        return FbxImporter::isFbxFile(filename) ? resolveAssetPath(FileUtils::pathFromUtf8(filename)).lexically_normal() : fs::path();
    };

    std::map<fs::path, std::vector<const SceneProject*>> files;
    for (const SceneProject& sceneProject : scenes) {
        if (!sceneProject.scene) {
            continue;
        }
        const std::unordered_set<Entity> sceneEntities(sceneProject.entities.begin(), sceneProject.entities.end());
        auto models = sceneProject.scene->getComponentArray<ModelComponent>();
        for (size_t i = 0; i < models->size(); i++) {
            const ModelComponent& model = models->getComponentFromIndex(i);
            const fs::path fbxPath = fbxPathOf(model.filename);
            if (fbxPath.empty() || !sceneEntities.count(models->getEntity(i))) {
                continue;
            }
            std::vector<const SceneProject*>& unloadedScenes = files[fbxPath];
            if (!model.gltfModel && (unloadedScenes.empty() || unloadedScenes.back() != &sceneProject)) {
                unloadedScenes.push_back(&sceneProject);
            }
        }
        // Foliage saves no model parts, so it never needs a reload
        auto terrains = sceneProject.scene->getComponentArray<TerrainComponent>();
        for (size_t i = 0; i < terrains->size(); i++) {
            for (const TerrainFoliageLayer& layer : terrains->getComponentFromIndex(i).foliageLayers) {
                const fs::path fbxPath = fbxPathOf(layer.meshPath);
                if (!fbxPath.empty()) {
                    files[fbxPath];
                }
            }
        }
    }
    return files;
}

// Records which import the saved parts of each FBX model come from, so an export can check
// a scene it cannot reload against the current FBX
void editor::Project::updateSceneImports(SceneProject* sceneProject) {
    const std::unordered_set<Entity> sceneEntities(sceneProject->entities.begin(), sceneProject->entities.end());
    // FBX -> the import its models were loaded from, empty when one is not loaded or they differ
    std::map<std::string, std::string> loaded;
    auto models = sceneProject->scene->getComponentArray<ModelComponent>();
    for (size_t i = 0; i < models->size(); i++) {
        const ModelComponent& model = models->getComponentFromIndex(i);
        if (!FbxImporter::isFbxFile(model.filename) || !sceneEntities.count(models->getEntity(i))) {
            continue;
        }
        const std::string key = normalizeToAssetsRelative(resolveAssetPath(FileUtils::pathFromUtf8(model.filename))).generic_string();
        const std::string id = model.gltfModel ? FbxImporter::getImportId(*model.gltfModel) : std::string();
        auto it = loaded.emplace(key, id).first;
        if (it->second != id) {
            it->second.clear();
        }
    }

    std::map<std::string, std::string> imports;
    for (const auto& [key, id] : loaded) {
        auto saved = sceneProject->imports.find(key);
        if (!id.empty()) {
            imports[key] = id;
        } else if (saved != sceneProject->imports.end()) {
            imports[key] = saved->second;
        }
    }
    sceneProject->imports = std::move(imports);
}

bool editor::Project::prepareFbxModelsForExport(std::string& error, std::map<std::string, std::string>& sceneModels) {
    const fs::path assetsRoot = getAssetsPath();
    auto files = collectSceneModelFiles();
    // the bundles' factories keep model parts too
    for (const auto& [bundlePath, bundle] : entityBundles) {
        if (!bundle.registry) {
            continue;
        }
        auto models = bundle.registry->getComponentArray<ModelComponent>();
        for (size_t i = 0; i < models->size(); i++) {
            const std::string& filename = models->getComponentFromIndex(i).filename;
            if (FbxImporter::isFbxFile(filename)) {
                files[resolveAssetPath(FileUtils::pathFromUtf8(filename)).lexically_normal()];
            }
        }
        auto terrains = bundle.registry->getComponentArray<TerrainComponent>();
        for (size_t i = 0; i < terrains->size(); i++) {
            for (const TerrainFoliageLayer& layer : terrains->getComponentFromIndex(i).foliageLayers) {
                if (FbxImporter::isFbxFile(layer.meshPath)) {
                    files[resolveAssetPath(FileUtils::pathFromUtf8(layer.meshPath)).lexically_normal()];
                }
            }
        }
    }
    {
        std::lock_guard<std::mutex> lock(fbxImportMutex);
        for (const auto& entry : files) {
            exportedImports.insert(entry.first);
        }
    }

    for (const auto& [fbxPath, unloadedScenes] : files) {
        const std::string key = normalizeToAssetsRelative(fbxPath).generic_string();
        const std::string fbxName = FileUtils::pathToUtf8(fbxPath.filename());
        std::error_code ec;
        if (!fs::is_regular_file(fbxPath, ec)) {
            error = "Cannot export: " + key + " is missing";
            return false;
        }

        // A scene that cannot reload keeps the model parts saved with it, which must come from this FBX
        const std::string sourceId = FbxImporter::getSourceId(fbxPath);
        // by the path it ships under, which a link does not change
        sceneModels[FileUtils::pathToGenericUtf8(fbxPath.lexically_relative(assetsRoot.lexically_normal()))] = sourceId;
        std::string outdatedScenes;
        for (const SceneProject* sceneProject : unloadedScenes) {
            auto saved = sceneProject->imports.find(key);
            if (saved == sceneProject->imports.end() || saved->second != sourceId) {
                outdatedScenes += (outdatedScenes.empty() ? "" : ", ") + sceneProject->name;
            }
        }
        if (!outdatedScenes.empty()) {
            error = "Cannot export: " + fbxName + " changed after these scenes were saved: " + outdatedScenes +
                ". Open them in the editor so their models reload, save them, then export again.";
            return false;
        }

        const fs::path glbPath = getImportedModelPath(fbxPath);
        if (FbxImporter::getState(fbxPath, glbPath, assetsRoot) != FbxImporter::State::UpToDate) {
            bool written = false;
            importFbx(fbxPath, glbPath, assetsRoot, false, true, written);
            if (!written) {
                error = "Cannot export: " + fbxName + " could not be imported";
                return false;
            }
            if (!reloadModelFile(fbxPath, true)) {
                queueModelReload(fbxPath);
                error = "Cannot export: " + fbxName + " is still loading. Export again once it finishes.";
                return false;
            }
        }
        for (const fs::path& missing : FbxImporter::findMissingLinkedFiles(fbxPath, glbPath)) {
            Out::warning("%s uses %s, which is missing, so it is exported without that texture",
                fbxName.c_str(), FileUtils::pathToUtf8(missing.filename()).c_str());
        }
    }
    return true;
}

void editor::Project::refreshModelFiles() {
    if (modelFileScan.valid() && modelFileScan.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
        takeModelFileScan(modelFileScan.get());
    }

    // A playing scene would restore its snapshot over the reload on Stop
    if (fbxImportsPaused || isAnyScenePlaying()) {
        return;
    }

    const bool waiting = !applyModelReloads(false).empty();

    const auto now = std::chrono::steady_clock::now();
    if (waiting || modelFileScan.valid() || projectPath.empty() ||
        std::chrono::duration<double>(now - lastModelFileCheck).count() < modelFileCheckIntervalSec) {
        return;
    }
    lastModelFileCheck = now;

    // FBX -> its .glb
    std::map<fs::path, fs::path> files;
    for (const auto& entry : collectSceneModelFiles()) {
        files[entry.first] = getImportedModelPath(entry.first);
    }
    std::map<std::string, ModelFile> models = collectModelFiles();
    if (files.empty() && models.empty()) {
        return;
    }

    // Hashing and converting can take seconds, so the check runs off the main thread
    modelFileScan = std::async(std::launch::async,
        [this, files, models, assetsRoot = getAssetsPath(), known = failedFbxImports]() {
            ModelFileScan scan;
            scan.models = models;
            checkModelFiles(scan.models, false);
            for (const auto& [fbxPath, glbPath] : files) {
                std::error_code ec;
                FbxImportFailure stamp;
                stamp.size = fs::file_size(fbxPath, ec);
                if (ec) {
                    continue;
                }
                stamp.time = fs::last_write_time(fbxPath, ec);
                // A failed file is retried once it changes again
                auto failed = known.find(fbxPath);
                if (failed != known.end() && failed->second.size == stamp.size && failed->second.time == stamp.time) {
                    continue;
                }
                // A missing .glb (a fresh clone, or a cleared cache) is built like a changed one
                const FbxImporter::State state = FbxImporter::getState(fbxPath, glbPath, assetsRoot);
                if (state == FbxImporter::State::UpToDate) {
                    continue;
                }
                bool written = false;
                importFbx(fbxPath, glbPath, assetsRoot, false, true, written);
                if (written) {
                    queueModelReload(fbxPath);
                } else {
                    scan.failedImports[fbxPath] = stamp;
                }
            }
            return scan;
        });
}

fs::path editor::Project::getPackedSheetPath(const std::string& sheetPath) const {
    return getImportPath() / FileUtils::pathFromUtf8(SpriteSheet::getImagePath(sheetPath));
}

const editor::PackedSheet* editor::Project::getPackedSheet(const std::string& sheetPath) {
    if (!sheetImports.count(sheetPath)) {
        importSpriteSheet(sheetPath);
    }
    auto it = sheetImports.find(sheetPath);
    return it != sheetImports.end() && it->second.packed.width > 0 ? &it->second.packed : nullptr;
}

uint64_t editor::Project::getSheetGeneration(const std::string& sheetPath) const {
    auto it = sheetImports.find(sheetPath);
    return it != sheetImports.end() ? it->second.generation : 0;
}

std::string editor::Project::getTextureAssetPath(const std::string& assetPath) {
    if (!SpriteSheet::isSheetFile(assetPath)) {
        return assetPath;
    }
    // the image has to be there for the texture to load
    getPackedSheet(assetPath);
    return SpriteSheet::getImagePath(assetPath);
}

bool editor::Project::importSpriteSheet(const std::string& sheetPath, bool force) {
    // the import mirrors the assets
    const fs::path relative = FileUtils::pathFromUtf8(sheetPath);
    const fs::path sheetFile = resolveAssetPath(relative);
    std::error_code ec;
    if (!Util::isSafeRelativePath(relative) || !fs::is_regular_file(sheetFile, ec)) {
        return false;
    }

    SpriteSheetImporter::Result result;
    {
        std::lock_guard<std::mutex> lock(sheetImportMutex);
        result = SpriteSheetImporter::import(sheetFile, getPackedSheetPath(sheetPath), getAssetsPath(), force, packsPowerOfTwo());
    }
    applySheetImport(sheetPath, result);
    return result.success;
}

bool editor::Project::packsPowerOfTwo() const {
    return textureStrategy != TextureStrategy::NONE;
}

std::map<std::string, editor::SpriteSheetImporter::Result> editor::Project::packSpriteSheets(const fs::path& assetsRoot,
        const fs::path& importRoot, const std::map<std::string, std::string>& known, bool all, bool powerOfTwo) {
    std::vector<std::string> sheets;
    if (all) {
        sheets = SpriteSheet::findAll(assetsRoot);
    } else {
        for (const auto& [sheetPath, sourceId] : known) {
            sheets.push_back(sheetPath);
        }
    }

    std::map<std::string, SpriteSheetImporter::Result> results;
    for (const std::string& sheetPath : sheets) {
        const fs::path path = assetsRoot / FileUtils::pathFromUtf8(sheetPath);
        auto it = known.find(sheetPath);
        if (it != known.end() && SpriteSheetImporter::getSourceId(path, assetsRoot, powerOfTwo) == it->second) {
            continue;
        }
        std::lock_guard<std::mutex> lock(sheetImportMutex);
        results[sheetPath] = SpriteSheetImporter::import(path,
            importRoot / FileUtils::pathFromUtf8(SpriteSheet::getImagePath(sheetPath)), assetsRoot, false, powerOfTwo);
    }
    return results;
}

void editor::Project::applySheetImport(const std::string& sheetPath, const SpriteSheetImporter::Result& result) {
    for (const std::string& warning : result.warnings) {
        Out::warning("%s: %s", sheetPath.c_str(), warning.c_str());
    }
    if (!result.success) {
        Out::error("Cannot pack %s: %s", sheetPath.c_str(), result.error.c_str());
    }

    SheetImport& sheet = sheetImports[sheetPath];
    // sprites keep the last packing that worked
    if (sheet.packed.width > 0) {
        sheet.previousWidth = sheet.packed.width;
        sheet.previousHeight = sheet.packed.height;
    }
    sheet.packed = result.packed;
    sheet.generation = ++sheetGeneration;
    // the sprites take the new frames at once
    lastSheetCheck = {};

    if (result.written) {
        reloadTextureFile(SpriteSheet::getImagePath(sheetPath));
        if (ResourcesWindow* resources = editor::getEditorHost().getResourcesWindow()) {
            resources->notifyResourceFileChanged(resolveAssetPath(FileUtils::pathFromUtf8(sheetPath)));
        }
    }
}

void editor::Project::applySpriteSheets(const std::map<std::string, SpriteSheetImporter::Result>& results) {
    for (const auto& [sheetPath, result] : results) {
        auto it = sheetImports.find(sheetPath);
        if (result.written || it == sheetImports.end() || it->second.packed.sourceId != result.packed.sourceId) {
            applySheetImport(sheetPath, result);
        }
    }
    syncSheetSprites();
}

// Invalidate every decode of this file. TexturePool also covers its sampler variants.
static void invalidateTextureFile(const std::string& path) {
    for (bool heightMap : {false, true}) {
        for (TextureAlphaBorder border : {TextureAlphaBorder::AUTO, TextureAlphaBorder::FIX}) {
            Texture texture;
            texture.setHeightMapMode(heightMap);
            texture.setAlphaBorder(border);
            texture.setPath(path);
            TextureDataPool::invalidate(texture.getId());
            TexturePool::invalidate(texture.getId());
        }
    }
}

// the folders of the imports the last file left
static void removeEmptyFolders(fs::path folder, const fs::path& importRoot) {
    std::error_code ec;
    while (folder != importRoot && !folder.lexically_relative(importRoot).empty() &&
            *folder.lexically_relative(importRoot).begin() != ".." && fs::is_empty(folder, ec) && !ec) {
        fs::remove(folder, ec);
        folder = folder.parent_path();
    }
}

void editor::Project::repackSpriteSheets() {
    // a scan running packs into the old layout
    if (sheetImportScan.valid()) {
        sheetImportScan.wait();
    }
    sheetImportScan = {};
    std::vector<std::string> previous;
    for (const auto& [sheetPath, sheet] : sheetImports) {
        previous.push_back(sheetPath);
    }
    sheetImports.clear();
    sheetScanBase.clear();
    applySpriteSheets(packSpriteSheets(getAssetsPath(), getImportPath(), {}, true, packsPowerOfTwo()));

    // what the old layout left in the imports
    std::error_code ec;
    for (const std::string& sheetPath : previous) {
        if (!sheetImports.count(sheetPath)) {
            for (const fs::path& file : SpriteSheetImporter::getFiles(getPackedSheetPath(sheetPath))) {
                fs::remove(file, ec);
            }
            removeEmptyFolders(getPackedSheetPath(sheetPath).parent_path(), getImportPath());
        }
    }
}

void editor::Project::reloadTextureFile(const std::string& path) {
    invalidateTextureFile(path);

    // a texture set again loads the file anew
    const auto reload = [&](std::string& assetPath) { return assetPath == path; };
    forEachLoadedScene([&](SceneProject& sceneProject) {
        if (visitAssetPathsInRegistry(sceneProject.scene, reload)) {
            sceneProject.scene->getSystem<RenderSystem>()->needReloadTerrainLayers(path);
            sceneProject.needUpdateRender = true;
        }
    });
    for (auto& [bundlePath, bundle] : entityBundles) {
        if (bundle.registry) {
            visitAssetPathsInRegistry(bundle.registry.get(), reload);
        }
    }
}

// the frame shown, by its region and texture rect
static int findShownFrame(const SpriteComponent& sprite, Rect shown, float sheetWidth, float sheetHeight) {
    if (shown.getWidth() < 0.0f) {
        shown = Rect(shown.getX() + shown.getWidth(), shown.getY(), -shown.getWidth(), shown.getHeight());
    }
    if (shown.getHeight() < 0.0f) {
        shown = Rect(shown.getX(), shown.getY() + shown.getHeight(), shown.getWidth(), -shown.getHeight());
    }
    if (shown.getWidth() <= 0.0f || shown.getHeight() <= 0.0f) {
        return -1;
    }

    float extent = 0.0f;
    for (unsigned int i = 0; i < sprite.numFramesRect; i++) {
        extent = std::max(extent, sprite.framesRect[i].rect.getX() + sprite.framesRect[i].rect.getWidth());
    }

    int found = -1;
    float foundWidth = 0.0f;
    for (unsigned int i = 0; i < sprite.numFramesRect; i++) {
        const SpriteFrameData& frame = sprite.framesRect[i];
        const Rect& rect = frame.rect;
        if (frame.region != sprite.frameRegion || rect.isNormalized()) {
            continue;
        }
        const float width = sheetWidth > 0.0f ? sheetWidth : rect.getWidth() / shown.getWidth();
        const float height = sheetHeight > 0.0f ? sheetHeight : rect.getHeight() / shown.getHeight();
        if (std::fabs(shown.getX() * width - rect.getX()) >= 0.5f || std::fabs(shown.getY() * height - rect.getY()) >= 0.5f ||
                std::fabs(shown.getWidth() * width - rect.getWidth()) >= 0.5f ||
                std::fabs(shown.getHeight() * height - rect.getHeight()) >= 0.5f || width < extent - 0.5f) {
            continue;
        }
        if (found < 0 || width < foundWidth) {
            found = static_cast<int>(i);
            foundWidth = width;
        }
    }
    return found;
}

bool editor::Project::syncSheetSprites(EntityRegistry* registry) {
    bool changed = false;

    auto sprites = registry->getComponentArray<SpriteComponent>();
    for (size_t i = 0; i < sprites->size(); i++) {
        MeshComponent* mesh = registry->findComponent<MeshComponent>(sprites->getEntity(i));
        if (!mesh || mesh->numSubmeshes == 0) {
            continue;
        }
        Submesh& submesh = mesh->submeshes[0];
        const std::string sheetPath = SpriteSheet::getSheetPath(submesh.material.baseColorTexture.getPath());
        const PackedSheet* packed = sheetPath.empty() ? nullptr : getPackedSheet(sheetPath);
        if (!packed) {
            continue;
        }

        SpriteComponent& sprite = sprites->getComponentFromIndex(i);
        const SheetImport& sheet = sheetImports[sheetPath];
        int shown = findShownFrame(sprite, submesh.textureRect, (float)sheet.previousWidth, (float)sheet.previousHeight);
        if (shown < 0) {
            shown = findShownFrame(sprite, submesh.textureRect, 0.0f, 0.0f);
        }

        bool spriteChanged = false;
        for (unsigned int f = 0; f < sprite.numFramesRect; f++) {
            SpriteFrameData& frame = sprite.framesRect[f];
            const SheetFrame* source = packed->findFrame(frame.name);
            // a frame that left the sheet keeps what it had
            if (!source) {
                continue;
            }

            if (static_cast<int>(f) == shown) {
                Rect textureRect(source->rect.getX() / packed->width, source->rect.getY() / packed->height,
                                 source->rect.getWidth() / packed->width, source->rect.getHeight() / packed->height);
                // mirrored stays mirrored
                if (submesh.textureRect.getWidth() < 0.0f) {
                    textureRect = Rect(textureRect.getX() + textureRect.getWidth(), textureRect.getY(), -textureRect.getWidth(), textureRect.getHeight());
                }
                if (submesh.textureRect.getHeight() < 0.0f) {
                    textureRect = Rect(textureRect.getX(), textureRect.getY() + textureRect.getHeight(), textureRect.getWidth(), -textureRect.getHeight());
                }
                // a frame of another size keeps the sprite's scale
                const float oldWidth = frame.region.getWidth() > 0.0f ? frame.rect.getWidth() / frame.region.getWidth() : 0.0f;
                const float oldHeight = frame.region.getHeight() > 0.0f ? frame.rect.getHeight() / frame.region.getHeight() : 0.0f;
                if (oldWidth >= 1.0f && oldHeight >= 1.0f && (std::fabs(oldWidth - source->width) >= 0.5f || std::fabs(oldHeight - source->height) >= 0.5f)) {
                    // zero is the size of the texture
                    if (sprite.width > 0) {
                        sprite.width = std::max(1u, (unsigned int)std::lround(sprite.width * source->width / oldWidth));
                    }
                    if (sprite.height > 0) {
                        sprite.height = std::max(1u, (unsigned int)std::lround(sprite.height * source->height / oldHeight));
                    }
                    spriteChanged = true;
                }
                if (submesh.textureRect != textureRect || sprite.frameRegion != source->region) {
                    submesh.textureRect = textureRect;
                    sprite.frameRegion = source->region;
                    spriteChanged = true;
                }
            }

            if (frame.rect != source->rect || frame.region != source->region) {
                frame.rect = source->rect;
                frame.region = source->region;
                spriteChanged = true;
            }
        }

        if (spriteChanged) {
            sprite.needUpdateSprite = true;
            changed = true;
        }
    }

    // a text finds its icons by name, so it has every frame
    auto texts = registry->getComponentArray<TextComponent>();
    for (size_t i = 0; i < texts->size(); i++) {
        TextComponent& text = texts->getComponentFromIndex(i);
        const std::string sheetPath = SpriteSheet::getSheetPath(text.rich->iconTexture.getPath());
        const PackedSheet* packed = sheetPath.empty() ? nullptr : getPackedSheet(sheetPath);
        // a sheet that could not be packed
        if (!packed && !sheetPath.empty()) {
            continue;
        }

        const std::vector<SpriteFrameData> icons = packed ? packed->getSpriteFrames() : std::vector<SpriteFrameData>();
        if (text.rich->icons != icons) {
            text.rich.edit().icons = icons;
            text.needUpdateText = true;
            changed = true;
        }
    }

    // an image has the names of its frames, or every frame for its animations and scripts
    const std::set<Entity> animated = ProjectUtils::getAnimatedEntities(registry);
    auto images = registry->getComponentArray<ImageComponent>();
    for (size_t i = 0; i < images->size(); i++) {
        ImageComponent& image = images->getComponentFromIndex(i);
        const Entity entity = images->getEntity(i);
        for (const ProjectUtils::UIFrame& shown : ProjectUtils::getUIFrames(registry, entity)) {
            SpriteFrameData& frame = *shown.frame;
            const PackedSheet* packed = (frame.name.empty() || shown.sheetPath.empty()) ? nullptr : getPackedSheet(shown.sheetPath);
            const SheetFrame* source = packed ? packed->findFrame(frame.name) : nullptr;
            if (source && (frame.rect != source->rect || frame.region != source->region)) {
                frame.rect = source->rect;
                frame.region = source->region;
                image.needUpdatePatches = true;
                if (shown.component == ComponentType::ButtonComponent) {
                    registry->getComponent<ButtonComponent>(entity).needUpdateButton = true;
                }
                changed = true;
            }
        }

        const std::string sheetPath = (image.frames.empty() && !animated.count(entity)) ? "" : ProjectUtils::getShownSheet(registry, entity);
        if (const PackedSheet* packed = sheetPath.empty() ? nullptr : getPackedSheet(sheetPath)) {
            const std::vector<SpriteFrameData> frames = packed->getSpriteFrames(image.frames);
            if (image.frames != frames) {
                image.frames = frames;
                changed = true;
            }
        }
    }
    return changed;
}

void editor::Project::renameSheetFrames(const std::string& sheetPath, const std::map<std::string, std::string>& renamed, bool closedOnly) {
    if (renamed.empty()) {
        return;
    }
    const auto rename = [&](EntityRegistry* registry) {
        bool changed = false;
        auto sprites = registry->getComponentArray<SpriteComponent>();
        for (size_t i = 0; i < sprites->size(); i++) {
            MeshComponent* mesh = registry->findComponent<MeshComponent>(sprites->getEntity(i));
            if (!mesh || mesh->numSubmeshes == 0 || SpriteSheet::getSheetPath(mesh->submeshes[0].material.baseColorTexture.getPath()) != sheetPath) {
                continue;
            }
            SpriteComponent& sprite = sprites->getComponentFromIndex(i);
            for (unsigned int f = 0; f < sprite.numFramesRect; f++) {
                auto it = renamed.find(sprite.framesRect[f].name);
                if (it != renamed.end()) {
                    sprite.framesRect[f].name = it->second;
                    changed = true;
                }
            }
        }

        auto images = registry->getComponentArray<ImageComponent>();
        for (size_t i = 0; i < images->size(); i++) {
            const auto renameFrame = [&](SpriteFrameData& frame) {
                auto it = renamed.find(frame.name);
                if (it != renamed.end()) {
                    frame.name = it->second;
                    changed = true;
                }
            };
            for (const ProjectUtils::UIFrame& shown : ProjectUtils::getUIFrames(registry, images->getEntity(i))) {
                if (shown.sheetPath == sheetPath) {
                    renameFrame(*shown.frame);
                }
            }
            if (ProjectUtils::getShownSheet(registry, images->getEntity(i)) == sheetPath) {
                for (SpriteFrameData& frame : images->getComponentFromIndex(i).frames) {
                    renameFrame(frame);
                }
            }
        }

        auto texts = registry->getComponentArray<TextComponent>();
        for (size_t i = 0; i < texts->size(); i++) {
            TextComponent& text = texts->getComponentFromIndex(i);
            if (!text.richText || SpriteSheet::getSheetPath(text.rich->iconTexture.getPath()) != sheetPath) {
                continue;
            }
            const bool textChanged = visitTagValues(text.text, "img", "[/img]", [&](std::string& name) {
                auto it = renamed.find(name);
                if (it == renamed.end()) {
                    return false;
                }
                name = it->second;
                return true;
            });
            if (textChanged) {
                text.needUpdateText = true;
                changed = true;
            }
        }
        return changed;
    };

    for (SceneProject& sceneProject : scenes) {
        if (sceneProject.scene && (!closedOnly || sceneProject.temporary) && rename(sceneProject.scene)) {
            sceneProject.isModified = true;
        }
    }
    for (auto& [bundlePath, bundle] : entityBundles) {
        if (bundle.registry && (!closedOnly || bundle.temporary) && rename(bundle.registry.get())) {
            bundle.isModified = true;
            saveEntityBundleToDisk(bundlePath);
        }
    }
}

void editor::Project::renameSheetImage(const std::string& oldImage, const std::string& newImage) {
    const std::string oldName = SpriteSheet::getDefaultName(oldImage);
    const std::string newName = SpriteSheet::getDefaultName(newImage);
    if (oldName == newName || !SpriteSheet::isSourceImage(FileUtils::pathFromUtf8(newImage))) {
        return;
    }

    for (const std::string& sheetPath : SpriteSheet::findAll(getAssetsPath())) {
        SpriteSheet sheet;
        try {
            sheet = SpriteSheet::load(resolveAssetPath(FileUtils::pathFromUtf8(sheetPath)));
        } catch (const std::exception&) {
            continue;
        }

        bool renamed = false;
        bool taken = false;
        for (const SpriteSheet::Entry& image : sheet.resolve(getAssetsPath())) {
            if (image.path == newImage) {
                renamed |= image.name.empty();
            } else {
                // the old name is of another image too
                taken |= (image.name.empty() ? SpriteSheet::getDefaultName(image.path) : image.name) == oldName;
            }
        }
        if (renamed && !taken) {
            renameSheetFrames(sheetPath, {{oldName, newName}});
            importSpriteSheet(sheetPath);
        }
    }
}

std::string editor::Project::findSheetSpriteProblem(EntityRegistry* registry, const std::string& place) {
    auto sprites = registry->getComponentArray<SpriteComponent>();
    for (size_t i = 0; i < sprites->size(); i++) {
        MeshComponent* mesh = registry->findComponent<MeshComponent>(sprites->getEntity(i));
        const std::string sheetPath = (mesh && mesh->numSubmeshes > 0) ? SpriteSheet::getSheetPath(mesh->submeshes[0].material.baseColorTexture.getPath()) : "";
        const PackedSheet* packed = sheetPath.empty() ? nullptr : getPackedSheet(sheetPath);
        const SpriteComponent& sprite = sprites->getComponentFromIndex(i);
        if (!packed || sprite.numFramesRect == 0) {
            continue;
        }
        const std::string where = "sprite \"" + registry->getEntityName(sprites->getEntity(i)) + "\" in " + place;

        for (unsigned int f = 0; f < sprite.numFramesRect; f++) {
            if (!packed->findFrame(sprite.framesRect[f].name)) {
                return "frame \"" + sprite.framesRect[f].name + "\" of " + where + " is not in " + sheetPath +
                    ". Remove the frame from the sprite, or put its image back in the sheet.";
            }
        }
        // synced just before, so the frame shown has its exact rect
        if (findShownFrame(sprite, mesh->submeshes[0].textureRect, (float)packed->width, (float)packed->height) < 0) {
            return where + " shows a part of " + sheetPath + " that is none of its frames. Apply one of its frames to it.";
        }
    }

    auto images = registry->getComponentArray<ImageComponent>();
    for (size_t i = 0; i < images->size(); i++) {
        for (const ProjectUtils::UIFrame& shown : ProjectUtils::getUIFrames(registry, images->getEntity(i))) {
            const std::string& name = shown.frame->name;
            const PackedSheet* packed = (name.empty() || shown.sheetPath.empty()) ? nullptr : getPackedSheet(shown.sheetPath);
            if (packed && !packed->findFrame(name)) {
                return "frame \"" + name + "\" of image \"" + registry->getEntityName(images->getEntity(i)) + "\" in " + place +
                    " is not in " + shown.sheetPath + ". Choose another frame for the image, or put its image back in the sheet.";
            }
        }
    }

    // a sprite cannot lose a frame, see above
    auto animations = registry->getComponentArray<SpriteAnimationComponent>();
    for (size_t i = 0; i < animations->size(); i++) {
        const SpriteAnimationComponent& animation = animations->getComponentFromIndex(i);
        const ActionComponent* action = registry->findComponent<ActionComponent>(animations->getEntity(i));
        const ImageComponent* image = action ? registry->findComponent<ImageComponent>(action->target) : nullptr;
        const std::string sheetPath = image ? ProjectUtils::getShownSheet(registry, action->target) : "";
        const PackedSheet* packed = sheetPath.empty() ? nullptr : getPackedSheet(sheetPath);
        for (unsigned int f = 0; packed && f < animation.framesSize; f++) {
            const int frame = animation.frames[f];
            const bool listed = frame >= 0 && (size_t)frame < image->frames.size();
            if (!listed || !packed->findFrame(image->frames[frame].name)) {
                return "frame " + (listed ? "\"" + image->frames[frame].name + "\"" : std::to_string(frame)) + " of animation \"" +
                    registry->getEntityName(animations->getEntity(i)) + "\" in " + place + " is not in " + sheetPath +
                    ". Remove the frame from the animation, or put its image back in the sheet.";
            }
        }
    }
    return "";
}

void editor::Project::syncSheetSprites() {
    for (SceneProject& sceneProject : scenes) {
        if (sceneProject.scene && syncSheetSprites(sceneProject.scene)) {
            sceneProject.isModified = true;
            sceneProject.needUpdateRender = true;
        }
    }
    for (auto& [bundlePath, bundle] : entityBundles) {
        if (bundle.registry && syncSheetSprites(bundle.registry.get())) {
            bundle.isModified = true;
            saveEntityBundleToDisk(bundlePath);
        }
    }
}

void editor::Project::refreshSpriteSheets() {
    // Stop restores the playing scene's snapshot
    if (projectPath.empty() || isAnyScenePlaying()) {
        return;
    }

    if (sheetImportScan.valid() && sheetImportScan.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
        for (const auto& [sheetPath, result] : sheetImportScan.get()) {
            // an import since the scan began is newer
            auto base = sheetScanBase.find(sheetPath);
            if (getSheetGeneration(sheetPath) == (base != sheetScanBase.end() ? base->second : 0)) {
                applySheetImport(sheetPath, result);
            }
        }
    }

    const auto now = std::chrono::steady_clock::now();
    if (std::chrono::duration<double>(now - lastSheetCheck).count() < sheetCheckIntervalSec) {
        return;
    }
    lastSheetCheck = now;

    syncSheetSprites();

    if (sheetImportScan.valid()) {
        return;
    }

    // sheet -> the source it was last packed from
    std::map<std::string, std::string> known;
    std::vector<std::string> missing;
    sheetScanBase.clear();
    for (const auto& [sheetPath, sheet] : sheetImports) {
        std::error_code ec;
        if (!fs::is_regular_file(resolveAssetPath(FileUtils::pathFromUtf8(sheetPath)), ec)) {
            missing.push_back(sheetPath);
            continue;
        }
        known[sheetPath] = sheet.packed.sourceId;
        sheetScanBase[sheetPath] = sheet.generation;
    }
    // deleted outside the editor
    for (const std::string& sheetPath : missing) {
        moveSheetImports(FileUtils::pathFromUtf8(sheetPath), {});
    }
    // the first scan also packs the sheets no scene uses
    const bool all = sheetScanAll;
    sheetScanAll = false;
    if (known.empty() && !all) {
        return;
    }

    // hashing and packing the images runs off the main thread
    sheetImportScan = std::async(std::launch::async, [this, known, all, assetsRoot = getAssetsPath(), importRoot = getImportPath(), powerOfTwo = packsPowerOfTwo()]() {
        return packSpriteSheets(assetsRoot, importRoot, known, all, powerOfTwo);
    });
}

bool editor::Project::hasPendingImports() const {
    return sheetImportScan.valid();
}

std::set<std::string> editor::Project::findDataImages() const {
    std::set<std::string> images;
    const auto add = [&](const Texture& texture) {
        for (size_t face = 0; face < 6; face++) {
            std::string path = texture.getPath(face);
            if (path.empty()) continue;
            if (path.rfind("asset://", 0) == 0) path.erase(0, 8);
            images.insert(FileUtils::pathToGenericUtf8(normalizeToAssetsRelative(resolveAssetPath(FileUtils::pathFromUtf8(path)))));
        }
    };
    // only the shader file knows what those of its parameters are
    const auto addShaderTextures = [&](const ShaderTextureValues& textures) {
        for (const auto& [name, texture] : textures) add(texture);
    };
    const auto visitShaderTextures = [&](const auto& components) {
        for (size_t i = 0; i < components->size(); i++) addShaderTextures(components->getComponentFromIndex(i).shaderTextures);
    };
    const auto visit = [&](EntityRegistry* registry) {
        visitShaderTextures(registry->getComponentArray<UIComponent>());
        visitShaderTextures(registry->getComponentArray<SkyComponent>());
        visitShaderTextures(registry->getComponentArray<WaterComponent>());
        visitShaderTextures(registry->getComponentArray<PointsComponent>());
        visitShaderTextures(registry->getComponentArray<LinesComponent>());
        const auto terrains = registry->getComponentArray<TerrainComponent>();
        for (size_t i = 0; i < terrains->size(); i++) {
            const TerrainComponent& terrain = terrains->getComponentFromIndex(i);
            add(terrain.heightMap);
            add(terrain.materialMap);
            for (const Texture& blendMap : terrain.blendMaps) add(blendMap);
            for (const TerrainFoliageLayer& layer : terrain.foliageLayers) add(layer.densityMap);
            for (const TerrainSurfaceLayer& layer : terrain.surfaceLayers) {
                for (const Texture* map : {&layer.normalTexture, &layer.roughnessTexture, &layer.metallicTexture, &layer.occlusionTexture, &layer.heightTexture}) add(*map);
            }
        }
        const auto meshes = registry->getComponentArray<MeshComponent>();
        for (size_t i = 0; i < meshes->size(); i++) {
            const MeshComponent& mesh = meshes->getComponentFromIndex(i);
            for (unsigned int s = 0; s < mesh.numSubmeshes; s++) {
                const Material& material = mesh.submeshes[s].material;
                for (const Texture* map : {&material.normalTexture, &material.metallicRoughnessTexture, &material.occlusionTexture}) add(*map);
                addShaderTextures(material.shaderTextures);
            }
        }
        const auto waters = registry->getComponentArray<WaterComponent>();
        for (size_t i = 0; i < waters->size(); i++) {
            const WaterComponent& water = waters->getComponentFromIndex(i);
            add(water.normalTexture);
            add(water.foamTexture);
        }
    };
    for (const SceneProject& sceneProject : scenes) {
        if (!sceneProject.scene) continue;
        visit(sceneProject.scene);
        for (const PostProcessPass& pass : sceneProject.scene->getPostProcessPasses()) addShaderTextures(pass.textures);
    }
    for (const auto& [bundlePath, bundle] : entityBundles) {
        if (bundle.registry) visit(bundle.registry.get());
    }
    return images;
}

bool editor::Project::prepareSpriteSheetsForExport(std::string& error, std::set<std::string>& leftOut, const fs::path& assetsSource) {
    // scenes take their frames from the sheets of the project
    for (const std::string& sheetPath : SpriteSheet::findAll(getAssetsPath())) {
        if (!importSpriteSheet(sheetPath)) {
            error = "Cannot export: " + sheetPath + " could not be packed";
            return false;
        }
    }

    // the export ships from its own assets directory
    std::set<std::string> kept;
    for (const std::string& sheetPath : SpriteSheet::findAll(assetsSource)) {
        SpriteSheet sheet;
        try {
            sheet = SpriteSheet::load(assetsSource / FileUtils::pathFromUtf8(sheetPath));
        } catch (const std::exception& e) {
            error = "Cannot export: " + sheetPath + " could not be read: " + e.what();
            return false;
        }
        for (const SpriteSheet::Entry& image : sheet.resolve(assetsSource)) {
            (sheet.exportImages ? kept : leftOut).insert(image.path);
        }
    }
    // an image another sheet ships stays in
    for (const std::string& image : kept) {
        leftOut.erase(image);
    }

    syncSheetSprites();

    // a rect of a sheet that is no frame shows another picture
    std::string problem;
    for (SceneProject& sceneProject : scenes) {
        if (problem.empty() && sceneProject.scene) {
            problem = findSheetSpriteProblem(sceneProject.scene, "scene \"" + sceneProject.name + "\"");
        }
    }
    for (auto& [bundlePath, bundle] : entityBundles) {
        if (problem.empty() && bundle.registry) {
            problem = findSheetSpriteProblem(bundle.registry.get(), "bundle " + FileUtils::pathToGenericUtf8(bundlePath));
        }
    }
    if (!problem.empty()) {
        error = "Cannot export: " + problem;
        return false;
    }

    // no texture can name an image left out, or of a sheet that is gone
    std::string used;
    std::string missing;
    const auto findUsed = [&](std::string& assetPath) {
        // named as the export names its file
        const std::string path = assetPath.rfind("asset://", 0) == 0 ? assetPath.substr(8) : assetPath;
        const std::string key = FileUtils::pathToGenericUtf8(normalizeToAssetsRelative(resolveAssetPath(FileUtils::pathFromUtf8(path))));
        if (leftOut.count(key)) {
            used = assetPath;
        }
        const std::string sheetPath = SpriteSheet::getSheetPath(key);
        std::error_code ec;
        if (!sheetPath.empty() && !fs::is_regular_file(assetsSource / FileUtils::pathFromUtf8(sheetPath), ec) &&
                !fs::is_regular_file(assetsSource / FileUtils::pathFromUtf8(key), ec)) {
            missing = sheetPath;
        }
        return false;
    };
    for (SceneProject& sceneProject : scenes) {
        if (sceneProject.scene) {
            visitAssetPathsInRegistry(sceneProject.scene, findUsed);
        }
    }
    for (auto& [bundlePath, bundle] : entityBundles) {
        if (bundle.registry) {
            visitAssetPathsInRegistry(bundle.registry.get(), findUsed);
        }
    }
    // the materials the export ships
    visitAssetPathsInMaterialFiles(findUsed, nullptr, assetsSource);

    // a model is shipped with the images it names
    std::error_code ec;
    const bool projectAssets = fs::equivalent(assetsSource, getAssetsPath(), ec);
    for (auto it = fs::recursive_directory_iterator(assetsSource, fs::directory_options::skip_permission_denied, ec);
            used.empty() && !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
        if (!FileUtils::isNarrowPath(it->path())) {
            continue;
        }
        // what the export leaves out, at the top of the assets
        const std::string name = it->path().filename().string();
        if (it.depth() == 0 && it->is_directory(ec) && (name.empty() || name[0] == '.' || name == "build")) {
            it.disable_recursion_pending();
            continue;
        }
        if (!it->is_regular_file(ec) || !Util::isModelFile(it->path().string())) {
            continue;
        }
        std::vector<fs::path> images;
        if (!FbxImporter::isFbxFile(it->path())) {
            images = ProjectUtils::getModelImages(it->path());
        } else if (projectAssets && importFbxModel(it->path())) {
            // its import names them from the FBX; of another
            // directory, the export checks it as it converts it
            images = ProjectUtils::getModelImages(getImportedModelPath(it->path()), it->path().parent_path());
        }
        for (const fs::path& image : images) {
            const fs::path relative = image.lexically_relative(assetsSource);
            if (!relative.empty() && leftOut.count(FileUtils::pathToGenericUtf8(relative))) {
                used = FileUtils::pathToGenericUtf8(relative) + " (in " + FileUtils::pathToGenericUtf8(it->path().lexically_relative(assetsSource)) + ")";
            }
        }
    }

    if (!missing.empty()) {
        error = "Cannot export: " + missing + " is missing, and a texture names the image it is packed into.";
        return false;
    }
    if (!used.empty()) {
        error = "Cannot export: " + used + " is used outside its sprite sheet, which keeps its images out of the export. "
            "Turn on Export Images in the sheet.";
        return false;
    }
    return true;
}

void editor::Project::moveSheetImports(const fs::path& oldRelative, const fs::path& newRelative) {
    // the sheets at or under the old path, packed or known
    std::set<std::string> sheets;
    for (const auto& [sheetPath, sheet] : sheetImports) {
        if (matchesRelativePath(oldRelative, FileUtils::pathFromUtf8(sheetPath))) {
            sheets.insert(sheetPath);
        }
    }
    const fs::path oldImport = getImportPath() / oldRelative;
    std::error_code ec;
    if (SpriteSheet::isSheetFile(oldRelative)) {
        sheets.insert(FileUtils::pathToGenericUtf8(oldRelative));
    } else if (fs::is_directory(oldImport, ec)) {
        for (auto it = fs::recursive_directory_iterator(oldImport, ec); !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
            const std::string sheetPath = SpriteSheet::getSheetPath(FileUtils::pathToGenericUtf8(it->path().lexically_relative(getImportPath())));
            if (!sheetPath.empty()) {
                sheets.insert(sheetPath);
            }
        }
    }

    for (const std::string& sheetPath : sheets) {
        // the pools forget the image at the old path
        invalidateTextureFile(SpriteSheet::getImagePath(sheetPath));
        auto entry = sheetImports.extract(sheetPath);
        const std::vector<fs::path> files = SpriteSheetImporter::getFiles(getPackedSheetPath(sheetPath));

        const fs::path sheet = FileUtils::pathFromUtf8(sheetPath);
        fs::path moved;
        if (!newRelative.empty()) {
            moved = sheet == oldRelative ? newRelative : newRelative / sheet.lexically_relative(oldRelative);
        }
        // deleted, or renamed to another kind of file
        if (!SpriteSheet::isSheetFile(moved)) {
            for (const fs::path& file : files) {
                fs::remove(file, ec);
            }
            removeEmptyFolders(files[0].parent_path(), getImportPath());
            continue;
        }

        const std::string movedPath = FileUtils::pathToGenericUtf8(moved);
        const std::vector<fs::path> targets = SpriteSheetImporter::getFiles(getPackedSheetPath(movedPath));
        fs::create_directories(targets[0].parent_path(), ec);
        for (size_t i = 0; i < files.size(); i++) {
            fs::rename(files[i], targets[i], ec);
        }
        removeEmptyFolders(files[0].parent_path(), getImportPath());
        // still watched for changes of its images
        if (entry) {
            sheetImports.erase(movedPath);
            entry.key() = movedPath;
            sheetImports.insert(std::move(entry));
        }
    }
}

bool editor::Project::visitAssetPathsInSheetFiles(const std::function<bool(std::string&)>& transform, std::vector<fs::path>* failed) {
    bool changed = false;

    for (const std::string& sheetPath : SpriteSheet::findAll(getAssetsPath())) {
        const fs::path path = resolveAssetPath(FileUtils::pathFromUtf8(sheetPath));
        SpriteSheet sheet;
        try {
            sheet = SpriteSheet::load(path);
        } catch (const std::exception& e) {
            Out::warning("Could not read sprite sheet %s: %s", sheetPath.c_str(), e.what());
            continue;
        }

        bool sheetChanged = false;
        for (SpriteSheet::Entry& entry : sheet.entries) {
            sheetChanged |= transform(entry.path);
        }
        if (!sheetChanged) {
            continue;
        }
        // a deleted image or folder leaves the sheet
        sheet.entries.erase(std::remove_if(sheet.entries.begin(), sheet.entries.end(),
            [](const SpriteSheet::Entry& entry) { return entry.path.empty(); }), sheet.entries.end());
        if (!sheet.save(path)) {
            Out::error("Failed to write sprite sheet: %s", sheetPath.c_str());
            if (failed) {
                failed->push_back(path);
            }
            continue;
        }
        changed = true;
    }
    return changed;
}

editor::SceneRender* editor::Project::createSceneRender(SceneType type, Scene* scene) const {
    if (!scene) {
        return nullptr;
    }

    pauseEngineScene(scene, true);
    scene->getSystem<NetworkSystem>()->setPaused(true);
    scene->getSystem<UISystem>()->setAnchorReferenceSize(canvasWidth, canvasHeight);

    switch (type) {
        case SceneType::SCENE_3D:
            return new SceneRender3D(scene);
        case SceneType::SCENE_2D:
            return new SceneRender2D(scene, canvasWidth, canvasHeight, false);
        case SceneType::SCENE_UI:
            return new SceneRender2D(scene, canvasWidth, canvasHeight, true);
        default:
            return new SceneRender3D(scene);
    }
}

Entity editor::Project::createDefaultCamera(SceneType type, Scene* scene) const {
    if (!scene) {
        return NULL_ENTITY;
    }
    if (type == SceneType::SCENE_3D){
        return NULL_ENTITY; // 3D scenes use Camera entity created in SceneRender3D
    }

    Entity defaultCamera = scene->createSystemEntity();
    scene->addComponent<CameraComponent>(defaultCamera, {});
    scene->addComponent<Transform>(defaultCamera, {});

    CameraComponent& camera = scene->getComponent<CameraComponent>(defaultCamera);
    camera.transparentSort = false;
    camera.depthTest = false;

    switch (type) {
        case SceneType::SCENE_UI:
            camera.type = CameraType::CAMERA_UI;
            break;
        case SceneType::SCENE_2D:
            camera.type = CameraType::CAMERA_ORTHO;
            break;
        default:
            break;
    }

    Transform& cameratransform = scene->getComponent<Transform>(defaultCamera);
    cameratransform.position = Vector3(0.0, 0.0, 1.0);

    return defaultCamera;
}

void editor::Project::setSceneType(uint32_t sceneId, SceneType type, YAML::Node editorCamera){
    sceneTypeChanges++;
    editor::getEditorHost().enqueueMainThreadTask([this, sceneId, type, editorCamera]() {
        sceneTypeChanges--;
        SceneProject* sceneProject = getScene(sceneId);
        if (!sceneProject || !sceneProject->sceneRender || sceneProject->sceneType == type){
            return;
        }
        // waits for Play or a save to end
        if (isAnyScenePlaying()){
            setSceneType(sceneId, type, editorCamera);
            return;
        }

        // the new viewport shows the same area
        Camera* camera = sceneProject->sceneRender->getCamera();
        Framebuffer& framebuffer = sceneProject->sceneRender->getFramebuffer();
        float width = std::max(1.0f, (float)framebuffer.getWidth());
        float height = std::max(1.0f, (float)framebuffer.getHeight());
        Vector3 center;
        float viewHeight;
        if (sceneProject->sceneType == SceneType::SCENE_3D){
            center = camera->getWorldTarget();
            viewHeight = 2.0f * camera->getDistanceFromTarget() * std::tan(Angle::defaultToRad(camera->getYFov()) / 2.0f);
        }else{
            center = camera->getWorldPosition() + Vector3(camera->getRightClip(), camera->getTopClip(), 0.0f) / 2.0f;
            center.z = 0.0f;
            viewHeight = camera->getTopClip();
        }

        delete sceneProject->sceneRender;
        if (sceneProject->defaultCamera != NULL_ENTITY){
            sceneProject->scene->destroyEntity(sceneProject->defaultCamera);
        }

        sceneProject->sceneType = type;
        sceneProject->sceneRender = createSceneRender(type, sceneProject->scene);
        scenesRevision++;
        sceneProject->defaultCamera = createDefaultCamera(type, sceneProject->scene);

        camera = sceneProject->sceneRender->getCamera();
        if (type == SceneType::SCENE_3D){
            float distance = viewHeight / 2.0f / std::tan(Angle::defaultToRad(camera->getYFov()) / 2.0f);
            distance = std::clamp(distance, MIN_EDITOR_CAMERA_DISTANCE, MAX_EDITOR_CAMERA_DISTANCE);
            camera->setPosition(center.x, center.y, center.z + distance);
            camera->setTarget(center);
        }else{
            float zoom = viewHeight / height;
            Vector3 position = camera->getPosition();
            camera->slide(center.x - width * zoom / 2.0f - position.x);
            camera->slideUp(center.y - height * zoom / 2.0f - position.y);
            static_cast<SceneRender2D*>(sceneProject->sceneRender)->setZoom(zoom);
        }

        // undo and redo bring back the view this type had
        if (editorCamera.IsMap()){
            float zoom = 0.0f;
            float walkSpeedOffset = 0.0f;
            Stream::decodeEditorCamera(camera, editorCamera, zoom, walkSpeedOffset);
            if (type == SceneType::SCENE_3D){
                static_cast<SceneRender3D*>(sceneProject->sceneRender)->setWalkSpeedOffset(walkSpeedOffset);
            }else if (zoom > 0.0f){
                static_cast<SceneRender2D*>(sceneProject->sceneRender)->setZoom(zoom);
            }
        }

        if (sceneId == getSelectedSceneId()){
            sceneProject->sceneRender->activate();
        }
        editor::getEditorHost().resetLastActivatedScene();
        markParentScenesNeedUpdate(sceneId);
        sceneProject->needUpdateRender = true;
    });
}

// A runtime clone has no SceneRender3D, so this stands in for the viewport camera
// the source scene plays with when it is opened
Entity editor::Project::createRuntimeCamera3D(Scene* scene, const SceneProject* source) const {
    Entity entity = scene->createSystemEntity();
    scene->addComponent<CameraComponent>(entity, {});
    scene->addComponent<Transform>(entity, {});

    Camera camera(scene, entity);
    camera.setType(CameraType::CAMERA_PERSPECTIVE);
    camera.setYFov(DEFAULT_EDITOR_CAMERA_FOV);
    camera.setNearClip(DEFAULT_EDITOR_CAMERA_NEAR);
    camera.setFarClip(DEFAULT_EDITOR_CAMERA_FAR);
    camera.setPosition(Vector3(10, 4, 10));
    camera.setTarget(Vector3(0, 0, 0));

    // start() snapshots open viewports; clones can be built on the startup thread
    if (source->editorCameraState.IsMap()) {
        float zoom = 0.0f;
        float walkSpeedOffset = 0.0f;
        Stream::decodeEditorCamera(&camera, source->editorCameraState, zoom, walkSpeedOffset);
    }

    return entity;
}

// Each child scene draws from its own camera, and a 3D one without a main camera only has the stand-in
void editor::Project::warnChildSceneCamera(const SceneProject* runtime) const {
    if (runtime && runtime->sceneType == SceneType::SCENE_3D && getSceneCamera(runtime) != runtime->mainCamera) {
        Out::warning("Child scene '%s' has no main camera: unless a script sets one, it plays from its own editor view", runtime->name.c_str());
    }
}

void editor::Project::checkUnsavedAndExecute(uint32_t sceneId, std::function<void()> action) {
    SceneProject* sceneProject = getScene(sceneId);

    if (sceneProject && hasSceneUnsavedChanges(sceneId)) {
        editor::getEditorHost().registerThreeButtonAlert(
            "Unsaved Changes",
            "There are unsaved changes. Do you want to save first?",
            [this, sceneId, action]() {
                saveScene(sceneId, [action](bool success) {
                    if (success && action) action();
                });
            },
            [this, sceneId, action]() {
                // No callback - execute action without saving
                discardInlineEdits(sceneId);
                if (action) action();
            },
            nullptr // Cancel: do nothing, keep scene open
        );
    } else {
        // No unsaved changes, execute action directly
        if (action) action();
    }
}

std::string editor::Project::getName() const {
    return name; 
}

void editor::Project::setName(std::string name){
    this->name = name;
    this->libName = Factory::toIdentifier(name);
    editor::getEditorHost().updateWindowTitle(name);
}

void editor::Project::setCanvasSize(unsigned int width, unsigned int height){
    this->canvasWidth = width;
    this->canvasHeight = height;

    for (auto& sceneProject : scenes) {
        if (!sceneProject.scene) {
            continue;
        }

        sceneProject.scene->getSystem<UISystem>()->setAnchorReferenceSize(width, height);

        if (sceneProject.sceneRender && sceneProject.sceneType != SceneType::SCENE_3D) {
            static_cast<SceneRender2D*>(sceneProject.sceneRender)->setCanvasFrameSize(width, height);
        }

        sceneProject.needUpdateRender = true;
    }
}

unsigned int editor::Project::getCanvasWidth() const{
    return canvasWidth;
}

unsigned int editor::Project::getCanvasHeight() const{
    return canvasHeight;
}

void editor::Project::setScalingMode(Scaling scalingMode){
    this->scalingMode = scalingMode;
}

Scaling editor::Project::getScalingMode() const{
    return scalingMode;
}

void editor::Project::setTextureStrategy(TextureStrategy textureStrategy){
    // the deprecated FIT is RESIZE
    this->textureStrategy = (textureStrategy == TextureStrategy::NONE) ? TextureStrategy::NONE : TextureStrategy::RESIZE;
}

TextureStrategy editor::Project::getTextureStrategy() const{
    return textureStrategy;
}

void editor::Project::setVulkanUploadBudgetMiB(int mib){
    vulkanUploadBudgetMiB = std::clamp(mib, Engine::minVulkanUploadBudgetMiB, Engine::maxVulkanUploadBudgetMiB);
}

int editor::Project::getVulkanUploadBudgetMiB() const{
    return vulkanUploadBudgetMiB;
}

void editor::Project::setMaxAnisotropy(unsigned int maxAnisotropy){
    this->maxAnisotropy = std::clamp(maxAnisotropy, 1u, 16u);
}

unsigned int editor::Project::getMaxAnisotropy() const{
    return maxAnisotropy;
}

static void applyTextStyles(const std::map<std::string, std::string>& textStyles){
    TextStyles::clear();
    for (const auto& [name, tags] : textStyles){
        TextStyles::set(name, tags);
    }
}

void editor::Project::setTextStyles(const std::map<std::string, std::string>& textStyles){
    this->textStyles = textStyles;

    applyTextStyles(textStyles);
    for (SceneProject& sceneProject : scenes){
        sceneProject.needUpdateRender = true;
    }
}

const std::map<std::string, std::string>& editor::Project::getTextStyles() const{
    return textStyles;
}

static void applyInputActions(const std::map<std::string, std::vector<std::string>>& inputActions){
    Input::clearActions();
    for (const auto& [name, inputs] : inputActions){
        Input::setActionBindings(name, inputs);
    }
}

void editor::Project::setInputActions(const std::map<std::string, std::vector<std::string>>& inputActions){
    this->inputActions = inputActions;

    // a running project keeps those it has until Stop
    if (!isAnyScenePlaying()){
        applyInputActions(inputActions);
    }
}

const std::map<std::string, std::vector<std::string>>& editor::Project::getInputActions() const{
    return inputActions;
}

void editor::Project::setVSyncEnabled(bool enabled){
    this->vsyncEnabled = enabled;
}

bool editor::Project::isVSyncEnabled() const{
    return vsyncEnabled;
}

void editor::Project::setWindowMode(WindowMode windowMode){
    this->windowMode = windowMode;
}

editor::WindowMode editor::Project::getWindowMode() const{
    return windowMode;
}

void editor::Project::setWindowSize(unsigned int width, unsigned int height){
    this->windowWidth = width;
    this->windowHeight = height;
}

unsigned int editor::Project::getWindowWidth() const{
    return windowWidth;
}

unsigned int editor::Project::getWindowHeight() const{
    return windowHeight;
}

void editor::Project::setWindowResizable(bool resizable){
    this->windowResizable = resizable;
}

bool editor::Project::isWindowResizable() const{
    return windowResizable;
}

void editor::Project::setWindowTitle(const std::string& title){
    this->windowTitle = title;
}

std::string editor::Project::getWindowTitle() const{
    return windowTitle;
}

void editor::Project::setWindowIcon(const std::filesystem::path& iconPath){
    this->windowIcon = iconPath;
}

std::filesystem::path editor::Project::getWindowIcon() const{
    return windowIcon;
}

editor::WindowSettings editor::Project::getWindowSettings() const{
    WindowSettings settings;
    settings.mode = windowMode;
    settings.width = windowWidth;
    settings.height = windowHeight;
    settings.resizable = windowResizable;
    if (!windowTitle.empty()) {
        settings.title = windowTitle;
    } else if (!name.empty()) {
        settings.title = name;
    }
    // The title is embedded in generated C++ and CMake string literals whose
    // escaping only covers quotes/backslashes; a control character (e.g. a
    // newline from a hand-edited project.yaml) would still break the literal.
    // Unsigned compare so UTF-8 continuation bytes are left untouched.
    for (char& c : settings.title) {
        unsigned char uc = static_cast<unsigned char>(c);
        if (uc < 0x20 || uc == 0x7F) c = ' ';
    }
    return settings;
}

void editor::Project::setAssetsDir(const std::filesystem::path& assetsDir){
    this->assetsDir = assetsDir;
}

std::filesystem::path editor::Project::getAssetsDir() const{
    return assetsDir;
}

void editor::Project::setLuaDir(const std::filesystem::path& luaDir){
    this->luaDir = luaDir;
}

void editor::Project::setTerrainMapsDir(const std::filesystem::path& terrainMapsDir){
    this->terrainMapsDir = normalizeDir(terrainMapsDir);
}

std::filesystem::path editor::Project::getTerrainMapsDir() const{
    return terrainMapsDir;
}

std::filesystem::path editor::Project::getLuaDir() const{
    return luaDir;
}

void editor::Project::setLuaDirOverride(const std::filesystem::path& luaDir){
    this->luaDirOverride = luaDir;
}

void editor::Project::setScriptDirs(std::vector<std::filesystem::path> scriptDirs){
    this->scriptDirs = std::move(scriptDirs);
}

const std::vector<std::filesystem::path>& editor::Project::getScriptDirs() const{
    return scriptDirs;
}

std::vector<std::filesystem::path> editor::Project::getBuildScriptDirs() const{
    std::vector<fs::path> dirs = scriptDirs;
    std::error_code ec;
    for (const fs::path& made : getScriptOutputPaths(true)) {
        if (fs::is_directory(made, ec)) dirs.push_back(made.lexically_relative(getProjectPath()));
    }
    return dirs;
}

void editor::Project::setCxxStandard(int standard){
    this->cxxStandard = sanitizeCxxStandard(standard);
}

int editor::Project::getCxxStandard() const{
    return cxxStandard;
}

void editor::Project::setLogicLanguage(LogicLanguage language){
    if (logicLanguage == language) {
        return;
    }
    logicLanguage = language;
    // the generated project lists the graphs written as C++
    if (modelLoaded) {
        markGeneratedSourcesDirty();
    }
}

editor::LogicLanguage editor::Project::getLogicLanguage() const{
    return logicLanguage;
}

void editor::Project::setPhysics2DEnabled(bool enabled){
    this->physics2DEnabled = enabled;
}

void editor::Project::setDisabledPlugins(const std::set<std::string>& plugins){
    this->disabledPlugins = plugins;
}

const std::set<std::string>& editor::Project::getDisabledPlugins() const{
    return disabledPlugins;
}

void editor::Project::setLibraryPlugins(const std::map<std::string, std::string>& plugins){
    this->libraryPlugins = plugins;
}

const std::map<std::string, std::string>& editor::Project::getLibraryPlugins() const{
    return libraryPlugins;
}

std::vector<editor::NativePluginInfo> editor::Project::collectEnabledPlugins(bool warnInvalid) const{
    std::vector<NativePluginInfo> plugins;
    std::vector<std::string> missing;
    const std::vector<NativePluginInfo> found = NativePlugins::select(
        NativePlugins::scan(getProjectPath(), AppSettings::getPluginLibraryFolders()), disabledPlugins, libraryPlugins, &missing);
    if (warnInvalid) {
        for (const std::string& name : missing) {
            Out::warning("The project uses the %s plugin, which this computer's plugin library doesn't have", name.c_str());
        }
    }
    for (NativePluginInfo plugin : found) {
        const auto used = libraryPlugins.find(plugin.name);
        if (warnInvalid && plugin.library && used != libraryPlugins.end() && used->second != plugin.version) {
            Out::warning("The project was set up with the %s plugin %s, and the plugin library has %s",
                plugin.name.c_str(), used->second.empty() ? "without a version" : used->second.c_str(),
                plugin.version.empty() ? "it without a version" : plugin.version.c_str());
        }
        if (!plugin.error.empty()) {
            if (warnInvalid) {
                Out::warning("Plugin %s is left out: %s %s",
                    FileUtils::pathToGenericUtf8(NativePlugins::getProjectRelativePath(plugin.dir, getProjectPath())).c_str(),
                    NativePlugins::descriptorName, plugin.error.c_str());
            }
            continue;
        }
        if (warnInvalid) {
            for (const std::string& warning : plugin.warnings) {
                Out::warning("Plugin %s: %s %s",
                    FileUtils::pathToGenericUtf8(NativePlugins::getProjectRelativePath(plugin.dir, getProjectPath())).c_str(),
                    NativePlugins::descriptorName, warning.c_str());
            }
        }
        plugins.push_back(std::move(plugin));
    }
    return plugins;
}

bool editor::Project::isPhysics2DEnabled() const{
    return physics2DEnabled;
}

void editor::Project::setPhysics3DEnabled(bool enabled){
    this->physics3DEnabled = enabled;
}

bool editor::Project::isPhysics3DEnabled() const{
    return physics3DEnabled;
}

void editor::Project::setLuaEnabled(bool enabled){
    this->luaEnabled = enabled;
}

bool editor::Project::isLuaEnabled() const{
    return luaEnabled;
}

void editor::Project::setCapacities(const SceneMaxValues& capacities){
    // only what is raised above the engine default is kept
    for (const Capacity& row : capacityRows) {
        const unsigned int value = capacities.*row.value;
        this->capacities.*row.value = value > row.engineDefault ? value : 0u;
    }
}

const editor::SceneMaxValues& editor::Project::getCapacities() const{
    return capacities;
}

static bool isInsideRoot(const std::filesystem::path& path, const std::filesystem::path& root){
    std::error_code ec;
    std::filesystem::path relativePath = std::filesystem::relative(path, root, ec);
    if (ec || relativePath.empty()){
        return false;
    }

    return *relativePath.begin() != "..";
}

static std::filesystem::path resolveRootDir(const std::filesystem::path& projectPath, const std::filesystem::path& dir){
    if (dir.empty() || dir == "."){
        return projectPath;
    }
    if (dir.is_absolute()){
        return dir.lexically_normal();
    }
    return (projectPath / dir).lexically_normal();
}

static std::filesystem::path resolveAgainstRoot(const std::filesystem::path& root, const std::filesystem::path& relative){
    if (relative.empty()){
        return {};
    }
    if (relative.is_absolute()){
        return relative.lexically_normal();
    }
    return (root / relative).lexically_normal();
}

static std::filesystem::path normalizeAgainstRoot(const std::filesystem::path& root, const std::filesystem::path& path){
    if (path.empty()){
        return {};
    }

    std::filesystem::path normalizedPath = path.lexically_normal();
    if (!normalizedPath.is_absolute()){
        return normalizedPath;
    }

    std::error_code ec;
    std::filesystem::path relativePath = std::filesystem::relative(normalizedPath, root, ec);
    if (ec || relativePath.empty()){
        return normalizedPath;
    }

    return relativePath.lexically_normal();
}

std::filesystem::path editor::Project::getAssetsPath() const{
    return resolveRootDir(projectPath, assetsDir);
}

std::filesystem::path editor::Project::getLuaPath() const{
    return resolveRootDir(projectPath, luaDirOverride.empty() ? luaDir : luaDirOverride);
}

std::filesystem::path editor::Project::resolveAssetPath(const std::filesystem::path& assetRelative) const{
    return resolveAgainstRoot(getAssetsPath(), assetRelative);
}

std::filesystem::path editor::Project::normalizeToAssetsRelative(const std::filesystem::path& path) const{
    return normalizeAgainstRoot(getAssetsPath(), path);
}

bool editor::Project::isInsideAssetsPath(const std::filesystem::path& path) const{
    return isInsideRoot(resolveAssetPath(path), getAssetsPath());
}

std::filesystem::path editor::Project::resolveLuaPath(const std::filesystem::path& luaRelative) const{
    return resolveAgainstRoot(getLuaPath(), luaRelative);
}

std::filesystem::path editor::Project::resolveLuaSource(const std::filesystem::path& luaRelative) const{
    const std::string path = FileUtils::pathToGenericUtf8(luaRelative);
    if (Util::isLogicGraphFile(path))
        return ProjectUtils::buildLogicScript(this, resolveLuaPath(luaRelative));
    PluginScripts::Type type;
    if (PluginScripts::find(path, &type) && !type.cpp) {
        const fs::path relative = normalizeToLuaRelative(resolveLuaPath(luaRelative));
        return Util::isSafeRelativePath(relative) ? PluginScripts::getOutput(getScriptOutputPath(type.plugin), relative) : fs::path();
    }
    return resolveLuaPath(luaRelative);
}

std::filesystem::path editor::Project::normalizeToLuaRelative(const std::filesystem::path& path) const{
    return normalizeAgainstRoot(getLuaPath(), path);
}

std::filesystem::path editor::Project::resolveScriptHeader(const std::filesystem::path& path, const std::filesystem::path& headerPath) const{
    PluginScripts::Type type;
    if (PluginScripts::find(FileUtils::pathToGenericUtf8(path), &type) && type.cpp) {
        const fs::path relative = normalizeToProjectRelative(path);
        return Util::isSafeRelativePath(relative) ? PluginScripts::getOutput(getScriptOutputPath(type.plugin), relative, true) : fs::path();
    }
    return headerPath.empty() || headerPath.is_absolute() ? headerPath : getProjectPath() / headerPath;
}

bool editor::Project::isInsideScriptDirs(const std::filesystem::path& path) const{
    for (const std::filesystem::path& scriptDir : scriptDirs){
        if (isInsideRoot(path, resolveRootDir(projectPath, scriptDir))){
            return true;
        }
    }
    return false;
}

// Only a directory without project files can be moved as a whole: those are referenced
// from the project root and would need their own remap.
static bool holdsOnlyAssets(const std::filesystem::path& directory){
    std::error_code ec;
    for (auto it = std::filesystem::recursive_directory_iterator(directory, std::filesystem::directory_options::skip_permission_denied, ec);
         it != std::filesystem::recursive_directory_iterator(); ++it){
        const auto& entry = *it;
        if (!entry.is_regular_file() || !editor::FileUtils::isNarrowPath(entry.path())){
            continue;
        }

        const std::string path = entry.path().string();
        if (editor::Util::isSceneFile(path) || editor::Util::isBundleFile(path) || editor::Util::isMaterialFile(path) ||
            editor::Util::isScriptFile(path) || editor::Util::isShaderFile(path)){
            return false;
        }
    }

    return !ec;
}

// False when the path or a parent is a file
static bool canHoldDirectory(const std::filesystem::path& directory){
    std::error_code ec;
    std::filesystem::path existing = directory;
    // a broken link is in the way too
    while (!existing.empty() && !std::filesystem::exists(std::filesystem::symlink_status(existing, ec))){
        existing = existing.parent_path();
    }
    return !existing.empty() && std::filesystem::is_directory(existing, ec);
}

static bool sameFileContent(const std::filesystem::path& a, const std::filesystem::path& b){
    std::error_code ec;
    if (!std::filesystem::is_regular_file(a, ec) || !std::filesystem::is_regular_file(b, ec) ||
        std::filesystem::file_size(a, ec) != std::filesystem::file_size(b, ec) || ec){
        return false;
    }

    std::ifstream fileA(a, std::ios::binary);
    std::ifstream fileB(b, std::ios::binary);
    if (!fileA || !fileB){
        return false;
    }
    char bufferA[8192];
    char bufferB[8192];
    while (fileA && fileB){
        fileA.read(bufferA, sizeof(bufferA));
        fileB.read(bufferB, sizeof(bufferB));
        if (fileA.gcount() != fileB.gcount() ||
            !std::equal(bufferA, bufferA + fileA.gcount(), bufferB)){
            return false;
        }
    }
    return true;
}

// First destination file whose content differs from its source
static std::filesystem::path findContentClash(const std::filesystem::path& source, const std::filesystem::path& destination){
    std::error_code ec;
    if (!std::filesystem::is_directory(std::filesystem::symlink_status(source, ec))){
        if (std::filesystem::exists(source, ec) && std::filesystem::exists(destination, ec) &&
            !sameFileContent(source, destination)){
            return destination;
        }
        return {};
    }

    for (auto it = std::filesystem::recursive_directory_iterator(source, std::filesystem::directory_options::skip_permission_denied, ec);
         it != std::filesystem::recursive_directory_iterator(); ++it){
        if (!it->is_regular_file()){
            continue;
        }
        const std::filesystem::path target = destination / it->path().lexically_relative(source);
        if (std::filesystem::exists(target, ec) && !sameFileContent(it->path(), target)){
            return target;
        }
    }
    return {};
}

// Probes without changing anything: append mode, then a new uniquely named directory
static bool isWritableForSave(const std::filesystem::path& file){
    std::error_code ec;
    if (std::filesystem::exists(file, ec)){
        std::ofstream probe(file, std::ios::binary | std::ios::app);
        if (!probe){
            return false;
        }
    }

    std::random_device random;
    for (int attempt = 0; attempt < 4; attempt++){
        const std::filesystem::path probe = file.parent_path() / (".doriax-probe-" + std::to_string(random()));
        if (std::filesystem::create_directory(probe, ec)){
            std::filesystem::remove(probe, ec);
            return true;
        }
        if (ec){
            return false;
        }
    }
    return false;
}

bool editor::Project::visitAssetPathsInMaterialFiles(const std::function<bool(std::string&)>& transform, std::vector<std::filesystem::path>* failed, const fs::path& root){
    return visitMaterialFiles([&](Material& material) {
        bool materialChanged = visitTexturePaths(material.baseColorTexture, transform);
        materialChanged |= visitTexturePaths(material.emissiveTexture, transform);
        materialChanged |= visitTexturePaths(material.metallicRoughnessTexture, transform);
        materialChanged |= visitTexturePaths(material.occlusionTexture, transform);
        materialChanged |= visitTexturePaths(material.normalTexture, transform);
        for (auto& texture : material.shaderTextures){
            materialChanged |= visitTexturePaths(texture.second, transform);
        }
        return materialChanged;
    }, failed, root);
}

// visits the project's .material files, saving changes
bool editor::Project::visitMaterialFiles(const std::function<bool(Material&)>& visit, std::vector<std::filesystem::path>* failed, const fs::path& root){
    if (projectPath.empty()){
        return false;
    }

    std::error_code ec;
    bool changed = false;

    for (auto it = fs::recursive_directory_iterator(root.empty() ? projectPath : root, fs::directory_options::skip_permission_denied, ec);
         it != fs::recursive_directory_iterator(); ++it){
        const auto& entry = *it;
        if (!FileUtils::isNarrowPath(entry.path())){
            continue;
        }

        const std::string name = entry.path().filename().string();
        if (entry.is_directory() && !name.empty() && (name[0] == '.' || name == "build")){
            it.disable_recursion_pending();
            continue;
        }

        if (!entry.is_regular_file() || !Util::isMaterialFile(entry.path().string())){
            continue;
        }

        Material material;
        try {
            material = Stream::decodeMaterial(TextEncoding::loadYamlFile(entry.path()));
        } catch (const std::exception& e) {
            Out::warning("Could not read material %s: %s", entry.path().string().c_str(), e.what());
            continue;
        }

        if (!visit(material)){
            continue;
        }

        if (!FileUtils::writeFileReplacing(entry.path(), YAML::Dump(Stream::encodeMaterial(material)))){
            Out::error("Failed to write material: %s", entry.path().string().c_str());
            if (failed){
                failed->push_back(entry.path());
            }
            continue;
        }
        changed = true;
    }

    return changed;
}

static std::string checkRootDirOf(const std::filesystem::path& projectPath, const std::filesystem::path& dir, const std::string& name){
    const fs::path resolved = resolveRootDir(projectPath, dir);
    const std::string shown = "The " + name + " \"" + editor::FileUtils::pathToGenericUtf8(dir) + "\"";
    // ".." after a link goes up from where the link leads
    if (std::find(dir.begin(), dir.end(), fs::path("..")) != dir.end()){
        return shown + " has \"..\" in it; name the folder from the project's";
    }
    std::error_code projectEc;
    std::error_code dirEc;
    const fs::path realProject = fs::weakly_canonical(projectPath, projectEc);
    const fs::path real = fs::weakly_canonical(resolved, dirEc);
    const bool resolvedReal = !projectEc && !dirEc;
    fs::path inside;
    if (editor::FileUtils::isWithin(resolved, projectPath)){
        inside = resolved.lexically_normal().lexically_relative(projectPath.lexically_normal());
    }else if (resolvedReal && editor::FileUtils::isWithin(real, realProject)){
        inside = real.lexically_relative(realProject);
    }else{
        return shown + " is outside the project folder, and a project keeps its files inside it";
    }
    for (const fs::path& part : inside){
        const std::string folder = editor::FileUtils::pathToUtf8(part);
        if (!folder.empty() && folder != "." && folder[0] == '.'){
            return shown + " is a hidden folder, which the editor and exports leave out";
        }
    }
    if (!resolvedReal){
        return shown + " could not be checked: " + (projectEc ? projectEc : dirEc).message();
    }
    if (!editor::FileUtils::isWithin(real, realProject)){
        return shown + " leads outside the project folder through a link";
    }
    for (const fs::path& part : real.lexically_relative(realProject)){
        const std::string folder = editor::FileUtils::pathToUtf8(part);
        if (!folder.empty() && folder != "." && folder[0] == '.'){
            return shown + " leads to a hidden folder, which the editor and exports leave out";
        }
    }
    return "";
}

std::string editor::Project::checkRootDir(const std::filesystem::path& dir, const std::string& name) const{
    return checkRootDirOf(projectPath, dir, name);
}

// the maps the Terrain Editor and the AI tools made in a folder
static std::vector<std::filesystem::path> findTerrainMapFiles(const std::filesystem::path& folder, std::error_code& ec){
    std::vector<std::filesystem::path> maps;
    for (std::filesystem::directory_iterator it(folder, ec), end; !ec && it != end; it.increment(ec)){
        const std::string name = editor::FileUtils::pathToUtf8(it->path().filename());
        std::error_code fileEc;
        if (it->is_regular_file(fileEc) && (name.rfind("terrain_edit_", 0) == 0 || name.rfind("terrain_ai_", 0) == 0)){
            maps.push_back(it->path());
        }
    }
    return maps;
}

std::string editor::Project::checkTerrainMapsDir(const std::filesystem::path& dir, const std::filesystem::path& assetsDir) const{
    const std::string shown = "The terrain maps directory \"" + FileUtils::pathToGenericUtf8(dir) + "\"";
    const fs::path normal = normalizeDir(dir);
    // ".." after a link goes up from where the link leads
    if (dir.has_root_path() || normal.empty() || normal == "." || std::find(dir.begin(), dir.end(), fs::path("..")) != dir.end()){
        return shown + " is not a folder inside the assets directory";
    }
    for (const fs::path& part : normal){
        const std::string folder = FileUtils::pathToUtf8(part);
        if (!folder.empty() && folder[0] == '.'){
            return shown + " is a hidden folder, which the editor and exports leave out";
        }
    }
    if (projectPath.empty()){
        return "";
    }

    const fs::path root = resolveRootDir(projectPath, assetsDir);
    std::error_code rootEc;
    std::error_code dirEc;
    const fs::path realRoot = fs::weakly_canonical(root, rootEc);
    const fs::path real = fs::weakly_canonical(root / normal, dirEc);
    if (rootEc || dirEc){
        return shown + " could not be checked: " + (rootEc ? rootEc : dirEc).message();
    }
    const fs::path inside = real.lexically_relative(realRoot);
    if (inside.empty() || inside == "." || *inside.begin() == ".."){
        return shown + " leads outside the assets directory through a link";
    }
    for (const fs::path& part : inside){
        const std::string folder = FileUtils::pathToUtf8(part);
        if (!folder.empty() && folder[0] == '.'){
            return shown + " leads to a hidden folder, which the editor and exports leave out";
        }
    }
    if (!canHoldDirectory(root / normal)){
        return shown + " is a file or lies under one";
    }
    return "";
}

// Their undo steps hold paths that moved
void editor::Project::clearSceneHistories(){
    for (const SceneProject& sceneProject : scenes){
        CommandHandle::remove(sceneProject.id);
    }
}

bool editor::Project::changeTerrainMapsDir(const std::filesystem::path& newDir, std::string* error){
    auto fail = [&](const std::string& reason) {
        Out::error("%s", reason.c_str());
        if (error){
            *error = reason;
        }
        return false;
    };

    const std::string invalid = checkTerrainMapsDir(newDir, assetsDir);
    if (!invalid.empty()){
        return fail("Terrain maps directory not changed: " + invalid + ".");
    }
    const fs::path dir = normalizeDir(newDir);
    const fs::path oldPath = normalizeDir(getTerrainMapsPath());
    const fs::path newPath = normalizeDir(getAssetsPath() / dir);
    if (projectPath.empty() || oldPath == newPath){
        terrainMapsDir = dir;
        return true;
    }
    if (isAnyScenePlaying() || isAnyModelLoading()){
        return fail("Terrain maps directory not changed: a scene is playing, loading or saving, or a model is loading.");
    }

    // pending strokes would land in the old folder
    if (!TerrainMapFileWriter::get().flushAll()){
        return fail("Terrain maps directory not changed: a terrain map could not be written.");
    }

    std::error_code ec;
    std::vector<std::pair<fs::path, fs::path>> moves;
    if (fs::is_directory(oldPath, ec)){
        for (const fs::path& map : findTerrainMapFiles(oldPath, ec)){
            const fs::path target = newPath / map.filename();
            std::error_code targetEc;
            if (fs::exists(fs::symlink_status(target, targetEc))){
                return fail("Terrain maps directory not changed: " + FileUtils::pathToUtf8(target) + " already exists.");
            }
            moves.push_back({map, target});
        }
        if (ec){
            return fail("Terrain maps directory not changed: " + ec.message() + ".");
        }
    }
    if (moves.empty()){
        terrainMapsDir = dir;
        return true;
    }

    fs::create_directories(newPath, ec);
    if (!fs::is_directory(newPath, ec)){
        return fail("Terrain maps directory not changed: " + FileUtils::pathToUtf8(newPath) + " could not be created.");
    }

    // cleared to find the scenes the moves change
    std::set<uint32_t> modified;
    for (SceneProject& sceneProject : scenes){
        if (sceneProject.isModified){
            modified.insert(sceneProject.id);
            sceneProject.isModified = false;
        }
    }

    fs::path failed;
    std::string failure;
    std::string unsaved;
    {
        ClosedSceneRename closedScenes(this, moves);
        for (const auto& [from, to] : moves){
            fs::rename(from, to, ec);
            if (ec){
                failed = from;
                failure = ec.message();
                break;
            }
            closedScenes.moved(from, to);
            remapFilePaths(from, to, false);
        }
        if (failed.empty()){
            terrainMapsDir = dir;
        }
        clearSceneHistories();

        // open scenes keep the new paths on disk too
        for (SceneProject& sceneProject : scenes){
            if (sceneProject.isModified && !sceneProject.temporary && !sceneProject.filepath.empty()){
                if (!saveSceneToPath(sceneProject.id, sceneProject.filepath)){
                    unsaved += (unsaved.empty() ? "" : ", ") + FileUtils::pathToGenericUtf8(sceneProject.filepath);
                }
            }else if (modified.count(sceneProject.id)){
                sceneProject.isModified = true;
            }
        }
    }
    // only an empty folder is removed, never a link
    if (!fs::is_symlink(oldPath, ec)){
        fs::remove(oldPath, ec);
    }

    if (!failed.empty()){
        std::string reason = "Terrain maps directory not changed: " + FileUtils::pathToUtf8(failed) + " could not be moved (" + failure + ").";
        if (failed != moves.front().first){
            reason += " The maps before it moved, and their references follow them.";
        }
        if (!unsaved.empty()){
            reason += " These scenes could not be saved and still hold the old paths on disk: " + unsaved + ".";
        }
        return fail(reason);
    }
    if (!unsaved.empty()){
        return fail("Terrain maps moved, but these scenes could not be saved and still hold the old paths on disk: " + unsaved +
                    ". They keep the new paths in the editor and can be saved again.");
    }
    return true;
}

bool editor::Project::changeAssetRoots(const std::filesystem::path& newAssetsDir, const std::filesystem::path& newLuaDir, std::string* error){
    const fs::path oldAssetsRoot = getAssetsPath();
    const fs::path oldLuaRoot = getLuaPath();
    const fs::path newAssetsRoot = resolveRootDir(projectPath, newAssetsDir);
    const fs::path newLuaRoot = resolveRootDir(projectPath, newLuaDir);

    if (projectPath.empty()){
        assetsDir = newAssetsDir;
        luaDir = newLuaDir;
        return true;
    }

    auto fail = [&](const std::string& reason) {
        Out::error("%s", reason.c_str());
        if (error){
            *error = reason;
        }
        return false;
    };

    for (const auto& [dir, name] : {std::make_pair(newAssetsDir, "assets directory"), std::make_pair(newLuaDir, "Lua directory")}){
        const std::string outside = checkRootDir(dir, name);
        if (!outside.empty()){
            return fail("Asset directories not changed: " + outside);
        }
    }

    if (oldAssetsRoot == newAssetsRoot && oldLuaRoot == newLuaRoot){
        assetsDir = newAssetsDir;
        luaDir = newLuaDir;
        return true;
    }

    // a model would load from its old path, and the scenes are saved here
    if (isAnyScenePlaying() || isAnyModelLoading()){
        return fail("Asset directories not changed: a scene is playing, loading or saving, or a model is loading");
    }

    if (!canHoldDirectory(newAssetsRoot) || !canHoldDirectory(newLuaRoot)){
        return fail("Asset directories not changed: a new directory is a file or lies under one");
    }

    // Buffers must reach disk before their files move, as a play session does
    editor::getEditorHost().saveAllCodeEditors();
    if (!TerrainMapFileWriter::get().flushAll()){
        return fail("Asset directories not changed: a terrain map could not be written");
    }

    const bool assetsChanged = oldAssetsRoot != newAssetsRoot;
    const bool luaChanged = oldLuaRoot != newLuaRoot;

    std::error_code ec;

    // Scenes that are not open still hold references, so they are loaded and unloaded again
    std::vector<uint32_t> temporarilyLoaded;
    for (size_t i = 0; i < scenes.size(); i++){
        if (scenes[i].filepath.empty() || scenes[i].scene){
            continue;
        }
        const uint32_t sceneId = scenes[i].id;
        loadScene(scenes[i].filepath, false, false, true);
        temporarilyLoaded.push_back(sceneId);
    }

    // Scenes that failed to save stay loaded so their new paths are kept
    std::vector<fs::path> failedSaves;
    std::unordered_set<uint32_t> unsavedScenes;
    auto unloadTemporaryScenes = [&]() {
        for (uint32_t sceneId : temporarilyLoaded){
            SceneProject* sceneProject = getScene(sceneId);
            if (sceneProject && !unsavedScenes.count(sceneId)){
                deleteSceneProject(sceneProject);
            }
        }
    };

    std::vector<std::pair<fs::path, fs::path>> completedMoves;
    std::vector<std::pair<fs::path, fs::path>> keptExisting;
    bool relocationFailed = false;

    // Merges into an existing destination, so a folder whose files were relocated one
    // by one still ends up whole.
    std::function<bool(const fs::path&, const fs::path&)> moveEntry =
        [&](const fs::path& source, const fs::path& destination) {
        std::error_code moveEc;
        if (!fs::exists(source, moveEc)){
            return false;
        }

        // Never walk into a linked directory
        if (fs::is_directory(fs::symlink_status(source, moveEc))){
            fs::create_directories(destination, moveEc);
            bool moved = false;
            for (const auto& entry : fs::directory_iterator(source, moveEc)){
                moved |= moveEntry(entry.path(), destination / entry.path().filename());
                // Reporting a move here would point the reference at what stayed behind.
                if (relocationFailed){
                    return false;
                }
            }
            // Only removes the source when everything left it.
            fs::remove(source, moveEc);
            return moved;
        }

        if (fs::exists(destination, moveEc)){
            Out::warning("Kept the existing %s: the reference points at it and %s is no longer used",
                         destination.string().c_str(), source.string().c_str());
            keptExisting.emplace_back(source, destination);
            return false;
        }

        fs::create_directories(destination.parent_path(), moveEc);
        fs::rename(source, destination, moveEc);
        if (moveEc){
            // A root on another volume rejects rename, so the file is copied and only then dropped.
            std::error_code copyEc;
            fs::copy_file(source, destination, copyEc);
            if (copyEc){
                // A partial copy would pass as an already relocated file on the next attempt.
                std::error_code cleanupEc;
                fs::remove(destination, cleanupEc);

                Out::error("Failed to copy %s: %s", source.string().c_str(), copyEc.message().c_str());
                relocationFailed = true;
                return false;
            }
            if (!fs::remove(source, copyEc)){
                Out::warning("Copied %s but could not remove the original", source.string().c_str());
            }
        }

        completedMoves.emplace_back(source, destination);
        return true;
    };

    // Keeps the project on its previous roots when a relocation could not finish.
    auto undoMoves = [&]() {
        for (size_t i = completedMoves.size(); i > 0; i--){
            const auto& [source, destination] = completedMoves[i - 1];
            std::error_code undoEc;

            // A directory emptied by the move is gone by now.
            fs::create_directories(source.parent_path(), undoEc);

            // The copy fallback may have left the original in place.
            if (fs::exists(source, undoEc)){
                fs::remove(destination, undoEc);
                continue;
            }

            fs::rename(destination, source, undoEc);
            if (!undoEc){
                continue;
            }

            fs::copy_file(destination, source, undoEc);
            if (undoEc){
                // References still point here, so a partial copy would pass as the file itself.
                std::error_code cleanupEc;
                fs::remove(source, cleanupEc);

                Out::error("Could not restore %s, the file is at %s: %s", source.string().c_str(),
                           destination.string().c_str(), undoEc.message().c_str());
                continue;
            }
            fs::remove(destination, undoEc);
        }
    };

    std::map<fs::path, fs::path> relocations;

    // Files outside the new root are moved into it, keeping their layout relative to
    // the old root so references between them (a model and its textures) still match.
    struct Relocation {
        fs::path destination;
        // The file, or its model folder
        fs::path source;
        fs::path sourceDestination;
    };
    auto planRelocation = [&](const fs::path& absolutePath, const fs::path& oldRoot, const fs::path& newRoot) {
        std::error_code planEc;
        const fs::path relativeToOld = fs::relative(absolutePath, oldRoot, planEc);
        if (planEc || relativeToOld.empty() || *relativeToOld.begin() == ".."){
            return std::optional<Relocation>();
        }

        Relocation plan;
        plan.destination = (newRoot / relativeToOld).lexically_normal();
        plan.source = absolutePath;
        plan.sourceDestination = plan.destination;

        // Models carry sidecar files referenced from inside the model, so their folder
        // moves along when it holds nothing else.
        if (Util::isModelFile(absolutePath.string()) && relativeToOld.has_parent_path()){
            const fs::path modelDir = (oldRoot / relativeToOld.parent_path()).lexically_normal();
            if (!isInsideRoot(newRoot, modelDir) && holdsOnlyAssets(modelDir)){
                plan.source = modelDir;
                plan.sourceDestination = (newRoot / relativeToOld.parent_path()).lexically_normal();
            }
        }
        return std::optional<Relocation>(plan);
    };

    auto relocate = [&](const fs::path& absolutePath, const fs::path& oldRoot, const fs::path& newRoot) {
        if (relocationFailed || isInsideRoot(absolutePath, newRoot) || relocations.count(absolutePath)){
            return;
        }

        const std::optional<Relocation> plan = planRelocation(absolutePath, oldRoot, newRoot);
        if (!plan){
            Out::warning("Reference outside both asset directories was kept as is: %s", absolutePath.string().c_str());
            relocations[absolutePath] = absolutePath;
            return;
        }
        relocations[absolutePath] = plan->destination;

        if (moveEntry(plan->source, plan->sourceDestination)){
            Out::info("Moved %s to %s", plan->source.string().c_str(), plan->sourceDestination.string().c_str());
            return;
        }

        // Nothing moved: the reference only follows when the file is already there.
        std::error_code relocateEc;
        if (fs::exists(plan->destination, relocateEc)){
            return;
        }

        relocations[absolutePath] = absolutePath;
    };

    // relative() resolves links, so a linked destination shows up outside the root
    auto findEscape = [&](const fs::path& source, const fs::path& destination, const fs::path& newRoot) {
        if (!isInsideRoot(destination, newRoot)){
            return destination;
        }
        std::error_code walkEc;
        if (fs::is_directory(fs::symlink_status(source, walkEc))){
            for (auto it = fs::recursive_directory_iterator(source, fs::directory_options::skip_permission_denied, walkEc);
                 it != fs::recursive_directory_iterator(); ++it){
                const fs::path target = destination / it->path().lexically_relative(source);
                if (!isInsideRoot(target, newRoot)){
                    return target;
                }
            }
        }
        return fs::path();
    };

    auto findBlocker = [&](const std::vector<fs::path>& sources, const fs::path& oldRoot, const fs::path& newRoot) {
        for (const fs::path& source : sources){
            if (isInsideRoot(source, newRoot)){
                continue;
            }
            const std::optional<Relocation> plan = planRelocation(source, oldRoot, newRoot);
            if (!plan){
                continue;
            }
            const fs::path escape = findEscape(plan->source, plan->sourceDestination, newRoot);
            if (!escape.empty()){
                return escape.string() + " would leave " + newRoot.string() + " through a link";
            }
            const fs::path clash = findContentClash(plan->source, plan->sourceDestination);
            if (!clash.empty()){
                return clash.string() + " already exists and differs from the file the project references; move or rename one of them first";
            }
        }
        return std::string();
    };

    // Files the change rewrites
    auto findUnwritable = [&]() {
        std::vector<fs::path> files = {projectPath / "project.yaml"};
        for (const SceneProject& sceneProject : scenes){
            if (!sceneProject.filepath.empty()){
                files.push_back(sceneProject.filepath.is_relative() ? projectPath / sceneProject.filepath : sceneProject.filepath);
            }
        }
        for (const auto& [bundlePath, bundle] : entityBundles){
            files.push_back(projectPath / bundlePath);
        }
        if (assetsChanged){
            std::error_code walkEc;
            for (auto it = fs::recursive_directory_iterator(projectPath, fs::directory_options::skip_permission_denied, walkEc);
                 it != fs::recursive_directory_iterator(); ++it){
                if (!FileUtils::isNarrowPath(it->path())){
                    continue;
                }
                const std::string name = it->path().filename().string();
                if (it->is_directory() && !name.empty() && (name[0] == '.' || name == "build")){
                    it.disable_recursion_pending();
                    continue;
                }
                if (it->is_regular_file() && (Util::isMaterialFile(it->path().string()) || SpriteSheet::isSheetFile(it->path()))){
                    files.push_back(it->path());
                }
            }
        }
        for (const fs::path& file : files){
            if (!isWritableForSave(file)){
                return file.string() + " cannot be written";
            }
        }
        return std::string();
    };

    // Resolved before anything moves: a file that cannot be relocated aborts the whole change.
    std::vector<fs::path> assetSources;
    std::vector<fs::path> luaSources;

    const std::function<bool(std::string&)> assetCollect = [&](std::string& stored) {
        if (!stored.empty()){
            // the image of a sheet is made from it, the sheet moves
            const std::string sheetPath = SpriteSheet::getSheetPath(stored);
            assetSources.push_back(resolveAgainstRoot(oldAssetsRoot, fs::path(sheetPath.empty() ? stored : sheetPath)));
        }
        return false;
    };
    const std::function<bool(std::string&)> luaCollect = [&](std::string& stored) {
        if (!stored.empty()){
            luaSources.push_back(resolveAgainstRoot(oldLuaRoot, fs::path(stored)));
        }
        return false;
    };

    auto rebase = [&](std::string& stored, const fs::path& oldRoot, const fs::path& newRoot) {
        if (stored.empty()){
            return false;
        }

        // the image of a sheet follows the sheet
        const std::string sheetPath = SpriteSheet::getSheetPath(stored);
        const fs::path source = resolveAgainstRoot(oldRoot, fs::path(sheetPath.empty() ? stored : sheetPath));
        const auto relocated = relocations.find(source);
        const fs::path absolutePath = relocated != relocations.end() ? relocated->second : source;

        // A file left outside the new root keeps its stored path: re-basing it would
        // only turn it into a "../" reference the runtime cannot resolve.
        if (!isInsideRoot(absolutePath, newRoot)){
            return false;
        }

        std::error_code rebaseEc;
        const fs::path updated = fs::relative(absolutePath, newRoot, rebaseEc);
        if (rebaseEc || updated.empty()){
            return false;
        }

        std::string updatedPath = updated.lexically_normal().generic_string();
        if (!sheetPath.empty()){
            updatedPath = SpriteSheet::getImagePath(updatedPath);
        }
        if (updatedPath == stored){
            return false;
        }

        stored = updatedPath;
        return true;
    };

    const std::function<bool(std::string&)> assetTransform = [&](std::string& stored) {
        return rebase(stored, oldAssetsRoot, newAssetsRoot);
    };
    const std::function<bool(std::string&)> luaTransform = [&](std::string& stored) {
        return rebase(stored, oldLuaRoot, newLuaRoot);
    };

    // Walks every reference the project holds, writing back only what a visitor changed.
    auto visitReferences = [&](const std::function<bool(std::string&)>& assetVisitor,
                               const std::function<bool(std::string&)>& luaVisitor) {
        for (auto& sceneProject : scenes){
            if (!sceneProject.scene){
                continue;
            }

            bool sceneChanged = assetsChanged && visitAssetPathsInRegistry(sceneProject.scene, assetVisitor);
            sceneChanged |= luaChanged && visitLuaPathsInRegistry(sceneProject.scene, luaVisitor);

            if (!sceneChanged){
                continue;
            }

            sceneProject.isModified = true;
            sceneProject.needUpdateRender = true;
            if (!sceneProject.filepath.empty() && !saveSceneToPath(sceneProject.id, sceneProject.filepath)){
                failedSaves.push_back(sceneProject.filepath);
                unsavedScenes.insert(sceneProject.id);
            }
        }

        for (auto& [bundlePath, bundle] : entityBundles){
            if (!bundle.registry){
                continue;
            }

            bool bundleChanged = assetsChanged && visitAssetPathsInRegistry(bundle.registry.get(), assetVisitor);
            bundleChanged |= luaChanged && visitLuaPathsInRegistry(bundle.registry.get(), luaVisitor);

            if (!bundleChanged){
                continue;
            }

            bundle.isModified = true;
            saveEntityBundleToDisk(bundlePath);
            if (bundle.isModified){
                failedSaves.push_back(bundlePath);
            }
        }

        if (assetsChanged){
            visitAssetPathsInMaterialFiles(assetVisitor, &failedSaves);
        }
    };

    visitReferences(assetCollect, luaCollect);

    // every sheet goes with its images, never a folder it lists
    if (assetsChanged){
        for (const std::string& sheetPath : SpriteSheet::findAll(oldAssetsRoot)){
            const fs::path sheetFile = resolveAgainstRoot(oldAssetsRoot, FileUtils::pathFromUtf8(sheetPath));
            assetSources.push_back(sheetFile);
            try {
                for (const SpriteSheet::Entry& image : SpriteSheet::load(sheetFile).resolve(oldAssetsRoot)){
                    assetSources.push_back(resolveAgainstRoot(oldAssetsRoot, FileUtils::pathFromUtf8(image.path)));
                }
            } catch (const std::exception& e) {
                Out::warning("Could not read sprite sheet %s: %s", sheetPath.c_str(), e.what());
            }
        }
    }

    // Generated maps follow the assets root, moved before references resolve against it
    const fs::path oldTerrainMaps = oldAssetsRoot / terrainMapsDir;
    const fs::path newTerrainMaps = newAssetsRoot / terrainMapsDir;
    std::vector<fs::path> terrainMaps;
    std::string blocker;
    if (assetsChanged && fs::is_directory(oldTerrainMaps, ec) &&
            !isInsideRoot(oldTerrainMaps, newAssetsRoot) && !isInsideRoot(newAssetsRoot, oldTerrainMaps)){
        terrainMaps = findTerrainMapFiles(oldTerrainMaps, ec);
        if (ec){
            blocker = oldTerrainMaps.string() + " could not be read: " + ec.message();
        }
    }

    if (blocker.empty()){
        blocker = findBlocker(assetSources, oldAssetsRoot, newAssetsRoot);
    }
    if (blocker.empty()){
        blocker = findBlocker(luaSources, oldLuaRoot, newLuaRoot);
    }
    for (const fs::path& map : terrainMaps){
        if (!blocker.empty()){
            break;
        }
        const fs::path escape = findEscape(map, newTerrainMaps / map.filename(), newAssetsRoot);
        const fs::path clash = findContentClash(map, newTerrainMaps / map.filename());
        if (!escape.empty()){
            blocker = escape.string() + " would leave " + newAssetsRoot.string() + " through a link";
        }else if (!clash.empty()){
            blocker = clash.string() + " already exists and differs from the generated terrain map";
        }
    }
    if (blocker.empty()){
        blocker = findUnwritable();
    }
    if (blocker.empty()){
        fs::create_directories(newAssetsRoot, ec);
        fs::create_directories(newLuaRoot, ec);
        if (!fs::is_directory(newAssetsRoot, ec) || !fs::is_directory(newLuaRoot, ec)){
            blocker = "a new directory could not be created";
        }
    }
    if (!blocker.empty()){
        unloadTemporaryScenes();
        return fail("Asset directories not changed: " + blocker);
    }

    for (const fs::path& map : terrainMaps){
        moveEntry(map, newTerrainMaps / map.filename());
        if (relocationFailed){
            break;
        }
    }

    for (const fs::path& source : assetSources){
        relocate(source, oldAssetsRoot, newAssetsRoot);
    }
    for (const fs::path& source : luaSources){
        relocate(source, oldLuaRoot, newLuaRoot);
    }

    if (relocationFailed){
        undoMoves();
        unloadTemporaryScenes();
        return fail("Asset directories not changed: a referenced file could not be moved");
    }

    assetsDir = newAssetsDir;
    luaDir = newLuaDir;
    clearSceneHistories();

    // sheets first, so the textures rebased next find their images
    if (assetsChanged){
        visitAssetPathsInSheetFiles(assetTransform, &failedSaves);
        repackSpriteSheets();
    }
    visitReferences(assetTransform, luaTransform);

    // Folders the moves emptied, except the project and the configured roots
    for (const auto& [source, destination] : completedMoves){
        std::error_code removeEc;
        for (fs::path dir = source.parent_path(); isInsideRoot(dir, projectPath); dir = dir.parent_path()){
            if (fs::equivalent(dir, projectPath, removeEc) || fs::equivalent(dir, newAssetsRoot, removeEc) ||
                fs::equivalent(dir, newLuaRoot, removeEc)){
                break;
            }
            // A folder moved whole is already gone, and a link stays whatever its target holds
            const fs::file_status status = fs::symlink_status(dir, removeEc);
            if (status.type() == fs::file_type::not_found){
                continue;
            }
            if (!fs::is_directory(status) || !fs::remove(dir, removeEc)){
                break;
            }
        }
    }

    // Open tabs still hold the old path, where a later save would recreate the script.
    for (const auto& [source, destination] : completedMoves){
        remapWindowFilePath(source, destination);
        remapSettingsFiles(source, destination);
    }

    // Nothing moved here, so the tab is reopened on the file the reference took.
    // One that could not be saved is left alone, its content would be discarded.
    if (CodeEditor* codeEditor = editor::getEditorHost().getCodeEditor()){
        for (const auto& [source, destination] : keptExisting){
            if (codeEditor->isFileOpen(source.string()) && !codeEditor->isFileModified(source.string())){
                codeEditor->closeFile(source.string());
                codeEditor->openFile(destination.string());
            }
        }
    }

    unloadTemporaryScenes();

    if (!saveProjectFile()){
        failedSaves.push_back("project.yaml");
    }
    if (!failedSaves.empty()){
        std::string files;
        for (const fs::path& file : failedSaves){
            const fs::path shown = file.is_absolute() ? file.lexically_relative(projectPath) : file;
            files += (files.empty() ? "" : ", ") + shown.generic_string();
        }
        return fail("Asset directories changed, but these files could not be saved and still hold the old paths on disk: " +
                    files + ". Scenes and bundles keep the new paths in the editor and can be saved again");
    }
    return true;
}

void editor::Project::setPackNativeResources(bool enabled){
    packNativeResources = enabled;
}

void editor::Project::setCompressImages(bool enabled){
    compressImages = enabled;
}

bool editor::Project::shouldCompressImages() const{
    return compressImages;
}

void editor::Project::setImageQuality(int quality){
    imageQuality = std::clamp(quality, 1, 100);
}

int editor::Project::getImageQuality() const{
    return imageQuality;
}

void editor::Project::setVersionControlMetadata(bool enabled){
    versionControlMetadata = enabled;
}

bool editor::Project::hasVersionControlMetadata() const{
    return versionControlMetadata;
}

bool editor::Project::shouldPackNativeResources() const{
    return packNativeResources;
}

editor::ShaderOverrides& editor::Project::getShaderOverrides(){
    return shaderOverrides;
}

const editor::ShaderOverrides& editor::Project::getShaderOverrides() const{
    return shaderOverrides;
}

editor::SourceCodeExportSettings& editor::Project::getSourceCodeExportSettings(){
    return sourceCodeExportSettings;
}

const editor::SourceCodeExportSettings& editor::Project::getSourceCodeExportSettings() const{
    return sourceCodeExportSettings;
}

editor::DesktopExportSettings& editor::Project::getDesktopExportSettings(){
    return desktopExportSettings;
}

const editor::DesktopExportSettings& editor::Project::getDesktopExportSettings() const{
    return desktopExportSettings;
}

// Leading numeric parts of a version, stopping at the first part that is not a
// number. Saturates instead of dropping digits, so date-stamped build numbers
// keep every digit that separates one release from the next.
static std::vector<unsigned int> versionParts(const std::string& source, size_t maxParts) {
    std::vector<unsigned int> parts;
    size_t start = 0;
    while (parts.size() < maxParts && start <= source.size()) {
        const size_t dot = source.find('.', start);
        const size_t end = dot == std::string::npos ? source.size() : dot;

        unsigned long long part = 0;
        size_t digits = 0;
        for (size_t i = start; i < end && std::isdigit(static_cast<unsigned char>(source[i])); i++) {
            part = std::min(part * 10 + static_cast<unsigned>(source[i] - '0'), 0xFFFFFFFFull);
            digits++;
        }
        if (digits == 0) break;

        parts.push_back(static_cast<unsigned int>(part));
        if (dot == std::string::npos) break;
        start = dot + 1;
    }
    return parts;
}

editor::ApplicationSettings& editor::Project::getApplicationSettings(){
    return applicationSettings;
}

const editor::ApplicationSettings& editor::Project::getApplicationSettings() const{
    return applicationSettings;
}

std::string editor::Project::getApplicationName(const std::string& platformOverride) const{
    if (!platformOverride.empty()) return platformOverride;
    if (!applicationSettings.name.empty()) return applicationSettings.name;
    if (!name.empty()) return name;
    return "Doriax";
}

std::string editor::Project::getApplicationIdentifier(const std::string& platformOverride) const{
    if (!platformOverride.empty()) return platformOverride;
    if (!applicationSettings.identifier.empty()) return applicationSettings.identifier;
    return ApplicationSettings{}.identifier;
}

std::string editor::Project::getApplicationVersion(const std::string& platformOverride) const{
    if (!platformOverride.empty()) return platformOverride;
    if (!applicationSettings.version.empty()) return applicationSettings.version;
    return ApplicationSettings{}.version;
}

std::string editor::Project::getApplicationBuild(const std::string& platformOverride) const{
    if (!platformOverride.empty()) return platformOverride;
    return std::to_string(std::max(1u, applicationSettings.build));
}

unsigned int editor::Project::getApplicationVersionCode(unsigned int platformOverride) const{
    if (platformOverride > 0) return platformOverride;
    return std::max(1u, applicationSettings.build);
}

std::string editor::Project::getApplicationFileVersion(const std::string& platformOverride) const{
    return toFourPartVersion(platformOverride.empty() ? getApplicationVersion() : platformOverride);
}

std::string editor::Project::toAppleVersion(const std::string& source){
    const std::vector<unsigned int> parts = versionParts(source, 3);
    if (parts.empty()) return "1";

    std::string result = std::to_string(parts[0]);
    for (size_t i = 1; i < parts.size(); i++) {
        result += "." + std::to_string(parts[i]);
    }
    return result;
}

std::string editor::Project::toFourPartVersion(const std::string& source){
    const std::vector<unsigned int> parts = versionParts(source, 4);

    std::string result;
    for (size_t i = 0; i < 4; i++) {
        if (i > 0) result += ".";
        result += std::to_string(i < parts.size() ? std::min(65535u, parts[i]) : 0u);
    }
    return result;
}

editor::WebProjectSettings& editor::Project::getWebProjectSettings(){
    return webProjectSettings;
}

const editor::WebProjectSettings& editor::Project::getWebProjectSettings() const{
    return webProjectSettings;
}

editor::LinuxProjectSettings& editor::Project::getLinuxProjectSettings(){
    return linuxProjectSettings;
}

const editor::LinuxProjectSettings& editor::Project::getLinuxProjectSettings() const{
    return linuxProjectSettings;
}

editor::WindowsProjectSettings& editor::Project::getWindowsProjectSettings(){
    return windowsProjectSettings;
}

const editor::WindowsProjectSettings& editor::Project::getWindowsProjectSettings() const{
    return windowsProjectSettings;
}

editor::MacOSProjectSettings& editor::Project::getMacOSProjectSettings(){
    return macOSProjectSettings;
}

const editor::MacOSProjectSettings& editor::Project::getMacOSProjectSettings() const{
    return macOSProjectSettings;
}

editor::IOSProjectSettings& editor::Project::getIOSProjectSettings(){
    return iosProjectSettings;
}

const editor::IOSProjectSettings& editor::Project::getIOSProjectSettings() const{
    return iosProjectSettings;
}

editor::AndroidProjectSettings& editor::Project::getAndroidProjectSettings(){
    return androidProjectSettings;
}

const editor::AndroidProjectSettings& editor::Project::getAndroidProjectSettings() const{
    return androidProjectSettings;
}

uint32_t editor::Project::getStartSceneId() const{
    return startSceneId;
}

void editor::Project::setStartSceneId(uint32_t sceneId){
    startSceneId = sceneId;
}

editor::LoadingSettings& editor::Project::getLoadingSettings(){
    return loadingSettings;
}

const editor::LoadingSettings& editor::Project::getLoadingSettings() const{
    return loadingSettings;
}

editor::TerrainEditorSettings& editor::Project::getTerrainEditorSettings(){
    return terrainEditorSettings;
}

const editor::TerrainEditorSettings& editor::Project::getTerrainEditorSettings() const{
    return terrainEditorSettings;
}

bool editor::Project::isSimulateTouch() const{
    return simulateTouch;
}

void editor::Project::setSimulateTouch(bool simulateTouch){
    this->simulateTouch = simulateTouch;
}

Vector2 editor::Project::getPlayAspect() const{
    return playAspect;
}

void editor::Project::setPlayAspect(const Vector2& playAspect){
    this->playAspect = playAspect;
}

editor::CommandHistory* editor::Project::getProjectCommandHistory(){
    return &projectHistory;
}

uint32_t editor::Project::createNewScene(std::string sceneName, SceneType type){
    if (isAnyScenePlaying()){
        Out::warning("Cannot create a new scene while a scene is playing.");
        return NULL_PROJECT_SCENE;
    }

    uint32_t previousSceneId = getSelectedSceneId();

    checkUnsavedAndExecute(previousSceneId, [this, sceneName, type, previousSceneId]() {
        createNewSceneInternal(sceneName, type, previousSceneId);
    });

    return NULL_PROJECT_SCENE; // Scene may be created asynchronously
}

uint32_t editor::Project::createNewSceneInternal(std::string sceneName, SceneType type, uint32_t previousSceneId){
    uint32_t reusedSceneId = NULL_PROJECT_SCENE;
    if (previousSceneId != NULL_PROJECT_SCENE) {
        SceneProject* previousScene = getScene(previousSceneId);
        if (previousScene && previousScene->transientId) {
            reusedSceneId = previousSceneId;
            closeScene(previousSceneId, true);
        }
    }

    unsigned int nameCount = 2;
    std::string baseName = sceneName;
    bool foundName = true;
    while (foundName){
        foundName = false;
        for (auto& sceneProject : scenes) {
            std::string usedName = sceneProject.name;
            if (usedName == sceneName){
                sceneName = baseName + " " + std::to_string(nameCount);
                nameCount++;
                foundName = true;
            }
        }
    }

    SceneProject data;
    data.id = (reusedSceneId != NULL_PROJECT_SCENE) ? reusedSceneId : allocateSceneId();
    data.name = sceneName;
    data.transientId = true;
    data.scene = new Scene();
    data.sceneType = type;
    data.sceneRender = createSceneRender(data.sceneType, data.scene);
    data.defaultCamera = createDefaultCamera(data.sceneType, data.scene);
    data.isVisible = true;

    scenes.push_back(data);
    scenesRevision++;

    setSelectedSceneId(data.id);

    if (data.sceneType == SceneType::SCENE_3D){
        // Scene-appearance defaults for newly created 3D scenes. Loaded scenes keep
        // the values decoded from disk (see SceneRender3D constructor note).
        data.scene->setLightState(LightState::ON);
        data.scene->setGlobalIllumination(0.2);
        data.scene->setBackgroundColor(Vector4(0.25, 0.45, 0.65, 1.0));

        CreateEntityCmd sunCreator(this, data.id, "Sun", EntityCreationType::DIRECTIONAL_LIGHT);
        sunCreator.addProperty<Vector3>(ComponentType::Transform, "position", Vector3(0.0f, 10.0f, 0.0f));
        sunCreator.addProperty<float>(ComponentType::LightComponent, "intensity", 4.0f);
        sunCreator.addProperty<Vector3>(ComponentType::LightComponent, "direction", Vector3(-0.2f, -0.5f, 0.3f));
        sunCreator.addProperty<bool>(ComponentType::LightComponent, "shadows", true);
        sunCreator.addProperty<float>(ComponentType::LightComponent, "range", 100);
        sunCreator.execute();

        CreateEntityCmd skyCreator(this, data.id, "Sky", EntityCreationType::SKY);
        Texture defaultSky;
        ProjectUtils::setDefaultSkyTexture(defaultSky);
        skyCreator.addProperty<Texture>(ComponentType::SkyComponent, "texture", defaultSky);
        skyCreator.execute();

        clearSelectedEntities(data.id);
        getScene(data.id)->isModified = false; // New scene starts as unmodified
    } else if (data.sceneType == SceneType::SCENE_2D) {
        data.scene->setLightState(LightState::OFF);
        data.scene->setBackgroundColor(Vector4(0.231, 0.298, 0.475, 1.0));
    } else if (data.sceneType == SceneType::SCENE_UI) {
        data.scene->setLightState(LightState::OFF);
        data.scene->setBackgroundColor(Vector4(0.525, 0.525, 0.525, 1.0));
    }

    editor::getEditorHost().addNewSceneToDock(data.id);

    // Close the previous scene after the new one is created
    if (previousSceneId != NULL_PROJECT_SCENE && previousSceneId != reusedSceneId) {
        closeScene(previousSceneId, true);
    }

    return data.id;
}

editor::SceneProject* editor::Project::createRuntimeCloneFromSource(const SceneProject* source) {
    if (!source) {
        return nullptr;
    }

    std::unique_ptr<SceneProject> runtime(new SceneProject());
    runtime->opened = false;
    runtime->isModified = false;
    runtime->isVisible = false;
    runtime->needUpdateRender = false;
    runtime->filepath = source->filepath;

    fs::path fullPath = runtime->filepath;
    if (fullPath.is_relative()) {
        fullPath = getProjectPath() / fullPath;
    }

    YAML::Node sceneNode = TextEncoding::loadYamlFile(fullPath);
    Stream::decodeSceneProject(runtime.get(), sceneNode, true);
    // the file's id differs if loading replaced a duplicate
    runtime->id = source->id;
    //runtime->sceneRender = createSceneRender(runtime->sceneType, runtime->scene);
    runtime->defaultCamera = createDefaultCamera(runtime->sceneType, runtime->scene);
    Stream::decodeSceneProjectEntities(this, runtime.get(), sceneNode);
    // the scene camera, not defaultCamera, so one a script activates during init still wins
    if (runtime->sceneType == SceneType::SCENE_3D && getSceneCamera(runtime.get()) == NULL_ENTITY) {
        runtime->scene->setCamera(createRuntimeCamera3D(runtime->scene, source));
    }
    pauseEngineScene(runtime->scene, true);

    return runtime.release();
}

void editor::Project::updateSceneCppScripts(SceneProject* sceneProject) {
    if (!sceneProject || !sceneProject->scene) {
        return;
    }

    sceneProject->cppScripts.clear();

    std::unordered_set<std::string> uniqueScripts;
    auto scriptsArray = sceneProject->scene->getComponentArray<ScriptComponent>();

    for (int i = 0; i < scriptsArray->size(); i++) {
        const ScriptComponent& scriptComponent = scriptsArray->getComponentFromIndex(i);

        // a disabled script is built too, only not created
        for (const auto& scriptEntry : scriptComponent.scripts) {
            if (scriptEntry.type == ScriptType::LUA)
                continue;
            if (scriptEntry.path.empty())
                continue;

            fs::path fullPath = scriptEntry.path;
            if (fullPath.is_relative()) {
                fullPath = getProjectPath() / fullPath;
            }

            if (!std::filesystem::exists(fullPath)) {
                if (scriptEntry.enabled)
                    Out::error("Script file not found: %s", fullPath.string().c_str());
                continue;
            }

            std::string key = fullPath.lexically_normal().generic_string();
            if (!uniqueScripts.insert(key).second) {
                continue;
            }

            SceneScriptSource sceneScript;
            sceneScript.path = scriptEntry.path;
            sceneScript.headerPath = scriptEntry.headerPath;
            sceneScript.className = scriptEntry.className;
            sceneScript.properties = toScriptPropertyInfos(scriptEntry.properties);
            sceneProject->cppScripts.push_back(std::move(sceneScript));
        }
    }

    // loading and Play move the components
    std::sort(sceneProject->cppScripts.begin(), sceneProject->cppScripts.end(),
        [](const SceneScriptSource& a, const SceneScriptSource& b) { return a.path < b.path; });
}

void editor::Project::updateSceneBundles(SceneProject* sceneProject) {
    if (!sceneProject) {
        return;
    }

    sceneProject->bundles.clear();

    for (const auto& [bundlePath, bundle] : entityBundles) {
        if (bundle.instances.find(sceneProject->id) != bundle.instances.end()) {
            BundleSceneInfo info;
            info.bundlePath = bundlePath;
            info.functionName = Factory::bundleToFunctionName(bundlePath);
            sceneProject->bundles.push_back(std::move(info));
        }
    }
}

// The JSON of a .gltf, or the JSON chunk of a .glb
static nlohmann::json readGltfJson(const fs::path& path, uintmax_t size) {
    std::ifstream file(path, std::ios::binary);
    // magic, version, length, then the first chunk's length and type
    uint32_t header[5];
    if (!file.read(reinterpret_cast<char*>(header), sizeof(header)) || header[0] != 0x46546C67u) {
        file.clear();
        file.seekg(0);
        return nlohmann::json::parse(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>(), nullptr, false);
    }
    if (header[4] != 0x4E4F534Au || sizeof(header) + header[3] > size) {
        return {};
    }
    std::string text(header[3], '\0');
    file.read(text.data(), static_cast<std::streamsize>(text.size()));
    return nlohmann::json::parse(text, nullptr, false);
}

// External buffers MeshSystem::loadGLTF gives a model: each distinct buffer view a mesh component
// reads, plus a view per primitive for byte indices, integer colors, sparse morphs and baked transforms.
// The quantized attributes of a view share one of floats for each number of components.
static unsigned int countGltfExternalBuffers(const fs::path& path, bool merged) {
    struct Count {
        uintmax_t size = 0;
        fs::file_time_type time;
        unsigned int separate = 0;
        unsigned int merged = 0;
    };
    static std::mutex mutex;
    static std::unordered_map<std::string, Count> cache;

    std::error_code ec;
    const uintmax_t size = fs::file_size(path, ec);
    if (ec) {
        return 0;
    }
    const fs::file_time_type time = fs::last_write_time(path, ec);
    if (ec) {
        return 0;
    }

    std::lock_guard<std::mutex> lock(mutex);
    Count& count = cache[editor::FileUtils::pathToGenericUtf8(path.lexically_normal())];
    if (count.size == size && count.time == time) {
        return merged ? count.merged : count.separate;
    }
    count = {size, time};

    const nlohmann::json gltf = readGltfJson(path, size);
    try {
        const nlohmann::json& nodes = gltf.at("nodes");
        const nlohmann::json& meshes = gltf.at("meshes");
        const nlohmann::json& accessors = gltf.at("accessors");

        // buffers of the given mesh nodes put on one component
        auto countBuffers = [&](const std::vector<size_t>& meshNodes, bool baked) {
            std::set<std::pair<size_t, std::string>> views;
            unsigned int generated = 0;
            auto add = [&](const std::string& name, const nlohmann::json& accessor, bool copied) {
                const int component = accessor.value("componentType", 0);
                const bool quantized = component != TINYGLTF_COMPONENT_TYPE_FLOAT && component != TINYGLTF_COMPONENT_TYPE_UNSIGNED_INT &&
                    (name == "POSITION" || name == "NORMAL" || name == "TANGENT" || name.rfind("TEXCOORD_", 0) == 0);
                if (copied || (quantized && accessor.contains("sparse"))) {
                    generated++;
                } else if (accessor.contains("bufferView")) {
                    views.insert({accessor["bufferView"].get<size_t>(), quantized ? accessor.value("type", "") : ""});
                }
            };
            for (size_t node : meshNodes) {
                for (const nlohmann::json& primitive : meshes[nodes[node]["mesh"].get<size_t>()].at("primitives")) {
                    // skipped by the loader
                    if (!primitive.contains("indices")) {
                        continue;
                    }
                    const nlohmann::json& indices = accessors.at(primitive["indices"].get<size_t>());
                    add("", indices, indices.value("componentType", 0) == TINYGLTF_COMPONENT_TYPE_UNSIGNED_BYTE);

                    for (const auto& attribute : primitive.at("attributes").items()) {
                        const nlohmann::json& accessor = accessors.at(attribute.value().get<size_t>());
                        const std::string& name = attribute.key();
                        const int component = accessor.value("componentType", 0);
                        const std::string type = accessor.value("type", "");
                        const bool color = name == "COLOR_0" && type == "VEC3" &&
                            (component == TINYGLTF_COMPONENT_TYPE_UNSIGNED_BYTE || component == TINYGLTF_COMPONENT_TYPE_UNSIGNED_SHORT);
                        const bool bake = baked &&
                            (((name == "POSITION" || name == "NORMAL") && type == "VEC3") || (name == "TANGENT" && type == "VEC4"));
                        add(name, accessor, color || bake);
                    }

                    for (const nlohmann::json& target : primitive.value("targets", nlohmann::json::array())) {
                        for (const auto& attribute : target.items()) {
                            const nlohmann::json& accessor = accessors.at(attribute.value().get<size_t>());
                            add(attribute.key(), accessor, accessor.contains("sparse"));
                        }
                    }
                }
            }
            return static_cast<unsigned int>(views.size()) + generated;
        };

        std::vector<size_t> meshNodes;
        for (size_t i = 0; i < nodes.size(); i++) {
            if (nodes[i].contains("mesh") && nodes[i]["mesh"].get<size_t>() < meshes.size()) {
                meshNodes.push_back(i);
            }
        }

        if (meshNodes.size() == 1) {
            // the transform from the scene root down to a lone mesh node is baked
            size_t root = meshNodes[0];
            const size_t scene = gltf.value("scene", size_t(0));
            if (gltf.contains("scenes") && scene < gltf["scenes"].size()) {
                const nlohmann::json roots = gltf["scenes"][scene].value("nodes", nlohmann::json::array());
                if (!roots.empty()) {
                    root = roots[0].get<size_t>();
                }
            }
            count.separate = countBuffers(meshNodes, meshNodes[0] != root);
            count.merged = count.separate;
        } else {
            // a child mesh per node, or all of them baked onto the root when merged
            for (size_t node : meshNodes) {
                count.separate = std::max(count.separate, countBuffers({node}, false));
            }
            count.merged = countBuffers(meshNodes, true);
        }
    } catch (const nlohmann::json::exception&) {
        count.separate = 0;
        count.merged = 0;
    }
    return merged ? count.merged : count.separate;
}

editor::SceneMaxValues editor::Project::getBundleMaxValues() const {
    SceneMaxValues maxValues;
    for (const BundleSceneInfo& info : collectAllBundles()) {
        const EntityBundle* bundle = getEntityBundle(info.bundlePath);
        if (bundle && bundle->registry) {
            calculateMaxValues(bundle->registry.get(), maxValues);
        }
    }
    return maxValues;
}

// The most that the scenes, the bundles and the project's capacities hold, and at least
// the engine default: the count of a scene misses what scripts make, and can miss a model's
editor::SceneMaxValues editor::Project::getExportCapacities() const {
    // a script can spawn a bundle that no scene places
    SceneMaxValues sizes = getBundleMaxValues();
    auto merge = [&sizes](const SceneMaxValues& values) {
        for (const Capacity& row : capacityRows) {
            sizes.*row.value = std::max(sizes.*row.value, values.*row.value);
        }
        sizes.maxSpriteAnimationFrames = std::max(sizes.maxSpriteAnimationFrames, values.maxSpriteAnimationFrames);
    };
    for (const SceneProject& sceneProject : scenes) {
        merge(sceneProject.maxValues);
    }
    merge(capacities);

    for (const Capacity& row : capacityRows) {
        sizes.*row.value = std::max(sizes.*row.value, row.engineDefault);
    }
    // an animation can play every frame of a sprite
    sizes.maxSpriteAnimationFrames = std::max(sizes.maxSpriteAnimationFrames, sizes.maxSpriteFrames);
    return sizes;
}

void editor::Project::warnPlayCapacities() {
    const auto now = std::chrono::steady_clock::now();
    if (!isPlaySessionActive() || now < playCapacitiesCheck) {
        return;
    }
    playCapacitiesCheck = now + std::chrono::seconds(1);

    std::vector<PlayRuntimeScene> runtimeScenes;
    {
        std::scoped_lock lock(playSessionMutex);
        if (activePlaySession && activePlaySession->started) {
            runtimeScenes = activePlaySession->runtimeScenes;
        }
    }
    SceneMaxValues made;
    for (const PlayRuntimeScene& entry : runtimeScenes) {
        if (entry.initialized && entry.runtime && entry.runtime->scene) {
            calculateMaxValues(entry.runtime->scene, made, true);
        }
    }

    // an animation holds at least the frames of a sprite, and has no row of its own
    const unsigned int animationHolds = std::max(playCapacities.maxSpriteAnimationFrames, playCapacities.maxSpriteFrames);
    if (made.maxSpriteAnimationFrames > animationHolds) {
        made.maxSpriteFrames = std::max(made.maxSpriteFrames, made.maxSpriteAnimationFrames);
        playCapacities.maxSpriteFrames = animationHolds;
    }
    for (const Capacity& row : capacityRows) {
        unsigned int& holds = playCapacities.*row.value;
        if (made.*row.value > holds) {
            Out::warning("%s: Play made %u and an export holds %u. Raise it in Project Settings > Build > Capacities",
                row.label, made.*row.value, holds);
            // once in a Play
            holds = std::numeric_limits<unsigned int>::max();
        }
    }
}

void editor::Project::calculateMaxValues(const EntityRegistry* registry, SceneMaxValues& maxValues, bool inPlay) const {
    if (!registry) {
        return;
    }

    auto meshes = registry->getComponentArray<MeshComponent>();
    for (size_t i = 0; i < meshes->size(); ++i) {
        const MeshComponent& mesh = meshes->getComponentFromIndex(i);
        maxValues.maxSubmeshes = std::max(maxValues.maxSubmeshes, mesh.numSubmeshes);
        maxValues.maxExternalBuffers = std::max(maxValues.maxExternalBuffers, mesh.numExternalBuffers);
    }

    auto skins = registry->getComponentArray<SkinComponent>();
    for (size_t i = 0; i < skins->size(); ++i) {
        maxValues.maxBones = std::max(maxValues.maxBones,
            static_cast<unsigned int>(skins->getComponentFromIndex(i).bonesMatrix.size()));
    }

    // models are not loaded on a command line export
    auto addModelFile = [&](const std::string& filename, bool merged) {
        if (filename.empty() || inPlay) {
            return;
        }
        fs::path path = resolveAssetPath(FileUtils::pathFromUtf8(filename));
        if (FbxImporter::isFbxFile(path)) {
            path = getImportedModelPath(path);
        }
        std::string extension = path.extension().string();
        std::transform(extension.begin(), extension.end(), extension.begin(), ::tolower);
        if (extension == ".glb" || extension == ".gltf") {
            maxValues.maxExternalBuffers = std::max(maxValues.maxExternalBuffers, countGltfExternalBuffers(path, merged));
        }
    };

    auto models = registry->getComponentArray<ModelComponent>();
    for (size_t i = 0; i < models->size(); ++i) {
        const ModelComponent& model = models->getComponentFromIndex(i);
        addModelFile(model.filename, model.mergeStaticMeshes);
    }

    // foliage chunks are merged models
    auto terrains = registry->getComponentArray<TerrainComponent>();
    for (size_t i = 0; i < terrains->size(); ++i) {
        for (const TerrainFoliageLayer& layer : terrains->getComponentFromIndex(i).foliageLayers) {
            addModelFile(layer.meshPath, true);
        }
    }

    if (inPlay) {
        // a hidden child has no box
        auto containers = registry->getComponentArray<UIContainerComponent>();
        for (size_t i = 0; i < containers->size(); ++i) {
            maxValues.maxContainerBoxes = std::max(maxValues.maxContainerBoxes, containers->getComponentFromIndex(i).numBoxes);
        }
    } else {
        // a box per child with a layout; numBoxes needs a UI update
        std::unordered_map<Entity, unsigned int> boxes;
        auto transforms = registry->getComponentArray<Transform>();
        const auto layout = registry->getComponentId<UILayoutComponent>();
        for (size_t i = 0; i < transforms->size(); ++i) {
            if (!registry->getSignature(transforms->getEntity(i)).test(layout)) {
                continue;
            }
            // as the UI does, up to the nearest one with a layout
            Entity parent = transforms->getComponentFromIndex(i).parent;
            while (parent != NULL_ENTITY && !registry->getSignature(parent).test(layout)) {
                const Transform* transform = transforms->findComponent(parent);
                parent = transform ? transform->parent : NULL_ENTITY;
            }
            if (parent != NULL_ENTITY && registry->getSignature(parent).test(registry->getComponentId<UIContainerComponent>())) {
                maxValues.maxContainerBoxes = std::max(maxValues.maxContainerBoxes, ++boxes[parent]);
            }
        }
    }

    auto sprites = registry->getComponentArray<SpriteComponent>();
    for (size_t i = 0; i < sprites->size(); ++i) {
        const SpriteComponent& sprite = sprites->getComponentFromIndex(i);
        maxValues.maxSpriteFrames = std::max(maxValues.maxSpriteFrames, sprite.numFramesRect);
    }

    auto points = registry->getComponentArray<PointsComponent>();
    for (size_t i = 0; i < points->size(); ++i) {
        const PointsComponent& pointsComponent = points->getComponentFromIndex(i);
        maxValues.maxSpriteFrames = std::max(maxValues.maxSpriteFrames, pointsComponent.numFramesRect);
    }

    // SpriteAnimationComponent.frames / framesTime are HybridArray<int, MAX_SPRITE_ANIMATION_FRAMES>.
    // Their counts are independent of (and can exceed) a sprite's numFramesRect (e.g. a ping-pong
    // sequence reuses frame indices), and the generated component code writes them with unchecked
    // operator[].
    auto spriteAnims = registry->getComponentArray<SpriteAnimationComponent>();
    for (size_t i = 0; i < spriteAnims->size(); ++i) {
        const SpriteAnimationComponent& spriteAnim = spriteAnims->getComponentFromIndex(i);
        maxValues.maxSpriteAnimationFrames = std::max({maxValues.maxSpriteAnimationFrames, spriteAnim.framesSize, spriteAnim.framesTimeSize});
    }

    // a script can animate every frame of an image
    if (!inPlay) {
        auto images = registry->getComponentArray<ImageComponent>();
        for (size_t i = 0; i < images->size(); ++i) {
            maxValues.maxSpriteAnimationFrames = std::max(maxValues.maxSpriteAnimationFrames, (unsigned int)images->getComponentFromIndex(i).frames.size());
        }
    }

    auto tilemaps = registry->getComponentArray<TilemapComponent>();
    for (size_t i = 0; i < tilemaps->size(); ++i) {
        const TilemapComponent& tilemap = tilemaps->getComponentFromIndex(i);
        maxValues.maxTilemapTilesRect = std::max(maxValues.maxTilemapTilesRect, tilemap.numTilesRect);
        maxValues.maxTilemapTiles = std::max(maxValues.maxTilemapTiles, tilemap.numTiles);
        maxValues.maxTilemapFrames = std::max(maxValues.maxTilemapFrames, tilemap.numFrames);
    }

    auto bodies2d = registry->getComponentArray<Body2DComponent>();
    for (size_t i = 0; i < bodies2d->size(); ++i) {
        const Body2DComponent& body = bodies2d->getComponentFromIndex(i);
        maxValues.maxShapes2D = std::max(maxValues.maxShapes2D, static_cast<unsigned int>(body.numShapes));
        for (size_t s = 0; s < body.numShapes; ++s) {
            maxValues.maxShapePoints2D = std::max(maxValues.maxShapePoints2D, static_cast<unsigned int>(body.shapes[s].numVertices));
        }
    }

    auto bodies3d = registry->getComponentArray<Body3DComponent>();
    for (size_t i = 0; i < bodies3d->size(); ++i) {
        const Body3DComponent& body = bodies3d->getComponentFromIndex(i);
        maxValues.maxShapes3D = std::max(maxValues.maxShapes3D, static_cast<unsigned int>(body.numShapes));
        for (size_t s = 0; s < body.numShapes; ++s) {
            // an export keeps the lists of a mesh that a script makes outside the arrays
            if (inPlay && body.shapes[s].source == Shape3DSource::RAW_MESH) {
                continue;
            }
            maxValues.maxShapeVertices3D = std::max(maxValues.maxShapeVertices3D, static_cast<unsigned int>(body.shapes[s].numVertices));
            maxValues.maxShapeIndices3D = std::max(maxValues.maxShapeIndices3D, static_cast<unsigned int>(body.shapes[s].numIndices));
        }
    }
}

// The scene file and the bundle versions its instances hold, which it doesn't store
std::string editor::Project::hashShaderKeySources(const SceneProject* sceneProject, const YAML::Node& sceneNode, const std::string& contentHash) const {
    std::string sources = contentHash.empty() ? Stream::hashSceneContent(sceneNode) : contentHash;
    for (const auto& bundlePath : sceneNode["bundles"]) {
        auto it = sceneProject->bundleHashes.find(bundlePath.as<std::string>());
        sources += "\n" + bundlePath.as<std::string>() + " " + (it != sceneProject->bundleHashes.end() ? it->second : std::string());
    }
    return SHA1::hash(sources);
}

bool editor::Project::hasStaleShaderKeys(const SceneProject* sceneProject, const YAML::Node& sceneNode, const std::string& contentHash) const {
    // older editors saved keys without a hash
    if (!sceneNode["shaderKeysHash"]) {
        return !sceneNode["shaderKeys"];
    }
    // An empty hash explicitly marks stale keys. Avoid emitting the whole scene to compare it.
    const auto hash = sceneNode["shaderKeysHash"].as<std::string>();
    return hash.empty() || hash != hashShaderKeySources(sceneProject, sceneNode, contentHash);
}

void editor::Project::collectSceneShaderKeys(const SceneProject* sceneProject, std::set<ShaderKey>& keys, bool includeRuntimeEntities) const {
    if (!sceneProject || !sceneProject->scene) {
        return;
    }

    Scene* scene = sceneProject->scene;
    const bool hasReflectionProbes = scene->getComponentArray<ReflectionProbeComponent>()->size() > 0;
    RenderSystem* renderSystem = scene->getSystem<RenderSystem>().get();
    // for what never drew, as in a headless editor
    const RenderSystem::SceneShading authoredShading = renderSystem->getAuthoredSceneShading();

    // resolve the effective custom shader (component > scene default > built-in) from the
    // strings rather than the cached customShaderId, which lags a reload frame after a
    // scene-default change and is zeroed by the build-fail fallback
    auto effectiveShaderId = [&](const std::string& shader, ShaderType type) -> uint16_t {
        return ShaderPool::registerCustomShader(shader.empty() ? scene->getDefaultCustomShader(type) : shader);
    };

    // the runtime falls back to the built-in variant when a custom shader fails to build,
    // so always collect the customId-0 key alongside a custom one
    const auto* fog = scene->findComponentFromIndex<FogComponent>(0);
    const bool volumetric = fog && fog->volumetricEnabled;
    if (volumetric) {
        keys.insert(ShaderPool::getShaderKey(ShaderType::FROXEL, 0));
        if (fog->volumetricTemporal) keys.insert(ShaderPool::getShaderKey(ShaderType::FROXEL, 1));
    }
    if (scene->isClusteredLighting())
        keys.insert(ShaderPool::getShaderKey(ShaderType::CLUSTER_LIGHTS, 0));
    auto insertKeys = [&](ShaderType type, uint64_t properties, uint16_t customShaderId) {
        auto add = [&](ShaderType pass) {
            // Export the local-light variant even if the authored lights are
            // all directional. Scripts can add point lights after loading.
            if ((pass == ShaderType::MESH || pass == ShaderType::VOLUME_MESH) && !customShaderId &&
                scene->isClusteredLighting() && (properties & (1u << 3))){
                properties &= ~(1ull << 33);
                const auto clustered = (properties & ~(1ull << 28)) | (1ull << 33);
                keys.insert(ShaderPool::getShaderKey(pass, clustered));
            }
            keys.insert(ShaderPool::getShaderKey(pass, properties, customShaderId));
            if (customShaderId != 0) keys.insert(ShaderPool::getShaderKey(pass, properties, 0));
        };
        add(type);
        // Keep the analytic variants for devices without compute.
        if (volumetric && type == ShaderType::MESH && (properties & (1u << 12))) add(ShaderType::VOLUME_MESH);
        if (volumetric && type == ShaderType::WATER && (properties & 1u)) add(ShaderType::VOLUME_WATER);
    };

    // Foliage entities are created at runtime and kept out of sceneProject->entities, so the
    // authored list alone would export the field without its instanced variant.
    std::vector<Entity> shaderEntities = sceneProject->entities;
    auto meshSystem = scene->getSystem<MeshSystem>();
    auto terrains = scene->getComponentArray<TerrainComponent>();
    for (size_t i = 0; i < terrains->size(); ++i) {
        const std::vector<Entity> foliage = meshSystem->getFoliageEntities(terrains->getEntity(i));
        shaderEntities.insert(shaderEntities.end(), foliage.begin(), foliage.end());
    }
    // Nor are the nodes a model builds as it loads
    const std::vector<Entity> modelNodes = ProjectUtils::getUnlistedModelNodes(scene, shaderEntities);
    shaderEntities.insert(shaderEntities.end(), modelNodes.begin(), modelNodes.end());
    std::unordered_set<Entity> listed(shaderEntities.begin(), shaderEntities.end());
    // Nor are the entities scripts create during Play; the editor's own are in the system pool
    if (includeRuntimeEntities) {
        for (Entity entity : scene->getEntityList()) {
            if (EntityManager::isUserEntity(entity) && listed.count(entity) == 0) {
                shaderEntities.push_back(entity);
            }
        }
    }

    // a cube sky's maps come once its texture has loaded, and meshes draw without them until then
    auto skys = scene->getComponentArray<SkyComponent>();
    const bool cubeSkyLoads = authoredShading.ibl && skys->size() > 0 &&
        effectiveShaderId(skys->getComponentFromIndex(0).shader, ShaderType::SKYBOX) == 0;
    RenderSystem::SceneShading loadingShading = authoredShading;
    loadingShading.ibl = false;

    if (scene->isComputeSkinning())
        keys.insert(ShaderPool::getShaderKey(ShaderType::SKINNING_COMPUTE, 0));

    // Particle actions create the target's instance component at start, after export.
    std::unordered_set<Entity> particleMeshes;
    for (Entity id : shaderEntities){
        if (!scene->isEntityCreated(id) || !scene->findComponent<ParticlesComponent>(id)) continue;
        const auto* action = scene->findComponent<ActionComponent>(id);
        if (action && action->target != NULL_ENTITY && scene->findComponent<MeshComponent>(action->target))
            particleMeshes.insert(action->target);
    }
    if (!particleMeshes.empty()){
        keys.insert(ShaderPool::getShaderKey(ShaderType::MESH_PARTICLES, 0));
        keys.insert(ShaderPool::getShaderKey(ShaderType::MESH_PARTICLES, 1));
    }

    const InstancedMeshComponent particleInstances;
    // the variants loadMesh takes from the scene as authored
    auto insertAuthoredMeshKeys = [&](Entity entity, const MeshComponent& mesh, unsigned int s, Signature signature) {
        const TerrainComponent* terrain = scene->findComponent<TerrainComponent>(entity);
        RenderSystem::SubmeshAttributes attributes = RenderSystem::getSubmeshAttributes(mesh, s, signature.test(scene->getComponentId<SkinComponent>()));
        // a terrain's grid, built as it first draws, has positions and normals
        if (terrain) {
            attributes.normal = true;
        }
        const InstancedMeshComponent* instmesh = terrain ? nullptr : scene->findComponent<InstancedMeshComponent>(entity);
        if (instmesh && instmesh->gpuCulling){
            keys.insert(ShaderPool::getShaderKey(ShaderType::MESH_PARTICLES, 1));
            if (instmesh->occlusionCulling){
                keys.insert(ShaderPool::getShaderKey(ShaderType::HIZ, 0));
                keys.insert(ShaderPool::getShaderKey(ShaderType::MESH_OCCLUSION, 0));
            }
        }
        auto insertFor = [&](const RenderSystem::SceneShading& sceneShading) {
            const RenderSystem::SubmeshShading shading = renderSystem->getSubmeshShading(entity, mesh, s, attributes, sceneShading, instmesh, terrain);
            insertKeys(ShaderType::MESH, shading.properties, shading.shaderFileId);
            // whether it casts shadows or not
            insertKeys(ShaderType::DEPTH, shading.depthProperties, shading.shaderFileId);
            if (shading.gbuffer) {
                insertKeys(ShaderType::GBUFFER, shading.gbufferProperties, shading.shaderFileId);
            }
        };
        insertFor(authoredShading);
        if (cubeSkyLoads) insertFor(loadingShading);
        if (!terrain && !instmesh && particleMeshes.count(entity)){
            instmesh = &particleInstances;
            insertFor(authoredShading);
            if (cubeSkyLoads) insertFor(loadingShading);
        }
    };

    // The scene file omits generated sprite geometry. Build one untextured
    // quad with the runtime code, without loading any of the scene's images.
    std::unique_ptr<MeshComponent> spriteQuad;

    // a sky drawn by a shader file is filtered into its lighting as the probes are
    bool capturedSky = false;
    for (Entity entity : shaderEntities) {
        // a script can remove it in Play
        if (!scene->isEntityCreated(entity)) continue;

        Signature signature = scene->getSignature(entity);

        if (signature.test(scene->getComponentId<MeshComponent>())) {
            const MeshComponent& mesh = scene->getComponent<MeshComponent>(entity);
            const bool isTerrain = signature.test(scene->getComponentId<TerrainComponent>());
            if (signature.test(scene->getComponentId<SpriteComponent>()) && mesh.buffer.getSize() == 0) {
                if (!spriteQuad) {
                    spriteQuad = std::make_unique<MeshComponent>();
                    SpriteComponent sprite;
                    sprite.width = sprite.height = 1;
                    CameraComponent camera;
                    meshSystem->createSprite(sprite, *spriteQuad, camera);
                }
                spriteQuad->submeshes[0].material = mesh.submeshes[0].material;
                spriteQuad->receiveLights = mesh.receiveLights;
                spriteQuad->receiveIBL = mesh.receiveIBL;
                spriteQuad->receiveShadows = mesh.receiveShadows;
                spriteQuad->castShadows = mesh.castShadows;
                insertAuthoredMeshKeys(entity, *spriteQuad, 0, signature);
            }
            for (unsigned int s = 0; s < mesh.numSubmeshes; ++s) {
                const Submesh& submesh = mesh.submeshes[s];
                // the variants it draws with now: a reload keeps them until the new ones have built, and a cube sky loads
                if (mesh.loaded || submesh.shader) {
                    const uint16_t customShaderId = isTerrain ? 0 : effectiveShaderId(submesh.material.shader, ShaderType::MESH);
                    insertKeys(ShaderType::MESH, submesh.shaderProperties, customShaderId);
                    insertKeys(ShaderType::DEPTH, submesh.depthShaderProperties, customShaderId);
                    if (submesh.gbufferShader) {
                        insertKeys(ShaderType::GBUFFER, submesh.gbufferShaderProperties, customShaderId);
                    }
                }
                // and the ones loadMesh takes from the scene as it is: before anything drew, or after a sky or light change
                if (isTerrain || mesh.buffer.getSize() > 0 || mesh.numExternalBuffers > 0) {
                    insertAuthoredMeshKeys(entity, mesh, s, signature);
                }
            }
        }

        if (signature.test(scene->getComponentId<UIComponent>())) {
            const UIComponent& ui = scene->getComponent<UIComponent>(entity);
            // a text has its font atlas once it draws
            const TextComponent* text = scene->findComponent<TextComponent>(entity);
            const uint16_t shaderId = effectiveShaderId(ui.shader, ShaderType::UI);
            if (ui.loaded || ui.shaderRender) insertKeys(ShaderType::UI, ui.shaderProperties, shaderId);
            // A loaded image or text can still be drawing its previous variant.
            insertKeys(ShaderType::UI, RenderSystem::getUIShaderProperties(text || !ui.texture.empty() || !ui.texture.getId().empty(),
                text != nullptr, text && text->richText), shaderId);
        }

        if (signature.test(scene->getComponentId<PointsComponent>())) {
            const PointsComponent& pts = scene->getComponent<PointsComponent>(entity);
            const uint32_t properties = (pts.loaded || pts.shaderRender) ? pts.shaderProperties : RenderSystem::getPointsShaderProperties(pts);
            insertKeys(ShaderType::POINTS, properties, effectiveShaderId(pts.shader, ShaderType::POINTS));
            keys.insert(ShaderPool::getShaderKey(ShaderType::POINT_PARTICLES, 0));
            keys.insert(ShaderPool::getShaderKey(ShaderType::POINT_PARTICLES, 1));
        }

        // lines and the sky have one variant, known before they are drawn
        if (signature.test(scene->getComponentId<LinesComponent>())) {
            const LinesComponent& ln = scene->getComponent<LinesComponent>(entity);
            insertKeys(ShaderType::LINES, ShaderPool::getLinesProperties(false, true), effectiveShaderId(ln.shader, ShaderType::LINES));
        }

        if (signature.test(scene->getComponentId<SkyComponent>())) {
            const SkyComponent& sky = scene->getComponent<SkyComponent>(entity);
            const uint16_t skyShaderId = effectiveShaderId(sky.shader, ShaderType::SKYBOX);
            insertKeys(ShaderType::SKYBOX, 0, skyShaderId);
            capturedSky = capturedSky || skyShaderId != 0;
        }

        // from the authored fields, as the cached variant lacks fog while the editor hides it
        if (signature.test(scene->getComponentId<WaterComponent>())) {
            const WaterComponent& water = scene->getComponent<WaterComponent>(entity);
            const bool sceneFog = scene->getComponentArray<FogComponent>()->size() > 0;
            // shadow lights counted as RenderSystem::checkLightsAndShadow does
            bool sceneShadows = false;
            if (scene->getLightState() != LightState::OFF){
                auto lights = scene->getComponentArray<LightComponent>();
                for (size_t i = 0; i < lights->size(); i++){
                    sceneShadows = sceneShadows || lights->getComponentFromIndex(i).shadows;
                }
            }
            keys.insert(ShaderPool::getShaderKey(ShaderType::WATER_WAKE, 0));
            insertKeys(ShaderType::WATER, ShaderPool::getWaterProperties(sceneFog, water.depthEffects, water.planarReflection,
                sceneShadows && water.receiveShadows, water.refraction, water.waveType == WaterWaveType::OCEAN, water.surfHeight > 0.0f, !water.foamTexture.empty()),
                effectiveShaderId(water.shader, ShaderType::WATER));
            if (water.underwater) {
                insertKeys(ShaderType::UNDERWATER, 0, effectiveShaderId(water.shader, ShaderType::WATER));
            }
        }
    }

    // what scripts destroyed or put back before the end
    if (includeRuntimeEntities) {
        for (ShaderKey key : renderSystem->getRequestedShaders()) {
            const ShaderType type = ShaderPool::getShaderTypeFromKey(key);
            const uint64_t properties = ShaderPool::getPropertiesFromKey(key);
            const uint16_t shaderId = ShaderPool::getCustomIdFromKey(key);
            insertKeys(type, properties, shaderId);
            // for devices without compute
            if (type == ShaderType::VOLUME_MESH) insertKeys(ShaderType::MESH, properties, shaderId);
            if (type == ShaderType::VOLUME_WATER) insertKeys(ShaderType::WATER, properties, shaderId);
        }
    }

    if (scene->isGTAOEnabled()) {
        keys.insert(ShaderPool::getShaderKey(ShaderType::GTAO, 0));
        keys.insert(ShaderPool::getShaderKey(ShaderType::GTAO_BLUR, 0));
        keys.insert(ShaderPool::getShaderKey(ShaderType::GTAO_BLUR_COMPUTE, 0));
    }

    if (hasReflectionProbes || capturedSky) {
        keys.insert(ShaderPool::getShaderKey(ShaderType::PROBE_FILTER, 0));
    }

    if (scene->isSSREnabled()) {
        keys.insert(ShaderPool::getShaderKey(ShaderType::SSR, 0));
        keys.insert(ShaderPool::getShaderKey(ShaderType::SSR_BLUR, 0));
        // HDR can change at runtime and depends on the device's render targets.
        keys.insert(ShaderPool::getShaderKey(ShaderType::SSR_BLUR_COMPUTE, 0));
        keys.insert(ShaderPool::getShaderKey(ShaderType::SSR_BLUR_COMPUTE, 1));
        keys.insert(ShaderPool::getShaderKey(ShaderType::COMPOSITE, 0));
    }

    // scripts can turn bloom and tone mapping on at any time
    keys.insert(ShaderPool::getShaderKey(ShaderType::BLOOM_DOWNSAMPLE, 0));
    keys.insert(ShaderPool::getShaderKey(ShaderType::BLOOM_DOWNSAMPLE_COMPUTE, 0));
    keys.insert(ShaderPool::getShaderKey(ShaderType::BLOOM_DOWNSAMPLE_COMPUTE, 1));
    keys.insert(ShaderPool::getShaderKey(ShaderType::BLOOM_UPSAMPLE, 0));
    keys.insert(ShaderPool::getShaderKey(ShaderType::TONEMAP, 0));

    // disabled passes ship too: the generated scene carries the whole chain
    for (const PostProcessPass& pass : scene->getPostProcessPasses()) {
        insertKeys(ShaderType::POSTPROCESS, 0, ShaderPool::registerCustomShader(pass.shader));
    }

    // fixed resolution upscales with it and a scene stack is presented with it
    keys.insert(ShaderPool::getShaderKey(ShaderType::BLIT, 0));

    // 2D lights with shadows render occluder segments through the shadow2d
    // pass. The runtime additionally gates on an enabled Occluder2D existing
    // (RenderSystem::loadLights2D), but scripts can spawn occluders at runtime,
    // so a shadow-casting light alone is enough to require the shader.
    {
        auto lights2d = scene->getComponentArray<Light2DComponent>();
        for (int i = 0; i < (int)lights2d->size(); i++) {
            if (lights2d->getComponentFromIndex(i).shadows) {
                keys.insert(ShaderPool::getShaderKey(ShaderType::SHADOW2D, 0));
                break;
            }
        }
    }

    // a script can turn the sky blend on or off, so its meshes ship with 'Fsk' and without
    if (authoredShading.fog) {
        const std::set<ShaderKey> sceneKeys = keys;
        for (ShaderKey key : sceneKeys) {
            const bool fogSky = key & (1u << 5);
            const auto type = ShaderPool::getShaderTypeFromKey(key);
            if ((type == ShaderType::MESH || type == ShaderType::VOLUME_MESH) && (fogSky || skys->size() > 0)) {
                keys.insert(ShaderPool::normalizeKey(key ^ (1u << 5)));
            }
        }
    }
}

void editor::Project::buildStandaloneShaderCache() {
    // the generated main.cpp registers every scene stack, so any of them can be loaded
    std::set<ShaderKey> shaderKeys;
    for (const auto& sceneProject : getScenes()) {
        std::set<ShaderKey> sceneKeys = sceneProject.shaderKeys;
        // stored keys are only as new as the last save of that scene
        collectSceneShaderKeys(&sceneProject, sceneKeys);
        shaderKeys.insert(sceneKeys.begin(), sceneKeys.end());
    }

    if (loadingSettings.splash.enabled) {
        for (bool textured : {false, true}) {
            shaderKeys.insert(ShaderPool::getShaderKey(ShaderType::UI, RenderSystem::getUIShaderProperties(textured, false, false)));
        }
    }

    ShaderBuilder builder;
    builder.buildMissingShaders(shaderKeys, this);
}

void editor::Project::invalidateCustomShaders() {
    // Drop the editor's compiled cache for shader files, free their GPU handles, and
    // flag every renderable that uses one so RenderSystem recompiles it on the next draw.
    editor::ShaderBuilder::invalidateCustomShaders();
    ShaderPool::destroyCustomShaders();
    flagCustomShaderUsers(nullptr);
}

void editor::Project::invalidateCustomShader(const std::string& shader) {
    // with the graphs that call it as a function
    for (const std::string& changed : editor::ShaderBuilder::invalidateCustomShader(shader)) {
        ShaderPool::destroyCustomShader(ShaderPool::registerCustomShader(changed));
        flagCustomShaderUsers(&changed);
    }
}

void editor::Project::forEachLoadedScene(const std::function<void(SceneProject&)>& visit) {
    for (SceneProject& sceneProject : scenes) {
        if (sceneProject.scene)
            visit(sceneProject);
    }

    std::scoped_lock lock(playSessionMutex);
    if (activePlaySession) {
        for (const auto& entry : activePlaySession->runtimeScenes) {
            if (entry.ownedRuntime && entry.runtime && entry.runtime->scene)
                visit(*entry.runtime);
        }
    }
}

void editor::Project::flagCustomShaderUsers(const std::string* shader) {
    // graph previews draw outside the project scenes
    if (GraphEditorWindow* graphEditor = editor::getEditorHost().getGraphEditorWindow())
        graphEditor->reloadPreviews();

    forEachLoadedScene([shader](SceneProject& sceneProject) {
        Scene* scene = sceneProject.scene;

        // a slot draws with its own shader, else the scene default
        auto uses = [shader](const std::string& own, const std::string& sceneDefault) {
            const std::string& resolved = own.empty() ? sceneDefault : own;
            return shader ? resolved == *shader : !resolved.empty();
        };

        // needReload is only consumed while the scene draws, and the idle loop skips
        // scenes that are not flagged, so the redraw has to be requested here. Saving a
        // shader file is not a command, so nothing else would request it.
        auto flagReload = [&sceneProject](bool& needReload, bool usesShader) {
            if (!usesShader)
                return;
            needReload = true;
            sceneProject.needUpdateRender = true;
        };

        // every component, not just the authored ones: generated foliage and Play
        // entities lost their handles too
        auto flagComponents = [&](auto* componentArray, auto&& usesShader) {
            for (size_t i = 0; i < componentArray->size(); i++) {
                auto& component = componentArray->getComponentFromIndex(i);
                flagReload(component.needReload, usesShader(component));
            }
        };

        const std::string sceneMesh = scene->getDefaultMeshShader();
        flagComponents(scene->getComponentArray<MeshComponent>(), [&](const MeshComponent& mesh) {
            for (unsigned int s = 0; s < mesh.numSubmeshes; s++) {
                if (uses(mesh.submeshes[s].material.shader, sceneMesh))
                    return true;
            }
            return false;
        });
        flagComponents(scene->getComponentArray<UIComponent>(), [&](const UIComponent& ui) {
            return uses(ui.shader, scene->getDefaultUIShader());
        });
        flagComponents(scene->getComponentArray<PointsComponent>(), [&](const PointsComponent& points) {
            return uses(points.shader, scene->getDefaultPointsShader());
        });
        flagComponents(scene->getComponentArray<LinesComponent>(), [&](const LinesComponent& lines) {
            return uses(lines.shader, scene->getDefaultLinesShader());
        });
        flagComponents(scene->getComponentArray<SkyComponent>(), [&](const SkyComponent& sky) {
            return uses(sky.shader, scene->getDefaultSkyShader());
        });
        flagComponents(scene->getComponentArray<WaterComponent>(), [&](const WaterComponent& water) {
            return uses(water.shader, scene->getDefaultWaterShader());
        });

        // post-process passes hold their shader directly, so the chain is rebuilt whole
        const std::vector<PostProcessPass>& passes = scene->getPostProcessPasses();
        const bool passUses = shader ? std::any_of(passes.begin(), passes.end(), [&](const PostProcessPass& pass) { return pass.shader == *shader; })
                                     : !passes.empty();
        if (passUses) {
            scene->getSystem<RenderSystem>()->needReloadPostProcess();
            sceneProject.needUpdateRender = true;
        }
    });
}

std::set<std::string> editor::Project::getTerrainImages() {
    std::set<std::string> images;
    const auto add = [&images](const Texture& texture) {
        if (!texture.isFramebuffer() && !texture.getPath().empty())
            images.insert(texture.getPath());
    };
    forEachLoadedScene([&](SceneProject& sceneProject) {
        auto terrains = sceneProject.scene->getComponentArray<TerrainComponent>();
        for (size_t i = 0; i < terrains->size(); i++) {
            TerrainComponent& terrain = terrains->getComponentFromIndex(i);
            add(terrain.heightMap);
            add(terrain.materialMap);
            for (const Texture& blendMap : terrain.blendMaps)
                add(blendMap);
            for (const TerrainFoliageLayer& layer : terrain.foliageLayers)
                add(layer.densityMap);
            for (TerrainSurfaceLayer& layer : terrain.surfaceLayers)
                forEachTerrainLayerTexture(layer, add);
        }
    });
    return images;
}

bool editor::Project::reloadChangedTextures() {
    auto now = std::chrono::steady_clock::now();
    if (textureChecks.empty()) {
        // a round a second at most
        if (now < nextTextureRound)
            return false;
        nextTextureRound = now + std::chrono::seconds(1);
        const std::vector<std::string> loaded = Texture::getLoadedFiles();
        std::set<std::string> files = getTerrainImages();
        files.insert(loaded.begin(), loaded.end());
        textureChecks.assign(files.begin(), files.end());
        // files no longer loaded are forgotten
        for (auto it = textureFileTimes.begin(); it != textureFileTimes.end();) {
            if (std::binary_search(textureChecks.begin(), textureChecks.end(), it->first))
                ++it;
            else
                it = textureFileTimes.erase(it);
        }
    }

    // a few each frame, and one decode at most
    bool reloaded = false;
    for (int checks = 0; checks < 32 && !textureChecks.empty(); checks++) {
        const std::string file = std::move(textureChecks.back());
        textureChecks.pop_back();

        std::error_code ec;
        fs::file_time_type time = fs::last_write_time(FileUtils::pathFromUtf8(FileData::getSystemPath(file)), ec);
        if (ec)
            continue;

        auto [known, added] = textureFileTimes.emplace(file, time);
        // one still being written waits for the next round
        if (added || known->second == time || FileUtils::isBeingWritten(time))
            continue;

        // one that fails to read is tried again when it changes
        known->second = time;
        // what the brushes write is already in memory
        const bool terrain = getTerrainImages().count(file) > 0;
        if (terrain && TerrainMapFileWriter::get().wrote(resolveAssetPath(FileUtils::pathFromUtf8(file)), time))
            continue;

        bool reshaped = false;
        reloaded = Texture::reloadFile(file, reshaped);
        if (reshaped)
            flagTextureUsers(file);
        // terrains keep the pixels of their maps
        if (terrain) {
            reloadTextureFile(file);
            reloaded = true;
        }
        break;
    }

    // idle scenes draw only when asked
    if (reloaded) {
        for (SceneProject& sceneProject : scenes)
            sceneProject.needUpdateRender = true;
    }

    return reloaded;
}

void editor::Project::flagTextureUsers(const std::string& path) {
    forEachLoadedScene([&path](SceneProject& sceneProject) {
        Scene* scene = sceneProject.scene;

        // transparency picks the pipeline, the size a sprite's quad
        auto meshes = scene->getComponentArray<MeshComponent>();
        for (size_t i = 0; i < meshes->size(); i++) {
            MeshComponent& mesh = meshes->getComponentFromIndex(i);
            for (unsigned int s = 0; s < mesh.numSubmeshes; s++) {
                if (mesh.submeshes[s].material.baseColorTexture.getPath() == path) {
                    mesh.needReload = true;
                    if (SpriteComponent* sprite = scene->findComponent<SpriteComponent>(meshes->getEntity(i))) {
                        sprite->needUpdateSprite = true;
                        // a frame in pixels, normalized by the new size
                        if (!sprite->pixelFrameRect.isNormalized())
                            sprite->needUpdateFrameRect = true;
                    }
                    break;
                }
            }
        }

        auto images = scene->getComponentArray<ImageComponent>();
        for (size_t i = 0; i < images->size(); i++) {
            UIComponent* ui = scene->findComponent<UIComponent>(images->getEntity(i));
            if (ui && ui->texture.getPath() == path)
                images->getComponentFromIndex(i).needUpdatePatches = true;
        }

        auto particles = scene->getComponentArray<PointsComponent>();
        for (size_t i = 0; i < particles->size(); i++) {
            PointsComponent& points = particles->getComponentFromIndex(i);
            if (points.texture.getPath() == path)
                points.needReload = true;
        }
    });
}

Entity editor::Project::getSceneCamera(const SceneProject* sceneProject) const {
    // removing the CameraComponent leaves mainCamera set
    if (sceneProject->mainCamera != NULL_ENTITY && sceneProject->scene->isEntityCreated(sceneProject->mainCamera)
            && sceneProject->scene->findComponent<CameraComponent>(sceneProject->mainCamera)) {
        return sceneProject->mainCamera;
    } else if (sceneProject->defaultCamera != NULL_ENTITY) {
        return sceneProject->defaultCamera;
    } else {
        return sceneProject->scene->getCamera();
    }
}

// camera, poses and boxes before init(), as an export has them
void editor::Project::prepareRuntimeScripts(const PlayRuntimeScene& entry) {
    if (entry.initialized || entry.initializing || !entry.runtime || !entry.runtime->scene) return;

    // what the scene holds before its scripts, saved or not, is what an export counts
    calculateMaxValues(entry.runtime->scene, playCapacities);

    // the edited scene keeps its editor camera for now
    if (entry.ownedRuntime) {
        Entity camera = getSceneCamera(entry.runtime);
        if (camera != NULL_ENTITY) {
            entry.runtime->scene->setCamera(camera);
        }
    }

    // bodies and joints made while editing hold the meshes and places of then
    Scene* scene = entry.runtime->scene;
    auto remake = [](auto components, auto flag) {
        for (size_t i = 0; i < components->size(); ++i) {
            components->getComponentFromIndex(i).*flag = true;
        }
    };
    remake(scene->getComponentArray<Body2DComponent>(), &Body2DComponent::needReloadBody);
    remake(scene->getComponentArray<Body3DComponent>(), &Body3DComponent::needReloadBody);
    remake(scene->getComponentArray<Joint2DComponent>(), &Joint2DComponent::needUpdateJoint);
    remake(scene->getComponentArray<Joint3DComponent>(), &Joint3DComponent::needUpdateJoint);

    scene->prepareScripts();
}

void editor::Project::prepareRuntimeScene(PlayRuntimeScene& entry) {
    if (!entry.runtime || !entry.runtime->scene) return;

    entry.runtime->scene->getSystem<MeshSystem>()->setFoliagePreviewEntity(NULL_ENTITY);

    // without one, Scene::load() falls back to the engine default camera
    Entity camera = getSceneCamera(entry.runtime);
    if (camera != NULL_ENTITY) {
        entry.runtime->scene->setCamera(camera);
    }

    // play reuses the edit-time Scene without a reload, so re-arm reflection
    // probes: "On Load" (and static capture-once) probes should capture the
    // game's starting state, not keep the edit-mode capture
    auto probes = entry.runtime->scene->getComponentArray<ReflectionProbeComponent>();
    for (size_t i = 0; i < probes->size(); ++i) {
        ReflectionProbeComponent& probe = probes->getComponentFromIndex(i);
        probe.needUpdate = true;
        probe.captureRevision++;
    }

    entry.runtime->scene->getSystem<ActionSystem>()->resetRunningActions();

    entry.runtime->scene->getSystem<UISystem>()->clearAnchorReferenceSize();
    pauseEngineScene(entry.runtime->scene, false);
    entry.runtime->scene->getSystem<NetworkSystem>()->setPaused(false);

    entry.initialized = true;

    if (entry.runtime->sceneRender){
        entry.runtime->sceneRender->setPlayMode(true);
    }
}

void editor::Project::cleanupPlaySession(const std::shared_ptr<PlaySession>& session) {
    if (!session) {
        return;
    }

    std::vector<PlayRuntimeScene> runtimeScenes;
    {
        std::scoped_lock lock(playSessionMutex);
        runtimeScenes.swap(session->runtimeScenes);
    }

    for (const auto& entry : runtimeScenes) {
        SceneProject* runtime = entry.runtime;
        if (!runtime) {
            continue;
        }

        SceneManager::removeScenePtr(entry.sourceSceneId);

        if (entry.ownedRuntime) {
            deleteSceneProject(runtime);
            delete runtime;
        }
    }
}

// the next Play may paint others under the same ids
void editor::Project::forgetPlayTextures(const PlaySession& session) const {
    for (const std::string& id : TextureDataPool::getDataIds()) {
        // the editor's own windows keep theirs
        if (!session.dataTextures.count(id) && id.rfind("editor:", 0) != 0) {
            TextureDataPool::invalidate(id);
            TexturePool::invalidate(id);
        }
    }
}

struct editor::Project::SceneFile {
    fs::path path;
    fs::file_time_type time;
    std::uintmax_t size;
    std::string hash;
    YAML::Node root;
    std::string contentHash;
    uint32_t sceneToClose;
    bool confirmed = false;
    uint64_t revision = 0;
};

bool editor::Project::loadScene(fs::path filepath, bool opened, bool isNewScene, bool loadSceneData){
    return loadSceneInternal(filepath, opened, isNewScene, loadSceneData, nullptr);
}

bool editor::Project::loadSceneInternal(fs::path filepath, bool opened, bool isNewScene, bool loadSceneData, const SceneFile* prepared){
    // Both outside the try so a failure can undo exactly what was built. The file is
    // parsed before anything is appended, so only this call's own entry may be popped.
    SceneProject* targetScene = nullptr;
    bool appendedScene = false;
    uint32_t previousId = NULL_PROJECT_SCENE;
    bool idClaimed = false;
    auto discard = [&]() {
        // a decode that threw may hold another scene's id
        if (targetScene && !idClaimed) targetScene->id = previousId;
        discardHalfLoadedScene(targetScene, appendedScene);
        // a failed open leaves a listed scene its id
        if (targetScene && !appendedScene) targetScene->id = previousId;
    };
    try {
        fs::path fullPath = filepath;
        if (fullPath.is_relative()) {
            fullPath = getProjectPath() / fullPath;
        }

        editor::getEditorHost().reportLoadingProgress("Loading scene");
        // Before reading, so a write during the load still counts
        std::error_code timeError;
        const auto fileTime = prepared ? prepared->time : (opened ? fs::last_write_time(fullPath, timeError) : fs::file_time_type{});
        const auto fileHash = prepared ? prepared->hash : (opened ? hashFile(fullPath) : std::string());
        YAML::Node sceneNode = prepared ? prepared->root : TextEncoding::loadYamlFile(fullPath);

        if (isNewScene) {
            scenes.emplace_back();
            scenesRevision++;
            appendedScene = true;
            targetScene = &scenes.back();
            std::error_code ec;
            fs::path relPath = fs::relative(fullPath, getProjectPath(), ec);
            if (ec || relPath.empty()) {
                scenes.pop_back();
                scenesRevision++;
                appendedScene = false;
                Out::error("Scene filepath must be relative to project path: %s", fullPath.string().c_str());
                return false;
            }
            targetScene->filepath = relPath;
            if (*relPath.begin() == "..") {
                Out::warning("Scene file is outside the project folder and cannot be saved or exported until it is moved inside: %s", fullPath.lexically_normal().string().c_str());
            }
        } else {
            auto it = std::find_if(scenes.begin(), scenes.end(),
                [this, &fullPath](const SceneProject& scene) { 
                    fs::path scenePath = scene.filepath;
                    if (scenePath.is_relative()) {
                        scenePath = getProjectPath() / scenePath;
                    }
                    return scenePath == fullPath; 
                });
            targetScene = &(*it);

            if (targetScene->scene != nullptr || targetScene->sceneRender != nullptr) {
                Out::error("Scene is already loaded");
                return false;
            }
        }

        previousId = targetScene->id;
        Stream::decodeSceneProject(targetScene, sceneNode, loadSceneData);
        // before anything is filed under it
        claimSceneId(targetScene, previousId);
        idClaimed = true;

        // Before the renderer exists, so the camera restore below picks it up
        applyRetainedSceneState(*targetScene);

        if (loadSceneData){
            targetScene->sceneRender = createSceneRender(targetScene->sceneType, targetScene->scene);

            // Null when decoding produced no Scene, as a file that parses as YAML but
            // holds nothing usable does. Everything below assumes both exist.
            if (!targetScene->sceneRender) {
                Out::error("Scene file has no usable scene data: %s", fullPath.string().c_str());
                editor::getEditorHost().registerAlert("Error", "Failed to open scene file!\n" + FileUtils::pathToUtf8(filepath));
                discard();
                return false;
            }

            if (targetScene->editorCameraState.IsDefined()) {
                Camera* editorCam = targetScene->sceneRender->getCamera();
                if (editorCam) {
                    float zoom = 0.0f;
                    float walkSpeedOffset = 0.0f;
                    Stream::decodeEditorCamera(editorCam, targetScene->editorCameraState, zoom, walkSpeedOffset);
                    if ((targetScene->sceneType == SceneType::SCENE_2D || targetScene->sceneType == SceneType::SCENE_UI) && zoom > 0.0f) {
                        static_cast<SceneRender2D*>(targetScene->sceneRender)->setZoom(zoom);
                    }
                    if (targetScene->sceneType == SceneType::SCENE_3D) {
                        static_cast<SceneRender3D*>(targetScene->sceneRender)->setWalkSpeedOffset(walkSpeedOffset);
                    }
                }
            }

            targetScene->bundleHashes.clear();
            loadSceneProjectData(targetScene, sceneNode);
            targetScene->shaderKeysStale = hasStaleShaderKeys(targetScene, sceneNode, prepared ? prepared->contentHash : std::string());
        }

        if (opened){
            // Sync linked materials with latest file contents on disk
            for (Entity entity : targetScene->entities) {
                editor::getEditorHost().reportLoadingProgress();
                MeshComponent* mesh = targetScene->scene->findComponent<MeshComponent>(entity);
                if (!mesh) continue;

                for (unsigned int submeshIndex = 0; submeshIndex < mesh->numSubmeshes; submeshIndex++) {
                    Material& material = mesh->submeshes[submeshIndex].material;
                    if (material.name.empty()) continue;

                    std::string normalizedPath = fs::path(material.name).lexically_normal().generic_string();

                    fs::path materialPath = projectPath / normalizedPath;
                    if (!fs::exists(materialPath) || fs::is_directory(materialPath)) continue;

                    try {
                        YAML::Node materialNode = TextEncoding::loadYamlFile(materialPath);
                        Material fileMaterial = Stream::decodeMaterial(materialNode);
                        fileMaterial.name = normalizedPath;

                        std::error_code ec;
                        materialFileLinks[MaterialLinkKey{targetScene->id, entity, submeshIndex}].lastWriteTime = fs::last_write_time(materialPath, ec);

                        if (material != fileMaterial) {
                            material = fileMaterial;
                            mesh->submeshes[submeshIndex].needUpdateTexture = true;
                            Catalog::updateSpriteBatch(targetScene->scene, entity);
                            targetScene->needUpdateRender = true;
                            // the saved keys were for the old material, and this is no user edit
                            targetScene->shaderKeysStale = true;
                        }
                    } catch (const std::exception& e) {
                        Out::error("Error loading linked material file '%s': %s", materialPath.string().c_str(), e.what());
                    }
                }
            }

            setSelectedSceneId(targetScene->id);

            editor::getEditorHost().addNewSceneToDock(targetScene->id);
        }

        targetScene->needUpdateRender = opened;
        targetScene->isModified.setSaved();
        targetScene->opened = opened;
        scenesRevision++;
        if (opened) {
            targetScene->fileTime = fileTime;
            targetScene->pendingFileTime = fileTime;
            targetScene->fileHash = fileHash;
            targetScene->reload = SceneReload::NONE;
            targetScene->reopenTab = false;
            targetScene->reopenInline = false;
        }

        if (opened) {
            addTab(TabType::SCENE, targetScene->filepath.string());
        }

        if (opened && !isNewScene) {
            removeMissingChildSceneReferences(*targetScene);
        }

        // The path answers again, so it is no longer one the project only knows by
        // name. Reordering invalidates targetScene, which must not be used after.
        const fs::path loadedPath = targetScene->filepath;
        if (appendedScene) {
            restoreUnresolvedScenePosition(loadedPath);
        }
        clearUnresolvedScene(loadedPath);
        if (opened) {
            editor::getEditorHost().postPluginEvent("sceneOpened", {FileUtils::pathToGenericUtf8(loadedPath)});
        }
        return true;

    } catch (const std::exception& e) {
        discard();
        const std::string file = FileUtils::pathToUtf8(filepath);
        Out::error("Failed to open scene %s: %s", file.c_str(), e.what());
        editor::getEditorHost().registerAlert("Error", "Failed to open scene file!\n" + file);
    }

    return false;
}

// A scene loadScene() appended goes away; one already in the project is put back the
// way a closed scene looks, since half-initialised pointers leak and fail every retry
// with "Scene is already loaded".
void editor::Project::discardHalfLoadedScene(SceneProject* sceneProject, bool appended){
    if (!sceneProject) {
        return;
    }

    const uint32_t sceneId = sceneProject->id;
    deleteSceneProject(sceneProject);

    if (sceneId != NULL_PROJECT_SCENE) {
        unlinkAllMaterialFiles(sceneId);
        cleanupEntityBundlesForScene(sceneId);
    }

    if (appended && !scenes.empty()) {
        scenes.pop_back();
        scenesRevision++;
    } else {
        sceneProject->opened = false;
        scenesRevision++;
        sceneProject->expandedInline = false;
        sceneProject->isModified = false;
        sceneProject->needUpdateRender = false;
    }
}

void editor::Project::requestOpenScene(fs::path filepath, bool closePrevious) {
    const SceneProject* target = getScene(findSceneByPath(filepath));
    if (!target || target->opened || isAnyScenePlaying()) {
        openScene(filepath, closePrevious);
        return;
    }

    const auto previous = closePrevious ? selectedScene : NULL_PROJECT_SCENE;
    // the tab reads the file, which lacks edits made inline
    if (target->expandedInline && hasLocalUnsavedChanges(target->id) && !hasChildScene(previous, target->id)) {
        checkUnsavedAndExecute(target->id, [this, filepath, closePrevious]() {
            requestOpenScene(filepath, closePrevious);
        });
        return;
    }

    const auto path = getProjectPath() / target->filepath;
    if (previous != NULL_PROJECT_SCENE && hasSceneUnsavedChanges(previous)) {
        cancelSceneOpen();
        // Saving the parent may rewrite an inline child, even with unchanged
        // timestamp and size. Only read the target after the decision.
        checkUnsavedAndExecute(previous, [this, previous, path]() {
            if (!isOpeningScene() && previous == selectedScene && getScene(findSceneByPath(path))) {
                readSceneForOpen(path, previous, true);
            }
        });
        return;
    }
    readSceneForOpen(path, previous, false);
}

void editor::Project::readSceneForOpen(fs::path path, uint32_t previous, bool confirmed) {
    // Publish the result before waking the backend. A wake inside a packaged
    // task can arrive before its future is ready, leaving an idle editor asleep.
    std::promise<std::shared_ptr<SceneFile>> result;
    pendingSceneOpen = result.get_future();
    const auto mainThread = std::this_thread::get_id();
    const auto revision = CommandHistory::getTotalRevision();
    // The final owner may be a superseded future or a rejected open. Free the
    // YAML tree off the UI thread in all cases, including those early exits.
    auto dispose = [mainThread](SceneFile* data) noexcept {
        std::unique_ptr<SceneFile> file(data);
        if (std::this_thread::get_id() != mainThread) return;
        try {
            ThreadPoolManager::enqueueIfRunning([file = std::move(file)]() mutable { file.reset(); });
        } catch (...) {
            // The unique_ptr still releases the file if queuing fails.
        }
    };
    ThreadPoolManager::getInstance().enqueue([path, previous, confirmed, revision, dispose, result = std::move(result)]() mutable {
        try {
            auto file = std::shared_ptr<SceneFile>(new SceneFile, dispose);
            file->path = path;
            file->sceneToClose = previous;
            file->confirmed = confirmed;
            file->revision = revision;
            file->time = fs::last_write_time(path);
            file->size = fs::file_size(path);
            file->hash = hashFileContents(path);
            file->root = TextEncoding::loadYamlFile(path);
            const YAML::Node& root = file->root;
            if (!root.IsMap()) throw std::runtime_error("Expected a scene mapping");
            // Bundle hashes are available only after loading the instances.
            if (root["shaderKeysHash"] && !root["shaderKeysHash"].as<std::string>().empty()) {
                file->contentHash = Stream::hashSceneContent(root);
            }
            result.set_value(std::move(file));
        } catch (const std::exception& e) {
            result.set_exception(std::make_exception_ptr(std::runtime_error(FileUtils::pathToUtf8(path) + "\n" + e.what())));
        } catch (...) {
            result.set_exception(std::current_exception());
        }
        // The backends wake for queued tasks even when rendering is idle.
        getEditorHost().enqueueMainThreadTask([] {});
    });
    getEditorHost().requestFrame();
}

void editor::Project::updateSceneOpen() {
    if (!pendingSceneOpen.valid() ||
        pendingSceneOpen.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return;

    std::shared_ptr<SceneFile> file;
    try {
        file = pendingSceneOpen.get();
    } catch (const std::exception& e) {
        Out::error("Failed to open scene %s", e.what());
        getEditorHost().registerAlert("Error", std::string("Failed to open scene file!\n") + e.what());
        return;
    }

    // Edits made during the read must also go through the unsaved-changes prompt.
    if (isAnyScenePlaying()) return;
    const auto previous = file->sceneToClose;
    if (previous != NULL_PROJECT_SCENE && previous != selectedScene) return;
    if (!getScene(findSceneByPath(file->path))) return;
    // A discard covers only the edits that existed at the time of the decision.
    if (file->revision != CommandHistory::getTotalRevision()) file->confirmed = false;
    std::error_code ec;
    if (fs::last_write_time(file->path, ec) != file->time || ec ||
        fs::file_size(file->path, ec) != file->size || ec) {
        readSceneForOpen(file->path, previous, file->confirmed);
        return;
    }
    if (!file->confirmed && previous != NULL_PROJECT_SCENE && hasSceneUnsavedChanges(previous)) {
        requestOpenScene(file->path);
        return;
    }

    openSceneInternal(file->path, previous, file.get());
}

void editor::Project::openScene(fs::path filepath, bool closePrevious){
    cancelSceneOpen();
    if (isAnyScenePlaying()){
        Out::warning("Cannot open a new scene while a scene is playing.");
        return;
    }

    uint32_t sceneToClose = NULL_PROJECT_SCENE;
    if (closePrevious) {
        SceneProject* selectedScene = getSelectedScene();
        if (selectedScene) {
            sceneToClose = selectedScene->id;
        }
    }

    checkUnsavedAndExecute(sceneToClose, [this, filepath, sceneToClose]() {
        openSceneInternal(filepath, sceneToClose);
    });
}

void editor::Project::openSceneInternal(fs::path filepath, uint32_t sceneToClose, const SceneFile* prepared){
    if (filepath.is_relative()) {
        filepath = getProjectPath() / filepath;
    }

    auto it = std::find_if(scenes.begin(), scenes.end(),
        [this, &filepath](const SceneProject& scene) { 
            fs::path scenePath = scene.filepath;
            if (scenePath.is_relative()) {
                scenePath = getProjectPath() / scenePath;
            }
            return scenePath == filepath; 
        });

    if (it != scenes.end()) {
        if (it->opened) {
            setSelectedSceneId(it->id);
            if (sceneToClose != NULL_PROJECT_SCENE && sceneToClose != it->id) {
                closeScene(sceneToClose, true);
            }
            return;
        }
        const auto targetId = it->id;
        if (it->expandedInline) {
            // Decode into the usual project slot so bundle lookups still see the
            // scene being built. Keep the old inline scene and its registrations
            // separate until the replacement has decoded successfully.
            getEditorHost().flushSceneMaterialWrites(targetId);
            const auto backupId = allocateSceneId();
            if (backupId == NULL_PROJECT_SCENE) return;
            auto moveInstances = [this](uint32_t from, uint32_t to) {
                for (auto& [path, bundle] : entityBundles) {
                    auto instances = bundle.instances.extract(from);
                    if (instances.empty()) continue;
                    instances.key() = to;
                    bundle.instances.insert(std::move(instances));
                }
            };
            moveInstances(targetId, backupId);
            decltype(materialFileLinks) links;
            for (auto link = materialFileLinks.begin(); link != materialFileLinks.end();) {
                if (std::get<0>(link->first) == targetId) {
                    links.insert(materialFileLinks.extract(link++));
                } else {
                    ++link;
                }
            }

            SceneProject replacement{};
            replacement.id = targetId;
            replacement.name = it->name;
            replacement.filepath = it->filepath;
            replacement.opened = false;
            replacement.sceneType = it->sceneType;
            replacement.displaySettings = it->displaySettings;
            replacement.editorCameraState = it->editorCameraState;
            replacement.inlineHistories = it->inlineHistories;
            std::swap(*it, replacement);
            if (!loadSceneInternal(filepath, true, false, true, prepared)) {
                std::swap(*it, replacement);
                moveInstances(backupId, targetId);
                materialFileLinks.merge(links);
                return;
            }
            deleteSceneProject(&replacement);
            cleanupEntityBundlesForScene(backupId);
            markParentScenesNeedUpdate(targetId);
            getEditorHost().clearSceneWindowState(targetId);
        } else if (!loadSceneInternal(filepath, true, false, true, prepared)) {
            return;
        }
        if (sceneToClose != NULL_PROJECT_SCENE && sceneToClose != targetId) {
            closeScene(sceneToClose, true);
        }
        // The project already lists this scene; only the open tabs changed.
        saveWorkspaceFile();
        return;
    }

    // Scene is not in project
    editor::getEditorHost().registerConfirmAlert(
        "Add Scene",
        "This scene is not part of the current project. Do you want to add it?",
        [this, filepath, sceneToClose]() {
            if (!loadScene(filepath, true, true, true)) return;
            if (sceneToClose != NULL_PROJECT_SCENE) {
                closeScene(sceneToClose, true);
            }
            saveProjectFile();
        },
        []() {
            // Do nothing
        }
    );
}

void editor::Project::closeScene(uint32_t sceneId, bool systemClose) {
    auto it = std::find_if(scenes.begin(), scenes.end(),
        [sceneId](const SceneProject& scene) { return scene.id == sceneId; });

    if (it == scenes.end() || !it->opened) {
        return;
    }

    // Count opened scenes
    int openedCount = 0;
    for (const auto& scene : scenes) {
        if (scene.opened) {
            openedCount++;
        }
    }

    if (!systemClose){
        if (openedCount == 1) {
            Out::error("Cannot close last scene");
            return;
        }

        if (selectedScene == sceneId) {
            Out::error("Scene is selected, cannot close it");
            return;
        }
    }

    // Debounced writes still need the live scene to encode the material from
    editor::getEditorHost().flushSceneMaterialWrites(sceneId);

    if (!it->filepath.empty()) {
        editor::getEditorHost().postPluginEvent("sceneClosed", {FileUtils::pathToGenericUtf8(it->filepath)});
    }

    deleteSceneProject(&(*it));
    forgetSceneEdits(&(*it));

    cleanupEntityBundlesForScene(sceneId);

    removeTab(TabType::SCENE, it->filepath.string());

    // Notify parent scenes so they rebuild their layers without the deleted scene
    markParentScenesNeedUpdate(sceneId);

    // If the scene was never saved, remove it entirely
    const bool removedFromProject = it->filepath.empty();
    if (removedFromProject) {
        // Nothing may stay pointing at an id no scene answers to any more
        purgeReferencesToScene(it->id);
        unlinkAllMaterialFiles(it->id);

        // setSelectedSceneId() early-outs on an unchanged id, so drop it here to let
        // the replacement scene run through selection again
        if (selectedScene == it->id) {
            selectedScene = NULL_PROJECT_SCENE;
        }
        if (selectedSceneForProperties == it->id) {
            selectedSceneForProperties = NULL_PROJECT_SCENE;
        }

        scenes.erase(it);
        scenesRevision++;
    } else {
        it->opened = false;
        scenesRevision++;
        it->expandedInline = false;
    }

    editor::getEditorHost().clearSceneWindowState(sceneId);
    editor::getEditorHost().enqueueMainThreadTask(Util::releaseFreeMemory);

    if (!systemClose){
        if (removedFromProject) {
            saveProjectFile();
        } else {
            saveWorkspaceFile();
        }
    }
}

void editor::Project::removeScene(uint32_t sceneId) {
    auto it = std::find_if(scenes.begin(), scenes.end(),
        [sceneId](const SceneProject& scene) { return scene.id == sceneId; });

    if (it == scenes.end()) {
        return;
    }

    if (scenes.size() <= 1) {
        Out::error("Cannot remove last scene");
        return;
    }

    // If selected, select another scene
    if (selectedScene == sceneId) {
         // Try to select the first one that is not this one
        for (const auto& scene : scenes) {
            if (scene.id != sceneId) {
                setSelectedSceneId(scene.id);
                break;
            }
        }
    }

    if (it->opened && !it->filepath.empty()) {
        editor::getEditorHost().postPluginEvent("sceneClosed", {FileUtils::pathToGenericUtf8(it->filepath)});
    }

    // Cleanup resources
    deleteSceneProject(&(*it));
    forgetSceneEdits(&(*it));

    // Remove C++ source file
    generator.clearSceneSource(it->id, it->name, getProjectInternalPath());

    // Cleanup EntityBundles
    cleanupEntityBundlesForScene(sceneId);

    removeTab(TabType::SCENE, it->filepath.string());
    editor::getEditorHost().clearSceneWindowState(sceneId);
    scenes.erase(it);
    scenesRevision++;

    if (startSceneId == sceneId) {
        startSceneId = NULL_PROJECT_SCENE;
    }
    if (loadingSettings.sceneId == sceneId) {
        loadingSettings.sceneId = NULL_PROJECT_SCENE;
    }

    // CMakeLists.txt still lists its source
    generatedSourcesDirty.store(true);
}

std::vector<std::filesystem::path> editor::Project::findSceneFiles() const {
    return findProjectFiles(&Util::isSceneFile);
}

uint32_t editor::Project::findSceneByPath(const std::filesystem::path& filepath) const {
    const fs::path normalized = normalizeToProjectRelative(filepath);
    if (normalized.empty()) {
        return NULL_PROJECT_SCENE;
    }

    for (const SceneProject& sceneProject : scenes) {
        if (sceneProject.filepath.lexically_normal() == normalized) {
            return sceneProject.id;
        }
    }

    return NULL_PROJECT_SCENE;
}

const editor::SceneProject* editor::Project::findOtherSceneUsingFile(const fs::path& filepath, uint32_t sceneId) const {
    const fs::path normalized = normalizeToProjectRelative(filepath);
    if (normalized.empty()) {
        return nullptr;
    }

    for (const SceneProject& sceneProject : scenes) {
        if (sceneProject.id == sceneId || sceneProject.filepath.empty()) {
            continue;
        }
        // equivalent() also catches names that differ only in case
        std::error_code ec;
        if (sceneProject.filepath.lexically_normal() == normalized ||
                fs::equivalent(getProjectPath() / sceneProject.filepath, getProjectPath() / normalized, ec)) {
            return &sceneProject;
        }
    }

    return nullptr;
}

void editor::Project::markParentScenesNeedUpdate(uint32_t childSceneId) {
    bool foundParent = false;

    for (auto& s : scenes) {
        auto& cs = s.childScenes;
        if (findChildScene(cs, childSceneId) != cs.end()) {
            s.needUpdateRender = true;
            foundParent = true;
        }
    }

    if (foundParent) {
        // The inline child layers feed SceneRender::activate(), so force a re-activation.
        editor::getEditorHost().resetLastActivatedScene();
    }
}

void editor::Project::loadSceneProjectData(SceneProject* sceneProject, const YAML::Node& sceneNode) {
    sceneProject->defaultCamera = createDefaultCamera(sceneProject->sceneType, sceneProject->scene);

    Stream::decodeSceneProjectEntities(this, sceneProject, sceneNode);

    for (Entity entity : sceneProject->entities) {
        MeshComponent* mesh = sceneProject->scene->findComponent<MeshComponent>(entity);
        if (!mesh) continue;
        for (unsigned int submeshIndex = 0; submeshIndex < mesh->numSubmeshes; submeshIndex++) {
            Material& material = mesh->submeshes[submeshIndex].material;
            if (material.name.empty()) continue;
            std::string normalizedPath = fs::path(material.name).lexically_normal().generic_string();
            linkMaterialFile(sceneProject->id, entity, submeshIndex, normalizedPath);
        }
    }

    // its sheets are packed before their images load
    visitAssetPathsInRegistry(sceneProject->scene, [&](std::string& path) {
        const std::string sheetPath = SpriteSheet::getSheetPath(path);
        if (!sheetPath.empty()) {
            getPackedSheet(sheetPath);
        }
        return false;
    });
    syncSheetSprites(sceneProject->scene);

    updateSceneCppScripts(sceneProject);
    updateSceneBundles(sceneProject);
}

bool editor::Project::loadChildSceneInline(uint32_t childSceneId) {
    SceneProject* childScene = getScene(childSceneId);
    if (!childScene) {
        Out::error("Child scene with ID %u not found", childSceneId);
        return false;
    }

    if (childScene->scene != nullptr) {
        // Already loaded (opened as tab or already expanded inline)
        childScene->expandedInline = true;
        markParentScenesNeedUpdate(childSceneId);
        return true;
    }

    if (childScene->filepath.empty()) {
        Out::error("Child scene has no filepath");
        return false;
    }

    bool idClaimed = false;
    try {
        fs::path fullPath = childScene->filepath;
        if (fullPath.is_relative()) {
            fullPath = getProjectPath() / fullPath;
        }

        // Before reading, so a write during the load still counts
        std::error_code timeError;
        const fs::file_time_type fileTime = fs::last_write_time(fullPath, timeError);
        const std::string fileHash = hashFile(fullPath);
        YAML::Node sceneNode = TextEncoding::loadYamlFile(fullPath);

        Stream::decodeSceneProject(childScene, sceneNode, true);
        claimSceneId(childScene, childSceneId);
        idClaimed = true;
        childScene->bundleHashes.clear();
        loadSceneProjectData(childScene, sceneNode);
        childScene->shaderKeysStale = hasStaleShaderKeys(childScene, sceneNode);

        setInlineSceneCamera(childScene);
        // edited, not running: the engine updates every layer
        pauseEngineScene(childScene->scene, true);
        childScene->scene->getSystem<NetworkSystem>()->setPaused(true);

        childScene->expandedInline = true;
        childScene->needUpdateRender = true;
        childScene->isModified.setSaved();
        childScene->fileTime = fileTime;
        childScene->pendingFileTime = fileTime;
        childScene->fileHash = fileHash;
        childScene->reload = SceneReload::NONE;
        childScene->reopenInline = false;

        removeMissingChildSceneReferences(*childScene);

        markParentScenesNeedUpdate(childSceneId);
        if (childScene->id != childSceneId) {
            markParentScenesNeedUpdate(childScene->id);
        }

        Out::info("Loaded child scene '%s' inline", childScene->name.c_str());
        return true;

    } catch (const std::exception& e) {
        Out::error("Failed to load child scene inline: %s", e.what());
    }
    // as loadScene() does: nothing half built stays, the id is kept
    if (!idClaimed) {
        childScene->id = childSceneId;
    }
    discardHalfLoadedScene(childScene, false);
    childScene->id = childSceneId;
    return false;
}

void editor::Project::unloadChildSceneInline(uint32_t childSceneId) {
    SceneProject* childScene = getScene(childSceneId);
    if (!childScene) {
        return;
    }

    if (childScene->opened) {
        // Scene is open as a tab, only clear the inline flag
        childScene->expandedInline = false;
        releaseInlineViewCamera(childScene);
        markParentScenesNeedUpdate(childSceneId);
        return;
    }

    // as closeScene() does
    editor::getEditorHost().flushSceneMaterialWrites(childSceneId);
    deleteSceneProject(childScene);
    forgetSceneEdits(childScene);
    cleanupEntityBundlesForScene(childSceneId);
    childScene->expandedInline = false;
    markParentScenesNeedUpdate(childSceneId);
    editor::getEditorHost().clearSceneWindowState(childSceneId);

    Out::info("Unloaded child scene '%s' from inline", childScene->name.c_str());
}

void editor::Project::discardInlineEdits(uint32_t sceneId) {
    std::vector<uint32_t> involvedIds;
    collectInvolvedScenes(sceneId, involvedIds);
    for (uint32_t id : involvedIds) {
        const SceneProject* sceneProject = getScene(id);
        if (sceneProject->expandedInline && !sceneProject->opened && hasLocalUnsavedChanges(id)) {
            unloadChildSceneInline(id);
        }
    }
}

void editor::Project::forgetSceneEdits(SceneProject* sceneProject) {
    sceneProject->isModified = false;
    // undo steps name entities of the scene that is gone
    CommandHandle::remove(sceneProject->id);
    for (uint32_t parentId : sceneProject->inlineHistories) {
        CommandHandle::remove(parentId);
    }
    sceneProject->inlineHistories.clear();
}

bool editor::Project::isInlineChildDrawn(const SceneProject* sceneProject, const SceneProject* childScene) const {
    return childScene->expandedInline && childScene->scene
        && sceneProject->playState == ScenePlayState::STOPPED && childScene->playState == ScenePlayState::STOPPED;
}

bool editor::Project::sharesSceneView(const SceneProject* sceneProject, const SceneProject* childScene) const {
    return isInlineChildDrawn(sceneProject, childScene) && childScene->sceneType == sceneProject->sceneType;
}

// a camera can be deleted or lose its components, and without a Transform it has no view
static bool isUsableCamera(Scene* scene, Entity camera) {
    return camera != NULL_ENTITY && scene->isEntityCreated(camera)
        && scene->findComponent<CameraComponent>(camera) && scene->findComponent<Transform>(camera);
}

Entity editor::Project::getInlineGameCamera(const SceneProject* childScene) const {
    Scene* scene = childScene->scene;
    // an open tab's editor camera last, which picking can need before a sync heals the scene camera
    Entity editorCamera = childScene->sceneRender ? childScene->sceneRender->getCamera()->getEntity() : NULL_ENTITY;
    for (Entity camera : {getSceneCamera(childScene), childScene->defaultCamera, scene->getCamera(), editorCamera}) {
        if (isUsableCamera(scene, camera)) {
            return camera;
        }
    }
    return NULL_ENTITY;
}

void editor::Project::setInlineSceneCamera(SceneProject* childScene) {
    Scene* scene = childScene->scene;
    Entity camera = getInlineGameCamera(childScene);
    if (camera == NULL_ENTITY && childScene->sceneType == SceneType::SCENE_3D) {
        camera = createRuntimeCamera3D(scene, childScene);
    }
    if (camera != NULL_ENTITY) {
        scene->setCamera(camera);
    }
}

void editor::Project::syncInlineViewCamera(SceneProject* sceneProject, SceneProject* childScene) {
    // a deleted camera would crash the sprite and UI updates, which read the scene's own camera
    if (!isUsableCamera(childScene->scene, childScene->scene->getCamera())) {
        if (childScene->sceneRender) {
            // a camera its hidden tab still previews, the tab heals only when it draws
            childScene->sceneRender->clearPreviewCamera();
        } else {
            setInlineSceneCamera(childScene);
        }
    }
    const bool shared = sharesSceneView(sceneProject, childScene);
    sceneProject->sceneRender->syncChildViewCamera(childScene->scene, childScene->inlineViewCamera, getInlineGameCamera(childScene), shared);
    // laid out on the canvas the parent shows, as an open tab is, and otherwise on the view
    if (!childScene->sceneRender) {
        childScene->scene->getSystem<UISystem>()->setAnchorReferenceSize(shared ? canvasWidth : 0, shared ? canvasHeight : 0);
    }
}

void editor::Project::releaseInlineViewCamera(SceneProject* childScene) {
    // a playing scene's view camera is its detached camera
    if (childScene->scene && childScene->playState == ScenePlayState::STOPPED) {
        SceneRender::releaseChildViewCamera(childScene->scene, childScene->inlineViewCamera);
    }
}

std::vector<std::pair<Scene*, Entity>> editor::Project::getViewEntities(uint32_t sceneId, bool onlySelected) {
    std::vector<std::pair<Scene*, Entity>> entities;
    SceneProject* sceneProject = getScene(sceneId);
    if (!sceneProject || !sceneProject->scene) {
        return entities;
    }

    std::vector<SceneProject*> viewScenes = {sceneProject};
    for (const ChildSceneRef& childSceneRef : sceneProject->childScenes) {
        SceneProject* childScene = getScene(childSceneRef.id);
        if (childScene && sharesSceneView(sceneProject, childScene)) {
            viewScenes.push_back(childScene);
        }
    }

    for (SceneProject* viewScene : viewScenes) {
        for (Entity entity : onlySelected ? viewScene->selectedEntities : viewScene->entities) {
            entities.emplace_back(viewScene->scene, entity);
        }
    }
    return entities;
}

bool editor::Project::addChildScene(uint32_t sceneId, uint32_t childSceneId, bool startActive) {
    SceneProject* sceneProject = getScene(sceneId);
    if (!sceneProject) {
        Out::error("Scene with ID %u not found", sceneId);
        return false;
    }

    // Prevent adding self as child
    if (sceneId == childSceneId) {
        Out::error("Cannot add a scene as its own child");
        return false;
    }

    // Check if child scene exists
    const SceneProject* childScene = getScene(childSceneId);
    if (!childScene) {
        Out::error("Child scene with ID %u not found", childSceneId);
        return false;
    }

    // Prevent child scene cycles
    if (wouldCreateChildSceneCycle(sceneId, childSceneId)) {
        Out::error("Cannot add '%s' to '%s': '%s' already contains '%s'", childScene->name.c_str(), sceneProject->name.c_str(), childScene->name.c_str(), sceneProject->name.c_str());
        return false;
    }

    // Check if already added
    auto& childScenes = sceneProject->childScenes;
    if (findChildScene(childScenes, childSceneId) != childScenes.end()) {
        Out::warning("Child scene '%s' already exists in scene '%s'", childScene->name.c_str(), sceneProject->name.c_str());
        return false;
    }

    childScenes.push_back({childSceneId, startActive});
    sceneProject->isModified = true;
    Out::info("Added child scene '%s' to scene '%s'", childScene->name.c_str(), sceneProject->name.c_str());
    return true;
}

void editor::Project::removeChildScene(uint32_t sceneId, uint32_t childSceneId) {
    SceneProject* sceneProject = getScene(sceneId);
    if (!sceneProject) {
        Out::error("Scene with ID %u not found", sceneId);
        return;
    }

    auto& childScenes = sceneProject->childScenes;
    auto it = findChildScene(childScenes, childSceneId);
    if (it != childScenes.end()) {
        childScenes.erase(it);
        sceneProject->isModified = true;
        sceneProject->needUpdateRender = true;
        // Dropped an inline child, so the Engine layers need rebuilding.
        editor::getEditorHost().resetLastActivatedScene();

        SceneProject* childScene = getScene(childSceneId);
        if (childScene) {
            releaseInlineViewCamera(childScene);
            Out::info("Removed child scene '%s' from scene '%s'", childScene->name.c_str(), sceneProject->name.c_str());
        }
    }
}

bool editor::Project::hasChildScene(uint32_t sceneId, uint32_t childSceneId) const {
    const SceneProject* sceneProject = getScene(sceneId);
    if (!sceneProject) {
        return false;
    }

    const auto& childScenes = sceneProject->childScenes;
    return findChildScene(childScenes, childSceneId) != childScenes.end();
}

bool editor::Project::wouldCreateChildSceneCycle(uint32_t sceneId, uint32_t childSceneId) {
    std::vector<uint32_t> childTreeIds;
    collectInvolvedScenes(childSceneId, childTreeIds);
    return std::find(childTreeIds.begin(), childTreeIds.end(), sceneId) != childTreeIds.end();
}

bool editor::Project::isChildSceneStartActive(uint32_t sceneId, uint32_t childSceneId) const {
    const SceneProject* sceneProject = getScene(sceneId);
    if (!sceneProject) {
        return true;
    }

    auto it = findChildScene(sceneProject->childScenes, childSceneId);
    return it == sceneProject->childScenes.end() ? true : it->startActive;
}

void editor::Project::setChildSceneStartActive(uint32_t sceneId, uint32_t childSceneId, bool startActive) {
    SceneProject* sceneProject = getScene(sceneId);
    if (!sceneProject) {
        Out::error("Scene with ID %u not found", sceneId);
        return;
    }

    auto it = findChildScene(sceneProject->childScenes, childSceneId);
    if (it == sceneProject->childScenes.end()) {
        Out::error("Child scene with ID %u not found in scene '%s'", childSceneId, sceneProject->name.c_str());
        return;
    }

    if (it->startActive == startActive) {
        return;
    }

    it->startActive = startActive;
    sceneProject->isModified = true;
}

std::vector<uint32_t> editor::Project::getChildScenes(uint32_t sceneId) const {
    const SceneProject* sceneProject = getScene(sceneId);
    if (!sceneProject) {
        return {};
    }
    std::vector<uint32_t> childSceneIds;
    childSceneIds.reserve(sceneProject->childScenes.size());
    for (const ChildSceneRef& childScene : sceneProject->childScenes) {
        childSceneIds.push_back(childScene.id);
    }
    return childSceneIds;
}

std::vector<uint32_t> editor::Project::getRelatedScenes(uint32_t sceneId) {
    std::vector<uint32_t> ancestorIds = {sceneId};
    for (size_t i = 0; i < ancestorIds.size(); i++) {
        for (const SceneProject& s : scenes) {
            if (findChildScene(s.childScenes, ancestorIds[i]) != s.childScenes.end() &&
                std::find(ancestorIds.begin(), ancestorIds.end(), s.id) == ancestorIds.end()) {
                ancestorIds.push_back(s.id);
            }
        }
    }

    std::vector<uint32_t> relatedSceneIds;
    for (uint32_t ancestorId : ancestorIds) {
        collectInvolvedScenes(ancestorId, relatedSceneIds);
    }
    return relatedSceneIds;
}

Entity editor::Project::createNewEntity(uint32_t sceneId, std::string entityName){
    for (int i = 0; i < scenes.size(); i++){
        if (scenes[i].id == sceneId){
            Entity entity = scenes[i].scene->createEntity();
            scenes[i].scene->setEntityName(entity, entityName);

            scenes[i].entities.push_back(entity);

            setSelectedEntity(sceneId, entity);

            return entity;
        }
    }

    return NULL_ENTITY;
}

bool editor::Project::createNewComponent(uint32_t sceneId, Entity entity, ComponentType component){
    for (int i = 0; i < scenes.size(); i++){
        if (scenes[i].id == sceneId){
            if (component == ComponentType::Transform){
                scenes[i].scene->addComponent<Transform>(entity, {});
            }
            if (component == ComponentType::MeshComponent){
                scenes[i].scene->addComponent<MeshComponent>(entity, {});
            }
            return true;
        }
    }

    return false;
}

void editor::Project::storeEditorCameraState(SceneProject* sceneProject){
    Camera* editorCam = sceneProject->sceneRender ? sceneProject->sceneRender->getCamera() : nullptr;
    if (!editorCam) {
        return;
    }
    float zoom = 0.0f;
    float walkSpeedOffset = 0.0f;
    if (sceneProject->sceneType == SceneType::SCENE_2D || sceneProject->sceneType == SceneType::SCENE_UI) {
        zoom = static_cast<SceneRender2D*>(sceneProject->sceneRender)->getZoom();
    } else if (sceneProject->sceneType == SceneType::SCENE_3D) {
        walkSpeedOffset = static_cast<SceneRender3D*>(sceneProject->sceneRender)->getWalkSpeedOffset();
    }
    sceneProject->editorCameraState = Stream::encodeEditorCamera(editorCam, zoom, walkSpeedOffset);
}

void editor::Project::deleteSceneProject(SceneProject* sceneProject){
    storeEditorCameraState(sceneProject);

    if (sceneProject->scene) {
        if (auto meshSystem = sceneProject->scene->getSystem<MeshSystem>())
            meshSystem->cancelAsyncModelLoads();
        // the engine lists it until another scene is activated
        Engine::removeScene(sceneProject->scene);
    }

    if (sceneProject->sceneRender)
        delete sceneProject->sceneRender;
    if (sceneProject->scene)
        delete sceneProject->scene;

    sceneProject->sceneRender = nullptr;
    sceneProject->scene = nullptr;
    // a clone is not in the list, and Play deletes some on its own thread
    if (std::any_of(scenes.begin(), scenes.end(), [&](const SceneProject& scene) { return &scene == sceneProject; })) {
        scenesRevision++;
    }

    sceneProject->mainCamera = NULL_ENTITY;
    sceneProject->defaultCamera = NULL_ENTITY;
    sceneProject->inlineViewCamera = NULL_ENTITY;

    sceneProject->entities.clear();
    sceneProject->unselectableEntities.clear();
    sceneProject->selectedEntities.clear();
}

void editor::Project::resetEngineConfigs(bool executeViewChanged) {
    Engine::setScalingMode(Scaling::NATIVE);
    Engine::setTextureStrategy(textureStrategy);
    Engine::setMaxAnisotropy(appliedMaxAnisotropy);
    Engine::setMouseCursor(CursorType::ARROW);
    Engine::setMouseMode(MouseMode::NORMAL);
    // a game may have changed these
    Engine::setAsyncLoading(true);
    Engine::setUseDegrees(true);
    AudioSystem::setGlobalVolume(1.0f);
    // a scene being edited loads faster than a playing one
    Engine::setResourceLoadingBudget(100.0f);
    applyTextStyles(textStyles);
    applyInputActions(inputActions);

    if (executeViewChanged) {
        Engine::systemViewChanged();
    }
}

void editor::Project::resetConfigs() {
    cancelSceneOpen();
    // its build reads the scenes dropped below
    stopDebug();
    debugger.reset();

    // Clear existing scenes
    for (auto& sceneProject : scenes) {
        deleteSceneProject(&sceneProject);
    }
    scenes.clear();
    scenesRevision++;
    unresolvedScenes.clear();
    unresolvedSceneStates.clear();
    entityBundles.clear();
    standaloneBundles.clear();
    editor::getEditorHost().resetLastActivatedScene();

    // A project may be closed, edited externally, then reopened in the same editor
    // process. Do not carry its dependency snapshots or compiled custom data across
    // that boundary.
    editor::ShaderBuilder::invalidateCustomShaders();

    // Scenes are gone: drop unreferenced pool assets from the previous project.
    // Keep entries still held by the editor/engine (fonts, active shaders, etc.).
    Engine::clearUnusedPools();

    // Reset state
    name = "";
    canvasWidth = defaultCanvasWidth;
    canvasHeight = defaultCanvasHeight;
    scalingMode = defaultScalingMode;
    textureStrategy = defaultTextureStrategy;
    maxAnisotropy = defaultMaxAnisotropy;
    vulkanUploadBudgetMiB = Engine::defaultVulkanUploadBudgetMiB;
    appliedMaxAnisotropy = defaultMaxAnisotropy;
    textStyles.clear();
    inputActions.clear();
    vsyncEnabled = defaultVSyncEnabled;
    windowMode = defaultWindowMode;
    windowWidth = defaultWindowWidth;
    windowHeight = defaultWindowHeight;
    windowResizable = defaultWindowResizable;
    windowTitle = defaultWindowTitle;
    windowIcon.clear();
    assetsDir = defaultAssetsDir;
    luaDir = defaultLuaDir;
    terrainMapsDir = defaultTerrainMapsDir;
    scriptDirs.clear();
    cxxStandard = defaultCxxStandard;
    logicLanguage = defaultLogicLanguage;
    physics2DEnabled = defaultPhysics2DEnabled;
    physics3DEnabled = defaultPhysics3DEnabled;
    luaEnabled = defaultLuaEnabled;
    disabledPlugins.clear();
    libraryPlugins.clear();
    capacities = SceneMaxValues();
    packNativeResources = defaultPackNativeResources;
    compressImages = defaultCompressImages;
    imageQuality = defaultImageQuality;
    versionControlMetadata = defaultVersionControlMetadata;
    shaderOverrides = {};
    sourceCodeExportSettings = {};
    desktopExportSettings = {};
    applicationSettings = {};
    webProjectSettings = {};
    linuxProjectSettings = {};
    windowsProjectSettings = {};
    macOSProjectSettings = {};
    iosProjectSettings = {};
    androidProjectSettings = {};
    workspaceMigrationPending = false;
    modelLoaded = false;
    generatedSourcesDirty.store(false);
    selectedScene = NULL_PROJECT_SCENE;
    selectedSceneForProperties = NULL_PROJECT_SCENE;
    startSceneId = NULL_PROJECT_SCENE;
    loadingSettings = {};
    terrainEditorSettings = {};
    simulateTouch = false;
    playAspect = Vector2(0, 0);
    projectPath.clear();
    materialFileLinks.clear();
    tabs.clear();
    lastMaterialRefreshTime = std::chrono::steady_clock::time_point{};
    lastSceneFileCheckTime = std::chrono::steady_clock::time_point{};
    textureFileTimes.clear();
    textureChecks.clear();
    nextTextureRound = std::chrono::steady_clock::time_point{};
    projectHistory.clear();
    // the scans write to this project
    if (modelFileScan.valid()) {
        modelFileScan.wait();
    }
    modelFileScan = {};
    modelFiles.clear();
    failedFbxImports.clear();
    lastModelFileCheck = std::chrono::steady_clock::time_point{};
    {
        std::lock_guard<std::mutex> lock(fbxImportMutex);
        modelReloads.clear();
    }
    if (sheetImportScan.valid()) {
        sheetImportScan.wait();
    }
    sheetImportScan = {};
    sheetImports.clear();
    sheetScanBase.clear();
    sheetScanAll = true;
    lastSheetCheck = std::chrono::steady_clock::time_point{};

    editor::getEditorHost().updateWindowTitle(name);

    resetEngineConfigs(false);

    //createNewScene("New Scene");
}

std::vector<editor::SceneScriptSource> editor::Project::collectAllSceneCppScripts(bool reportUnmade) const {
    std::unordered_set<std::string> uniquePaths;
    std::unordered_set<std::string> madeHeaders;
    std::vector<SceneScriptSource> mergedScripts;

    auto merge = [&](const SceneScriptSource& script) {
        std::string pathKey = script.path.lexically_normal().generic_string();
        if (!uniquePaths.insert(pathKey).second) {
            return;
        }

        fs::path sourcePath = script.path;
        if (sourcePath.is_relative()) {
            sourcePath = getProjectPath() / sourcePath;
        }
        if (sourcePath.empty() || !fs::exists(sourcePath)) {
            return;
        }

        const std::string scriptPath = FileUtils::pathToGenericUtf8(script.path);
        const std::string problem = checkScriptOutput({ScriptType::CPP, scriptPath, script.headerPath.string()});
        if (!problem.empty()) {
            if (reportUnmade) Out::error("%s", problem.c_str());
            return;
        }

        SceneScriptSource merged = script;
        const fs::path headerPath = resolveScriptHeader(script.path, script.headerPath);
        if (PluginScripts::isCpp(scriptPath)) {
            merged.headerPath = headerPath.lexically_relative(getProjectPath());
            // its class would be made and deleted twice
            const std::string made = FileUtils::pathToGenericUtf8(merged.headerPath);
            if (!madeHeaders.insert(made).second) {
                if (reportUnmade) Out::error("Cannot use %s: another script is made into %s too. Rename one of them.", scriptPath.c_str(), made.c_str());
                return;
            }
            merged.path = fs::path(merged.headerPath).replace_extension(".cpp");
            // the header can have all the code
            if (!fs::exists(getProjectPath() / merged.path)) merged.path = merged.headerPath;
        }

        // scene data can predate the last header edit, and only one scene contributes each script
        if (!headerPath.empty()) {
            const auto parsed = ScriptParser::parseScriptProperties(headerPath);
            if (!parsed) {
                return;
            }
            merged.properties = toScriptPropertyInfos(*parsed);
        }

        mergedScripts.push_back(std::move(merged));
    };

    for (const auto& sceneProject : scenes) {
        for (const auto& script : sceneProject.cppScripts) {
            merge(script);
        }
    }

    // scripts of standalone bundles, which no scene holds
    for (const fs::path& bundlePath : standaloneBundles) {
        const EntityBundle* bundle = getEntityBundle(bundlePath);
        if (!bundle || !bundle->registry) {
            continue;
        }
        auto scriptsArray = bundle->registry->getComponentArray<ScriptComponent>();
        for (size_t i = 0; i < scriptsArray->size(); i++) {
            for (const auto& scriptEntry : scriptsArray->getComponentFromIndex(i).scripts) {
                if (scriptEntry.type == ScriptType::LUA || scriptEntry.path.empty()) {
                    continue;
                }
                merge({scriptEntry.path, scriptEntry.headerPath, scriptEntry.className, toScriptPropertyInfos(scriptEntry.properties)});
            }
        }
    }

    for (SceneScriptSource& script : collectLogicCppScripts()) {
        const bool sameClass = std::any_of(mergedScripts.begin(), mergedScripts.end(),
            [&](const SceneScriptSource& other) { return other.className == script.className; });
        if (sameClass) {
            Out::error("%s.logic is not built: a C++ script already has the class %s", script.logicPath.c_str(), script.className.c_str());
            continue;
        }
        mergedScripts.push_back(std::move(script));
    }

    return mergedScripts;
}

std::vector<fs::path> editor::Project::collectLogicGraphs() const {
    std::vector<fs::path> graphs;
    std::error_code ec;
    for (auto it = fs::recursive_directory_iterator(getLuaPath(), fs::directory_options::skip_permission_denied, ec);
         !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
        // the folders an export leaves out of the Lua directory
        const std::string name = it->path().filename().string();
        if (it.depth() == 0 && it->is_directory(ec) && (name.empty() || name[0] == '.' || name == "build")) {
            it.disable_recursion_pending();
            continue;
        }
        if (it->is_regular_file(ec) && Util::isLogicGraphFile(name)) {
            graphs.push_back(it->path());
        }
    }
    // the directory order is not the same everywhere
    std::sort(graphs.begin(), graphs.end());
    return graphs;
}

// Builds the Lua of the logic graphs and names each as scene entries do
std::vector<std::string> editor::Project::collectLogicLuaScripts() const {
    std::vector<std::string> scripts;
    std::error_code ec;
    for (const fs::path& graph : collectLogicGraphs()) {
        // a Lua script of that name is the one that runs
        if (ProjectUtils::getLogicLanguage(this, graph) == LogicLanguage::CPP || fs::exists(fs::path(graph).replace_extension(".lua"), ec)) {
            continue;
        }
        const fs::path script = ProjectUtils::buildLogicScript(this, graph);
        if (!script.empty() && fs::exists(script, ec)) {
            scripts.push_back(FileUtils::pathToGenericUtf8(normalizeToLuaRelative(graph).replace_extension(".lua")));
        }
    }
    return scripts;
}

std::vector<editor::SceneScriptSource> editor::Project::collectLogicCppScripts() const {
    std::error_code ec;

    std::vector<SceneScriptSource> scripts;
    for (const fs::path& graph : collectLogicGraphs()) {
        if (ProjectUtils::getLogicLanguage(this, graph) != LogicLanguage::CPP) {
            continue;
        }
        // entries name a graph's script as the .lua an export ships
        if (fs::exists(fs::path(graph).replace_extension(".lua"), ec)) {
            Out::error("%s is not built: a Lua script beside it has its name", graph.filename().string().c_str());
            continue;
        }
        const fs::path source = ProjectUtils::buildLogicScript(this, graph);
        const fs::path header = fs::path(source).replace_extension(".h");
        if (source.empty() || !fs::exists(source, ec) || !fs::exists(header, ec)) {
            continue;
        }

        SceneScriptSource script;
        script.path = fs::relative(source, getProjectPath(), ec);
        script.headerPath = fs::relative(header, getProjectPath(), ec);
        script.className = source.stem().string();
        script.properties = toScriptPropertyInfos(ScriptParser::parseScriptProperties(header).value_or(std::vector<ScriptProperty>()));
        script.logicPath = FileUtils::pathToGenericUtf8(normalizeToLuaRelative(graph).replace_extension());
        scripts.push_back(std::move(script));
    }

    return scripts;
}

std::vector<editor::BundleSceneInfo> editor::Project::collectAllBundles() const {
    std::unordered_set<std::string> uniquePaths;
    std::vector<BundleSceneInfo> result;

    for (const auto& sceneProject : scenes) {
        for (const auto& bundle : sceneProject.bundles) {
            std::string pathKey = bundle.bundlePath.generic_string();
            if (!uniquePaths.insert(pathKey).second) {
                continue;
            }

            fs::path fullPath = bundle.bundlePath;
            if (fullPath.is_relative()) {
                fullPath = getProjectPath() / fullPath;
            }
            if (!fs::exists(fullPath)) {
                continue;
            }

            result.push_back(bundle);
        }
    }

    // Standalone bundles have no scene recording them, and only the loaded ones get a source
    for (const fs::path& bundlePath : standaloneBundles) {
        const EntityBundle* bundle = getEntityBundle(bundlePath);
        if (!bundle || !bundle->registry || !uniquePaths.insert(bundlePath.generic_string()).second) {
            continue;
        }

        BundleSceneInfo info;
        info.bundlePath = bundlePath;
        info.functionName = Factory::bundleToFunctionName(bundlePath);
        result.push_back(std::move(info));
    }

    return result;
}

void editor::Project::pauseEngineScene(Scene* scene, bool pause) const{
    scene->getSystem<PhysicsSystem>()->setPaused(pause);
    scene->getSystem<ActionSystem>()->setPaused(pause);
    scene->getSystem<AudioSystem>()->setPaused(pause);
    scene->getSystem<RenderSystem>()->setAnimationPaused(pause);
}

void editor::Project::copyEngineApiToProject() {
    try {
        std::filesystem::path engineApiSource = FileUtils::getEngineDir();

        if (!std::filesystem::exists(engineApiSource)) {
            Out::warning("engine folder not found at: %s", engineApiSource.string().c_str());
            return;
        }

        std::filesystem::path engineApiDest = getProjectInternalPath() / "engine-api";

        // Create internal path if it doesn't exist
        if (!std::filesystem::exists(getProjectInternalPath())) {
            std::filesystem::create_directories(getProjectInternalPath());
        }

        int updatedFiles = 0;

        editor::getEditorHost().reportLoadingProgress("Syncing engine API...");

        // Sync only files whose contents actually changed so reopening the editor
        // does not touch header timestamps and force a rebuild of game scripts.
        for (auto it = std::filesystem::recursive_directory_iterator(engineApiSource); it != std::filesystem::recursive_directory_iterator(); ++it) {
            const auto& dirEntry = *it;
            editor::getEditorHost().reportLoadingProgress();

            // vendored iOS SDKs, only the Xcode export uses them and it reads the engine folder
            if (dirEntry.is_directory() && dirEntry.path().extension() == ".xcframework") {
                it.disable_recursion_pending();
                continue;
            }

            if (dirEntry.is_regular_file()) {
                auto ext = dirEntry.path().extension().string();
                auto relPath = std::filesystem::relative(dirEntry.path(), engineApiSource);

                // The native application backends are compiled by the project's
                // own build (see Generator::getPlatformCMakeConfig), so their
                // implementations travel with the snapshot; everything else is
                // header-only API.
                const bool isPlatformSource =
                    !relPath.empty() && relPath.begin()->string() == "platform" &&
                    (ext == ".cpp" || ext == ".mm" || ext == ".m");
                // definitions for lua-language-server
                const bool isLuaApi = !relPath.empty() && relPath.begin()->string() == "lua-api" && ext == ".lua";

                if (ext == ".h" || ext == ".hpp" || ext == ".inl" || ext == ".glsl" || ext == ".frag" || ext == ".vert" || isPlatformSource || isLuaApi) {
                    auto destPath = engineApiDest / relPath;
                    std::filesystem::create_directories(destPath.parent_path());

                    std::ifstream sourceFile(dirEntry.path(), std::ios::in | std::ios::binary);
                    if (!sourceFile) {
                        Out::warning("Failed to read engine API source file: %s", dirEntry.path().string().c_str());
                        continue;
                    }

                    std::string sourceContent(
                        (std::istreambuf_iterator<char>(sourceFile)),
                        std::istreambuf_iterator<char>());

                    if (FileUtils::writeFile(destPath, sourceContent) == FileUtils::WriteResult::Written) {
                        updatedFiles++;
                    }
                }
            }
        }

        Out::info("Synced engine API in project: %s (%d files updated)", engineApiDest.string().c_str(), updatedFiles);

    } catch (const std::exception& e) {
        Out::error("Failed to copy engine API: %s", e.what());
    }
}

void editor::Project::finalizeStart(SceneProject* mainSceneProject, PlaySession& session) {
    std::vector<uint32_t> activeSceneIds;
    if (mainSceneProject) {
        collectStartActiveScenes(mainSceneProject->id, activeSceneIds);
    }

    for (auto& entry : session.runtimeScenes) {
        SceneProject* sceneProject = entry.runtime;
        if (!sceneProject || !sceneProject->scene) {
            continue;
        }

        if (!entry.initialized) {
            prepareRuntimeScene(entry);
        }

        bool isActiveScene = std::find(activeSceneIds.begin(), activeSceneIds.end(), entry.sourceSceneId) != activeSceneIds.end();
        if (sceneProject != mainSceneProject && isActiveScene) {
            Engine::addSceneLayer(sceneProject->scene);
        }
    }

    if (!session.faulted) {
        Engine::pauseGameEvents(false);
        Engine::onViewLoaded.call();
        Engine::systemViewChanged();
    }
    // stays loading until the Stop that follows
    if (session.faulted) {
        Engine::pauseGameEvents(true);
        return;
    }

    if (mainSceneProject) {
        session.started = true;
        mainSceneProject->playState = ScenePlayState::PLAYING;
        mainSceneProject->needUpdateRender = true;
        editor::getEditorHost().requestScenePlayFocus(mainSceneProject->id);
        editor::getEditorHost().resetLastActivatedScene();
        Out::success("Scene '%s' started", mainSceneProject->name.c_str());
        editor::getEditorHost().postPluginEvent("playStarted", {FileUtils::pathToGenericUtf8(mainSceneProject->filepath)});
    }
}

template<typename T>
static void copyTrackValues(Scene* scene, Entity entity, T& values) {
    if (const T* comp = scene->findComponent<T>(entity)) {
        values = *comp;
    }
}

template<typename T>
static void restoreTrackValues(Scene* scene, Entity entity, T& values) {
    if (T* comp = scene->findComponent<T>(entity)) {
        *comp = std::move(values);
    }
}

// the play snapshot leaves out the keys of tracks
static std::unordered_map<Entity, ModelTrackKeys> copyTrackKeys(Scene* scene) {
    std::unordered_map<Entity, ModelTrackKeys> keys;

    auto tracks = scene->getComponentArray<KeyframeTracksComponent>();
    for (size_t i = 0; i < tracks->size(); i++) {
        const Entity entity = tracks->getEntity(i);
        ModelTrackKeys& copy = keys[entity];
        copy.keyframe = tracks->getComponentFromIndex(i);
        copyTrackValues(scene, entity, copy.translate);
        copyTrackValues(scene, entity, copy.rotate);
        copyTrackValues(scene, entity, copy.scale);
        copyTrackValues(scene, entity, copy.morph);
    }

    return keys;
}

static void restoreTrackKeys(Scene* scene, std::unordered_map<Entity, ModelTrackKeys>& keys) {
    for (auto& [entity, copy] : keys) {
        KeyframeTracksComponent* keyframe = scene->isEntityCreated(entity) ? scene->findComponent<KeyframeTracksComponent>(entity) : nullptr;
        if (!keyframe) {
            continue;
        }
        keyframe->times = std::move(copy.keyframe.times);
        keyframe->easings = std::move(copy.keyframe.easings);
        restoreTrackValues(scene, entity, copy.translate);
        restoreTrackValues(scene, entity, copy.rotate);
        restoreTrackValues(scene, entity, copy.scale);
        restoreTrackValues(scene, entity, copy.morph);
    }
}

// Authored, alive before Play, or foliage chunks that MeshSystem streams in while playing
static std::set<Entity> getPlayKeptEntities(const editor::SceneProject* sceneProject) {
    Scene* scene = sceneProject->scene;

    std::set<Entity> keep = sceneProject->playStateEntities;
    keep.insert(sceneProject->entities.begin(), sceneProject->entities.end());

    auto meshSystem = scene->getSystem<MeshSystem>();
    auto terrains = scene->getComponentArray<TerrainComponent>();
    for (size_t i = 0; i < terrains->size(); i++) {
        const std::vector<Entity> foliage = meshSystem->getFoliageEntities(terrains->getEntity(i));
        keep.insert(foliage.begin(), foliage.end());
    }

    return keep;
}

// Engine cameras live in the system range, so only user entities count as made by the game
std::vector<Entity> editor::Project::getPlayCreatedEntities(const SceneProject* sceneProject) const {
    if (!sceneProject || !sceneProject->scene ||
        (sceneProject->playState != ScenePlayState::PLAYING && sceneProject->playState != ScenePlayState::PAUSED)) {
        return {};
    }

    const std::set<Entity> keep = getPlayKeptEntities(sceneProject);

    std::vector<Entity> created;
    for (Entity entity : sceneProject->scene->getEntityList()) {
        if (EntityManager::isUserEntity(entity) && keep.count(entity) == 0) {
            created.push_back(entity);
        }
    }

    return created;
}

// Entities a script spawns while playing are not in the editor list, so without this they
// stay alive after Stop: drawn in the viewport but no longer reachable from the Structure.
void editor::Project::destroyPlayCreatedEntities(SceneProject* sceneProject) {
    Scene* scene = sceneProject->scene;

    const std::set<Entity> keep = getPlayKeptEntities(sceneProject);

    for (Entity entity : scene->getEntityList()) {
        // an owner's removal can destroy other entities in this list
        if (keep.count(entity) == 0 && scene->isEntityCreated(entity)) {
            scene->destroyEntity(entity);
        }
    }
}

void editor::Project::finalizeStop(SceneProject* mainSceneProject, std::vector<PlayRuntimeScene> runtimeScenes, const std::map<uint32_t, std::set<ShaderKey>>& playShaderKeys, bool started) {
    bool saveMainOnStop = false;
    bool keepMainModified = false;
    auto snapshots = std::make_shared<std::vector<YAML::Node>>();

    for (const auto& entry : runtimeScenes) {
        SceneProject* sceneProject = entry.runtime;
        if (!sceneProject || !sceneProject->scene) {
            continue;
        }

        bool saveOnStop = false;
        bool keepModified = false;

        pauseEngineScene(sceneProject->scene, true);
        sceneProject->scene->getSystem<NetworkSystem>()->setPaused(true);
        sceneProject->scene->getSystem<UISystem>()->setAnchorReferenceSize(canvasWidth, canvasHeight);

        // Stop scene audio before restoring snapshot to prevent stale SoLoud handles on the next play
        sceneProject->scene->getSystem<AudioSystem>()->stopSceneSounds();

        // Merge newly discovered keys into the editor-side scene and mark it modified so the file is saved.
        if (entry.sourceSceneId != NULL_PROJECT_SCENE) {
            auto playKeys = playShaderKeys.find(entry.sourceSceneId);
            if (playKeys != playShaderKeys.end()) {
                SceneProject* editorScene = entry.ownedRuntime ? getScene(entry.sourceSceneId) : sceneProject;
                if (editorScene) {
                    const bool wasModified = editorScene->isModified;
                    const size_t prevSize = editorScene->shaderKeys.size();
                    editorScene->shaderKeys.insert(playKeys->second.begin(), playKeys->second.end());
                    if (editorScene->shaderKeys.size() > prevSize) {
                        editorScene->isModified = true;
                        saveOnStop = true;
                        keepModified = wasModified;

                        if (mainSceneProject && entry.sourceSceneId == mainSceneProject->id) {
                            saveMainOnStop = true;
                            keepMainModified = wasModified;
                        }
                    }
                }
            }
        }

        // Destroy all bundle instances created during play
        BundleManager::destroyAllInstances(sceneProject->scene);

        // Scripts slow the time, and the scene is edited at its own
        sceneProject->scene->setTimeScale(1.0f);
        sceneProject->scene->getSystem<ActionSystem>()->setTimeScale(1.0f);

        // Drop the wakes left during play, and start the effect clock over
        sceneProject->scene->getSystem<RenderSystem>()->clearWaterWakes();
        sceneProject->scene->getSystem<RenderSystem>()->resetAnimationTime();
        sceneProject->scene->getSystem<RenderSystem>()->clearIK();

        // Restore snapshot if present
        if (sceneProject->playStateSnapshot && !sceneProject->playStateSnapshot.IsNull()) {
            Stream::decodeScene(sceneProject->scene, sceneProject->playStateSnapshot["scene"]);

            // entities are still live, so the decode also removes components added during play
            auto entitiesNode = sceneProject->playStateSnapshot["entities"];
            const std::unordered_set<Entity> modelNodes(sceneProject->playModelNodes.begin(), sceneProject->playModelNodes.end());
            std::vector<Entity> playStartOrder;
            size_t insertAt = 0;
            for (const auto& entityNode : entitiesNode) {
                std::vector<Entity> restored = Stream::decodeEntity(entityNode, sceneProject->scene, nullptr, nullptr, sceneProject, NULL_ENTITY, false, true);
                playStartOrder.insert(playStartOrder.end(), restored.begin(), restored.end());

                // A script can destroy entities while playing and the decode recreates them, but
                // only the tracked list makes them visible to the editor again
                for (Entity entity : restored) {
                    if (modelNodes.count(entity)) {
                        continue;
                    }
                    auto it = std::find(sceneProject->entities.begin(), sceneProject->entities.end(), entity);
                    if (it != sceneProject->entities.end()) {
                        insertAt = std::distance(sceneProject->entities.begin(), it) + 1;
                        continue;
                    }

                    insertAt = std::min(insertAt, sceneProject->entities.size());
                    sceneProject->entities.insert(sceneProject->entities.begin() + insertAt, entity);
                    insertAt++;
                }
            }
            // a node a script destroyed or moved comes back last
            ProjectUtils::sortTransformsByEntityOrder(sceneProject->scene, playStartOrder);
            ProjectUtils::sortEntitiesByTransformOrder(sceneProject->scene, sceneProject->entities);
            restoreTrackKeys(sceneProject->scene, sceneProject->playStateKeys);
            ProjectUtils::reloadLostModelMeshes(sceneProject->scene);

            // the cleanup below would destroy overlays a detached view made while playing
            if (sceneProject->sceneRender) {
                sceneProject->sceneRender->clearEntityOverlays();
            }
            destroyPlayCreatedEntities(sceneProject);

            deselectDestroyedEntities(sceneProject);

            // snapshot decode leaves camera-linked textures unresolved (no framebuffer)
            CameraTextureLink::resolve(sceneProject->scene);

            snapshots->push_back(sceneProject->playStateSnapshot);
            // an assignment would keep the old snapshot in memory
            sceneProject->playStateSnapshot.reset();
            CommandHandle::get(sceneProject->id)->endPlay();
            sceneProject->playStateKeys.clear();
            sceneProject->playStateEntities.clear();
            sceneProject->playModelNodes.clear();
        }
        restorePlayBundleEntities(sceneProject);

        // Drop the pointer left during play, then the focus, which draws the buttons again
        sceneProject->scene->getSystem<UISystem>()->resetPointer();
        sceneProject->scene->getSystem<UISystem>()->setFocus(NULL_ENTITY);

        sceneProject->playState = ScenePlayState::STOPPED;
        // the editing view draws at its own size from the first frame
        editor::getEditorHost().applySceneViewSize(sceneProject->id, false);

        Entity cameraEntity = sceneProject->scene->getCamera();
        if (cameraEntity != NULL_ENTITY && sceneProject->scene->isEntityCreated(cameraEntity)) {
            if (CameraComponent* cameraComponent = sceneProject->scene->findComponent<CameraComponent>(cameraEntity)) {
                cameraComponent->needUpdate = true;
            }
        }

        if (sceneProject->sceneRender){
            sceneProject->sceneRender->setPlayMode(false);
        }

        if (sceneProject != mainSceneProject) {
            editor::getEditorHost().enqueueMainThreadTask([this, sceneProject, entry, saveOnStop, keepModified]() {
                SceneProject* editorScene = entry.ownedRuntime ? getScene(entry.sourceSceneId) : sceneProject;
                if (saveOnStop && editorScene && !editorScene->filepath.empty()) {
                    saveLoadedSceneOnStop(sceneProject, editorScene, keepModified);
                }

                Engine::removeScene(sceneProject->scene);

                // Delete runtime clones that aren't opened in the editor.
                if (entry.ownedRuntime) {
                    deleteSceneProject(sceneProject);
                    delete sceneProject;
                }
            });
        }
    }

    // once per scene, also for copies retired while playing
    for (SceneProject& sceneProject : scenes) {
        restorePlayBundleInstances(&sceneProject);
    }

    editor::getEditorHost().enqueueMainThreadTask([]() {
        SceneManager::clearAll();
        BundleManager::clearAll();
        editor::getEditorHost().resetLastActivatedScene();
    });

    resetEngineConfigs(true);

    if (mainSceneProject) {
        Out::success("Scene '%s' stopped", mainSceneProject->name.c_str());
        if (started) {
            editor::getEditorHost().postPluginEvent("playStopped", {FileUtils::pathToGenericUtf8(mainSceneProject->filepath)});
        }
        if (saveMainOnStop && !mainSceneProject->filepath.empty()) {
            uint32_t mainSceneId = mainSceneProject->id;
            editor::getEditorHost().enqueueMainThreadTask([this, mainSceneId, keepMainModified]() {
                SceneProject* sceneProject = getScene(mainSceneId);
                if (sceneProject) {
                    saveLoadedSceneOnStop(sceneProject, sceneProject, keepMainModified);
                }
            });
        }
    }

    // the stop ends once the tasks above have run
    stopCleanups++;
    editor::getEditorHost().enqueueMainThreadTask([this, snapshots]() {
        // on a worker, as a large scene has many nodes to free
        ThreadPoolManager::enqueueIfRunning([snapshots]() {
            snapshots->clear();
        });
        stopCleanups--;
    });
}

// Lock files are never deleted, or two editors could lock different files at one path.
// Symlinked folders are left alone, as their targets are outside the project.
static void removeAllExcept(const fs::path& dir, const fs::path& kept) {
    if (fs::is_symlink(dir)) {
        return;
    }
    for (const auto& entry : fs::directory_iterator(dir)) {
        if (!editor::Util::isInsidePath(kept, entry.path())) {
            fs::remove_all(entry.path());
        } else if (entry.path() != kept) {
            removeAllExcept(entry.path(), kept);
        }
    }
}

bool editor::Project::lockFolder(const std::filesystem::path& path, ProjectLock& lock) const {
    if (!editor::getEditorHost().locksProjects() || projectLock.isHeldFor(path)) {
        return true;
    }
    ProjectLock::Status status = lock.acquire(path);
    if (status == ProjectLock::Status::Unavailable) {
        Out::warning("Could not lock project folder: \"%s\"", path.string().c_str());
    }
    return status != ProjectLock::Status::HeldElsewhere;
}

bool editor::Project::createTempProject(std::string projectName, bool deleteIfExists) {
    if (isAnyScenePlaying()) {
        Out::warning("Cannot create a new project while a scene is running or stopping.");
        return false;
    }
    // closed scenes take the renames of the last Play
    applyPendingRenames();

    try {
        // The workspace is written from the live model, which resetConfigs() is about
        // to drop, so the outgoing project is flushed first
        if (modelLoaded && !projectPath.empty()) {
            saveWorkspaceFile();
        }

        editor::getEditorHost().prepareForProjectSwitch();

        resetConfigs();

        // Clear the last project path in settings when creating a new temp project
        AppSettings::setLastProjectPath(std::filesystem::path());

        // Skips temp folders other editors are using, and symlinks, which a reset leaves as they are
        fs::path tempPath = std::filesystem::temp_directory_path() / projectName;
        ProjectLock lock;
        for (int i = 2; fs::is_symlink(tempPath) || !lockFolder(tempPath, lock); i++) {
            tempPath = std::filesystem::temp_directory_path() / (projectName + std::to_string(i));
        }
        if (!projectLock.isHeldFor(tempPath)) {
            projectLock = std::move(lock);
        }

        projectPath = tempPath;
        fs::path projectFile = projectPath / "project.yaml";

        // Set the project name so libName (used for the generated CMake target
        // and project()) is populated. Without this a freshly created temp
        // project has an empty name, producing an invalid CMakeLists.txt.
        setName(projectName);

        if (deleteIfExists && fs::exists(projectPath)) {
            removeAllExcept(projectPath, ProjectLock::getLockFile(projectPath));
        }

        if (!std::filesystem::exists(projectFile)) {
            if (!std::filesystem::exists(projectPath)) {
                std::filesystem::create_directory(projectPath);
            }
            Out::info("Created project directory: \"%s\"", projectPath.string().c_str());

            // Inherit the compiler chosen in a previous session so new temp projects
            // don't silently fall back to the Default toolchain every time. Drop a
            // stale compiler path that no longer exists on disk.
            {
                LocalBuildSettings build;
                build.cCompiler = AppSettings::getLastCMakeCCompiler();
                build.cxxCompiler = AppSettings::getLastCMakeCxxCompiler();
                build.generator = AppSettings::getLastCMakeGenerator();
                if (!build.cxxCompiler.empty() && !fs::exists(build.cxxCompiler)) {
                    build = LocalBuildSettings();
                }
                if (!build.cCompiler.empty() || !build.cxxCompiler.empty() || !build.generator.empty()) {
                    AppSettings::setBuildSettings(projectFile, build);
                }
            }

            modelLoaded = true;
            saveProject();
            createNewScene("New Scene", SceneType::SCENE_3D);
            copyEngineApiToProject();
            updateDebuggerAccess();
        } else {
            Out::info("Project directory already exists: \"%s\"", projectPath.string().c_str());
            loadProject(projectPath);
        }

        editor::getEditorHost().updateResourcesPath();

    } catch (const std::exception& e) {
        printf("Error: %s\n", e.what());
        // prepareForProjectSwitch() suspends background resource work.
        // Always release that suspension even when project creation fails.
        editor::getEditorHost().updateResourcesPath();
        return false;
    }

    return true;
}

bool editor::Project::saveProject(bool userCalled, std::function<void()> callback) {
    if (isTempProject() && userCalled) {
        editor::getEditorHost().registerProjectSaveDialog([callback](bool saved) {
            if (saved && callback) callback();
        });
        return true;
    }

    bool saveret = saveProjectToPath(projectPath);

    if (callback) {
        callback();
    }

    return saveret;
}

bool editor::Project::saveProjectFile() {
    if (projectPath.empty()) {
        return false;
    }

    if (!saveWorkspaceFile()) {
        // encodeProject() no longer emits the per-user keys, so while project.yaml
        // still holds the only copy of them, writing it now would discard them
        if (workspaceMigrationPending) {
            Out::error("Project not saved: its editor state has not reached \"%s\" yet",
                       Workspace::getUserDirectory(projectPath).string().c_str());
            return false;
        }
        Out::warning("Editor workspace could not be written, saving the project anyway. This session's tab layout and viewport cameras are lost.");
    }

    if (versionControlMetadata) {
        writeVersionControlMetadata();
    }

    try {
        std::filesystem::path projectFile = projectPath / "project.yaml";

        // Trailing newline: git reports a file without one as changed as soon as
        // anything is appended to it
        if (!FileUtils::writeFileReplacing(projectFile, YAML::Dump(Stream::encodeProject(this)) + "\n")) {
            Out::error("Failed to write project file: %s", projectFile.string().c_str());
            return false;
        }

        return true;
    } catch (const std::exception& e) {
        Out::error("Failed to save project file: \"%s\"", e.what());
        return false;
    }
}

bool editor::Project::saveWorkspaceFile() {
    if (projectPath.empty()) {
        return false;
    }
    if (!Workspace::save(this)) {
        return false;
    }
    workspaceMigrationPending = false;
    return true;
}

namespace {

const char* versionControlMarker = "# Generated by Doriax Editor.";

// What the editor regenerates, and what belongs to one machine or one developer
const char* versionControlIgnore =
    "# Generated by Doriax Editor.\n"
    "\n"
    "# Engine API snapshot, generated C++, build trees, this machine's build\n"
    "# settings and this user's editor workspace.\n"
    ".doriax/\n"
    "\n"
    "# Regenerated on every build.\n"
    "/CMakeLists.txt\n"
    "\n"
    "# Deleted assets, until the trash is emptied.\n"
    ".trash/\n"
    "\n"
    "# Build output.\n"
    "build/\n"
    "\n"
    "# Per-developer IDE configuration.\n"
    ".vscode/\n"
    ".idea/\n"
    "*.user\n"
    "CMakeUserPresets.json\n"
    "\n"
    "# Written by the game while it runs, Play mode included.\n"
    "UserSettings.xml\n"
    "\n"
    "*.log\n"
    ".DS_Store\n"
    "Thumbs.db\n";

// Scenes and project.yaml only diff and merge while every checkout agrees on the
// line ending, so it is not left to core.autocrlf
const char* versionControlAttributes =
    "# Generated by Doriax Editor.\n"
    "\n"
    "* text=auto eol=lf\n"
    "\n"
    "*.scene   text eol=lf\n"
    "*.bundle  text eol=lf\n"
    "*.yaml    text eol=lf\n"
    "*.lua     text eol=lf\n"
    "*.cmake   text eol=lf\n"
    "*.h       text eol=lf\n"
    "*.cpp     text eol=lf\n"
    "\n"
    "*.png     binary\n"
    "*.jpg     binary\n"
    "*.jpeg    binary\n"
    "*.webp    binary\n"
    "*.tga     binary\n"
    "*.ktx     binary\n"
    "*.dds     binary\n"
    "*.glb     binary\n"
    "*.gltf    binary\n"
    "*.fbx     binary\n"
    "*.obj     binary\n"
    "*.ogg     binary\n"
    "*.wav     binary\n"
    "*.mp3     binary\n"
    "*.ttf     binary\n"
    "*.otf     binary\n";

// The lines of a refreshed file that the editor did not write, in their order
std::string addedVersionControlLines(std::istream& file, const char* content) {
    std::multiset<std::string> generated;
    std::istringstream stream(content);
    std::string line;
    while (std::getline(stream, line)) {
        generated.insert(line);
    }

    std::string added;
    while (std::getline(file, line)) {
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        auto it = generated.find(line);
        if (it != generated.end()) {
            generated.erase(it);
        } else if (!added.empty() || !line.empty()) {
            added += line + "\n";
        }
    }
    while (!added.empty() && added.back() == '\n') {
        added.pop_back();
    }
    return added.empty() ? added : added + "\n";
}

} // namespace

bool editor::Project::writeVersionControlMetadata() {
    if (projectPath.empty()) {
        return false;
    }

    const std::pair<const char*, const char*> files[] = {
        {".gitignore", versionControlIgnore},
        {".gitattributes", versionControlAttributes},
    };

    bool success = true;
    for (const auto& [name, content] : files) {
        const fs::path target = projectPath / name;

        // Rules the project wrote itself are worth more than the editor's, so only a
        // file carrying the marker is refreshed, and the lines added to it are kept
        std::string merged = content;
        std::ifstream fin(target);
        if (fin) {
            std::string firstLine;
            std::getline(fin, firstLine);
            if (firstLine.rfind(versionControlMarker, 0) != 0) {
                continue;
            }
            fin.seekg(0);
            const std::string added = addedVersionControlLines(fin, content);
            if (!added.empty()) {
                merged += "\n" + added;
            }
        }
        fin.close();

        if (!FileUtils::writeIfChanged(target, merged)) {
            Out::error("Failed to write %s", target.string().c_str());
            success = false;
        }
    }

    return success;
}

void editor::Project::clearTrash() {
    if (projectPath.empty())
        return;

    std::filesystem::path trashPath = projectPath / ".trash";
    if (std::filesystem::exists(trashPath)) {
        try {
            std::filesystem::remove_all(trashPath);
            TerrainMapFileWriter::get().moved(trashPath, std::filesystem::path());
            Out::info("Cleared trash directory: %s", trashPath.string().c_str());
        } catch (const std::exception& e) {
            Out::error("Failed to clear trash directory: %s", e.what());
        }
    }
}

// Without the build folders, whose caches name the old place
static void copyProjectFiles(const fs::path& from, const fs::path& to) {
    fs::create_directories(to);
    for (const auto& entry : fs::directory_iterator(from)) {
        const fs::path name = entry.path().filename();
        if (from.filename() == ".doriax" && (name == "build" || name == "externalbuild")) {
            continue;
        }
        if (entry.is_symlink()) {
            fs::copy_symlink(entry.path(), to / name);
        } else if (entry.is_directory()) {
            copyProjectFiles(entry.path(), to / name);
        } else if (fs::copy_file(entry.path(), to / name, fs::copy_options::skip_existing)) {
            // open tabs tell a change by the time
            fs::last_write_time(to / name, entry.last_write_time());
        }
    }
}

bool editor::Project::saveProjectToPath(const std::filesystem::path& path) {
    if (path != projectPath && Util::isInsidePath(path, projectPath)) {
        Out::error("A project cannot be saved inside itself: \"%s\"", path.string().c_str());
        return false;
    }

    // Try to create the directory if it doesn't exist
    std::error_code ec;
    if (!std::filesystem::exists(path, ec)) {
        try {
            std::filesystem::create_directory(path);
        } catch (const std::exception& e) {
            Out::error("Failed to create project directory: %s", e.what());
            editor::getEditorHost().registerAlert("Error", "Failed to create project directory!");
            return false;
        }
    }

    ProjectLock lock;
    if (!lockFolder(path, lock)) {
        Out::error("Project is already open in another Doriax editor: \"%s\"", path.string().c_str());
        return false;
    }

    // Check if we're moving from temp location
    bool wasTemp = isTempProject();
    std::filesystem::path oldPath = projectPath;

    projectPath = path;

    // Its files go along, only a temporary folder is emptied
    if (!oldPath.empty() && oldPath != path) {
        try {
            copyProjectFiles(oldPath, path);

            // Scene filepaths are stored as relative paths within the project,
            // and the directory structure is preserved by the copy, so they
            // remain valid without modification.

            // Build settings and the workspace live under .doriax, which the copy
            // above carried across, so nothing has to be re-keyed

        } catch (const std::exception& e) {
            Out::error("Failed to copy project files: %s", e.what());
            editor::getEditorHost().registerAlert("Error", "Failed to copy project files to the new location!");
            projectPath = oldPath;
            return false;
        }

        // its steps act on files of the old folder
        projectHistory.clear();

        // Delete the temp directory after moving all files
        if (wasTemp) {
            try {
                removeAllExcept(oldPath, ProjectLock::getLockFile(oldPath));
            } catch (const std::exception& e) {
                Out::warning("Failed to delete temp project files: %s", e.what());
            }
        }
    }

    if (!projectLock.isHeldFor(path)) {
        projectLock = std::move(lock);
    }

    if (!saveProjectFile()) {
        return false;
    }

    if (!isTempProject() && editor::getEditorHost().recordsRecentProjects()){
        AppSettings::setLastProjectPath(path);
    }
    editor::getEditorHost().updateResourcesPath();

    return true;
}

bool editor::Project::loadProject(const std::filesystem::path path, bool updateLastOpened) {
    if (isAnyScenePlaying()) {
        Out::warning("Cannot load a project while a scene is running or stopping.");
        return false;
    }
    // closed scenes take the renames of the last Play
    applyPendingRenames();

    try {
        if (!std::filesystem::exists(path)) {
            Out::error("Project directory does not exist: \"%s\"", path.string().c_str());
            editor::getEditorHost().registerAlert("Project Not Found", "\"" + FileUtils::pathToUtf8(path) + "\" does not exist.");
            return false;
        }

        std::filesystem::path projectFile = path / "project.yaml";
        if (!std::filesystem::exists(projectFile)) {
            Out::error("Project file does not exist: %s", projectFile.string().c_str());
            editor::getEditorHost().registerAlert("Project Not Found", "\"" + FileUtils::pathToUtf8(path) + "\" has no project.yaml.");
            return false;
        }

        ProjectLock lock;
        if (!lockFolder(path, lock)) {
            Out::error("Project is already open in another Doriax editor: \"%s\"", path.string().c_str());
            editor::getEditorHost().registerAlert("Project Already Open", "\"" + FileUtils::pathToUtf8(path) + "\" is already open in another Doriax editor.");
            return false;
        }

        // Load and parse project file
        editor::getEditorHost().reportLoadingProgress("Loading project...");
        YAML::Node projectNode = TextEncoding::loadYamlFile(projectFile);

        // a project keeps its files inside its folder: refused before it takes the open one's place
        struct RootDirKey { const char* key; const char* title; const char* name; };
        for (const RootDirKey& dir : {RootDirKey{"assetsDir", "Assets Directory", "assets directory"}, RootDirKey{"luaDir", "Lua Directory", "Lua directory"}}){
            const YAML::Node value = projectNode[dir.key];
            if (!value) continue;
            // as decodeProject() reads it; a list or map throws there
            const std::string outside = (value.IsSequence() || value.IsMap())
                ? std::string("The ") + dir.name + " is not a folder name"
                : checkRootDirOf(path, FileUtils::pathFromUtf8(value.as<std::string>()), dir.name);
            if (!outside.empty()){
                const std::string message = outside + ". Put its files in a folder of the project and set " + dir.key + " in project.yaml to it.";
                Out::error("%s", message.c_str());
                editor::getEditorHost().registerAlert(dir.title, message);
                return false;
            }
        }

        // The workspace is written from the live model, which resetConfigs() is about
        // to drop, so the outgoing project is flushed first
        if (modelLoaded && !projectPath.empty()) {
            saveWorkspaceFile();
        }

        editor::getEditorHost().prepareForProjectSwitch();

        resetConfigs();
        projectPath = path;
        if (!projectLock.isHeldFor(path)) {
            projectLock = std::move(lock);
        }

        // Per-user state comes from .doriax/user/, falling back to the copy an older
        // editor left in project.yaml
        Workspace workspace;
        workspace.load(projectPath);
        workspace.adoptLegacyProjectState(projectNode);
        workspaceMigrationPending = workspace.hasAdoptedLegacyState();

        Stream::decodeProject(this, projectNode, workspace);
        setUnresolvedSceneStates(workspace.statesForUnresolvedScenes(this));

        // unlike the other settings they apply while editing too, textures are shared with Play
        Engine::setTextureStrategy(textureStrategy);
        appliedMaxAnisotropy = maxAnisotropy;
        Engine::setMaxAnisotropy(appliedMaxAnisotropy);
        editor::getEditorHost().reportLoadingProgress("Finishing project load...");

        // Guarantee a non-empty name: project.yaml files without a "name" field
        // (older or hand-authored projects) would otherwise leave libName empty
        // and generate an invalid CMakeLists.txt. Fall back to the folder name.
        if (getName().empty()) {
            setName(path.filename().string());
        }

        // Create a default scene if no scenes were loaded
        if (scenes.empty()) {
            createNewScene("New Scene", SceneType::SCENE_3D);
        }

        for (auto& sceneProject : scenes) {
            if (sceneProject.opened) {
                removeMissingChildSceneReferences(sceneProject);
            }
        }

        if (editor::getEditorHost().shouldSyncEngineApi()) {
            copyEngineApiToProject();
        }
        updateDebuggerAccess();

        editor::getEditorHost().updateResourcesPath();

        // Save this as the last opened project
        if (updateLastOpened && !isTempProject()) {
            AppSettings::setLastProjectPath(projectPath);
        }

        clearTrash();
        modelLoaded = true;

        // The whole migration: project.yaml keeps the keys until the user saves for
        // a reason of their own, so opening a project never rewrites a tracked file
        if (workspaceMigrationPending && !saveWorkspaceFile()) {
            Out::warning("This project's editor state could not be written to \"%s\"; project.yaml still holds the only copy",
                         Workspace::getUserDirectory(projectPath).string().c_str());
        }

        Out::info("Project loaded successfully: \"%s\"", projectPath.string().c_str());

        // opened by the user, not to run or export it
        missingFilesWait = updateLastOpened;
        return true;

    } catch (const YAML::Exception& e) {
        Out::error("Failed to load project YAML: \"%s\"", e.what());
        editor::getEditorHost().registerAlert("Error", "Failed to load project file!");
        editor::getEditorHost().updateResourcesPath();
        return false;
    } catch (const std::exception& e) {
        Out::error("Failed to load project: \"%s\"", e.what());
        editor::getEditorHost().registerAlert("Error", "Failed to load project!");
        editor::getEditorHost().updateResourcesPath();
        return false;
    }
}

bool editor::Project::isOpenInAnotherEditor(const std::filesystem::path& path) const {
    ProjectLock probe;
    return !lockFolder(path, probe);
}

bool editor::Project::saveLoadedSceneOnStop(SceneProject* loadedSceneProject, SceneProject* editorScene, bool keepModified) {
    if (!loadedSceneProject || !editorScene || editorScene->filepath.empty()) {
        return true;
    }

    // a file changed on disk during Play is still reloaded
    const bool known = hashFile(getProjectPath() / editorScene->filepath) == editorScene->fileHash;

    bool success = false;
    if (loadedSceneProject == editorScene && known) {
        // modified only for the keys Play found, so the restored content counts as it was
        const bool modified = editorScene->isModified;
        editorScene->isModified = keepModified;
        success = saveSceneFile(editorScene, editorScene->filepath, false);
        editorScene->isModified = modified;
    } else {
        // the runtime clone holds the played state, so only the shader keys are written
        success = saveSceneShaderKeys(editorScene);
        if (success && known) {
            noteSceneFile(editorScene);
        }
    }

    if (success) {
        editorScene->isModified = keepModified;
        Out::info("Auto-saved scene '%s' on stop", editorScene->name.c_str());
    }

    return success;
}

bool editor::Project::saveSceneShaderKeys(const SceneProject* sceneProject) {
    fs::path fullPath = sceneProject->filepath;
    if (fullPath.is_relative()) {
        fullPath = getProjectPath() / fullPath;
    }

    try {
        YAML::Node root = TextEncoding::loadYamlFile(fullPath);
        root["shaderKeys"] = Stream::encodeShaderKeys(sceneProject->shaderKeys);
        if (!FileUtils::writeFileReplacing(fullPath, YAML::Dump(root) + "\n")) {
            Out::error("Failed to write scene file: %s", fullPath.string().c_str());
            return false;
        }
    } catch (const std::exception& e) {
        Out::error("Failed to save shader keys of scene '%s': %s", sceneProject->name.c_str(), e.what());
        return false;
    }

    return true;
}

// Only certify scenes whose authored drawables collectSceneShaderKeys covers
// before the first frame. Keep the warning for models, bundles, generated
// geometry with unknown attributes and widgets that create extra drawables.
static bool canDerive2DShaderKeys(const editor::SceneProject& project) {
    if (project.sceneType != editor::SceneType::SCENE_2D && project.sceneType != editor::SceneType::SCENE_UI) return false;
    Scene* scene = project.scene;
    Signature supported;
    supported.set(scene->getComponentId<Transform>()).set(scene->getComponentId<CameraComponent>())
        .set(scene->getComponentId<MeshComponent>()).set(scene->getComponentId<SpriteComponent>())
        .set(scene->getComponentId<ActionComponent>()).set(scene->getComponentId<SpriteAnimationComponent>())
        .set(scene->getComponentId<KeyframeTracksComponent>()).set(scene->getComponentId<RotateTracksComponent>())
        .set(scene->getComponentId<TranslateTracksComponent>()).set(scene->getComponentId<ScaleTracksComponent>())
        .set(scene->getComponentId<UIComponent>()).set(scene->getComponentId<UILayoutComponent>())
        .set(scene->getComponentId<ImageComponent>()).set(scene->getComponentId<TextComponent>())
        .set(scene->getComponentId<ProgressbarComponent>()).set(scene->getComponentId<ScriptComponent>())
        .set(scene->getComponentId<SoundComponent>());
#ifdef DORIAX_PHYSICS_2D
    supported.set(scene->getComponentId<Body2DComponent>()).set(scene->getComponentId<Joint2DComponent>())
        .set(scene->getComponentId<Character2DComponent>());
#endif

    const std::unordered_set<Entity> listed(project.entities.begin(), project.entities.end());
    for (Entity entity : scene->getEntityList()) {
        if (EntityManager::isUserEntity(entity) && !listed.count(entity)) return false;
    }
    bool hasDrawable = false;
    for (Entity entity : project.entities) {
        if (!scene->isEntityCreated(entity)) return false;
        const Signature signature = scene->getSignature(entity);
        if ((signature & ~supported).any()) return false;
        if (const auto* mesh = scene->findComponent<MeshComponent>(entity)) {
            if (!signature.test(scene->getComponentId<SpriteComponent>()) || mesh->numSubmeshes > 1 ||
                mesh->numExternalBuffers != 0 || (mesh->buffer.getSize() && mesh->numSubmeshes != 1)) return false;
            hasDrawable = true;
        }
        if (signature.test(scene->getComponentId<UIComponent>())) hasDrawable = true;
        if (const auto* bar = scene->findComponent<ProgressbarComponent>(entity)) {
            if (bar->fill == NULL_ENTITY || !listed.count(bar->fill) ||
                !scene->findComponent<UIComponent>(bar->fill) || !scene->findComponent<ImageComponent>(bar->fill)) return false;
        }
    }
    // A scene made entirely by scripts still needs keys observed during Play.
    return hasDrawable;
}

// so collectSceneShaderKeys finds all the scene needs as it is
static bool hasDrawnAll(const editor::SceneProject* sceneProject) {
    auto meshSystem = sceneProject->scene->getSystem<MeshSystem>();
    bool keysComplete = !sceneProject->needUpdateRender && sceneProject->scene->getSystem<RenderSystem>()->isAllLoaded() &&
        !meshSystem->hasPendingAsyncModelLoads() && !meshSystem->hasPendingFoliageUpdates();
    auto meshes = sceneProject->scene->getComponentArray<MeshComponent>();
    for (size_t i = 0; keysComplete && i < meshes->size(); i++) {
        const MeshComponent& mesh = meshes->getComponentFromIndex(i);
        keysComplete = !(mesh.loaded && mesh.needReload);
    }
    // the shaders of a model that failed to load are not known
    auto models = sceneProject->scene->getComponentArray<ModelComponent>();
    for (size_t i = 0; keysComplete && i < models->size(); i++) {
        const ModelComponent& model = models->getComponentFromIndex(i);
        keysComplete = model.filename.empty() || model.loadedFilename == MeshSystem::getModelFilenameKey(model.filename);
    }
    return keysComplete;
}

bool editor::Project::wouldSaveStaleShaderKeys(const SceneProject* sceneProject) const {
    // a renamed path changes no key of a scene that was never drawn
    if (sceneProject->temporary) {
        return sceneProject->shaderKeysStale;
    }
    return (sceneProject->shaderKeysStale || sceneProject->isModified) && !hasDrawnAll(sceneProject) && !canDerive2DShaderKeys(*sceneProject);
}

std::set<ShaderKey> editor::Project::findUnusedShaderKeys() const {
    std::set<ShaderKey> used, unused;
    for (const SceneProject& sceneProject : scenes) {
        const bool known = sceneProject.scene && sceneProject.playState == ScenePlayState::STOPPED && hasDrawnAll(&sceneProject);
        for (ShaderKey key : sceneProject.shaderKeys) {
            (known ? unused : used).insert(ShaderPool::normalizeKey(key));
        }
        // alone, as its fog and sky add variants of every mesh in the set
        std::set<ShaderKey> sceneKeys;
        collectSceneShaderKeys(&sceneProject, sceneKeys);
        used.insert(sceneKeys.begin(), sceneKeys.end());
    }
    for (ShaderKey key : used) {
        for (ShaderKey variant : Exporter::getPairedShaderKeys(key)) unused.erase(variant);
    }
    return unused;
}

void editor::Project::forgetShaderKeys(const std::set<ShaderKey>& shaderKeys) {
    for (SceneProject& sceneProject : scenes) {
        for (auto it = sceneProject.shaderKeys.begin(); it != sceneProject.shaderKeys.end();) {
            if (shaderKeys.count(ShaderPool::normalizeKey(*it))) {
                it = sceneProject.shaderKeys.erase(it);
                sceneProject.isModified = true;
            } else {
                ++it;
            }
        }
    }
}

void editor::Project::saveScene(uint32_t sceneId, std::function<void(bool)> callback) {
    SceneProject* sceneProject = getScene(sceneId);
    if (!sceneProject) {
        Out::error("Cannot save scene - invalid scene ID: %u", sceneId);
        if (callback) callback(false);
        return;
    }

    if (sceneProject->playState != ScenePlayState::STOPPED) {
        Out::warning("Cannot save scene '%s' while it is busy.", sceneProject->name.c_str());
        if (callback) callback(false);
        return;
    }

    auto finishWithChildren = [this, sceneId, callback](bool success) {
        if (!success) {
            if (callback) callback(false);
            return;
        }

        saveModifiedChildScenes(sceneId, callback);
    };

    if (!sceneProject->scene) {
        finishWithChildren(true);
        return;
    }

    if (isSceneFileChanged(*sceneProject)) {
        askSceneOverwrite(*sceneProject, [this, sceneId, callback]() { saveScene(sceneId, callback); }, [callback]() { if (callback) callback(false); });
    } else if (!sceneProject->filepath.empty()) {
        saveSceneToPathAsync(sceneId, sceneProject->filepath, finishWithChildren);
    } else {
        editor::getEditorHost().registerSaveSceneDialog(sceneId, finishWithChildren);
    }
}

void editor::Project::saveSceneListSequentially(std::vector<uint32_t> sceneIds, std::function<bool(uint32_t)> needsSave, std::function<void(bool)> callback) {
    auto it = std::find_if(sceneIds.begin(), sceneIds.end(), needsSave);
    if (it == sceneIds.end()) {
        if (callback) callback(true);
        return;
    }

    const uint32_t sceneId = *it;
    sceneIds.erase(sceneIds.begin(), it + 1);

    // The rest of the list is owned by the pending save, so it is freed when the last one ends
    saveScene(sceneId, [this, sceneIds, needsSave, callback](bool success) {
        if (success) {
            saveSceneListSequentially(sceneIds, needsSave, callback);
        } else if (callback) {
            callback(false);
        }
    });
}

void editor::Project::saveModifiedChildScenes(uint32_t sceneId, std::function<void(bool)> callback) {
    std::vector<uint32_t> involvedIds;
    collectInvolvedScenes(sceneId, involvedIds);

    std::vector<uint32_t> childIds;
    for (uint32_t id : involvedIds) {
        if (id == sceneId) continue;
        const SceneProject* childScene = getScene(id);
        if (childScene && hasLocalUnsavedChanges(id)) {
            childIds.push_back(id);
        }
    }

    saveSceneListSequentially(std::move(childIds), [this](uint32_t id) { return hasSceneUnsavedChanges(id); }, std::move(callback));
}

bool editor::Project::saveSceneFile(SceneProject* sceneProject, const std::filesystem::path& path, bool stopTransientPreviews) {
    if (!sceneProject || path.empty()) {
        return false;
    }

    if (stopTransientPreviews) {
        editor::getEditorHost().stopTransientPreviews();
    }

    fs::path fullPath = path;
    if (fullPath.is_relative()) {
        fullPath = getProjectPath() / fullPath;
    }

    std::error_code ec;
    fs::path relPath = fs::relative(fullPath, getProjectPath(), ec);
    if (ec || relPath.empty() || relPath.is_absolute() || relPath == "." || *relPath.begin() == "..") {
        Out::error("Scene filepath must be inside the project folder: %s", path.string().c_str());
        return false;
    }

    // Two scenes on one file would overwrite each other
    if (const SceneProject* owner = findOtherSceneUsingFile(relPath, sceneProject->id)) {
        Out::error("Cannot save scene '%s' to \"%s\": the file belongs to scene '%s'", sceneProject->name.c_str(), FileUtils::pathToUtf8(relPath).c_str(), owner->name.c_str());
        return false;
    }

    if (relPath == sceneProject->filepath.lexically_normal() && isSceneFileChanged(*sceneProject)) {
        Out::error("Scene '%s' was not saved, its file changed on disk: %s", sceneProject->name.c_str(), FileUtils::pathToUtf8(relPath).c_str());
        return false;
    }

    fs::create_directories(fullPath.parent_path(), ec);
    if (ec) {
        Out::error("Failed to create scene directory: %s", ec.message().c_str());
        return false;
    }

    for (const auto& [filepath, bundle] : entityBundles) {
        if (bundle.instances.find(sceneProject->id) != bundle.instances.end() && bundle.isModified) {
            saveEntityBundleToDisk(filepath);
        }
    }

    SceneMaxValues maxValues;
    maxValues.maxBones = sceneProject->maxValues.maxBones;
    // a model not loaded, as in a closed scene, has no submeshes to count
    auto models = sceneProject->scene->getComponentArray<ModelComponent>();
    for (size_t i = 0; i < models->size(); i++) {
        if (models->getComponentFromIndex(i).needUpdateModel) {
            maxValues.maxSubmeshes = sceneProject->maxValues.maxSubmeshes;
        }
    }
    calculateMaxValues(sceneProject->scene, maxValues);
    sceneProject->maxValues = maxValues;

    // Over the existing keys, so those from components not yet rendered by RenderSystem are preserved.
    std::set<ShaderKey> shaderKeys = sceneProject->shaderKeys;
    collectSceneShaderKeys(sceneProject, shaderKeys);
    // Except those of deleted shader files, which exports could not build
    for (auto it = shaderKeys.begin(); it != shaderKeys.end();) {
        const std::string shaderFile = ShaderPool::getCustomShaderName(ShaderPool::getCustomIdFromKey(*it));
        if (!shaderFile.empty() && !fs::exists(projectPath / shaderFile) && !ProjectUtils::isEngineShader(shaderFile)) {
            it = shaderKeys.erase(it);
        } else {
            ++it;
        }
    }
    sceneProject->shaderKeys = std::move(shaderKeys);
    sceneProject->shaderKeysStale = wouldSaveStaleShaderKeys(sceneProject);

    updateSceneCppScripts(sceneProject);
    updateSceneBundles(sceneProject);
    updateSceneImports(sceneProject);

    try {
        const YAML::Node root = Stream::encodeSceneProject(this, sceneProject);
        std::string text = YAML::Dump(root) + "\n";
        // as hashSceneContent, but a large scene takes long to emit again
        const std::string contentHash = SHA1::hash(withoutRootKeys(text, {"shaderKeys"}));
        // an empty hash keeps the keys stale in the file
        text += "shaderKeysHash: " + (sceneProject->shaderKeysStale ? "\"\"" : hashShaderKeySources(sceneProject, root, contentHash)) + "\n";
        std::error_code writeEc;
        if (!FileUtils::writeFileReplacing(fullPath, text, writeEc)) {
            Out::error("Failed to write scene file %s: %s", fullPath.string().c_str(), writeEc.message().c_str());
            return false;
        }

        // Every id this file carries has reached disk and can no longer be reclaimed
        sceneProject->transientId = false;
        for (const ChildSceneRef& childSceneRef : sceneProject->childScenes) {
            if (SceneProject* childScene = getScene(childSceneRef.id)) {
                childScene->transientId = false;
            }
        }
        markReferencedSceneIdsPersisted(sceneProject->scene);

        sceneProject->filepath = relPath;
        noteSceneFile(sceneProject);
        // Saving into a path the project only knew as missing resolves it
        clearUnresolvedScene(relPath);
        editor::getEditorHost().postPluginEvent("sceneSaved", {FileUtils::pathToGenericUtf8(relPath)});
        // Terrain map writes are asynchronous; when any failed to reach disk the
        // save is incomplete even though the scene YAML is written: keep the
        // scene dirty so quit/open flows still prompt, and report failure so
        // save-and-quit flows don't proceed to close while sculpt data exists
        // only in memory. The next save retries the writes.
        if (!TerrainEditWindow::cleanUnusedTerrainMaps(this)){
            sceneProject->isModified = true;
            return false;
        }
        sceneProject->isModified.setSaved();
    } catch (const std::exception& e) {
        Out::error("Failed to save scene file: %s", e.what());
        return false;
    }

    return true;
}

bool editor::Project::saveSceneToPath(uint32_t sceneId, const std::filesystem::path& path, bool stopTransientPreviews) {
    if (!writeSceneToPath(sceneId, path, stopTransientPreviews)) {
        return false;
    }

    ensureStartScene();
    return saveProject();
}

// Like Project Settings and the export window, falls back to the first saved scene
void editor::Project::ensureStartScene() {
    if (startSceneId != NULL_PROJECT_SCENE) {
        return;
    }
    for (const SceneProject& sceneProject : scenes) {
        if (!sceneProject.filepath.empty()) {
            startSceneId = sceneProject.id;
            return;
        }
    }
}

bool editor::Project::saveScenesForExport(const std::function<bool(size_t)>& beforeSave, std::string& error) {
    error.clear();
    // A partial batch needs regeneration even when the caller kept the old sources.
    markGeneratedSourcesDirty();
    // Every scene contributes to the same main.cpp, script registry and project files.
    // Configure them once, after the last scene has refreshed its scripts.
    bool saved = false;
    try {
        for (size_t i = 0; i < scenes.size(); ++i) {
            auto& scene = scenes[i];
            if (scene.filepath.empty() || !scene.scene) continue;
            if (!beforeSave(i)) {
                error = "Export cancelled";
                break;
            }
            updateAllScriptsProperties(scene.id);
            if (!writeSceneToPath(scene.id, scene.filepath, true, true)) {
                error = "Failed to save scene " + scene.name + ", see Output for details";
                break;
            }
            saved = true;
        }
        if (error.empty()) {
            // main.cpp also lists scenes that have never been saved.
            writeSceneSources(true);
            configureGenerator();
        }
    } catch (const std::exception& e) {
        error = e.what();
    } catch (...) {
        error = "Unexpected exception while saving scene sources";
    }

    // A cancellation cannot undo the scene files already committed to disk.
    if (saved) {
        ensureStartScene();
        if (!saveProject()) {
            if (!error.empty()) error += ". ";
            error += "Failed to save project";
        }
    }
    if (error.empty()) generatedSourcesDirty.store(false);
    return error.empty();
}

bool editor::Project::writeSceneToPath(uint32_t sceneId, const std::filesystem::path& path, bool stopTransientPreviews, bool deferGenerator) {
    SceneProject* sceneProject = getScene(sceneId);
    if (!sceneProject) {
        return false;
    }

    fs::path fullPath = path;
    if (fullPath.is_relative()) {
        fullPath = getProjectPath() / fullPath;
    }

    std::string oldFilepath = sceneProject->filepath.string();
    if (!saveSceneFile(sceneProject, path, stopTransientPreviews)) {
        return false;
    }

    // Update tabs: if filepath changed, update existing tab entry
    if (sceneProject->opened) {
        if (!oldFilepath.empty() && oldFilepath != sceneProject->filepath.string()) {
            removeTab(TabType::SCENE, oldFilepath);
        }
        addTab(TabType::SCENE, sceneProject->filepath.string());
    }

    writeSceneSource(sceneProject);
    if (!deferGenerator) configureGenerator();

    // Written on the main thread, where closed scenes can be read
    if (!deferGenerator && hasMissingSceneSources()) {
        generatedSourcesDirty.store(true);
    }

    Out::info("Scene saved to: \"%s\"", fullPath.string().c_str());

    return true;
}

void editor::Project::writeSceneSource(const SceneProject* sceneProject) {
    std::vector<BundleInstanceInfo> bundleInstances = generator.writeBundleSources(entityBundles, sceneProject->id, getProjectPath(), getProjectInternalPath());
    generator.writeSceneSource(sceneProject->scene, sceneProject->id, sceneProject->name, sceneProject->entities, getSceneCamera(sceneProject), getProjectPath(), getProjectInternalPath(), bundleInstances, collectSceneResources(sceneProject->id, sceneProject->scene));
}

bool editor::Project::hasMissingSceneSources() const {
    return std::any_of(scenes.begin(), scenes.end(), [&](const SceneProject& sceneProject){
        return !generator.hasSceneSource(sceneProject.id, sceneProject.name, getProjectInternalPath());
    });
}

// Scenes the editor never saved or played, like one created outside it.
// All of them when a file may be newer than its source, as after a git pull
void editor::Project::writeSceneSources(bool onlyMissing, std::string* unmade) {
    for (SceneProject& sceneProject : scenes) {
        if (onlyMissing && generator.hasSceneSource(sceneProject.id, sceneProject.name, getProjectInternalPath())) {
            continue;
        }

        if (sceneProject.scene) {
            if (!onlyMissing) {
                updateSceneCppScripts(&sceneProject);
            }
            writeSceneSource(&sceneProject);
            continue;
        }

        std::unique_ptr<SceneProject> probe;
        try {
            probe.reset(createRuntimeCloneFromSource(&sceneProject));
            syncSheetSprites(probe->scene);
            writeSceneSource(probe.get());
            if (unmade && unmade->empty()) *unmade = findUnmadeScript(probe->scene);
            // what the generator and the shader cache read of it, as the file is now
            updateSceneCppScripts(probe.get());
            sceneProject.cppScripts = probe->cppScripts;
            sceneProject.shaderKeys.insert(probe->shaderKeys.begin(), probe->shaderKeys.end());
            collectSceneShaderKeys(probe.get(), sceneProject.shaderKeys);
        } catch (const std::exception& e) {
            Out::warning("Source of scene '%s' not generated: %s", sceneProject.name.c_str(), e.what());
        }
        if (probe) {
            deleteSceneProject(probe.get());
        }
        // forget the bundle instances the probe registered
        cleanupEntityBundlesForScene(sceneProject.id);
    }
}

void editor::Project::configureGenerator() {
    // the standalone build starts the selected scene
    const uint32_t chosen = debugScene ? debugScene : selectedScene;
    const uint32_t startId = getScene(chosen) ? chosen : startSceneId;

    std::vector<editor::SceneBuildInfo> scenesToConfig;
    for (SceneProject& sceneConf : scenes) {
        bool isMain = (startId == sceneConf.id);
        std::vector<uint32_t> involvedSceneIds;
        std::vector<uint32_t> activeSceneIds;
        collectInvolvedScenes(sceneConf.id, involvedSceneIds);
        collectStartActiveScenes(sceneConf.id, activeSceneIds);

        scenesToConfig.push_back({sceneConf.id, sceneConf.name, involvedSceneIds, activeSceneIds, isMain});
    }

    std::vector<SceneScriptSource> mergedCppScripts = collectAllSceneCppScripts();
    std::vector<BundleSceneInfo> bundleBuildInfos = collectAllBundles();
    generator.setPlugins(collectEnabledPlugins(false));
    generator.setTextStyles(textStyles);
    generator.setInputActions(inputActions);
    generator.configure(scenesToConfig, libName, mergedCppScripts, bundleBuildInfos, getProjectPath(), getProjectInternalPath(), getAssetsPath(), getLuaPath(), getBuildScriptDirs(), getCxxStandard(), scalingMode, textureStrategy, maxAnisotropy, canvasWidth, canvasHeight, vsyncEnabled, getWindowSettings(), loadingSettings, collectLogicLuaScripts(), vulkanUploadBudgetMiB);
}

void editor::Project::updateGeneratedSources() {
    if (!generatedSourcesDirty.load() || isAnyScenePlaying()) {
        return;
    }
    generatedSourcesDirty.store(false);

    std::error_code ec;
    if (fs::exists(getProjectPath() / "CMakeLists.txt", ec)) {
        writeGeneratedSources();
        return;
    }

    // A cancelled first export may have written scene sources before CMakeLists.txt.
    // Shader and logic graphs also create this directory on fresh checkouts.
    const auto generated = Generator::getGeneratedPath(getProjectInternalPath());
    for (fs::directory_iterator it(generated, ec), end; !ec && it != end; it.increment(ec)) {
        const auto& path = it->path();
        if (path.extension() == ".cpp" && FileUtils::pathToGenericUtf8(path.filename()).rfind("scene_", 0) == 0 && it->is_regular_file(ec)) {
            writeGeneratedSources();
            return;
        }
    }
}

void editor::Project::markGeneratedSourcesDirty() {
    generatedSourcesDirty.store(true);
}

bool editor::Project::writeGeneratedSources(bool allScenes, std::string* unmade) {
    if (isAnyScenePlaying()) {
        return false;
    }
    try {
        writeSceneSources(!allScenes, unmade);
        configureGenerator();
    } catch (const std::exception& e) {
        Out::error("Failed to update generated sources: %s", e.what());
        return false;
    }
    return true;
}

void editor::Project::updateDebuggerAccess() {
    const LocalBuildSettings build = AppSettings::getBuildSettings(getProjectPath() / "project.yaml");
    ExternalEditor::setDebuggerAllowed(build.debugInfo != ScriptDebugInfo::NONE);
}

void editor::Project::saveSceneToPathAsync(uint32_t sceneId, const std::filesystem::path& path, std::function<void(bool)> callback) {
    // a scene type change or a new model lands first, and Play startup saves open scenes itself
    if (isSceneTypeChanging() || isAnyModelLoading() || isAnySceneLoading()) {
        editor::getEditorHost().enqueueMainThreadTask([this, sceneId, path, callback = std::move(callback)]() mutable {
            saveSceneToPathAsync(sceneId, path, std::move(callback));
        });
        return;
    }

    SceneProject* sceneProject = getScene(sceneId);
    if (!sceneProject) {
        if (callback) callback(false);
        return;
    }

    if (sceneProject->playState != ScenePlayState::STOPPED) {
        Out::warning("Cannot save scene '%s' while it is busy.", sceneProject->name.c_str());
        if (callback) callback(false);
        return;
    }

    editor::getEditorHost().stopTransientPreviews();

    sceneProject->playState = ScenePlayState::SAVING;
    fs::path savePath = path;

    std::thread([this, sceneId, savePath, callback = std::move(callback)]() mutable {
        bool success = false;
        try {
            success = writeSceneToPath(sceneId, savePath, false);
        } catch (const std::exception& e) {
            Out::error("Failed to save scene in background: %s", e.what());
        }

        editor::getEditorHost().enqueueMainThreadTask([this, sceneId, success, callback = std::move(callback)]() mutable {
            if (success) {
                ensureStartScene();
                success = saveProject();
            }

            if (SceneProject* sceneProject = getScene(sceneId)) {
                if (sceneProject->playState == ScenePlayState::SAVING) {
                    sceneProject->playState = ScenePlayState::STOPPED;
                }
                if (!success) {
                    editor::getEditorHost().registerAlert("Save Failed", "Scene '" + sceneProject->name + "' could not be saved. See Output for details.");
                }
            }

            if (callback) callback(success);
        });
    }).detach();
}

void editor::Project::saveAllScenes(std::function<void(bool)> callback) {
    std::vector<uint32_t> sceneIds;
    for (auto& sceneProject : scenes) {
        if (hasSceneUnsavedChanges(sceneProject.id)) {
            sceneIds.push_back(sceneProject.id);
        }
    }

    saveSceneListSequentially(std::move(sceneIds), [this](uint32_t id) { return hasSceneUnsavedChanges(id); }, std::move(callback));
}

void editor::Project::saveScenesWithoutFile(std::function<void(bool)> callback) {
    std::vector<uint32_t> sceneIds;
    for (const auto& sceneProject : scenes) {
        if (sceneProject.filepath.empty() && sceneProject.scene) {
            sceneIds.push_back(sceneProject.id);
        }
    }

    // each one opens the scene save dialog
    saveSceneListSequentially(std::move(sceneIds), [this](uint32_t id) {
        const SceneProject* sceneProject = getScene(id);
        return sceneProject && sceneProject->filepath.empty();
    }, std::move(callback));
}

void editor::Project::saveLastSelectedScene(std::function<void(bool)> callback){
    saveScene(selectedScene, callback);
}

Ray editor::Project::screenToRayFromCamera(const CameraComponent& camera, float x, float y) const{
    float normalized_x = ((2.0f * x) / Engine::getCanvasWidth()) - 1.0f;
    float normalized_y = -(((2.0f * y) / Engine::getCanvasHeight()) - 1.0f);

    Vector4 near_point_ndc = {normalized_x, normalized_y, -1.0f, 1.0f};
    Vector4 far_point_ndc = {normalized_x, normalized_y, 1.0f, 1.0f};

    Matrix4 inverseViewProjection = camera.viewProjectionMatrix.inverse();
    Vector4 near_point_world = inverseViewProjection * near_point_ndc;
    Vector4 far_point_world = inverseViewProjection * far_point_ndc;

    near_point_world.divideByW();
    far_point_world.divideByW();

    Vector3 ray_origin = {near_point_world[0], near_point_world[1], near_point_world[2]};
    Vector3 ray_end = {far_point_world[0], far_point_world[1], far_point_world[2]};
    Vector3 ray_direction = ray_end - ray_origin;

    if (camera.type == CameraType::CAMERA_ORTHO) {
        float length = camera.farClip - camera.nearClip;
        ray_direction = ray_direction.normalize() * length;
    }

    return Ray(ray_origin, ray_direction);
}

const editor::SceneProject* editor::Project::getEditedScene(const Scene* scene) const{
    for (const SceneProject& sceneProject : scenes){
        if (sceneProject.scene == scene) return &sceneProject;
    }
    return nullptr;
}

// a light, camera or sound whose icon is not hidden
bool editor::Project::hasShownIcon(Scene* scene, Entity entity) const{
    const SceneProject* edited = getEditedScene(scene);
    const SceneDisplaySettings settings = edited ? edited->displaySettings : SceneDisplaySettings();
    return scene->findComponent<Light2DComponent>(entity) ||
        (scene->findComponent<LightComponent>(entity) && !settings.hideLightIcons) ||
        (scene->findComponent<CameraComponent>(entity) && !settings.hideCameraView) ||
        (scene->findComponent<SoundComponent>(entity) && !settings.hideSoundIcons);
}

AABB editor::Project::getEntityWorldAABB(Scene* scene, Entity entity, Scene* mainScene, const CameraComponent* billboardView) const{
    AABB aabb;
    Signature signature = scene->getSignature(entity);
    const bool showsGuides = (scene == mainScene);

    if (signature.test(scene->getComponentId<MeshComponent>())){
        const InstancedMeshComponent* instmesh = scene->findComponent<InstancedMeshComponent>(entity);
        if (billboardView && instmesh && instmesh->instancedBillboard){
            aabb = SceneRender::getBillboardsAABB(scene, entity, *billboardView, false);
        }else{
            aabb = scene->getComponent<MeshComponent>(entity).worldAABB;
        }
    }else if (signature.test(scene->getComponentId<WaterComponent>())){
        aabb = scene->getComponent<WaterComponent>(entity).worldAABB;
    }else if (signature.test(scene->getComponentId<WaterExclusionComponent>())){
        aabb = scene->getComponent<WaterExclusionComponent>(entity).worldAABB;
    }else if (signature.test(scene->getComponentId<UIComponent>()) || signature.test(scene->getComponentId<UILayoutComponent>())){
        // a container or a spacer has only its layout
        if (UIComponent* ui = scene->findComponent<UIComponent>(entity)) aabb = ui->worldAABB;
        if (!signature.test(scene->getComponentId<PolygonComponent>()) && signature.test(scene->getComponentId<UILayoutComponent>())){
            UILayoutComponent& layout = scene->getComponent<UILayoutComponent>(entity);
            if (layout.width > 0 && layout.height > 0){
                Vector2 center = GraphicUtils::getUILayoutCenter(scene, entity, layout);
                Transform& transform = scene->getComponent<Transform>(entity);
                aabb = transform.modelMatrix * AABB(-center.x, -center.y, 0, layout.width-center.x, layout.height-center.y, 0);
            }
        }
    }else if (showsGuides && hasShownIcon(scene, entity)){
        Transform& transform = scene->getComponent<Transform>(entity);
        float size = 16.0f;
        SceneRender* editorRender = nullptr;
        for (const SceneProject& sceneProject : scenes){
            if (sceneProject.scene == mainScene){
                editorRender = sceneProject.sceneRender;
                break;
            }
        }
        if (editorRender){
            size = editorRender->billboardScreenScale(transform.worldPosition, 16.0f);
        }else{
            Transform& camtransform = mainScene->getComponent<Transform>(mainScene->getCamera());
            CameraComponent& camera = mainScene->getComponent<CameraComponent>(mainScene->getCamera());
            if (camera.type == CameraType::CAMERA_ORTHO){
                float zoom = (camera.topClip - camera.bottomClip) / std::max(1.0f, (float)Engine::getCanvasHeight());
                size = 16.0f * zoom;
            }else{
                float dist = (transform.worldPosition - camtransform.worldPosition).length();
                size = dist * std::tan(camera.yfov * 0.5f) * 0.0237f;
            }
        }
        aabb = transform.modelMatrix * AABB(-size, -size, -size, size, size, size);
    }else if (showsGuides && signature.test(scene->getComponentId<Occluder2DComponent>()) && scene->getComponent<Occluder2DComponent>(entity).enabled){
        const Occluder2DComponent& occluder = scene->getComponent<Occluder2DComponent>(entity);
        Transform& transform = scene->getComponent<Transform>(entity);

        // hug the polygon points; the entity origin is only the fallback when
        // there is nothing else to bound
        AABB localAABB(Vector3(0, 0, -1), Vector3(0, 0, 1));
        if (occluder.shape == Occluder2DShape::POLYGON && occluder.points.size() > 0){
            localAABB.setNull();
            for (const Vector2& point : occluder.points){
                localAABB.merge(Vector3(point.x, point.y, 0.0f));
            }
            Vector3 mn = localAABB.getMinimum(); mn.z = -1.0f;
            Vector3 mx = localAABB.getMaximum(); mx.z = 1.0f;
            localAABB.setExtents(mn, mx);
        }
        aabb = transform.modelMatrix * localAABB;
    }else if (signature.test(scene->getComponentId<PointsComponent>()) || signature.test(scene->getComponentId<LinesComponent>())){
        if (signature.test(scene->getComponentId<Transform>())) {
            const Transform& transform = scene->getComponent<Transform>(entity);
            const Transform& camtransform = mainScene->getComponent<Transform>(mainScene->getCamera());
            const CameraComponent& camera = mainScene->getComponent<CameraComponent>(mainScene->getCamera());

            auto mergeWorldPoint = [&](const Vector3& worldPos) {
                float size;
                if (camera.type == CameraType::CAMERA_PERSPECTIVE) {
                    float dist = (worldPos - camtransform.worldPosition).length();
                    size = dist * std::tan(camera.yfov * 0.5f) * 0.0237f;
                } else {
                    size = (camera.topClip - camera.bottomClip) * 0.02f;
                }
                if (size < 0.001f) size = 0.001f;
                aabb.merge(AABB(worldPos.x - size, worldPos.y - size, worldPos.z - size,
                                worldPos.x + size, worldPos.y + size, worldPos.z + size));
            };

            // Always include the entity origin
            mergeWorldPoint(transform.worldPosition);

            if (signature.test(scene->getComponentId<PointsComponent>())){
                const PointsComponent& pts = scene->getComponent<PointsComponent>(entity);
                for (const PointData& pt : pts.points) {
                    if (!pt.visible) continue;
                    mergeWorldPoint(transform.modelMatrix * pt.position);
                }
            }

            if (signature.test(scene->getComponentId<LinesComponent>())){
                const LinesComponent& lines = scene->getComponent<LinesComponent>(entity);
                for (const LineData& line : lines.lines) {
                    mergeWorldPoint(transform.modelMatrix * line.pointA);
                    mergeWorldPoint(transform.modelMatrix * line.pointB);
                }
            }
        }
    }

    return aabb;
}

AABB editor::Project::getEntityLocalAABB(Scene* scene, Entity entity, bool showsGuides, const CameraComponent* billboardView) const{
    AABB aabb;
    Signature signature = scene->getSignature(entity);

    if (signature.test(scene->getComponentId<MeshComponent>())){
        const InstancedMeshComponent* instmesh = scene->findComponent<InstancedMeshComponent>(entity);
        if (billboardView && instmesh && instmesh->instancedBillboard){
            aabb = SceneRender::getBillboardsAABB(scene, entity, *billboardView, true);
        }else{
            aabb = SceneRender::getMeshLocalAABB(scene->getComponent<MeshComponent>(entity));
        }
    }else if (signature.test(scene->getComponentId<WaterComponent>())){
        aabb = scene->getComponent<WaterComponent>(entity).aabb;
    }else if (signature.test(scene->getComponentId<WaterExclusionComponent>())){
        aabb = scene->getComponent<WaterExclusionComponent>(entity).aabb;
    }else if (signature.test(scene->getComponentId<UIComponent>()) || signature.test(scene->getComponentId<UILayoutComponent>())){
        if (UIComponent* ui = scene->findComponent<UIComponent>(entity)) aabb = ui->aabb;
        if (!signature.test(scene->getComponentId<PolygonComponent>()) && signature.test(scene->getComponentId<UILayoutComponent>())){
            UILayoutComponent& layout = scene->getComponent<UILayoutComponent>(entity);
            if (layout.width > 0 && layout.height > 0){
                Vector2 center = GraphicUtils::getUILayoutCenter(scene, entity, layout);
                aabb = AABB(-center.x, -center.y, 0, layout.width-center.x, layout.height-center.y, 0);
            }
        }
    }else if (showsGuides && signature.test(scene->getComponentId<Bone2DComponent>())){
        const float length = scene->getComponent<Bone2DComponent>(entity).length;
        const float half = std::max(std::fabs(length) * 0.12f, 3.0f);
        aabb = AABB(std::min(length, 0.0f), -half, 0, std::max(length, 0.0f), half, 0);
    }else if (showsGuides && hasShownIcon(scene, entity)){
        aabb = AABB::ZERO;
    }else if (showsGuides && signature.test(scene->getComponentId<Occluder2DComponent>()) && scene->getComponent<Occluder2DComponent>(entity).enabled){
        const Occluder2DComponent& occluder = scene->getComponent<Occluder2DComponent>(entity);
        aabb.setNull();
        if (occluder.shape == Occluder2DShape::POLYGON && occluder.points.size() > 0){
            // hug the polygon points only
            for (const Vector2& point : occluder.points){
                aabb.merge(Vector3(point.x, point.y, 0.0f));
            }
        }else{
            aabb.merge(Vector3::ZERO); // fallback: the entity origin
        }
    }else if (signature.test(scene->getComponentId<PointsComponent>()) || signature.test(scene->getComponentId<LinesComponent>())){
        aabb.setNull();
        // Always include the entity origin (local space zero)
        aabb.merge(Vector3::ZERO);
        if (signature.test(scene->getComponentId<PointsComponent>())){
            const PointsComponent& pts = scene->getComponent<PointsComponent>(entity);
            for (const PointData& pt : pts.points) {
                if (!pt.visible) continue;
                aabb.merge(pt.position);
            }
        }
        if (signature.test(scene->getComponentId<LinesComponent>())){
            const LinesComponent& lines = scene->getComponent<LinesComponent>(entity);
            for (const LineData& line : lines.lines) {
                aabb.merge(line.pointA);
                aabb.merge(line.pointB);
            }
        }
    }

    return aabb;
}

// visible and on one of the layers the camera draws
static bool isDrawnBy(const Transform& transform, const CameraComponent& view){
    return transform.visibleInHierarchy && (transform.layersInHierarchy & view.cullMask);
}

float editor::Project::getInnerHitDistance(Scene* scene, Entity entity, const Ray& ray, const AABB& aabb) const{
    float nearest = FLT_MAX;
    const Transform* transform = scene->findComponent<Transform>(entity);
    if (transform && !scene->findComponent<InstancedMeshComponent>(entity)){
        raycastMesh(scene, entity, transform->modelMatrix, ray, nearest);
    }
    return (nearest != FLT_MAX) ? nearest : SceneRender::getBoxExit(ray, aabb);
}

bool editor::Project::raycastMesh(Scene* scene, Entity entity, const Matrix4& matrix, const Ray& ray, float& nearest) const{
    const MeshComponent* mesh = scene->findComponent<MeshComponent>(entity);
    const float determinant = matrix.determinant();
    if (!mesh || mesh->numSubmeshes == 0 || determinant == 0.0f) return false;

    size_t count = 0;
    for (unsigned int s = 0; s < mesh->numSubmeshes; s++){
        // shaped on the GPU, or not a triangle list
        const Submesh& submesh = mesh->submeshes[s];
        if (submesh.hasSkinning || submesh.hasMorphTarget || submesh.primitiveType != PrimitiveType::TRIANGLES) return false;
        count += submesh.vertexCount / 3 * 3;
    }

    // a drag asks every frame
    RayMesh& rayMesh = rayMeshes[{scene, entity}];
    const uint64_t signature = PhysicsSystem::getMeshSignature(scene, entity);
    if (rayMesh.signature != signature){
        rayMesh = {signature, {}};
        PhysicsSystem::getMeshTriangles(scene, entity, Matrix4(), rayMesh.corners);
    }
    const std::vector<Vector3>& corners = rayMesh.corners;
    if (corners.size() != count) return false;

    const Matrix4 inverse = matrix.inverse();
    const Vector3 origin = inverse * ray.getOrigin();
    const Vector3 direction = inverse.linear() * ray.getDirection();

    // Play draws with the culling of each mesh
    const SceneProject* edited = getEditedScene(scene);
    const bool cullingOff = edited && edited->displaySettings.disableFaceCulling && edited->playState == ScenePlayState::STOPPED;
    float front = ((mesh->windingOrder == WindingOrder::CCW) == (mesh->cullingMode == CullingMode::BACK)) ? 1.0f : -1.0f;
    if (determinant < 0.0f) front = -front; // mirrored
    nearest = FLT_MAX;
    size_t c = 0;
    for (unsigned int s = 0; s < mesh->numSubmeshes; s++){
        const bool culled = mesh->submeshes[s].faceCulling && !cullingOff;
        for (const size_t end = c + mesh->submeshes[s].vertexCount / 3 * 3; c < end; c += 3){
            const Vector3 edge1 = corners[c + 1] - corners[c];
            const Vector3 edge2 = corners[c + 2] - corners[c];
            const Vector3 p = direction.crossProduct(edge2);
            const float det = edge1.dotProduct(p); // positive from the counter-clockwise side
            if (det == 0.0f || (culled && det * front < 0.0f)) continue;

            const Vector3 t = origin - corners[c];
            const float u = t.dotProduct(p) / det;
            const Vector3 q = t.crossProduct(edge1);
            const float v = direction.dotProduct(q) / det;
            const float distance = edge2.dotProduct(q) / det;
            if (u >= 0.0f && v >= 0.0f && u + v <= 1.0f && distance >= 0.0f && distance <= 1.0f) nearest = std::min(nearest, distance);
        }
    }
    return true;
}

bool editor::Project::raycastShape(Scene* scene, Entity entity, const Ray& ray, const CameraComponent& view, float& nearest, int& instance) const{
    if (!scene->findComponent<InstancedMeshComponent>(entity)){
        return raycastMesh(scene, entity, scene->getComponent<Transform>(entity).modelMatrix, ray, nearest);
    }

    nearest = FLT_MAX;
    for (const InstanceHit& hit : SceneRender::hitTestInstances(scene, entity, ray, view)){
        if (hit.entry >= nearest) break;
        float distance = hit.distance; // stays for a shape it does not know
        raycastMesh(scene, entity, hit.matrix, ray, distance);
        if (distance < nearest){
            nearest = distance;
            instance = hit.index;
        }
    }
    return true;
}

void editor::Project::clearRayMeshes(){
    rayMeshes.clear();
}

void editor::Project::findBestEntityByRay(const std::vector<Entity>& entities, Scene* scene, const Ray& ray, Scene* mainScene, SceneType sceneType, const CameraComponent& view, const SceneRender* render, bool selectableOnly, bool precise, RayHit& best) const{
    Vector3 rayDirection = ray.getDirection();
    float rayLengthSq = rayDirection.dotProduct(rayDirection);
    if (rayLengthSq <= std::numeric_limits<float>::epsilon()) return;
    precise = precise && sceneType == SceneType::SCENE_3D;

    // drawn inside another scene too, whose view may be the last
    const SceneProject* edited = getEditedScene(scene);
    const CameraComponent* billboardView = (edited && edited->expandedInline) ? &view : nullptr;

    for (auto& entity : entities) {
        Signature signature = scene->getSignature(entity);
        if (!signature.test(scene->getComponentId<Transform>())) continue;
        if (!isDrawnBy(scene->getComponent<Transform>(entity), view)) continue;
        if (selectableOnly && edited && !isEntitySelectable(edited, entity)) continue;
        if (render && render->isGizmoHidden(entity)) continue;
        // a scene drawn inside another shows no guides
        if (scene != mainScene && SceneRender::isGuideOnly(scene, entity)) continue;

        if (signature.test(scene->getComponentId<TerrainComponent>())) {
            TerrainComponent& terrain = scene->getComponent<TerrainComponent>(entity);
            Transform& transform = scene->getComponent<Transform>(entity);
            Vector3 worldPoint;
            if (!scene->getSystem<MeshSystem>()->raycastTerrainSurface(ray, terrain, transform, worldPoint)) continue;

            float terrainDistance = (worldPoint - ray.getOrigin()).dotProduct(rayDirection) / rayLengthSq;
            if (terrainDistance < 0.0f || terrainDistance > 1.0f) continue;

            size_t nIndex = scene->getComponentArray<Transform>()->getIndex(entity);
            if (terrainDistance < best.distance || (nIndex >= best.index && sceneType != SceneType::SCENE_3D)){
                best = {entity, -1, terrainDistance, nIndex};
            }
            continue;
        }

        AABB aabb = getEntityWorldAABB(scene, entity, mainScene, billboardView);

        if (!aabb.isNull() && !aabb.isInfinite()){
            RayReturn rreturn = ray.intersects(aabb);
            if (rreturn.hit){
                // no shape is nearer than its box
                if (precise && rreturn.distance > best.distance) continue;

                float hitDistance = rreturn.distance;
                int instance = -1;
                const bool byShape = precise && raycastShape(scene, entity, ray, view, hitDistance, instance);
                if (hitDistance == FLT_MAX) continue;
                if (!byShape && sceneType == SceneType::SCENE_3D && hitDistance == 0.0f){
                    hitDistance = getInnerHitDistance(scene, entity, ray, aabb);
                }
                size_t nIndex = scene->getComponentArray<Transform>()->getIndex(entity);
                // on the same plane, as a child in front of its parent
                if (hitDistance < best.distance || (nIndex >= best.index && (sceneType != SceneType::SCENE_3D || hitDistance == best.distance))){
                    best = {entity, instance, hitDistance, nIndex};
                }
            }
        }
    }
}

bool editor::Project::selectEntitiesInRect(uint32_t sceneId, const std::vector<Entity>& entities, Scene* scene, const CameraComponent& view, Vector2 start, Vector2 end, bool inlineChild){
    Vector2 minRect = Vector2(std::min(start.x, end.x), std::min(start.y, end.y));
    Vector2 maxRect = Vector2(std::max(start.x, end.x), std::max(start.y, end.y));

    // a hidden gizmo is not boxed either
    const SceneProject* rectScene = getScene(sceneId);
    const SceneRender* render = rectScene ? rectScene->sceneRender : nullptr;
    const CameraComponent* billboardView = (rectScene && rectScene->expandedInline) ? &view : nullptr;

    bool found = false;
    for (auto& entity : entities) {
        if (!scene->getSignature(entity).test(scene->getComponentId<Transform>())) continue;
        if (!isDrawnBy(scene->getComponent<Transform>(entity), view)) continue;
        if (rectScene && !isEntitySelectable(rectScene, entity)) continue;
        if (render && render->isGizmoHidden(entity)) continue;
        if (inlineChild && SceneRender::isGuideOnly(scene, entity)) continue;

        AABB aabb = getEntityLocalAABB(scene, entity, !inlineChild, billboardView);

        if (!aabb.isNull() && !aabb.isInfinite()){
            Transform& transform = scene->getComponent<Transform>(entity);
            const Vector3* corners = aabb.getCorners();

            bool inside = true;
            float minDepth = FLT_MAX;
            float maxDepth = -FLT_MAX;
            for (int c = 0; c < 8; c++){
                Vector4 clipCorner = view.viewProjectionMatrix * transform.modelMatrix * Vector4(corners[c], 1.0);
                // behind the camera it would land mirrored
                if (clipCorner.w <= 0.0f){
                    inside = false;
                    break;
                }

                Vector3 ndcCorner = Vector3(clipCorner) / clipCorner.w;
                minDepth = std::min(minDepth, ndcCorner.z);
                maxDepth = std::max(maxDepth, ndcCorner.z);

                if (!(ndcCorner.x >= minRect.x && ndcCorner.x <= maxRect.x && ndcCorner.y >= minRect.y && ndcCorner.y <= maxRect.y)){
                    inside = false;
                    break;
                }
            }

            // all of it past a clip plane is not drawn
            if (inside && minDepth <= 1.0f && maxDepth >= -1.0f){
                addSelectedEntity(sceneId, entity);
                found = true;
            }
        }
    }
    return found;
}

Entity editor::Project::findObjectByRay(uint32_t sceneId, float x, float y, uint32_t* outSceneId, bool selectableOnly, bool precise, int* outInstance){
    SceneProject* scenedata = getScene(sceneId);
    Camera* camera = scenedata->sceneRender->getCamera();
    Ray ray = camera->screenToRay(x, y);
    const CameraComponent& view = scenedata->scene->getComponent<CameraComponent>(camera->getEntity());

    RayHit hit;
    findBestEntityByRay(scenedata->entities, scenedata->scene, ray, scenedata->scene, scenedata->sceneType, view, scenedata->sceneRender, selectableOnly, precise, hit);

    // entities the game created, listed by the Structure while playing
    findBestEntityByRay(getPlayCreatedEntities(scenedata), scenedata->scene, ray, scenedata->scene, scenedata->sceneType, view, scenedata->sceneRender, selectableOnly, precise, hit);

    // an inline child is picked whole
    if (outInstance) *outInstance = hit.instance;

    // inline child scenes are only drawn while stopped
    if (hit.entity != NULL_ENTITY || !outSceneId || scenedata->playState != ScenePlayState::STOPPED) {
        if (outSceneId) *outSceneId = sceneId;
        return hit.entity;
    }

    for (const ChildSceneRef& childSceneRef : scenedata->childScenes) {
        uint32_t childId = childSceneRef.id;
        SceneProject* childScene = getScene(childId);
        if (!childScene || !isInlineChildDrawn(scenedata, childScene)) continue;

        // what the child is drawn from, whichever viewport drew it last
        Ray childRay = ray;
        const CameraComponent* childView = &view;
        if (!sharesSceneView(scenedata, childScene)) {
            Entity childCamEntity = getInlineGameCamera(childScene);
            if (childCamEntity == NULL_ENTITY) continue;
            childView = &childScene->scene->getComponent<CameraComponent>(childCamEntity);
            childRay = screenToRayFromCamera(*childView, x, y);
        }

        findBestEntityByRay(childScene->entities, childScene->scene, childRay, scenedata->scene, childScene->sceneType, *childView, childScene->sceneRender, selectableOnly, precise, hit);

        if (hit.entity != NULL_ENTITY) {
            if (outSceneId) *outSceneId = childId;
            return hit.entity;
        }
    }

    if (outSceneId) *outSceneId = sceneId;
    return NULL_ENTITY;
}

bool editor::Project::isEntityPickable(uint32_t sceneId, Entity entity) const{
    const SceneProject* scenedata = getScene(sceneId);
    if (!scenedata || !scenedata->scene) return false;

    Scene* scene = scenedata->scene;
    if (!scene->isEntityCreated(entity)) return false;
    if (!scene->getSignature(entity).test(scene->getComponentId<Transform>())) return false;

    AABB aabb = getEntityLocalAABB(scene, entity);
    return !aabb.isNull() && !aabb.isInfinite();
}

bool editor::Project::isEntitySelectable(const SceneProject* sceneProject, Entity entity){
    while (!sceneProject->unselectableEntities.empty() && entity != NULL_ENTITY){
        if (sceneProject->unselectableEntities.count(entity)) return false;
        const Transform* transform = sceneProject->scene->findComponent<Transform>(entity);
        entity = transform ? transform->parent : NULL_ENTITY;
    }
    return true;
}

bool editor::Project::selectObjectByRay(uint32_t sceneId, float x, float y, bool shiftPressed){
    SceneProject* scenedata = getScene(sceneId);

    setSelectedSceneForProperties(sceneId);

    uint32_t hitSceneId = sceneId;
    Entity selEntity = findObjectByRay(sceneId, x, y, &hitSceneId);

    if (!scenedata->sceneRender->isAnyGizmoSideSelected()){
        if (selEntity != NULL_ENTITY){
            if (hitSceneId != sceneId){
                setSelectedSceneForProperties(hitSceneId);
            }
            if (!shiftPressed){
                clearAllSelections(sceneId);
            }
            addSelectedEntity(hitSceneId, selEntity);
            return true;
        }

        clearAllSelections(sceneId);
    }

    return false;
}

bool editor::Project::selectObjectsByRect(uint32_t sceneId, Vector2 start, Vector2 end){
    SceneProject* scenedata = getScene(sceneId);

    setSelectedSceneForProperties(sceneId);

    Camera* camera = scenedata->sceneRender->getCamera();
    const CameraComponent& view = scenedata->scene->getComponent<CameraComponent>(camera->getEntity());

    clearAllSelections(sceneId);

    bool found = selectEntitiesInRect(sceneId, scenedata->entities, scenedata->scene, view, start, end);
    found = selectEntitiesInRect(sceneId, getPlayCreatedEntities(scenedata), scenedata->scene, view, start, end) || found;

    // inline child scenes are only drawn while stopped
    if (found || scenedata->playState != ScenePlayState::STOPPED) {
        return false;
    }

    // Try children if no main scene selections
    for (const ChildSceneRef& childSceneRef : scenedata->childScenes) {
        uint32_t childId = childSceneRef.id;
        SceneProject* childScene = getScene(childId);
        if (!childScene || !isInlineChildDrawn(scenedata, childScene)) continue;

        // what the child is drawn from, whichever viewport drew it last
        const CameraComponent* childView = &view;
        if (!sharesSceneView(scenedata, childScene)) {
            Entity childCamEntity = getInlineGameCamera(childScene);
            if (childCamEntity == NULL_ENTITY) continue;
            childView = &childScene->scene->getComponent<CameraComponent>(childCamEntity);
        }

        if (selectEntitiesInRect(childId, childScene->entities, childScene->scene, *childView, start, end, true)) {
            setSelectedSceneForProperties(childId);
        }
    }

    return false;
}

std::vector<editor::SceneProject>& editor::Project::getScenes(){
    return scenes;
}

uint64_t editor::Project::getScenesRevision() const{
    return scenesRevision;
}

const std::vector<editor::SceneProject>& editor::Project::getScenes() const{
    return scenes;
}

std::vector<editor::TabEntry>& editor::Project::getTabs(){
    return tabs;
}

const std::vector<editor::TabEntry>& editor::Project::getTabs() const{
    return tabs;
}

void editor::Project::addTab(TabType type, const std::string& filepath){
    if (!hasTab(type, filepath)){
        tabs.push_back({type, filepath});
    }
}

void editor::Project::removeTab(TabType type, const std::string& filepath){
    tabs.erase(
        std::remove_if(tabs.begin(), tabs.end(), [&](const TabEntry& t){
            return t.type == type && t.filepath == filepath;
        }),
        tabs.end()
    );
}

bool editor::Project::hasTab(TabType type, const std::string& filepath) const{
    return std::any_of(tabs.begin(), tabs.end(), [&](const TabEntry& t){
        return t.type == type && t.filepath == filepath;
    });
}

template<typename T>
T* editor::Project::findScene(uint32_t sceneId) const {
    for (int i = 0; i < scenes.size(); i++) {
        if (scenes[i].id == sceneId) {
            return const_cast<T*>(&scenes[i]);
        }
    }
    return nullptr;
}

// Non-const version
editor::SceneProject* editor::Project::getScene(uint32_t sceneId) {
    return findScene<editor::SceneProject>(sceneId);
}

// Const version
const editor::SceneProject* editor::Project::getScene(uint32_t sceneId) const {
    return findScene<const editor::SceneProject>(sceneId);
}

editor::SceneProject* editor::Project::getSelectedScene(){
    return getScene(selectedScene);
}

const editor::SceneProject* editor::Project::getSelectedScene() const{
    return getScene(selectedScene);
}

uint32_t editor::Project::allocateSceneId() const{
    static std::mt19937 generator{std::random_device{}()};
    std::uniform_int_distribution<uint32_t> distribution(1, std::numeric_limits<uint32_t>::max());

    // The loop covers collisions inside this project, the size of the space those
    // against a branch not merged yet
    for (int attempt = 0; attempt < 1000; attempt++){
        const uint32_t candidate = distribution(generator);
        if (!getScene(candidate)){
            return candidate;
        }
    }

    Out::error("Could not allocate a free scene id");
    return NULL_PROJECT_SCENE;
}

// Random ids make a clash unlikely, but a merged project can bring one.
// A missing or taken id falls back to the one it had, or a new one.
void editor::Project::claimSceneId(SceneProject* sceneProject, uint32_t previousId) {
    auto taken = [&](uint32_t id) {
        return id == NULL_PROJECT_SCENE || std::any_of(scenes.begin(), scenes.end(), [&](const SceneProject& other) {
            return &other != sceneProject && other.id == id;
        });
    };
    const uint32_t fileId = sceneProject->id;
    if (!taken(fileId)) {
        return;
    }
    sceneProject->id = taken(previousId) ? allocateSceneId() : previousId;
    if (fileId != NULL_PROJECT_SCENE) {
        Out::warning("Scene with ID '%u' already exists, using ID %u. References to the old id may need to be set again.", fileId, sceneProject->id);
    } else {
        Out::warning("Scene has no ID, assigning ID %u", sceneProject->id);
    }
}

void editor::Project::setSelectedSceneId(uint32_t selectedScene){
    if (this->selectedScene != selectedScene){
        if (SceneProject* previousScene = getScene(this->selectedScene)){
            if (previousScene->sceneRender){
                previousScene->sceneRender->getUILayer()->setCameraGaugeVisible(false);
            }
        }

        this->selectedScene = selectedScene;
        this->selectedSceneForProperties = selectedScene;

        // The standalone build starts the selected scene, but opening a project writes nothing.
        if (modelLoaded){
            generatedSourcesDirty.store(true);
        }

        // A newly selected scene must draw at least once.
        if (SceneProject* sceneProject = getScene(selectedScene)){
            sceneProject->needUpdateRender = true;
        }

        //debugSceneHierarchy();
    }
}

uint32_t editor::Project::getSelectedSceneId() const{
    return selectedScene;
}

void editor::Project::setSelectedSceneForProperties(uint32_t selectedScene){
    this->selectedSceneForProperties = selectedScene;
}

uint32_t editor::Project::getSelectedSceneForProperties() const{
    return selectedSceneForProperties;
}

bool editor::Project::isTempProject() const{
    // The menu asks every frame, and relative() opens both paths
    if (projectPath == tempCheckPath) {
        return tempCheckResult;
    }
    tempCheckPath = projectPath;

    std::error_code ec;
    auto relPath = std::filesystem::relative(projectPath, std::filesystem::temp_directory_path(), ec);

    // relative() returns empty across different roots, like a project on D: while temp is on C:
    tempCheckResult = !ec && !relPath.empty() && *relPath.begin() != "..";
    return tempCheckResult;
}

bool editor::Project::isModelLoaded() const{
    return modelLoaded;
}

bool editor::Project::isTempUnsavedProject() const{
    bool isTemp = isTempProject();

    if (isTemp){
        for (auto& scene : scenes){
            if (!scene.filepath.empty() || scene.isModified){
                return true;
            }
        }
    }

    return false;
}

std::filesystem::path editor::Project::getProjectPath() const{
    return projectPath;
}

std::filesystem::path editor::Project::getScriptOutputPath(const std::string& plugin) const{
    return getProjectInternalPath() / "scripts" / plugin;
}

std::vector<std::filesystem::path> editor::Project::getScriptOutputPaths(bool cpp) const{
    std::vector<fs::path> paths;
    for (const std::string& plugin : PluginScripts::getPlugins(cpp)) paths.push_back(getScriptOutputPath(plugin));
    return paths;
}

std::string editor::Project::checkScriptOutput(const ScriptEntry& script) const{
    const std::string& path = script.path;
    const bool cpp = script.type == ScriptType::CPP;
    const bool own = cpp ? (!script.headerPath.empty() || Util::isScriptFile(path)) : (Util::isLuaFile(path) || Util::isLogicGraphFile(path));
    if (path.empty() || own) return {};
    const std::string missing = path + " has no " + (cpp ? "C++" : "Lua");
    PluginScripts::Type made;
    if (!PluginScripts::find(path, &made) || made.cpp != cpp) {
        return missing + ": no plugin makes it, so its plugin may be off or untrusted";
    }
    const fs::path file = cpp ? getProjectPath() / path : resolveLuaPath(path);
    const fs::path output = cpp ? resolveScriptHeader(path, {}) : resolveLuaSource(path);
    std::error_code ec;
    if (fs::is_regular_file(output, ec) || !fs::exists(file, ec)) return {};
    return missing + " yet: plugin " + made.plugin + " writes it to " + FileUtils::pathToUtf8(output);
}

std::string editor::Project::findUnmadeScript(EntityRegistry* also) const{
    auto find = [this](EntityRegistry* registry) -> std::string {
        auto scriptsArray = registry->getComponentArray<ScriptComponent>();
        for (size_t i = 0; i < scriptsArray->size(); i++) {
            for (const ScriptEntry& entry : scriptsArray->getComponentFromIndex(i).scripts) {
                const std::string problem = checkScriptOutput(entry);
                if (!problem.empty()) return problem;
            }
        }
        return {};
    };
    for (const SceneProject& sceneProject : scenes) {
        const std::string problem = sceneProject.scene ? find(sceneProject.scene) : std::string();
        if (!problem.empty()) return problem;
    }
    for (const auto& [bundlePath, bundle] : entityBundles) {
        const std::string problem = bundle.registry ? find(bundle.registry.get()) : std::string();
        if (!problem.empty()) return problem;
    }
    return also ? find(also) : std::string();
}

// what plugins made of a moved or deleted script, or folder
void editor::Project::removeScriptOutput(const fs::path& path) const{
    const fs::path file = getProjectPath() / path;
    std::error_code ec;
    // the record has the types of plugins that are off too
    std::vector<PluginScripts::Type> types;
    for (const auto& [plugin, targets] : PluginImports::read(projectPath).scripts) {
        for (const auto& [extension, target] : targets) types.push_back({"", extension, plugin, "", target == "cpp"});
    }
    for (const PluginScripts::Type& type : types) {
        const bool cpp = type.cpp;
        const fs::path relative = cpp ? normalizeToProjectRelative(file) : normalizeToLuaRelative(file).lexically_normal();
        if (!Util::isSafeRelativePath(relative) || relative == ".") continue;
        const fs::path folder = getScriptOutputPath(type.plugin) / relative;
        if (fs::is_directory(folder, ec)) {
            // scripts of the other kind, from another root, may share it
            std::vector<fs::path> made;
            for (fs::recursive_directory_iterator it(folder, ec), end; !ec && it != end; it.increment(ec)) {
                const std::string extension = it->path().extension().string();
                if (!it->is_directory(ec) && (extension == ".lua" || extension == ".map") != cpp) made.push_back(it->path());
            }
            for (const fs::path& output : made) fs::remove(output, ec);
        } else if (PluginScripts::isOfType(FileUtils::pathToGenericUtf8(path), type.extension)) {
            const fs::path output = PluginScripts::getOutput(getScriptOutputPath(type.plugin), relative, cpp);
            fs::remove(output, ec);
            fs::remove(cpp ? fs::path(output).replace_extension(".cpp") : fs::path(output).concat(".map"), ec);
        }
    }
}

std::filesystem::path editor::Project::resolveLuaChunk(const std::string& chunk) const{
    const fs::path relative = FileUtils::pathFromUtf8(chunk);
    const fs::path inLua = resolveLuaPath(relative);
    std::error_code ec;
    if (fs::is_regular_file(inLua, ec)) return inLua;
    for (const fs::path& root : getScriptOutputPaths(false)) {
        const fs::path made = resolveAgainstRoot(root, relative);
        if (fs::is_regular_file(made, ec)) return made;
    }
    return inLua;
}

std::filesystem::path editor::Project::getProjectInternalPath() const{
    return projectPath / ".doriax";
}

std::filesystem::path editor::Project::getImportPath() const{
    return getProjectInternalPath() / "imported";
}

fs::path editor::Project::getUserDataPath() const{
    // One player's progress, not project content: among the assets, every playtest
    // would leave a modified file in the working tree.
    const fs::path path = getProjectInternalPath() / "user" / "rundata";
    std::error_code ec;
    fs::create_directories(path, ec);
    if (ec) {
        Out::error("Failed to create the Play mode data directory: %s", ec.message().c_str());
        return getAssetsPath();
    }
    return path;
}

void editor::Project::addUnresolvedScene(size_t listPosition, const fs::path& filepath){
    const fs::path normalized = filepath.lexically_normal();
    auto it = std::find_if(unresolvedScenes.begin(), unresolvedScenes.end(),
        [&normalized](const std::pair<size_t, fs::path>& entry) { return entry.second == normalized; });
    if (it == unresolvedScenes.end()) {
        unresolvedScenes.emplace_back(listPosition, normalized);
    }
}

// Without this, restoring a file mid-session opens the scene with defaults and the
// next save writes those over what was kept for it.
void editor::Project::applyRetainedSceneState(SceneProject& sceneProject){
    if (sceneProject.filepath.empty()) {
        return;
    }

    auto it = unresolvedSceneStates.find(sceneProject.filepath.lexically_normal().generic_string());
    if (it == unresolvedSceneStates.end()) {
        return;
    }

    Stream::decodeSceneDisplaySettings(it->second, sceneProject.displaySettings);
    if (it->second["editorCamera"]) {
        sceneProject.editorCameraState = YAML::Clone(it->second["editorCamera"]);
    }
}

// project.yaml lists scenes in model order, so one left at the end where loadScene()
// appended it would reorder the shared file
void editor::Project::restoreUnresolvedScenePosition(const fs::path& filepath){
    const fs::path normalized = filepath.lexically_normal();
    if (scenes.size() < 2 || scenes.back().filepath.lexically_normal() != normalized) {
        return;
    }

    size_t listPosition = 0;
    bool wasUnresolved = false;
    for (const auto& [position, path] : unresolvedScenes) {
        if (path == normalized) {
            listPosition = position;
            wasUnresolved = true;
        }
    }
    if (!wasUnresolved) {
        return;
    }

    // Its recorded position counts entries still missing ahead of it, which hold no
    // place in scenes
    size_t missingAhead = 0;
    for (const auto& [position, path] : unresolvedScenes) {
        if (path != normalized && position < listPosition) {
            missingAhead++;
        }
    }

    const size_t target = std::min(listPosition - std::min(listPosition, missingAhead), scenes.size() - 1);
    std::rotate(scenes.begin() + target, scenes.end() - 1, scenes.end());
}

bool editor::Project::clearUnresolvedScene(const fs::path& filepath){
    const fs::path normalized = filepath.lexically_normal();
    unresolvedSceneStates.erase(normalized.generic_string());

    const size_t before = unresolvedScenes.size();
    unresolvedScenes.erase(
        std::remove_if(unresolvedScenes.begin(), unresolvedScenes.end(),
            [&normalized](const std::pair<size_t, fs::path>& entry) { return entry.second == normalized; }),
        unresolvedScenes.end());
    return unresolvedScenes.size() != before;
}

const std::vector<std::pair<size_t, fs::path>>& editor::Project::getUnresolvedScenes() const{
    return unresolvedScenes;
}

void editor::Project::setUnresolvedSceneStates(std::map<std::string, YAML::Node> states){
    unresolvedSceneStates = std::move(states);
}

const std::map<std::string, YAML::Node>& editor::Project::getUnresolvedSceneStates() const{
    return unresolvedSceneStates;
}

fs::path editor::Project::getTerrainMapsPath() const{
    // Painted maps are referenced like any other texture, so they live under the
    // assets root and ship with it.
    return getAssetsPath() / terrainMapsDir;
}

fs::path editor::Project::getThumbsDir() const{
    return getProjectInternalPath() / "thumbs";
}

fs::path editor::Project::getThumbnailPath(const fs::path& originalPath) const {
    fs::path thumbsDir = getThumbsDir();
    fs::path resolvedPath = originalPath;

    if (resolvedPath.is_relative() && !projectPath.empty()) {
        resolvedPath = projectPath / resolvedPath;
    }

    resolvedPath = resolvedPath.lexically_normal();

    fs::path relativePath;
    if (!projectPath.empty()) {
        relativePath = resolvedPath.lexically_relative(projectPath.lexically_normal());
    }

    std::string hashInput = relativePath.empty() ? resolvedPath.generic_string() : relativePath.generic_string();

    std::error_code ec;
    const auto fileSize = fs::file_size(resolvedPath, ec);
    if (!ec) {
        hashInput += "_" + std::to_string(static_cast<uint64_t>(fileSize));
    }

    ec.clear();
    const auto modTime = fs::last_write_time(resolvedPath, ec);
    if (!ec) {
        hashInput += "_" + std::to_string(static_cast<int64_t>(modTime.time_since_epoch().count()));
    }

    // Hash the combined string
    std::string hash = SHA1::hash(hashInput);

    std::string thumbFilename = hash + ".thumb.png";
    return thumbsDir / thumbFilename;
}

std::vector<Entity> editor::Project::getEntities(uint32_t sceneId) const{
    return getScene(sceneId)->entities;
}

void editor::Project::replaceSelectedEntities(uint32_t sceneId, std::vector<Entity> selectedEntities){
    // Ctrl-click deselect reaches the selection only through here.
    getScene(sceneId)->needUpdateRender = true;
    getScene(sceneId)->selectedEntities = selectedEntities;
}

void editor::Project::setSelectedEntity(uint32_t sceneId, Entity selectedEntity){
    // The selection outline/gizmo is rendered, so a selection change needs a redraw.
    getScene(sceneId)->needUpdateRender = true;
    std::vector<Entity>& entities = getScene(sceneId)->selectedEntities;

    entities.clear();
    if (selectedEntity != NULL_ENTITY){
        entities.push_back(selectedEntity);
    }
}

void editor::Project::addSelectedEntity(uint32_t sceneId, Entity selectedEntity){
    getScene(sceneId)->needUpdateRender = true;
    std::vector<Entity>& entities = getScene(sceneId)->selectedEntities;
    Scene* scene = getScene(sceneId)->scene;
    auto transforms = scene->getComponentArray<Transform>();

    if (selectedEntity != NULL_ENTITY){
        if (std::find(entities.begin(), entities.end(), selectedEntity) == entities.end()) {
            entities.push_back(selectedEntity);
        }
    }

    // removing childs of selected entities
    std::vector<Entity> removeChilds;
    for (auto& entity: entities){
        if (scene->getSignature(entity).test(scene->getComponentId<Transform>())){
            size_t firstIndex = transforms->getIndex(entity);
            size_t branchIndex = scene->findBranchLastIndex(entity);
            for (int t = (firstIndex+1); t <= branchIndex; t++){
                Entity childEntity = transforms->getEntity(t);
                if (std::find(entities.begin(), entities.end(), childEntity) != entities.end()) {
                    removeChilds.push_back(childEntity);
                    #ifdef _DEBUG
                    printf("DEBUG: Removed entity %u from selection\n", childEntity);
                    #endif
                }
            }
        }
    }
    entities.erase(
        std::remove_if(entities.begin(), entities.end(), [&removeChilds](Entity value) {
            return std::find(removeChilds.begin(), removeChilds.end(), value) != removeChilds.end();
        }),
        entities.end()
    );
}

bool editor::Project::isSelectedEntity(uint32_t sceneId, Entity selectedEntity){
    std::vector<Entity>& entities = getScene(sceneId)->selectedEntities;

    if (std::find(entities.begin(), entities.end(), selectedEntity) != entities.end()) {
        return true;
    }

    return false;
}

void editor::Project::deselectDestroyedEntities(SceneProject* sceneProject){
    std::vector<Entity>& selected = sceneProject->selectedEntities;
    auto destroyed = std::remove_if(selected.begin(), selected.end(), [sceneProject](Entity entity) {
        return !sceneProject->scene->isEntityCreated(entity);
    });
    if (destroyed != selected.end()){
        selected.erase(destroyed, selected.end());
        sceneProject->needUpdateRender = true;
    }
}

void editor::Project::clearSelectedEntities(uint32_t sceneId){
    SceneProject* sceneProject = getScene(sceneId);
    if (!sceneProject->selectedEntities.empty()){
        sceneProject->needUpdateRender = true;
    }
    sceneProject->selectedEntities.clear();
}

void editor::Project::clearAllSelections(uint32_t sceneId){
    clearSelectedEntities(sceneId);
    for (uint32_t cId : getChildScenes(sceneId)) {
        clearSelectedEntities(cId);
    }
}

std::vector<Entity> editor::Project::getSelectedEntities(uint32_t sceneId) const{
    return getScene(sceneId)->selectedEntities;
}

bool editor::Project::hasSelectedEntities(uint32_t sceneId) const{
    return (getScene(sceneId)->selectedEntities.size() > 0);
}

bool editor::Project::hasSelectedSceneUnsavedChanges() const{
    return hasSceneUnsavedChanges(selectedScene);
}

bool editor::Project::hasSelectedSceneUnsavedEntityBundles() const{
    return hasUnsavedEntityBundles(selectedScene);
}

bool editor::Project::hasLocalUnsavedChanges(uint32_t sceneId) const{
    const SceneProject* sceneProject = getScene(sceneId);
    if (!sceneProject){
        return false;
    }

    if (sceneProject->isModified){
        return true;
    }

    if (hasUnsavedEntityBundles(sceneId)){
        return true;
    }

    return false;
}

bool editor::Project::hasSceneUnsavedChangesImpl(uint32_t sceneId, std::unordered_set<uint32_t>& visited) const{
    if (!visited.insert(sceneId).second){
        return false;
    }

    const SceneProject* sceneProject = getScene(sceneId);
    if (!sceneProject){
        return false;
    }

    if (hasLocalUnsavedChanges(sceneId)){
        return true;
    }

    for (const ChildSceneRef& childSceneRef : sceneProject->childScenes) {
        if (hasSceneUnsavedChangesImpl(childSceneRef.id, visited)) {
            return true;
        }
    }

    return false;
}

bool editor::Project::hasSceneUnsavedChanges(uint32_t sceneId) const{
    std::unordered_set<uint32_t> visited;
    return hasSceneUnsavedChangesImpl(sceneId, visited);
}

bool editor::Project::hasUnsavedEntityBundles(uint32_t sceneId) const{
    for (const auto& [filepath, bundle] : entityBundles) {
        if (bundle.isModified && bundle.hasInstances(sceneId)) {
            return true;
        }
    }

    return false;
}

bool editor::Project::hasScenesUnsavedChanges() const{
    for (auto& scene: scenes){
        if (scene.isModified){
            return true;
        }
    }

    if (hasUnsavedEntityBundles()){
         return true;
    }

    return false;
}

bool editor::Project::hasUnsavedEntityBundles() const{
    for (const auto& [filepath, bundle] : entityBundles) {
        if (bundle.isModified) {
            return true;
        }
    }

    return false;
}


void editor::Project::updateAllScriptsProperties(uint32_t sceneId){
    SceneProject* sceneProject = getScene(sceneId);
    if (!sceneProject) return;

    for (Entity entity : sceneProject->entities) {
        Signature signature = sceneProject->scene->getSignature(entity);
        if (signature.test(sceneProject->scene->getComponentId<ScriptComponent>())) {
            ScriptComponent& scriptComponent = sceneProject->scene->getComponent<ScriptComponent>(entity);
            updateScriptProperties(sceneProject, entity, scriptComponent.scripts);
        }
    }
}

bool editor::Project::updateScriptProperties(SceneProject* sceneProject, Entity entity, std::vector<ScriptEntry>& scripts, const std::string& inMemoryContent, const std::string& inMemoryPath) {
    bool hasChanges = false;

    // Update properties for each script in the component
    for (auto& scriptEntry : scripts) {
        // C++ scripts: keep existing behavior
        if (scriptEntry.type == ScriptType::CPP) {

            const fs::path fullPath = resolveScriptHeader(scriptEntry.path, scriptEntry.headerPath);
            if (fullPath.empty()) continue;

            std::vector<ScriptProperty> parsedProperties;
            if (!inMemoryContent.empty() && fullPath.string() == fs::path(inMemoryPath).string()) {
                parsedProperties = ScriptParser::parseScriptPropertiesFromString(inMemoryContent, fullPath.string());
            } else if (auto parsed = ScriptParser::parseScriptProperties(fullPath)) {
                parsedProperties = std::move(*parsed);
            } else {
                // a header that can't be read keeps what the scene holds
                continue;
            }

            hasChanges |= mergeScriptProperties(scriptEntry.properties, parsedProperties);

            continue;
        }

        // Lua scripts: load properties from Lua file
        if (scriptEntry.type == ScriptType::LUA) {
            if (scriptEntry.path.empty()) continue;

            fs::path fullPath = resolveLuaSource(scriptEntry.path);

            // a logic graph written as C++ declares them in its header
            if (Util::isLogicGraphFile(scriptEntry.path) && ProjectUtils::getLogicLanguage(this, fs::path(scriptEntry.path)) == LogicLanguage::CPP) {
                const fs::path header = fs::path(fullPath).replace_extension(".h");
                const auto parsed = ScriptParser::parseScriptProperties(header);
                if (!fullPath.empty() && parsed) {
                    hasChanges |= mergeScriptProperties(scriptEntry.properties, *parsed);
                }
                continue;
            }

            // a plugin's script has none until its Lua is written, which the
            // code editor watches for, nor while its plugin does not run
            std::error_code ec;
            if (!Util::isLuaFile(fullPath.string()) || (PluginScripts::isLua(scriptEntry.path) && !fs::is_regular_file(fullPath, ec))) continue;

            ScriptEntry parsedEntry = scriptEntry;

            if (!inMemoryContent.empty() && fullPath.string() == fs::path(inMemoryPath).string()) {
                ProjectUtils::loadLuaScriptPropertiesFromString(parsedEntry, inMemoryContent, fullPath.string());
            } else {
                ProjectUtils::loadLuaScriptProperties(parsedEntry, fullPath.string());
            }

            hasChanges |= mergeScriptProperties(scriptEntry.properties, parsedEntry.properties);

            continue;
        }
    }

    if (hasChanges && sceneProject) {
        sceneProject->isModified = true;
    }

    return hasChanges;
}

void editor::Project::updateBundleScriptsProperties(){
    // what a spawned instance starts with
    for (auto& [filepath, bundle] : entityBundles) {
        if (!bundle.registry) continue;
        for (Entity entity : bundle.registryEntities) {
            ScriptComponent* scriptComponent = bundle.registry->findComponent<ScriptComponent>(entity);
            if (scriptComponent && updateScriptProperties(nullptr, entity, scriptComponent->scripts)) {
                bundle.isModified = true;
            }
        }
    }
}

void editor::Project::callScriptMethod(uint32_t sceneId, Entity entity, size_t scriptIndex, const std::string& name) {
    SceneProject* sceneProject = getScene(sceneId);
    if (!sceneProject || (sceneProject->playState != ScenePlayState::PLAYING && sceneProject->playState != ScenePlayState::PAUSED)) return;
    if (!sceneProject->scene->isEntityCreated(entity)) return;

    ScriptComponent* scriptComp = sceneProject->scene->findComponent<ScriptComponent>(entity);
    if (!scriptComp || scriptIndex >= scriptComp->scripts.size()) return;

    const ScriptEntry& entry = scriptComp->scripts[scriptIndex];
    if (entry.type == ScriptType::LUA) {
        LuaBinding::callScriptMethod(entry, name);
    } else if (entry.instance) {
        conector.callScriptMethod(sceneProject->scene, entity, scriptIndex, name);
    }
}

bool editor::Project::createEntityBundle(uint32_t sceneId, fs::path filepath, YAML::Node entityNode){
    if (!filepath.is_relative()) {
        Out::error("EntityBundle filepath must be relative: %s", filepath.string().c_str());
        return false;
    }

    auto it = entityBundles.find(filepath);
    if (it != entityBundles.end()) {
        Out::error("EntityBundle group already exists at %s", filepath.string().c_str());
        return false;
    }

    // Get all entities in the branch (root + children)
    SceneProject* sceneProject = getScene(sceneId);
    if (!sceneProject) {
        return false;
    }

    // Create new group
    EntityBundle newGroup;
    newGroup.registry = std::make_unique<EntityRegistry>();
    newGroup.isModified = true;

    EntityBundle::Instance newInstance;
    newInstance.instanceId = newGroup.nextInstanceId++;

    // Keep original scene order for member mapping and undo operations.
    std::vector<Entity> branchEntities;
    ProjectUtils::collectEntities(entityNode, branchEntities);

    std::vector<Entity> regEntities = Stream::decodeEntitySelection(clearEntitiesNode(YAML::Clone(entityNode)), newGroup.registry.get(), &newGroup.registryEntities);
    if (branchEntities.size() == regEntities.size()) {
        std::unordered_map<Entity, Entity> localToRegistry;
        for (size_t i = 0; i < branchEntities.size(); ++i) {
            localToRegistry[branchEntities[i]] = regEntities[i];
        }
        remapEntityProperties(newGroup.registry.get(), regEntities, localToRegistry);
    } else {
        Out::error("createEntityBundle(%s): entity count mismatch: branchEntities=%zu, regEntities=%zu",
            filepath.string().c_str(), branchEntities.size(), regEntities.size());
        // Without a member mapping every ref would keep a scene-local ID; store
        // None rather than letting stale IDs into the registry
        remapEntityProperties(newGroup.registry.get(), regEntities, {});
    }

    Scene* scene = sceneProject->scene;
    Entity rootEntity = scene->createUserEntity();

    BundleComponent bundleComp;
    bundleComp.name = filepath.stem().string();
    bundleComp.path = filepath.string();
    scene->addComponent<BundleComponent>(rootEntity, bundleComp);

    // Only create a transform root when bundle top-level entities use hierarchy.
    std::vector<Entity> topLevelEntities = getTopLevelEntities(newGroup.registry.get(), regEntities);
    bool hasTopLevelTransform = false;
    for (Entity topLevelEntity : topLevelEntities) {
        if (newGroup.registry->getSignature(topLevelEntity).test(newGroup.registry->getComponentId<Transform>())) {
            hasTopLevelTransform = true;
            break;
        }
    }

    if (hasTopLevelTransform) {
        scene->addComponent<Transform>(rootEntity, {});
    }

    std::string rootName = filepath.stem().string();
    if (rootName.empty()) {
        rootName = "Bundle";
    }

    sceneProject->entities.push_back(rootEntity);

    Entity firstBundleEntity = NULL_ENTITY;
    Entity firstBundleTransformEntity = NULL_ENTITY;
    size_t firstBundleIndex = std::numeric_limits<size_t>::max();
    size_t firstBundleTransformIndex = std::numeric_limits<size_t>::max();

    for (Entity branchEntity : branchEntities) {
        auto itSceneEntity = std::find(sceneProject->entities.begin(), sceneProject->entities.end(), branchEntity);
        if (itSceneEntity == sceneProject->entities.end()) {
            continue;
        }

        size_t entityIndex = std::distance(sceneProject->entities.begin(), itSceneEntity);
        if (entityIndex < firstBundleIndex) {
            firstBundleIndex = entityIndex;
            firstBundleEntity = branchEntity;
        }

        if (scene->findComponent<Transform>(branchEntity) && entityIndex < firstBundleTransformIndex) {
            firstBundleTransformIndex = entityIndex;
            firstBundleTransformEntity = branchEntity;
        }
    }

    // Place root before the first bundled entity to preserve visual ordering.
    Entity moveTarget = hasTopLevelTransform ? firstBundleTransformEntity : firstBundleEntity;
    if (moveTarget != NULL_ENTITY) {
        Entity oldParent = NULL_ENTITY;
        size_t oldIndex = 0;
        bool hasTransform = false;
        ProjectUtils::moveEntityOrderByTarget(scene, sceneProject->entities, rootEntity, moveTarget, InsertionType::BEFORE, oldParent, oldIndex, hasTransform);
    }

    // named where it was placed, the branch goes under it
    std::unordered_set<Entity> ignoredEntities(branchEntities.begin(), branchEntities.end());
    ignoredEntities.insert(rootEntity);
    Transform* rootPlace = scene->findComponent<Transform>(rootEntity);
    scene->setEntityName(rootEntity, ProjectUtils::makeUniqueEntityName(scene, sceneProject->entities, rootPlace ? rootPlace->parent : NULL_ENTITY, rootName, ignoredEntities));

    // Reparent top-level transformed bundle entities under the new root, which takes their placement.
    if (hasTopLevelTransform) {
        std::vector<Entity> sceneTopLevelEntities;
        bool hasAnchoredUI = false;
        for (Entity topLevelEntity : getTopLevelEntities(scene, branchEntities)) {
            if (scene->findComponent<Transform>(topLevelEntity)) {
                sceneTopLevelEntities.push_back(topLevelEntity);

                // Anchors already place UI, so its root stays at the origin
                UILayoutComponent* layout = scene->findComponent<UILayoutComponent>(topLevelEntity);
                if (layout && layout->usingAnchors) {
                    hasAnchoredUI = true;
                }
            }
        }

        Transform& rootTransform = scene->getComponent<Transform>(rootEntity);
        bool changeTransform = true;
        if (sceneTopLevelEntities.size() == 1 && !hasAnchoredUI) {
            Entity entity = sceneTopLevelEntities[0];
            Transform& transform = scene->getComponent<Transform>(entity);

            rootTransform.position = transform.position;
            rootTransform.rotation = transform.rotation;
            rootTransform.scale = transform.scale;
            // The matrix origin of a pivoted UI element is not its position
            if (UILayoutComponent* layout = scene->findComponent<UILayoutComponent>(entity)) {
                rootTransform.position += getUIPivotShift(*layout, transform.rotation, transform.scale);
            }

            transform.position = Vector3::ZERO;
            transform.rotation = Quaternion::IDENTITY;
            transform.scale = Vector3::UNIT_SCALE;
            changeTransform = false;
        } else if (!hasAnchoredUI) {
            // Same pivot as the move gizmo
            Vector3 pivot;
            for (Entity topLevelEntity : sceneTopLevelEntities) {
                pivot += scene->getComponent<Transform>(topLevelEntity).worldPosition;
            }
            pivot /= sceneTopLevelEntities.size();

            Transform* parentTransform = scene->findComponent<Transform>(rootTransform.parent);
            rootTransform.position = parentTransform ? parentTransform->modelMatrix.inverse() * pivot : pivot;
            rootTransform.rotation = Quaternion::IDENTITY;
            rootTransform.scale = Vector3::UNIT_SCALE;
            scene->getSystem<RenderSystem>()->updateTransform(rootTransform, rootEntity);
        }

        for (Entity topLevelEntity : sceneTopLevelEntities) {
            scene->addEntityChild(rootEntity, topLevelEntity, changeTransform);
        }
        ProjectUtils::sortEntitiesByTransformOrder(scene, sceneProject->entities);
    }

    newInstance.rootEntity = rootEntity;

    for (int i = 0; i < regEntities.size(); i++) {
        newInstance.members.push_back({branchEntities[i], regEntities[i]});

        // The bundle stores top-level members relative to the root
        Transform* transform = scene->findComponent<Transform>(branchEntities[i]);
        Transform* regTransform = newGroup.registry->findComponent<Transform>(regEntities[i]);
        if (transform && regTransform && transform->parent == rootEntity) {
            regTransform->position = transform->position;
            regTransform->rotation = transform->rotation;
            regTransform->scale = transform->scale;
        }
    }

    // References to entities outside the bundle stayed on the scene members while the
    // registry stored None; keep and persist them by overriding those components.
    overrideExternalRefComponents(scene, newInstance);

    newGroup.instances[sceneId].push_back(std::move(newInstance));

    entityBundles.emplace(filepath, std::move(newGroup));

    // Set up event subscriptions for this shared group
    saveEntityBundleToDisk(filepath);

    updateSceneBundles(sceneProject);

    sceneProject->isModified = true;

    return true;
}

bool editor::Project::removeEntityBundle(const std::filesystem::path& filepath) {
    auto it = entityBundles.find(filepath);
    if (it == entityBundles.end()) {
        return false;
    }

    // Undo scene-side changes introduced by createEntityBundle for each instance.
    for (const auto& [sceneId, instances] : it->second.instances) {
        SceneProject* sceneProject = getScene(sceneId);
        if (!sceneProject) {
            continue;
        }

        for (const auto& instance : instances) {
            if (instance.rootEntity == NULL_ENTITY) {
                continue;
            }

            Scene* scene = sceneProject->scene;
            if (!scene || !scene->isEntityCreated(instance.rootEntity)) {
                continue;
            }

            // If the bundle root owns transformed members, detach them back before removing root.
            Transform* rootTransform = scene->findComponent<Transform>(instance.rootEntity);
            if (rootTransform) {
                Entity rootParent = rootTransform->parent;

                for (const auto& member : instance.members) {
                    if (member.localEntity == NULL_ENTITY || member.localEntity == instance.rootEntity) {
                        continue;
                    }

                    Transform* memberTransform = scene->findComponent<Transform>(member.localEntity);
                    if (memberTransform && memberTransform->parent == instance.rootEntity) {
                        scene->addEntityChild(rootParent, member.localEntity, true);
                    }
                }

                ProjectUtils::sortEntitiesByTransformOrder(scene, sceneProject->entities);
            }

            DeleteEntityCmd::destroyEntity(sceneProject->scene, instance.rootEntity, sceneProject->entities, this, sceneId);
        }
    }

    if (it->second.registry) {
        it->second.registry->clear();
    }

    entityBundles.erase(it);

    for (SceneProject& sceneProject : scenes) {
        // a closed scene keeps the list of its file
        if (sceneProject.scene) updateSceneBundles(&sceneProject);
    }

    editor::Out::info("Removed entity bundle: %s", filepath.string().c_str());
    return true;
}

bool editor::Project::addComponentToBundle(uint32_t sceneId, Entity entity, ComponentType componentType, bool addToItself){
    ComponentRecovery recovery;
    return addComponentToBundle(sceneId, entity, componentType, recovery, addToItself);
}

bool editor::Project::addComponentToBundle(uint32_t sceneId, Entity entity, ComponentType componentType, const ComponentRecovery& recovery, bool addToItself){
    if (isScenePlaying(sceneId)) {
        return false;
    }

    fs::path filepath = findEntityBundlePathFor(sceneId, entity);
    if (filepath.empty()) {
        Out::error("Entity %u in scene %u is not part of any bundle", entity, sceneId);
        return false;
    }

    EntityBundle* bundle = getEntityBundle(filepath);
    uint32_t instanceId = bundle->getInstanceId(sceneId, entity);

    // Bundle roots don't have registry entities; their components are per-instance
    if (bundle->getRootEntity(sceneId, entity) == entity) {
        return true;
    }

    if (bundle->hasComponentOverride(sceneId, entity, componentType)){
        Out::warning("Component %s of entity %u in scene %u is overridden", Catalog::getComponentName(componentType).c_str(), entity, sceneId);
        return false;
    }

    Entity registryEntity = bundle->getRegistryEntity(sceneId, entity);
    if (registryEntity == NULL_ENTITY) {
        Out::error("Failed to find registry entities for bundle entities %u in scene %u", entity, sceneId);
        return false;
    }

    YAML::Node regNode;
    std::string recoveryDefKey = std::to_string(NULL_PROJECT_SCENE);
    if (recovery.find(recoveryDefKey) != recovery.end()) {
        if (recovery.at(recoveryDefKey).entity == registryEntity){
            regNode = recovery.at(recoveryDefKey).node;
        }else{
            Out::error("Component recovery entity (%u) does not match registry entity (%u)", recovery.at(recoveryDefKey).entity, registryEntity);
            return false;
        }
    }

    ProjectUtils::addEntityComponent(bundle->registry.get(), registryEntity, componentType, bundle->registryEntities, regNode);

    std::vector<uint32_t> staleBundleScenes;
    for (auto& [otherSceneId, sceneInstances] : bundle->instances) {
        SceneProject* otherScene = getScene(otherSceneId);
        if (!otherScene) {
            Out::error("Failed to find scene %u", otherSceneId);
            staleBundleScenes.push_back(otherSceneId);
            continue;
        }
        if (!otherScene->scene) {
            Out::error("Scene %u is not loaded", otherSceneId);
            staleBundleScenes.push_back(otherSceneId);
            continue;
        }
        for (auto& instance : sceneInstances) {
            if ((otherSceneId != sceneId) || (instance.instanceId != instanceId) || addToItself) {
                Entity otherEntity = bundle->getLocalEntity(otherSceneId, instance.instanceId, registryEntity);

                if (otherEntity != NULL_ENTITY) {
                    if (!bundle->hasComponentOverride(otherSceneId, otherEntity, componentType)) {
                        YAML::Node compNode;
                        std::string recoveryKey = std::to_string(otherSceneId) + "_" + std::to_string(instance.instanceId);
                        if (recovery.find(recoveryKey) != recovery.end()) {
                            if (recovery.at(recoveryKey).entity == otherEntity){
                                compNode = recovery.at(recoveryKey).node;
                            }else{
                                Out::warning("Component recovery entity (%u) does not match scene (%u) entity (%u)", recovery.at(recoveryKey).entity, otherSceneId, otherEntity);
                                return false;
                            }
                        }

                        ProjectUtils::addEntityComponent(otherScene->scene, otherEntity, componentType, otherScene->entities, compNode);

                        otherScene->isModified = true;
                    }
                }
            }
        }
        if (componentType == ComponentType::CameraComponent) {
            CameraTextureLink::resolve(otherScene->scene);
        }
    }
    for (uint32_t staleId : staleBundleScenes) {
        cleanupEntityBundlesForScene(staleId);
    }

    bundle->isModified = true;

    return true;
}

editor::ComponentRecovery editor::Project::removeComponentFromBundle(uint32_t sceneId, Entity entity, ComponentType componentType, bool encodeComponent, bool removeToItself){
    if (isScenePlaying(sceneId)) {
        return {};
    }

    fs::path filepath = findEntityBundlePathFor(sceneId, entity);
    if (filepath.empty()) {
        Out::error("Entity %u in scene %u is not part of any bundle", entity, sceneId);
        return {};
    }

    EntityBundle* bundle = getEntityBundle(filepath);
    uint32_t instanceId = bundle->getInstanceId(sceneId, entity);

    // Bundle roots don't have registry entities; their components are per-instance
    if (bundle->getRootEntity(sceneId, entity) == entity) {
        return {};
    }

    if (bundle->hasComponentOverride(sceneId, entity, componentType)){
        Out::warning("Component %s of entity %u in scene %u is overridden", Catalog::getComponentName(componentType).c_str(), entity, sceneId);
        return {};
    }

    Entity registryEntity = bundle->getRegistryEntity(sceneId, entity);
    if (registryEntity == NULL_ENTITY) {
        Out::error("Failed to find registry entities for bundle entities %u in scene %u", entity, sceneId);
        return {};
    }

    ComponentRecovery recovery;
    std::string recoveryDefKey = std::to_string(NULL_PROJECT_SCENE);
    recovery[recoveryDefKey].entity = registryEntity;
    recovery[recoveryDefKey].node = ProjectUtils::removeEntityComponent(bundle->registry.get(), registryEntity, componentType, bundle->registryEntities, encodeComponent);

    std::vector<uint32_t> staleBundleScenes;
    for (auto& [otherSceneId, sceneInstances] : bundle->instances) {
        SceneProject* otherScene = getScene(otherSceneId);
        if (!otherScene) {
            Out::error("Failed to find scene %u", otherSceneId);
            staleBundleScenes.push_back(otherSceneId);
            continue;
        }
        if (!otherScene->scene) {
            Out::error("Scene %u is not loaded", otherSceneId);
            staleBundleScenes.push_back(otherSceneId);
            continue;
        }
        for (auto& instance : sceneInstances) {
            if ((otherSceneId != sceneId) || (instance.instanceId != instanceId) || removeToItself) {
                Entity otherEntity = bundle->getLocalEntity(otherSceneId, instance.instanceId, registryEntity);

                if (otherEntity != NULL_ENTITY) {
                    if (!bundle->hasComponentOverride(otherSceneId, otherEntity, componentType)) {
                        std::string recoveryKey = std::to_string(otherSceneId) + "_" + std::to_string(instance.instanceId);
                        recovery[recoveryKey].entity = otherEntity;
                        recovery[recoveryKey].node = ProjectUtils::removeEntityComponent(otherScene->scene, otherEntity, componentType, otherScene->entities, encodeComponent);

                        otherScene->isModified = true;
                    }
                }
            }
        }
        ProjectUtils::reconcileTrackedEntities(otherScene->scene, otherScene->entities, this, otherSceneId);
        if (componentType == ComponentType::CameraComponent) {
            CameraTextureLink::resolve(otherScene->scene);
        }
    }
    for (uint32_t staleId : staleBundleScenes) {
        cleanupEntityBundlesForScene(staleId);
    }

    bundle->isModified = true;

    return recovery;
}

const std::vector<std::filesystem::path>& editor::Project::getStandaloneBundles() const {
    return standaloneBundles;
}

bool editor::Project::isStandaloneBundle(const std::filesystem::path& filepath) const {
    const std::string key = filepath.generic_string();
    for (const fs::path& bundlePath : standaloneBundles) {
        if (bundlePath.generic_string() == key) {
            return true;
        }
    }
    return false;
}

bool editor::Project::loadBundleFile(const std::filesystem::path& filepath) {
    EntityBundle bundle;
    bundle.registry = std::make_unique<EntityRegistry>();

    try {
        YAML::Node node = TextEncoding::loadYamlFile(getProjectPath() / filepath);
        Stream::decodeEntitySelection(node, bundle.registry.get(), &bundle.registryEntities);
        removeMissingModelNodes(bundle);
        entityBundles.emplace(filepath, std::move(bundle));
        return true;
    } catch (const std::exception& e) {
        Out::error("Failed to load entity bundle: %s", e.what());
    }
    return false;
}

// Loads the listed bundles, dropping the ones whose file is gone or cannot be read
void editor::Project::setStandaloneBundles(std::vector<std::filesystem::path> bundlePaths) {
    standaloneBundles = std::move(bundlePaths);

    for (auto it = entityBundles.begin(); it != entityBundles.end();) {
        if (it->second.instances.empty() && !isStandaloneBundle(it->first)) {
            it = entityBundles.erase(it);
        } else {
            ++it;
        }
    }

    for (auto it = standaloneBundles.begin(); it != standaloneBundles.end();) {
        std::error_code ec;
        if (!entityBundles.count(*it) && fs::exists(getProjectPath() / *it, ec)) {
            loadBundleFile(*it);
        }

        if (!entityBundles.count(*it)) {
            Out::warning("Entity bundle \"%s\" is not available, removed from the standalone bundles", it->string().c_str());
            it = standaloneBundles.erase(it);
            continue;
        }

        ++it;
    }
}

std::vector<std::filesystem::path> editor::Project::findProjectFiles(const std::function<bool(const std::string&)>& matches) const {
    std::vector<fs::path> files;
    if (projectPath.empty()) {
        return files;
    }

    std::error_code ec;

    for (fs::recursive_directory_iterator it(projectPath, fs::directory_options::skip_permission_denied, ec), end;
         it != end && !ec; it.increment(ec)) {
        const fs::directory_entry& entry = *it;
        if (!FileUtils::isNarrowPath(entry.path())) {
            continue;
        }

        // '.doriax' holds the engine copy and the generated resources, 'build' the artifacts
        const std::string filename = entry.path().filename().string();
        if (filename.rfind('.', 0) == 0 || filename == "build") {
            if (entry.is_directory(ec)) it.disable_recursion_pending();
            continue;
        }

        if (!entry.is_regular_file(ec) || !matches(entry.path().string())) {
            continue;
        }

        fs::path relativePath = normalizeToProjectRelative(entry.path());
        if (!relativePath.empty() && !relativePath.is_absolute()) {
            files.push_back(std::move(relativePath));
        }
    }

    std::sort(files.begin(), files.end());

    return files;
}

std::vector<std::filesystem::path> editor::Project::findBundleFiles() const {
    return findProjectFiles(&Util::isBundleFile);
}

std::vector<std::string> editor::Project::findMissingFiles() const {
    std::map<std::pair<PathRoot, std::string>, std::vector<std::string>> named;
    for (const auto& [position, scenePath] : unresolvedScenes) {
        named[{PathRoot::PROJECT, FileUtils::pathToGenericUtf8(scenePath)}] = {"project.yaml"};
    }
    auto collect = [&](const fs::path& file, const std::string& unsaved) {
        std::ifstream stream(getProjectPath() / file, std::ios::binary);
        std::string text = !unsaved.empty() ? unsaved : std::string(std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>());
        text.erase(std::remove(text.begin(), text.end(), '\r'), text.end());
        const std::string source = FileUtils::pathToGenericUtf8(file);
        try {
            visitFilesInText(text, [&](const std::string& path, PathRoot root) {
                std::vector<std::string>& sources = named[{root, path}];
                if (sources.empty() || sources.back() != source) sources.push_back(source);
            });
        } catch (const YAML::Exception& e) {
            Out::warning("The files that %s names are not checked: %s", source.c_str(), e.what());
        }
    };
    for (const SceneProject& sceneProject : scenes) {
        if (sceneProject.filepath.empty()) continue;
        collect(sceneProject.filepath, sceneProject.scene && sceneProject.isModified ? YAML::Dump(Stream::encodeSceneProject(this, &sceneProject)) : "");
    }
    for (const fs::path& bundlePath : findBundleFiles()) {
        const EntityBundle* bundle = getEntityBundle(bundlePath);
        collect(bundlePath, bundle && bundle->isModified ? YAML::Dump(encodeEntityBundleNode(bundlePath)) : "");
    }

    std::vector<std::string> missing;
    for (const auto& [file, sources] : named) {
        const auto& [root, name] = file;
        const bool asset = root == PathRoot::ASSETS;
        // a sheet's image is made from the sheet
        const std::string sheet = asset ? SpriteSheet::getSheetPath(name) : std::string();
        const fs::path path = FileUtils::pathFromUtf8(TextEncoding::legacyToUtf8(sheet.empty() ? name : sheet));
        const fs::path fullPath = asset ? resolveAssetPath(path) : root == PathRoot::LUA ? resolveLuaPath(path) : getProjectPath() / path;
        std::error_code ec;
        const bool found = name.empty() || name.find("://") != std::string::npos || fs::exists(fullPath, ec) || (asset && fs::exists(getImportPath() / path, ec));
        if (found) continue;
        const std::string others = sources.size() > 1 ? " and " + std::to_string(sources.size() - 1) + " more" : "";
        missing.push_back(FileUtils::pathToGenericUtf8(normalizeToProjectRelative(fullPath)) + " (" + sources.front() + others + ")");
    }
    std::sort(missing.begin(), missing.end());
    return missing;
}

bool editor::Project::waitsForMissingFiles() const {
    return missingFilesWait;
}

void editor::Project::reportMissingFiles() {
    missingFilesWait = false;
    const std::vector<std::string> missing = findMissingFiles();
    for (const std::string& file : missing) {
        Out::warning("Missing file: %s", file.c_str());
    }
    if (!missing.empty()) {
        editor::getEditorHost().registerAlert("Missing Files", "These files were not found:\n\n" + shortenMissingFiles(missing));
    }
}

std::string editor::Project::shortenMissingFiles(const std::vector<std::string>& files) {
    std::string text;
    for (size_t i = 0; i < std::min<size_t>(files.size(), 10); i++) {
        text += (i ? "\n" : "") + files[i];
    }
    return files.size() > 10 ? text + "\nand " + std::to_string(files.size() - 10) + " more, in the Output window" : text;
}

void editor::Project::saveEntityBundleToDisk(const std::filesystem::path& filepath) {
    EntityBundle* bundle = getEntityBundle(filepath);
    YAML::Node encodedNode = encodeEntityBundleNode(filepath);
    if (encodedNode && !encodedNode.IsNull()) {
        std::filesystem::path fullBundlePath = getProjectPath() / filepath;
        const std::string content = YAML::Dump(encodedNode);
        if (FileUtils::writeFileReplacing(fullBundlePath, content)) {
            bundle->isModified = false;
            markReferencedSceneIdsPersisted(bundle->registry.get());
            // edits reach every instance, so each scene now holds this version
            const std::string contentHash = SHA1::hash(content);
            for (const auto& [sceneId, instances] : bundle->instances) {
                if (SceneProject* sceneProject = getScene(sceneId)) {
                    sceneProject->bundleHashes[filepath.generic_string()] = contentHash;
                }
            }
        } else {
            Out::error("Failed to open file for writing: %s", fullBundlePath.string().c_str());
        }
    }
}

editor::EntityBundle* editor::Project::getEntityBundle(const std::filesystem::path& filepath){
    if (filepath.empty()){
        return nullptr;
    }
    auto it = entityBundles.find(filepath);
    if (it != entityBundles.end()) {
        return &it->second;
    }
    return nullptr;
}

const editor::EntityBundle* editor::Project::getEntityBundle(const std::filesystem::path& filepath) const{
    if (filepath.empty()){
        return nullptr;
    }
    auto it = entityBundles.find(filepath);
    if (it != entityBundles.end()) {
        return &it->second;
    }
    return nullptr;
}

std::map<std::filesystem::path, const editor::EntityBundle*> editor::Project::getEntityBundles(uint32_t sceneId) const {
    std::map<std::filesystem::path, const EntityBundle*> bundlesInScene;
    for (const auto& [filepath, bundle] : entityBundles) {
        if (bundle.hasInstances(sceneId)) {
            bundlesInScene[filepath] = &bundle;
        }
    }
    return bundlesInScene;
}

std::filesystem::path editor::Project::findEntityBundlePathFor(uint32_t sceneId, Entity entity) const {
    // First pass: prefer member matches (so nested bundle roots resolve to the outer bundle)
    for (const auto& [filepath, bundle] : entityBundles) {
        auto sceneIt = bundle.instances.find(sceneId);
        if (sceneIt == bundle.instances.end()) {
            continue;
        }

        for (const auto& instance : sceneIt->second) {
            for (const auto& member : instance.members) {
                if (member.localEntity == entity) {
                    return filepath;
                }
            }
        }
    }

    // Second pass: root matches
    for (const auto& [filepath, bundle] : entityBundles) {
        auto sceneIt = bundle.instances.find(sceneId);
        if (sceneIt == bundle.instances.end()) {
            continue;
        }

        for (const auto& instance : sceneIt->second) {
            if (instance.rootEntity == entity) {
                return filepath;
            }
        }
    }

    return std::filesystem::path();
}

YAML::Node editor::Project::clearEntitiesNode(YAML::Node node) {
    if (!node || !node.IsMap())
        return node;

    node.remove("entity");

    if (node["members"] && node["members"].IsSequence()) {
        for (size_t i = 0; i < node["members"].size(); ++i) {
            node["members"][i] = clearEntitiesNode(node["members"][i]);
        }
        return node;
    }

    if (node["children"] && node["children"].IsSequence()) {
        for (size_t i = 0; i < node["children"].size(); ++i) {
            node["children"][i] = clearEntitiesNode(node["children"][i]);
        }
    }

    return node;
}

YAML::Node editor::Project::changeEntitiesNode(Entity& firstEntity, YAML::Node node) {
    if (!node || !node.IsMap())
        return node;

    if (node["members"] && node["members"].IsSequence()) {
        for (size_t i = 0; i < node["members"].size(); ++i) {
            node["members"][i] = changeEntitiesNode(firstEntity, node["members"][i]);
        }
        return node;
    }

    // Assign the current entity ID
    node["entity"] = firstEntity++;

    // Recursively process children
    if (node["children"] && node["children"].IsSequence()) {
        for (size_t i = 0; i < node["children"].size(); ++i) {
            node["children"][i] = changeEntitiesNode(firstEntity, node["children"][i]);
        }
    }

    return node;
}

YAML::Node editor::Project::encodeEntityBundleNode(const std::filesystem::path& filepath) const {
    const EntityBundle* bundle = getEntityBundle(filepath);
    if (!bundle || !bundle->registry) {
        return YAML::Node();
    }

    std::vector<Entity> topLevelEntities = getTopLevelEntities(bundle->registry.get(), bundle->registryEntities);
    return Stream::encodeEntitySelection(topLevelEntities, bundle->registry.get(), this);
}

void editor::Project::dropBundleSources() {
    if (isAnyScenePlaying()) {
        return;
    }
    for (auto& [bundlePath, bundle] : entityBundles) {
        bundle.source.reset();
    }
}

std::vector<Entity> editor::Project::importEntityBundle(SceneProject* sceneProject, std::vector<Entity>* entities, const std::filesystem::path& filepath, Entity rootEntity, bool needSaveScene, const YAML::Node& bundleOverrides, const YAML::Node& bundleLocalEntities, const YAML::Node& bundleMembers, std::unordered_map<Entity, Entity>* entityRemap) {
    if (!filepath.is_relative()) {
        Out::error("EntityBundle filepath must be relative: %s", filepath.string().c_str());
        return {};
    }

    // Cycle detection for nested bundles
    static thread_local std::unordered_set<std::string> loadingPaths;
    std::string pathStr = filepath.string();
    if (loadingPaths.count(pathStr)) {
        Out::error("Circular bundle reference detected: %s", pathStr.c_str());
        return {};
    }
    loadingPaths.insert(pathStr);
    struct LoadingPathGuard {
        std::unordered_set<std::string>& paths;
        const std::string& path;
        ~LoadingPathGuard() { paths.erase(path); }
    } loadingGuard{loadingPaths, pathStr};

    auto it = entityBundles.find(filepath);

    if (it == entityBundles.end()) {
        EntityBundle newGroup;
        newGroup.registry = std::make_unique<EntityRegistry>();
        newGroup.isModified = false;

        auto [newIt, inserted] = entityBundles.emplace(filepath, std::move(newGroup));
        it = newIt;
    }

    auto& bundle = it->second;

    EntityBundle::Instance newInstance;
    newInstance.instanceId = bundle.nextInstanceId++;

    YAML::Node node;
    std::string hash;
    if (bundle.isModified) {
        node = encodeEntityBundleNode(filepath);
        hash = SHA1::hash(YAML::Dump(node));
    } else {
        try {
            const fs::path file = getProjectPath() / filepath;
            const auto time = fs::last_write_time(file);
            if (!bundle.source || bundle.source->time != time) {
                const YAML::Node fileNode = TextEncoding::loadYamlFile(file);
                bundle.registry->clear();
                bundle.registryEntities.clear();
                Stream::decodeEntitySelection(fileNode, bundle.registry.get(), &bundle.registryEntities);
                removeMissingModelNodes(bundle);
                bundle.source = EntityBundle::Source{fileNode, SHA1::hash(YAML::Dump(fileNode)), time};
            }
        } catch (const std::exception& e) {
            Out::error("Failed to load entity bundle file: %s", e.what());
            return {};
        }
        // the ids change below
        node = YAML::Clone(bundle.source->node);
        hash = bundle.source->hash;
    }
    sceneProject->bundleHashes[filepath.generic_string()] = hash;

    Scene* scene = sceneProject->scene;

    // new ids as in an export: a script may have destroyed whose they were
    if (sceneProject->playState != ScenePlayState::STOPPED) {
        node = clearEntitiesNode(node);
    } else if (bundleMembers && bundleMembers.IsSequence()) {
        Stream::applyBundleMembers(node, bundleMembers);
    }

    // Decode bundle entities into the scene
    std::vector<Entity> newEntities = Stream::decodeEntitySelection(node, scene, entities);

    // Reparent top-level transformed bundle entities under root
    bool hasTopLevelTransform = scene->getSignature(rootEntity).test(scene->getComponentId<Transform>());
    if (hasTopLevelTransform) {
        std::vector<Entity> sceneTopLevelEntities = getTopLevelEntities(scene, newEntities);
        for (Entity topLevelEntity : sceneTopLevelEntities) {
            if (scene->findComponent<Transform>(topLevelEntity)) {
                scene->addEntityChild(rootEntity, topLevelEntity, false);
            }
        }
    }

    newInstance.rootEntity = rootEntity;

    std::vector<Entity> regEntities = bundle.registryEntities;
    if (newEntities.size() == regEntities.size()) {
        std::unordered_map<Entity, Entity> registryToLocal;
        for (size_t i = 0; i < newEntities.size(); i++) {
            newInstance.members.push_back({newEntities[i], regEntities[i]});
            registryToLocal[regEntities[i]] = newEntities[i];
        }
        remapEntityProperties(scene, newEntities, registryToLocal);
    } else {
        Out::error("importEntityBundle(%s): entity count mismatch: newEntities=%zu, regEntities=%zu",
            filepath.string().c_str(), newEntities.size(), regEntities.size());
        // Without a member mapping every ref would keep a registry ID; store None
        // rather than letting it resolve to an arbitrary entity in this scene
        remapEntityProperties(scene, newEntities, {});
    }

    // Remove decoded children of nested bundle roots
    // (they will be recreated by the recursive import below)
    std::unordered_set<Entity> nestedBundleRoots;
    for (Entity ent : newEntities) {
        if (scene->findComponent<BundleComponent>(ent)) {
            nestedBundleRoots.insert(ent);
        }
    }
    if (!nestedBundleRoots.empty()) {
        std::unordered_set<Entity> entitiesToRemove;
        for (Entity ent : newEntities) {
            if (nestedBundleRoots.count(ent)) continue;
            Transform* tf = scene->findComponent<Transform>(ent);
            if (!tf) continue;
            Entity ancestor = tf->parent;
            while (ancestor != NULL_ENTITY) {
                if (nestedBundleRoots.count(ancestor)) {
                    entitiesToRemove.insert(ent);
                    break;
                }
                Transform* parentTf = scene->findComponent<Transform>(ancestor);
                ancestor = parentTf ? parentTf->parent : NULL_ENTITY;
            }
        }
        for (Entity ent : entitiesToRemove) {
            scene->destroyEntity(ent);
            if (entities) {
                entities->erase(std::remove(entities->begin(), entities->end(), ent), entities->end());
            }
        }
        newEntities.erase(
            std::remove_if(newEntities.begin(), newEntities.end(),
                [&entitiesToRemove](Entity e) { return entitiesToRemove.count(e); }),
            newEntities.end());
        newInstance.members.erase(
            std::remove_if(newInstance.members.begin(), newInstance.members.end(),
                [&entitiesToRemove](const EntityBundle::EntityMember& m) { return entitiesToRemove.count(m.localEntity); }),
            newInstance.members.end());
    }

    // Collect nested overrides/localEntities (entries with bundlePath)
    std::map<std::string, YAML::Node> nestedOverridesMap;
    std::map<std::string, YAML::Node> nestedLocalEntitiesMap;

    if (bundleOverrides && bundleOverrides.IsSequence()) {
        for (const auto& entry : bundleOverrides) {
            if (entry["bundlePath"]) {
                std::string bp = entry["bundlePath"].as<std::string>();
                if (entry["bundleRootRegistryEntity"]) {
                    bp += "_" + std::to_string(entry["bundleRootRegistryEntity"].as<Entity>());
                }
                YAML::Node cleanEntry;
                cleanEntry["registryEntity"] = entry["registryEntity"];
                if (entry["components"]) cleanEntry["components"] = entry["components"];
                nestedOverridesMap[bp].push_back(cleanEntry);
            }
        }
    }

    if (bundleLocalEntities && bundleLocalEntities.IsSequence()) {
        for (const auto& entry : bundleLocalEntities) {
            if (entry["bundlePath"]) {
                std::string bp = entry["bundlePath"].as<std::string>();
                if (entry["bundleRootRegistryEntity"]) {
                    bp += "_" + std::to_string(entry["bundleRootRegistryEntity"].as<Entity>());
                }
                YAML::Node cleanEntry = YAML::Clone(entry);
                cleanEntry.remove("bundlePath");
                cleanEntry.remove("bundleRootRegistryEntity");
                nestedLocalEntitiesMap[bp].push_back(cleanEntry);
            }
        }
    }

    // Apply component overrides keyed by registryEntity (skip nested entries)
    if (bundleOverrides && bundleOverrides.IsSequence()) {
        for (const auto& entry : bundleOverrides) {
            if (entry["bundlePath"]) continue;
            if (!entry["registryEntity"]) continue;
            Entity regEntity = entry["registryEntity"].as<Entity>();

            // Find the local entity for this registryEntity
            Entity localEntity = NULL_ENTITY;
            for (const auto& member : newInstance.members) {
                if (member.registryEntity == regEntity) {
                    localEntity = member.localEntity;
                    break;
                }
            }
            if (localEntity == NULL_ENTITY) continue;

            if (entry["components"]) {
                // Save parent before decoding so Transform overrides don't reparent
                Transform* existingTf = scene->findComponent<Transform>(localEntity);
                Entity savedParent = existingTf ? existingTf->parent : NULL_ENTITY;

                Stream::decodeComponents(localEntity, savedParent, scene, entry["components"]);

                // Track which components are overridden
                ComponentMask overrideMask;
                for (auto compIt = entry["components"].begin(); compIt != entry["components"].end(); ++compIt) {
                    ComponentType compType = Catalog::getComponentType(compIt->first.as<std::string>());
                    overrideMask |= Catalog::componentTypeToMask(compType);
                }
                newInstance.overrides[localEntity] = overrideMask;
            }
        }
    }

    std::vector<Entity> allResult = newEntities;

    // Recursively import nested bundles
    for (Entity ent : newEntities) {
        BundleComponent* bundleComp = scene->findComponent<BundleComponent>(ent);
        if (bundleComp && !bundleComp->path.empty()) {
            // Find the registry entity for this nested bundle root in the parent bundle
            Entity nestedRegEntity = NULL_ENTITY;
            for (const auto& member : newInstance.members) {
                if (member.localEntity == ent) {
                    nestedRegEntity = member.registryEntity;
                    break;
                }
            }

            std::string nestedKey = bundleComp->path;
            if (nestedRegEntity != NULL_ENTITY) {
                nestedKey += "_" + std::to_string(nestedRegEntity);
            }

            YAML::Node nestedOvr, nestedLoc;
            auto ovrIt = nestedOverridesMap.find(nestedKey);
            if (ovrIt != nestedOverridesMap.end()) nestedOvr = ovrIt->second;
            auto locIt = nestedLocalEntitiesMap.find(nestedKey);
            if (locIt != nestedLocalEntitiesMap.end()) nestedLoc = locIt->second;
            YAML::Node nestedMembers;
            if (nestedRegEntity != NULL_ENTITY && bundleMembers && bundleMembers.IsSequence()) {
                for (const auto& entry : bundleMembers) {
                    if (entry["bundleMembers"] && entry["registryEntity"].as<Entity>(NULL_ENTITY) == nestedRegEntity) {
                        nestedMembers = entry["bundleMembers"];
                        break;
                    }
                }
            }
            std::vector<Entity> nestedEntities = importEntityBundle(sceneProject, entities, bundleComp->path, ent, false, nestedOvr, nestedLoc, nestedMembers, entityRemap);
            allResult.insert(allResult.end(), nestedEntities.begin(), nestedEntities.end());
        }
    }

    // Create scene-specific local entities (skip nested entries)
    if (bundleLocalEntities && bundleLocalEntities.IsSequence()) {
        for (const auto& localEntNode : bundleLocalEntities) {
            if (localEntNode["bundlePath"]) continue;
            Entity parentRegEntity = NULL_ENTITY;
            size_t childIndex = 0;
            if (localEntNode["parentRegistryEntity"]) {
                parentRegEntity = localEntNode["parentRegistryEntity"].as<Entity>();
            }
            if (localEntNode["childIndex"]) {
                childIndex = localEntNode["childIndex"].as<size_t>();
            }

            // Find the parent local entity (or use bundle root)
            Entity parentEntity = rootEntity;
            if (parentRegEntity != NULL_ENTITY) {
                for (const auto& member : newInstance.members) {
                    if (member.registryEntity == parentRegEntity) {
                        parentEntity = member.localEntity;
                        break;
                    }
                }
            }

            std::vector<Entity> decoded = Stream::decodeEntity(localEntNode, scene, entities, this, sceneProject,
                parentEntity, true, false, entityRemap);
            if (!decoded.empty()) {
                Entity localEntity = decoded[0];
                scene->addEntityChild(parentEntity, localEntity, true);

                // childIndex counts the direct children, and the new entity is the last of them
                if (scene->findComponent<Transform>(localEntity) && scene->findComponent<Transform>(parentEntity)) {
                    auto transforms = scene->getComponentArray<Transform>();
                    size_t targetIndex = transforms->getIndex(parentEntity) + 1;
                    for (size_t i = 0; i < childIndex && transforms->getEntity(targetIndex) != localEntity; i++) {
                        targetIndex = scene->findBranchLastIndex(transforms->getEntity(targetIndex)) + 1;
                    }
                    scene->moveChildToIndex(localEntity, targetIndex);
                }

                allResult.insert(allResult.end(), decoded.begin(), decoded.end());
            }
        }
    }

    bundle.instances[sceneProject->id].push_back(std::move(newInstance));

    updateSceneBundles(sceneProject);

    sceneProject->isModified = needSaveScene;

    return allResult;
}

void editor::Project::removeBundleInstanceTracking(uint32_t sceneId, Entity rootEntity) {
    removeBundleInstanceTracking(getScene(sceneId), rootEntity);
}

// a Play copy has the id of the scene it copies
void editor::Project::removeBundleInstanceTracking(SceneProject* sceneProject, Entity rootEntity) {
    if (!sceneProject || !sceneProject->scene) {
        return;
    }

    const uint32_t sceneId = sceneProject->id;
    Scene* scene = sceneProject->scene;
    std::unordered_set<Entity> visitedEntities;
    auto removeBundleInstance = [&](auto&& self, Entity entity) -> void {
        if (entity == NULL_ENTITY || !scene->isEntityCreated(entity) ||
            !visitedEntities.insert(entity).second) {
            return;
        }

        const BundleComponent* component = scene->findComponent<BundleComponent>(entity);
        EntityBundle* nestedBundle = component ? getEntityBundle(component->path) : nullptr;
        if (!nestedBundle) {
            return;
        }

        std::vector<Entity> nestedMembers;
        auto sceneIt = nestedBundle->instances.find(sceneId);
        if (sceneIt != nestedBundle->instances.end()) {
            auto instance = std::find_if(sceneIt->second.begin(), sceneIt->second.end(),
                [entity](const EntityBundle::Instance& candidate) {
                    return candidate.rootEntity == entity;
                });
            if (instance != sceneIt->second.end()) {
                nestedMembers.reserve(instance->members.size());
                for (const EntityBundle::EntityMember& member : instance->members) {
                    nestedMembers.push_back(member.localEntity);
                }
            }
        }

        for (Entity member : nestedMembers) {
            self(self, member);
        }

        sceneIt = nestedBundle->instances.find(sceneId);
        if (sceneIt != nestedBundle->instances.end()) {
            auto& instances = sceneIt->second;
            instances.erase(std::remove_if(instances.begin(), instances.end(),
                [entity](const EntityBundle::Instance& candidate) {
                    return candidate.rootEntity == entity;
                }), instances.end());
            if (instances.empty()) {
                nestedBundle->instances.erase(sceneIt);
            }
        }
    };

    removeBundleInstance(removeBundleInstance, rootEntity);

    updateSceneBundles(sceneProject);
}

bool editor::Project::unimportEntityBundle(uint32_t sceneId, const std::filesystem::path& filepath, Entity rootEntity, const std::vector<Entity>& memberEntities) {
    return unimportEntityBundle(getScene(sceneId), filepath, rootEntity, memberEntities);
}

// a Play copy has the id of the scene it copies
bool editor::Project::unimportEntityBundle(SceneProject* sceneProject, const std::filesystem::path& filepath, Entity rootEntity, const std::vector<Entity>& memberEntities, bool keepRoot) {
    if (!sceneProject || !sceneProject->scene) {
        return false;
    }

    const uint32_t sceneId = sceneProject->id;
    Scene* scene = sceneProject->scene;

    // Collect all entities to destroy (members + local entities that are children of root/members)
    std::unordered_set<Entity> memberSet(memberEntities.begin(), memberEntities.end());
    // a kept root keeps the children its scene gave it
    if (!keepRoot) {
        memberSet.insert(rootEntity);
    }
    std::vector<Entity> allEntitiesToDestroy;

    // Gather non-member children (local entities) from Transform hierarchy
    auto transforms = scene->getComponentArray<Transform>();
    for (size_t i = 0; i < transforms->size(); i++) {
        Entity ent = transforms->getEntity(i);
        if (memberSet.count(ent)) continue;
        // Walk up parent chain to see if this entity is a descendant of the root or a member
        Transform& tf = transforms->getComponentFromIndex(i);
        Entity ancestor = tf.parent;
        while (ancestor != NULL_ENTITY) {
            if (memberSet.count(ancestor)) {
                allEntitiesToDestroy.push_back(ent);
                break;
            }
            Transform* parentTf = scene->findComponent<Transform>(ancestor);
            ancestor = parentTf ? parentTf->parent : NULL_ENTITY;
        }
    }

    // Drop bundle metadata recursively before any corresponding scene entity disappears.
    // The additional flat pass covers nested bundle roots stored as scene-local children
    // rather than members of their containing bundle.
    removeBundleInstanceTracking(sceneProject, rootEntity);
    if (EntityBundle* rootBundle = getEntityBundle(filepath)) {
        auto sceneIt = rootBundle->instances.find(sceneId);
        if (sceneIt != rootBundle->instances.end()) {
            auto& instances = sceneIt->second;
            instances.erase(std::remove_if(instances.begin(), instances.end(),
                [rootEntity](const EntityBundle::Instance& instance) {
                    return instance.rootEntity == rootEntity;
                }), instances.end());
            if (instances.empty()) {
                rootBundle->instances.erase(sceneIt);
            }
        }
    }
    for (Entity entity : memberEntities) {
        removeBundleInstanceTracking(sceneProject, entity);
    }
    for (Entity entity : allEntitiesToDestroy) {
        removeBundleInstanceTracking(sceneProject, entity);
    }

    // Destroy local entities first (they may reference members as parents)
    DeleteEntityCmd::destroyEntities(scene, allEntitiesToDestroy,
        sceneProject->entities, this, sceneId);

    // Destroy all imported member entities
    DeleteEntityCmd::destroyEntities(scene, memberEntities,
        sceneProject->entities, this, sceneId);

    // Destroy root entity
    if (!keepRoot && rootEntity != NULL_ENTITY && scene->isEntityCreated(rootEntity)) {
        DeleteEntityCmd::destroyEntity(scene, rootEntity, sceneProject->entities, this, sceneId);
    }

    updateSceneBundles(sceneProject);

    sceneProject->isModified = true;

    return true;
}

bool editor::Project::addEntityToBundle(uint32_t sceneId, const std::vector<Entity>& entities, Entity parent, bool createItself){
    const Entity entity = entities.front();
    SceneProject* sceneProject = getScene(sceneId);
    if (!sceneProject){
        return false;
    }

    Scene* scene = sceneProject->scene;

    // Find which bundle the parent belongs to
    // First check if parent is a bundle root (for explicit "Insert to Bundle" targeting)
    fs::path filepath;
    for (const auto& [bundlePath, bundle] : entityBundles) {
        auto sceneIt = bundle.instances.find(sceneId);
        if (sceneIt == bundle.instances.end()) continue;
        for (const auto& instance : sceneIt->second) {
            if (instance.rootEntity == parent) {
                filepath = bundlePath;
                break;
            }
        }
        if (!filepath.empty()) break;
    }
    // Fall back to general lookup if parent is not a root
    if (filepath.empty()) {
        filepath = findEntityBundlePathFor(sceneId, parent);
    }
    if (filepath.empty()) {
        Out::error("Entity parent %u in scene %u is not part of any entity bundle", parent, sceneId);
        return false;
    }

    EntityBundle* bundle = getEntityBundle(filepath);
    if (!bundle) {
        return false;
    }
    uint32_t instanceId = bundle->getInstanceId(sceneId, parent);
    if (instanceId == 0) {
        Out::error("Failed to find instance for parent entity %u in scene %u", parent, sceneId);
        return false;
    }

    // Every instance gets the entity, so none can be inside one of its bundles
    const std::unordered_set<std::string> branchBundles = withNestedBundles(ProjectUtils::getBranchBundles(scene, entity));
    for (const auto& [otherSceneId, sceneInstances] : bundle->instances) {
        SceneProject* otherScene = getScene(otherSceneId);
        if (!otherScene || !otherScene->scene) {
            continue;
        }
        for (const EntityBundle::Instance& instance : sceneInstances) {
            if (isInsideBundle(otherSceneId, instance.rootEntity, branchBundles)) {
                Out::error("Cannot add entity %u to '%s': a bundle cannot be inside another instance of itself", entity, filepath.string().c_str());
                return false;
            }
        }
    }

    Entity registryParent = bundle->getRegistryEntity(sceneId, parent);
    // parent could be the bundle root (no registryEntity)
    // In that case the entity will be a top-level member under root

    // Encode the entity (preserve original for entity ID collection)
    YAML::Node nodeOriginal = Stream::encodeEntitySelection(entities, scene, nullptr, sceneProject);
    YAML::Node nodeRegData = clearEntitiesNode(YAML::Clone(nodeOriginal));

    // Don't add nested bundle children to parent bundle's registry
    bool isNestedBundle = scene->findComponent<BundleComponent>(entity) != nullptr;
    if (isNestedBundle) {
        nodeRegData.remove("children");
    }

    // Decode into registry
    std::vector<Entity> regEntities = Stream::decodeEntitySelection(nodeRegData, bundle->registry.get(), &bundle->registryEntities);
    if (regEntities.empty()) {
        Out::error("Failed to decode entity into bundle registry");
        return false;
    }

    bool hasTransform = scene->getSignature(entity).test(scene->getComponentId<Transform>());
    Entity previousRegistryEntity = NULL_ENTITY;
    auto regEntityIt = std::find(bundle->registryEntities.begin(), bundle->registryEntities.end(), regEntities[0]);
    if (regEntityIt != bundle->registryEntities.begin() && regEntityIt != bundle->registryEntities.end()) {
        previousRegistryEntity = *std::prev(regEntityIt);
    }

    // Position in registry if parent has a registry entity
    if (registryParent != NULL_ENTITY) {
        ProjectUtils::moveEntityOrderByTransform(bundle->registry.get(), bundle->registryEntities, regEntities[0], registryParent);
    }

    // Remap the newly decoded registry entities: references to an existing member or
    // to the new subtree translate to registry IDs; anything outside the bundle is
    // cleared to None so a scene-local ID never leaks into the shared registry.
    {
        std::unordered_map<Entity, Entity> localToRegistry;
        if (const EntityBundle::Instance* srcInstance = bundle->getInstanceById(sceneId, instanceId)) {
            for (const auto& member : srcInstance->members) {
                localToRegistry[member.localEntity] = member.registryEntity;
            }
        }
        std::vector<Entity> srcBranch;
        ProjectUtils::collectEntities(nodeOriginal, srcBranch);
        if (srcBranch.size() == regEntities.size()) {
            for (size_t i = 0; i < regEntities.size(); i++) {
                localToRegistry[srcBranch[i]] = regEntities[i];
            }
        }
        remapEntityProperties(bundle->registry.get(), regEntities, localToRegistry);
    }

    // For each instance, add the entity as a new member
    for (auto& [otherSceneId, sceneInstances] : bundle->instances) {
        SceneProject* otherScene = getScene(otherSceneId);
        if (!otherScene || !otherScene->scene) {
            continue;
        }

        for (auto& instance : sceneInstances) {
            std::vector<Entity> newOtherEntities;

            // Find the parent in this instance.
            Entity otherParent = instance.rootEntity;
            if (registryParent != NULL_ENTITY) {
                for (const auto& member : instance.members) {
                    if (member.registryEntity == registryParent) {
                        otherParent = member.localEntity;
                        break;
                    }
                }
            }

            if ((otherSceneId != sceneId) || (instance.instanceId != instanceId) || createItself) {

                YAML::Node nodeData = Stream::encodeEntitySelection(getTopLevelEntities(bundle->registry.get(), regEntities), bundle->registry.get());
                newOtherEntities = Stream::decodeEntitySelection(nodeData, otherScene->scene, &otherScene->entities);
                if (hasTransform && !newOtherEntities.empty()) {
                    ProjectUtils::moveEntityOrderByTransform(otherScene->scene, otherScene->entities, newOtherEntities[0], otherParent);
                }

                // For nested bundles, import the bundle contents for this instance too
                if (isNestedBundle && !newOtherEntities.empty()) {
                    BundleComponent* bc = otherScene->scene->findComponent<BundleComponent>(newOtherEntities[0]);
                    if (bc) {
                        importEntityBundle(otherScene, &otherScene->entities, bc->path, newOtherEntities[0], false);
                    }
                }
            } else {
                // Current instance: collect the existing entity IDs and reparent under the bundle.
                if (isNestedBundle) {
                    newOtherEntities.push_back(entity);
                } else {
                    ProjectUtils::collectEntities(nodeOriginal, newOtherEntities);
                }

                if (hasTransform && !newOtherEntities.empty()) {
                    ProjectUtils::moveEntityOrderByTransform(otherScene->scene, otherScene->entities, newOtherEntities[0], otherParent);
                }
            }

            if (!hasTransform && !newOtherEntities.empty()) {
                Entity orderAnchor = instance.rootEntity;
                if (previousRegistryEntity != NULL_ENTITY) {
                    Entity previousLocalEntity = bundle->getLocalEntity(otherSceneId, instance.instanceId, previousRegistryEntity);
                    if (previousLocalEntity != NULL_ENTITY) {
                        orderAnchor = previousLocalEntity;
                    }
                }

                if (orderAnchor != NULL_ENTITY && orderAnchor != newOtherEntities[0]) {
                    Entity oldParent = NULL_ENTITY;
                    size_t oldIndex = 0;
                    bool hasTransform = false;
                    ProjectUtils::moveEntityOrderByTarget(otherScene->scene, otherScene->entities, newOtherEntities[0], orderAnchor, InsertionType::AFTER, oldParent, oldIndex, hasTransform);
                }
            }

            // Add members mapping
            if (regEntities.size() == newOtherEntities.size()) {
                for (size_t e = 0; e < newOtherEntities.size(); e++) {
                    instance.members.push_back({newOtherEntities[e], regEntities[e]});
                }

                if ((otherSceneId != sceneId) || (instance.instanceId != instanceId) || createItself) {
                    // Freshly decoded from the registry: translate registry IDs to this
                    // instance's local IDs (references outside the bundle stay None).
                    std::unordered_map<Entity, Entity> registryToLocal;
                    for (const auto& member : instance.members) {
                        registryToLocal[member.registryEntity] = member.localEntity;
                    }
                    remapEntityProperties(otherScene->scene, newOtherEntities, registryToLocal);
                } else {
                    // Current instance kept its original scene references; persist any
                    // that point outside the bundle by overriding those components.
                    overrideExternalRefComponents(otherScene->scene, instance);
                }
            }

            otherScene->isModified = true;
        }
    }

    bundle->isModified = true;

    return true;
}

bool editor::Project::addEntityToBundle(uint32_t sceneId, const NodeRecovery& recoveryData, Entity parent,
        bool createItself, std::unordered_map<Entity, Entity>* entityRemap, std::vector<Entity>* restoredEntities){
    fs::path filepath = findEntityBundlePathFor(sceneId, parent);
    if (filepath.empty()) {
        Out::error("Entity parent %u in scene %u is not part of any entity bundle", parent, sceneId);
        return false;
    }

    EntityBundle* bundle = getEntityBundle(filepath);
    if (!bundle) {
        return false;
    }
    bool wasBundleModified = bundle->isModified;
    bool deferSourceRemap = entityRemap && restoredEntities;

    Entity registryParent = bundle->getRegistryEntity(sceneId, parent);

    // Recover registry data
    std::string recoveryDefKey = std::to_string(NULL_PROJECT_SCENE);
    YAML::Node nodeRegData;
    size_t regTransformIndex = 0;
    if (auto recoveryIt = recoveryData.find(recoveryDefKey); recoveryIt != recoveryData.end()) {
        nodeRegData = recoveryIt->second.node;
        regTransformIndex = recoveryIt->second.transformIndex;
    }

    if (!nodeRegData) {
        Out::error("No registry data in recovery for addEntityToBundle");
        return false;
    }

    std::unordered_map<Entity, Entity> recoveredRegistryIds;
    std::vector<Entity> regEntities = Stream::decodeEntity(nodeRegData, bundle->registry.get(),
        &bundle->registryEntities, nullptr, nullptr, NULL_ENTITY, true, false, &recoveredRegistryIds);
    if (regEntities.empty()) {
        Out::error("Could not recover registry data for entity bundle");
        return false;
    }
    remapEntityProperties(bundle->registry.get(), bundle->registryEntities, recoveredRegistryIds, false);
    bool regHasTransform = bundle->registry->getSignature(regEntities[0]).test(bundle->registry->getComponentId<Transform>());
    ProjectUtils::moveEntityOrderByIndex(bundle->registry.get(), bundle->registryEntities, regEntities[0], registryParent, regTransformIndex, regHasTransform);
    uint32_t sourceInstanceId = bundle->getInstanceId(sceneId, parent);

    struct InstanceRecoveryTarget {
        uint32_t sceneId = NULL_PROJECT_SCENE;
        uint32_t instanceId = 0;
        Entity rootEntity = NULL_ENTITY;
    };

    std::vector<InstanceRecoveryTarget> recoveryTargets;
    for (const auto& [otherSceneId, sceneInstances] : bundle->instances) {
        for (const EntityBundle::Instance& instance : sceneInstances) {
            recoveryTargets.push_back({otherSceneId, instance.instanceId, instance.rootEntity});
        }
    }

    struct PendingInstanceRecovery {
        uint32_t sceneId = NULL_PROJECT_SCENE;
        uint32_t instanceId = 0;
        const NodeRecoveryEntry* recoveredEntry = nullptr;
        std::vector<Entity> entities;
        std::vector<EntityBundle::EntityMember> members;
        std::unordered_map<Entity, Entity> localRemap;
        Entity parent = NULL_ENTITY;
        size_t transformIndex = 0;
        bool decodeBranch = false;
    };

    std::vector<PendingInstanceRecovery> pendingRecoveries;
    std::map<uint32_t, bool> sceneModifiedStates;
    std::map<uint32_t, std::vector<Entity>> referenceEntitiesByScene;
    bool validRecovery = true;

    // Decode every instance first. Membership and override metadata are committed only after
    // all exact saved pairs have resolved, so a failed nested import can be rolled back cleanly.
    const std::unordered_set<Entity> recoveredRegistryEntities(regEntities.begin(), regEntities.end());
    for (const InstanceRecoveryTarget& target : recoveryTargets) {
        SceneProject* otherScene = getScene(target.sceneId);
        if (!otherScene || !otherScene->scene) {
            continue;
        }
        sceneModifiedStates.emplace(target.sceneId, otherScene->isModified);
        if (!deferSourceRemap || target.sceneId != sceneId) {
            referenceEntitiesByScene.try_emplace(target.sceneId, otherScene->entities);
        }

        EntityBundle::Instance* instance = bundle->getInstanceById(target.sceneId, target.instanceId);
        if (!instance) {
            validRecovery = false;
            break;
        }

        std::string recoveryKey = std::to_string(target.sceneId) + "_" + std::to_string(target.rootEntity);
        YAML::Node nodeData;
        size_t transformIndex = 0;
        const NodeRecoveryEntry* recoveredEntry = nullptr;

        auto recoveryIt = recoveryData.find(recoveryKey);
        if (recoveryIt != recoveryData.end()) {
            recoveredEntry = &recoveryIt->second;
            nodeData = recoveredEntry->node;
            transformIndex = recoveredEntry->transformIndex;
        } else {
            nodeData = Stream::encodeEntity(regEntities[0], bundle->registry.get());
        }

        // Resolve everything needed from the instance before decoding. A malformed circular
        // bundle can recursively append another instance of this bundle and reallocate its
        // instance vector, so no iterator, reference, or pointer may survive the decode.
        Entity otherParent = instance->rootEntity;
        if (registryParent != NULL_ENTITY) {
            for (const auto& member : instance->members) {
                if (member.registryEntity == registryParent) {
                    otherParent = member.localEntity;
                    break;
                }
            }
        }

        std::vector<Entity> newOtherEntities;
        bool isSourceInstance = target.sceneId == sceneId && target.instanceId == sourceInstanceId;

        bool decodeBranch = !isSourceInstance || createItself;
        std::unordered_map<Entity, Entity> recoveredLocalIds;
        if (decodeBranch) {
            newOtherEntities = Stream::decodeEntity(nodeData, otherScene->scene,
                &otherScene->entities, this, otherScene, NULL_ENTITY, true, false, &recoveredLocalIds);
        } else {
            ProjectUtils::collectEntities(nodeData, newOtherEntities);
        }

        const std::unordered_set<Entity> branchEntities(newOtherEntities.begin(), newOtherEntities.end());
        bool nestedBundlesMapped = true;
        if (recoveredEntry) {
            for (const NestedBundleRecovery& savedBundle : recoveredEntry->nestedBundles) {
                Entity nestedRoot = savedBundle.rootEntity;
                if (auto rootRemap = recoveredLocalIds.find(nestedRoot); rootRemap != recoveredLocalIds.end()) {
                    nestedRoot = rootRemap->second;
                }

                EntityBundle* nestedBundle = getEntityBundle(savedBundle.path);
                const EntityBundle::Instance* nestedInstance = nestedBundle ?
                    nestedBundle->getInstance(target.sceneId, nestedRoot) : nullptr;
                if (!nestedInstance || nestedInstance->rootEntity != nestedRoot ||
                    !otherScene->scene->isEntityCreated(nestedRoot) ||
                    (decodeBranch && !branchEntities.count(nestedRoot))) {
                    nestedBundlesMapped = false;
                    break;
                }

                for (const EntityBundle::EntityMember& savedMember : savedBundle.members) {
                    Entity registryEntity = savedMember.registryEntity;
                    if (nestedBundle == bundle) {
                        if (auto registryRemap = recoveredRegistryIds.find(registryEntity);
                            registryRemap != recoveredRegistryIds.end()) {
                            registryEntity = registryRemap->second;
                        }
                    }

                    auto restoredMember = std::find_if(nestedInstance->members.begin(), nestedInstance->members.end(),
                        [&](const EntityBundle::EntityMember& member) {
                            return member.registryEntity == registryEntity;
                        });
                    if (restoredMember == nestedInstance->members.end() ||
                        !otherScene->scene->isEntityCreated(restoredMember->localEntity) ||
                        (decodeBranch && !branchEntities.count(restoredMember->localEntity))) {
                        nestedBundlesMapped = false;
                        break;
                    }
                    if (restoredMember->localEntity != savedMember.localEntity) {
                        recoveredLocalIds[savedMember.localEntity] = restoredMember->localEntity;
                    }
                }
                if (!nestedBundlesMapped) {
                    break;
                }
            }
        }

        std::vector<EntityBundle::EntityMember> membersToRestore;
        if (recoveredEntry && !recoveredEntry->members.empty()) {
            membersToRestore.reserve(recoveredEntry->members.size());
            for (const EntityBundle::EntityMember& saved : recoveredEntry->members) {
                Entity localEntity = saved.localEntity;
                auto localRemap = recoveredLocalIds.find(localEntity);
                if (localRemap != recoveredLocalIds.end()) {
                    localEntity = localRemap->second;
                }

                Entity registryEntity = saved.registryEntity;
                auto registryRemap = recoveredRegistryIds.find(registryEntity);
                if (registryRemap != recoveredRegistryIds.end()) {
                    registryEntity = registryRemap->second;
                }

                if (branchEntities.count(localEntity) && recoveredRegistryEntities.count(registryEntity) &&
                    otherScene->scene->isEntityCreated(localEntity) &&
                    bundle->registry->isEntityCreated(registryEntity)) {
                    membersToRestore.push_back({localEntity, registryEntity});
                }
            }
        } else if (regEntities.size() == newOtherEntities.size()) {
            for (size_t i = 0; i < regEntities.size(); ++i) {
                membersToRestore.push_back({newOtherEntities[i], regEntities[i]});
            }
        }

        bool canPairMembers = nestedBundlesMapped && (recoveredEntry && !recoveredEntry->members.empty() ?
            membersToRestore.size() == recoveredEntry->members.size() :
            membersToRestore.size() == regEntities.size());
        pendingRecoveries.push_back({target.sceneId, target.instanceId, recoveredEntry,
            std::move(newOtherEntities), std::move(membersToRestore),
            std::move(recoveredLocalIds), otherParent, transformIndex,
            decodeBranch});
        if (!canPairMembers) {
            validRecovery = false;
            break;
        }
    }

    if (validRecovery) {
        validRecovery = std::all_of(pendingRecoveries.begin(), pendingRecoveries.end(),
            [&](const PendingInstanceRecovery& pending) {
                return bundle->getInstanceById(pending.sceneId, pending.instanceId) != nullptr;
            });
    }

    if (!validRecovery) {
        for (PendingInstanceRecovery& pending : pendingRecoveries) {
            if (!pending.decodeBranch) {
                continue;
            }
            SceneProject* pendingScene = getScene(pending.sceneId);
            if (!pendingScene || !pendingScene->scene) {
                continue;
            }
            for (Entity entity : pending.entities) {
                removeBundleInstanceTracking(pending.sceneId, entity);
                if (!pendingScene->scene->isEntityCreated(entity)) {
                    continue;
                }
                if (ActionComponent* action = pendingScene->scene->findComponent<ActionComponent>(entity)) {
                    action->ownedTarget = false;
                }
                if (AnimationComponent* animation = pendingScene->scene->findComponent<AnimationComponent>(entity)) {
                    animation->ownedActions = false;
                }
            }
            DeleteEntityCmd::destroyEntities(pendingScene->scene, pending.entities,
                pendingScene->entities, this, pending.sceneId);
        }

        std::unordered_map<Entity, Entity> reverseRegistryRemap;
        for (const auto& [oldEntity, newEntity] : recoveredRegistryIds) {
            reverseRegistryRemap[newEntity] = oldEntity;
        }
        remapEntityProperties(bundle->registry.get(), bundle->registryEntities,
            reverseRegistryRemap, false);
        DeleteEntityCmd::destroyEntities(bundle->registry.get(), regEntities, bundle->registryEntities);
        for (const auto& [otherSceneId, modified] : sceneModifiedStates) {
            if (SceneProject* otherScene = getScene(otherSceneId)) {
                otherScene->isModified = modified;
            }
        }
        bundle->isModified = wasBundleModified;
        Out::error("Could not pair recovered entity bundle members");
        return false;
    }

    std::map<uint32_t, std::unordered_map<Entity, Entity>> sceneEntityRemaps;
    for (PendingInstanceRecovery& pending : pendingRecoveries) {
        SceneProject* pendingScene = getScene(pending.sceneId);
        EntityBundle::Instance* instance = bundle->getInstanceById(pending.sceneId, pending.instanceId);
        if (!pendingScene || !pendingScene->scene || !instance) {
            continue;
        }
        Scene* otherScene = pendingScene->scene;

        if (!pending.entities.empty()) {
            bool hasTransform = otherScene->getSignature(pending.entities[0]).test(
                otherScene->getComponentId<Transform>());
            ProjectUtils::moveEntityOrderByIndex(otherScene, pendingScene->entities,
                pending.entities[0], pending.parent, pending.transformIndex, hasTransform);
        }

        instance->members.insert(instance->members.end(),
            pending.members.begin(), pending.members.end());

        if (entityRemap && pending.recoveredEntry && pending.sceneId == sceneId) {
            for (const auto& [oldEntity, newEntity] : pending.localRemap) {
                (*entityRemap)[oldEntity] = newEntity;
            }
        }
        if (pending.recoveredEntry) {
            for (const auto& [oldEntity, overrideMask] : pending.recoveredEntry->overrides) {
                Entity localEntity = oldEntity;
                auto localRemap = pending.localRemap.find(oldEntity);
                if (localRemap != pending.localRemap.end()) {
                    localEntity = localRemap->second;
                }
                if (otherScene->isEntityCreated(localEntity)) {
                    instance->overrides[localEntity] = overrideMask;
                }
            }
        }
        if (restoredEntities && pending.sceneId == sceneId) {
            restoredEntities->insert(restoredEntities->end(),
                pending.entities.begin(), pending.entities.end());
        }
        if (!deferSourceRemap || pending.sceneId != sceneId) {
            auto& referenceEntities = referenceEntitiesByScene[pending.sceneId];
            referenceEntities.insert(referenceEntities.end(), pending.entities.begin(), pending.entities.end());
        }

        if (pending.decodeBranch && !pending.recoveredEntry) {
            std::unordered_map<Entity, Entity> registryToLocal;
            for (const EntityBundle::EntityMember& member : instance->members) {
                registryToLocal[member.registryEntity] = member.localEntity;
            }
            remapEntityProperties(otherScene, pending.entities, registryToLocal);
        } else {
            if (pending.decodeBranch && !pending.localRemap.empty()) {
                auto& sceneRemap = sceneEntityRemaps[pending.sceneId];
                for (const auto& [oldEntity, newEntity] : pending.localRemap) {
                    sceneRemap[oldEntity] = newEntity;
                }
            }
            if (!pending.recoveredEntry) {
                overrideExternalRefComponents(otherScene, *instance);
            }
        }

        pendingScene->isModified = true;
    }

    for (const auto& [otherSceneId, entityMap] : sceneEntityRemaps) {
        if (deferSourceRemap && otherSceneId == sceneId) {
            continue;
        }
        SceneProject* otherScene = getScene(otherSceneId);
        auto references = referenceEntitiesByScene.find(otherSceneId);
        if (!otherScene || !otherScene->scene || references == referenceEntitiesByScene.end()) {
            continue;
        }
        std::vector<Entity> liveReferences;
        std::unordered_set<Entity> seenReferences;
        for (Entity entity : references->second) {
            if (otherScene->scene->isEntityCreated(entity) && seenReferences.insert(entity).second) {
                liveReferences.push_back(entity);
            }
        }
        remapEntityProperties(otherScene->scene, liveReferences, entityMap, false);
    }

    // textures of other members show a camera that came back
    if (std::any_of(regEntities.begin(), regEntities.end(), [&](Entity entity) { return bundle->registry->findComponent<CameraComponent>(entity); })) {
        for (const auto& [otherSceneId, modified] : sceneModifiedStates) {
            SceneProject* otherScene = getScene(otherSceneId);
            if (otherScene && otherScene->scene) {
                CameraTextureLink::resolve(otherScene->scene);
            }
        }
    }

    bundle->isModified = true;

    return true;
}

editor::NodeRecovery editor::Project::removeEntityFromBundle(uint32_t sceneId, Entity entity, bool destroyItself) {
    fs::path filepath = findEntityBundlePathFor(sceneId, entity);
    if (filepath.empty()) {
        Out::error("Entity %u in scene %u is not part of any entity bundle", entity, sceneId);
        return {};
    }

    EntityBundle* bundle = getEntityBundle(filepath);
    if (!bundle) {
        return {};
    }

    uint32_t instanceId = bundle->getInstanceId(sceneId, entity);

    SceneProject* sceneProject = getScene(sceneId);
    if (!sceneProject) {
        return {};
    }

    Entity registryEntity = bundle->getRegistryEntity(sceneId, entity);
    if (registryEntity == NULL_ENTITY) {
        Out::error("Failed to find registry entity for bundle entity %u in scene %u", entity, sceneId);
        return {};
    }

    YAML::Node regData = Stream::encodeEntity(registryEntity, bundle->registry.get(), nullptr, nullptr);

    size_t transformIndex = ProjectUtils::getEntityOrderIndex(bundle->registry.get(), bundle->registryEntities, registryEntity);
    NodeRecovery recovery;

    std::string recoveryDefKey = std::to_string(NULL_PROJECT_SCENE);
    recovery[recoveryDefKey] = {YAML::Clone(regData), transformIndex};

    // Registry entities behind members the engine cascade orphaned in the scene instances.
    // The shared registry has no systems and never cascades, so these are mirrored into the
    // registry removal below to keep the saved bundle definition consistent with the instances.
    std::unordered_set<Entity> cascadedRegistryEntities;

    // Process each scene that has instances
    for (auto& [otherSceneId, sceneInstances] : bundle->instances) {
        SceneProject* otherScene = getScene(otherSceneId);
        if (!otherScene || !otherScene->scene) {
            continue;
        }

        for (auto it = sceneInstances.rbegin(); it != sceneInstances.rend(); ++it) {
            auto& instance = *it;
            // Find the local entity for this registry entity in this instance
            Entity otherEntity = NULL_ENTITY;
            for (const auto& member : instance.members) {
                if (member.registryEntity == registryEntity) {
                    otherEntity = member.localEntity;
                    break;
                }
            }

            if (otherEntity == NULL_ENTITY) {
                continue;
            }

            const BundleComponent* nestedComponent = otherScene->scene->findComponent<BundleComponent>(otherEntity);
            const EntityBundle* nestedBundle = nestedComponent ? getEntityBundle(nestedComponent->path) : nullptr;
            const EntityBundle::Instance* nestedInstance = nestedBundle ?
                nestedBundle->getInstance(otherSceneId, otherEntity) : nullptr;
            bool isNestedBundleRoot = nestedInstance && nestedInstance->rootEntity == otherEntity;
            YAML::Node nodeExtend = Stream::encodeEntity(otherEntity, otherScene->scene,
                this, otherScene, !isNestedBundleRoot);

            std::vector<Entity> allEntities;
            ProjectUtils::collectEntities(nodeExtend, allEntities);

            // Project-aware snapshots keep nested bundle branches opaque. Expand their live
            // instance members and hierarchy here so the scene-side removal still destroys
            // the complete branch while recovery remains bundle-aware.
            std::unordered_set<Entity> collectedEntities(allEntities.begin(), allEntities.end());
            // Expansion records each imported root before appending its members, preserving
            // the parent-before-child order used to resolve deeper roots during recovery.
            std::vector<NestedBundleRecovery> nestedBundles;
            auto appendEntity = [&](Entity candidate) {
                if (candidate != NULL_ENTITY && otherScene->scene->isEntityCreated(candidate) &&
                    collectedEntities.insert(candidate).second) {
                    allEntities.push_back(candidate);
                }
            };
            auto transforms = otherScene->scene->getComponentArray<Transform>();
            for (size_t entityIndex = 0; entityIndex < allEntities.size(); ++entityIndex) {
                Entity branchEntity = allEntities[entityIndex];
                const BundleComponent* component = otherScene->scene->findComponent<BundleComponent>(branchEntity);
                const EntityBundle* childBundle = component ? getEntityBundle(component->path) : nullptr;
                const EntityBundle::Instance* childInstance = childBundle ?
                    childBundle->getInstance(otherSceneId, branchEntity) : nullptr;
                if (childInstance && childInstance->rootEntity == branchEntity) {
                    nestedBundles.push_back({component->path, branchEntity, childInstance->members});
                    for (const EntityBundle::EntityMember& member : childInstance->members) {
                        appendEntity(member.localEntity);
                    }
                }

                for (size_t transformIndex = 0; transformIndex < transforms->size(); ++transformIndex) {
                    if (transforms->getComponentFromIndex(transformIndex).parent == branchEntity) {
                        appendEntity(transforms->getEntity(transformIndex));
                    }
                }
            }

            transformIndex = ProjectUtils::getEntityOrderIndex(otherScene->scene, otherScene->entities, otherEntity);

            std::string recoveryKey = std::to_string(otherSceneId) + "_" + std::to_string(instance.rootEntity);
            NodeRecoveryEntry& recoveryEntry = recovery[recoveryKey];
            recoveryEntry = {nodeExtend, transformIndex};
            recoveryEntry.nestedBundles = std::move(nestedBundles);

            // Remove members from this instance
            for (const Entity& e : allEntities) {
                auto itRem = std::find_if(instance.members.begin(), instance.members.end(),
                    [e](const EntityBundle::EntityMember& member) {
                        return member.localEntity == e;
                    });
                if (itRem != instance.members.end()) {
                    recoveryEntry.members.push_back(*itRem);
                    instance.members.erase(itRem);
                }

                auto override = instance.overrides.find(e);
                if (override != instance.overrides.end()) {
                    recoveryEntry.overrides[e] = override->second;
                }
                instance.overrides.erase(e);
            }

            // Destroy entities in other instances (or in this one if destroyItself)
            if ((otherSceneId != sceneId) || (instance.instanceId != instanceId) || destroyItself) {
                // Remove nested-instance metadata and suppress authored ownership callbacks
                // before any component removal can cascade into a later entity in the branch.
                for (const Entity& entityToDestroy : allEntities) {
                    removeBundleInstanceTracking(otherSceneId, entityToDestroy);
                    if (ActionComponent* action = otherScene->scene->findComponent<ActionComponent>(entityToDestroy)) {
                        action->ownedTarget = false;
                    }
                    if (AnimationComponent* animation = otherScene->scene->findComponent<AnimationComponent>(entityToDestroy)) {
                        animation->ownedActions = false;
                    }
                }
                // DeleteEntityCmd captures ownership dependencies explicitly in the source
                // scene. Other instance overrides must not broaden that shared deletion.
                DeleteEntityCmd::destroyEntities(otherScene->scene, allEntities,
                    otherScene->entities, this, otherSceneId);
            }

            // A destroy above can cascade inside the engine and take other members of this
            // instance with it. Drop any such missing member (and its override entry) to keep
            // the bundle instance metadata in sync with the scene.
            for (auto memberIt = instance.members.begin(); memberIt != instance.members.end(); ) {
                if (!otherScene->scene->isEntityCreated(memberIt->localEntity)) {
                    if (destroyItself && memberIt->registryEntity != NULL_ENTITY) {
                        cascadedRegistryEntities.insert(memberIt->registryEntity);
                    }
                    instance.overrides.erase(memberIt->localEntity);
                    memberIt = instance.members.erase(memberIt);
                } else {
                    ++memberIt;
                }
            }

            otherScene->isModified = true;
        }

        sceneInstances.erase(
            std::remove_if(sceneInstances.begin(), sceneInstances.end(),
                [](const EntityBundle::Instance& inst) {
                    return inst.members.empty() && inst.rootEntity == NULL_ENTITY;
                }),
            sceneInstances.end()
        );
    }

    for (auto it = bundle->instances.begin(); it != bundle->instances.end(); ) {
        if (it->second.empty()) {
            it = bundle->instances.erase(it);
        } else {
            ++it;
        }
    }

    // Destroy from registry
    std::vector<Entity> registryEntitiesToRemove;
    ProjectUtils::collectEntities(regData, registryEntitiesToRemove);

    // Mirror scene-side system cascades into the shared definition. The registry has no
    // systems and therefore does not perform the equivalent cleanup on its own.
    for (Entity regEntity : cascadedRegistryEntities) {
        registryEntitiesToRemove.push_back(regEntity);
    }

    DeleteEntityCmd::destroyEntities(bundle->registry.get(), registryEntitiesToRemove,
        bundle->registryEntities);

    bundle->isModified = true;

    return recovery;
}

bool editor::Project::isEntityInBundle(uint32_t sceneId, Entity entity) const{
    for (const auto& [filepath, bundle] : entityBundles){
        if (bundle.containsEntity(sceneId, entity)) {
            return true;
        }
    }
    return false;
}

void editor::Project::cleanupEntityBundlesForScene(uint32_t sceneId){
    for (auto it = entityBundles.begin(); it != entityBundles.end(); ) {
        it->second.instances.erase(sceneId);
        if (it->second.instances.empty() && !isStandaloneBundle(it->first)) {
            it = entityBundles.erase(it);
        } else {
            ++it;
        }
    }
}

// To or from a bundle's registry, its entity references with them
static void copyBundleProperties(EntityRegistry* source, Entity sourceEntity, EntityRegistry* target, Entity targetEntity,
        editor::ComponentType componentType, std::vector<std::string> properties, const std::unordered_map<Entity, Entity>& entityMap) {
    if (properties.empty()) {
        editor::Catalog::copyComponent(source, sourceEntity, target, targetEntity, componentType);
    }
    for (const auto& property : properties) {
        if (editor::Catalog::copyPropertyValue(source, sourceEntity, target, targetEntity, componentType, property)) {
            properties.clear();
            break;
        }
    }
    editor::Project::remapEntityPropertiesInComponent(target, targetEntity, componentType, properties, entityMap);
}

bool editor::Project::bundlePropertyChanged(uint32_t sceneId, Entity entity, ComponentType componentType, std::vector<std::string> properties, bool changeItself){
    // Stop takes back what is edited while playing
    if (isScenePlaying(sceneId)) {
        return true;
    }

    fs::path filepath = findEntityBundlePathFor(sceneId, entity);

    if (filepath.empty()) {
        Out::error("Entity %u in scene %u is not part of any entity bundle", entity, sceneId);
        return false;
    }

    EntityBundle* bundle = getEntityBundle(filepath);
    uint32_t instanceId = bundle->getInstanceId(sceneId, entity);

    // Bundle roots don't have registry entities; their properties are per-instance
    if (bundle->getRootEntity(sceneId, entity) == entity) {
        return true;
    }

    if (!bundle->hasComponentOverride(sceneId, entity, componentType)){
        Entity registryEntity = bundle->getRegistryEntity(sceneId, entity);
        if (registryEntity == NULL_ENTITY) {
            Out::error("Failed to find registry entity for bundle entity %u in scene %u", entity, sceneId);
            return false;
        }
        EntityRegistry* registry = bundle->registry.get();

        // Build the source instance's member map (the only shareable reference targets).
        std::unordered_map<Entity, Entity> localToRegistry;
        std::unordered_set<Entity> memberLocals;
        if (const EntityBundle::Instance* sourceInstance = bundle->getInstanceById(sceneId, instanceId)) {
            for (const auto& member : sourceInstance->members) {
                localToRegistry[member.localEntity] = member.registryEntity;
                memberLocals.insert(member.localEntity);
            }
        }

        if (componentHasExternalEntityRef(getScene(sceneId)->scene, entity, componentType, memberLocals)) {
            // The component now points outside the bundle, so it is per-instance data.
            // Promote it to an override on this instance and leave the shared registry
            // (and the other instances) untouched.
            bundle->setComponentOverride(sceneId, entity, componentType);
        } else {
            // Entity references go from scene-local IDs to registry IDs.
            copyBundleProperties(getScene(sceneId)->scene, entity, registry, registryEntity, componentType, properties, localToRegistry);

            std::vector<uint32_t> staleBundleScenes;
            for (auto& [otherSceneId, sceneInstances] : bundle->instances) {
                SceneProject* otherScene = getScene(otherSceneId);
                if (!otherScene) {
                    Out::error("Failed to find scene %u", otherSceneId);
                    staleBundleScenes.push_back(otherSceneId);
                    continue;
                }
                if (!otherScene->scene) {
                    Out::error("Scene %u is not loaded", otherSceneId);
                    staleBundleScenes.push_back(otherSceneId);
                    continue;
                }
                for (auto& instance : sceneInstances) {
                    if ((otherSceneId != sceneId) || (instance.instanceId != instanceId) || changeItself) {
                        Entity otherEntity = bundle->getLocalEntity(otherSceneId, instance.instanceId, registryEntity);

                        // Instances that hold their own external reference on this component
                        // are overridden, so they are skipped here and keep their wiring.
                        if (!bundle->hasComponentOverride(otherSceneId, otherEntity, componentType)) {
                            if (otherScene->isVisible){
                                otherScene->needUpdateRender = true;
                            }
                            // Copy from registry (with correct registry IDs) to target-local IDs
                            std::unordered_map<Entity, Entity> registryToOtherLocal;
                            for (const auto& member : instance.members) {
                                registryToOtherLocal[member.registryEntity] = member.localEntity;
                            }
                            copyBundleProperties(registry, registryEntity, otherScene->scene, otherEntity, componentType, properties, registryToOtherLocal);
                        }
                    }
                }
            }
            for (uint32_t staleId : staleBundleScenes) {
                cleanupEntityBundlesForScene(staleId);
            }
        }
    }

    bundle->isModified = true;

    return true;
}

void editor::Project::bundleModelNodesChanged(uint32_t sceneId, Entity entity){
    EntityBundle* bundle = getEntityBundle(findEntityBundlePathFor(sceneId, entity));
    const Entity registryEntity = bundle ? bundle->getRegistryEntity(sceneId, entity) : NULL_ENTITY;
    // the bundle may have lost the model that this instance keeps
    ModelComponent* shared = registryEntity != NULL_ENTITY ? bundle->registry->findComponent<ModelComponent>(registryEntity) : nullptr;
    if (!shared || isScenePlaying(sceneId)) {
        return;
    }

    removeMissingModelNodes(*bundle);
    const ModelComponent& model = getScene(sceneId)->scene->getComponent<ModelComponent>(entity);
    if (model.filename == shared->filename) {
        std::unordered_map<Entity, Entity> localToRegistry;
        for (const auto& member : bundle->getInstance(sceneId, entity)->members) {
            localToRegistry[member.localEntity] = member.registryEntity;
        }
        ProjectUtils::copyModelNodes(model, *shared, localToRegistry);
    }

    for (const auto& [otherSceneId, sceneInstances] : bundle->instances) {
        SceneProject* otherScene = getScene(otherSceneId);
        for (const EntityBundle::Instance& instance : sceneInstances) {
            const Entity otherEntity = bundle->getLocalEntity(otherSceneId, instance.instanceId, registryEntity);
            ModelComponent* otherModel = otherScene && otherScene->scene ? otherScene->scene->findComponent<ModelComponent>(otherEntity) : nullptr;
            if (!otherModel || (otherSceneId == sceneId && otherEntity == entity)) {
                continue;
            }
            // one with a file of its own and nodes of its own
            if (otherModel->filename != shared->filename && otherScene->scene->getSystem<MeshSystem>()->hasModelParts(*otherModel)) {
                continue;
            }

            std::unordered_map<Entity, Entity> registryToLocal;
            for (const auto& member : instance.members) {
                registryToLocal[member.registryEntity] = member.localEntity;
            }
            ProjectUtils::destroyUntrackedModelNodes(otherScene->scene, *otherModel, otherScene->entities);
            ProjectUtils::copyModelNodes(*shared, *otherModel, registryToLocal);
            otherModel->loadedFilename.clear();
            otherModel->needUpdateModel = true;
        }
    }
}

bool editor::Project::bundleNameChanged(uint32_t sceneId, Entity entity, std::string name, bool changeItself){
    if (isScenePlaying(sceneId)) {
        return true;
    }

    fs::path filepath = findEntityBundlePathFor(sceneId, entity);

    if (filepath.empty()) {
        Out::error("Entity %u in scene %u is not part of any entity bundle", entity, sceneId);
        return false;
    }

    EntityBundle* bundle = getEntityBundle(filepath);
    uint32_t instanceId = bundle->getInstanceId(sceneId, entity);

    // Bundle roots don't have registry entities; their name is per-instance
    if (bundle->getRootEntity(sceneId, entity) == entity) {
        return true;
    }

    Entity registryEntity = bundle->getRegistryEntity(sceneId, entity);
    if (registryEntity == NULL_ENTITY) {
        Out::error("Failed to find registry entity for bundle entity %u in scene %u", entity, sceneId);
        return false;
    }
    EntityRegistry* registry = bundle->registry.get();

    registry->setEntityName(registryEntity, name);

    std::vector<uint32_t> staleBundleScenes;
    for (auto& [otherSceneId, sceneInstances] : bundle->instances) {
        SceneProject* otherScene = getScene(otherSceneId);
        if (!otherScene) {
            Out::error("Failed to find scene %u", otherSceneId);
            staleBundleScenes.push_back(otherSceneId);
            continue;
        }
        if (!otherScene->scene) {
            Out::error("Scene %u is not loaded", otherSceneId);
            staleBundleScenes.push_back(otherSceneId);
            continue;
        }
        for (auto& instance : sceneInstances) {
            if ((otherSceneId != sceneId) || (instance.instanceId != instanceId) || changeItself) {
                Entity otherEntity = bundle->getLocalEntity(otherSceneId, instance.instanceId, registryEntity);

                otherScene->scene->setEntityName(otherEntity, name);
                otherScene->isModified = true;
            }
        }
    }
    for (uint32_t staleId : staleBundleScenes) {
        cleanupEntityBundlesForScene(staleId);
    }

    bundle->isModified = true;

    return true;
}

std::unordered_set<std::string> editor::Project::withNestedBundles(std::unordered_set<std::string> bundlePaths) const {
    std::vector<std::string> pending(bundlePaths.begin(), bundlePaths.end());
    while (!pending.empty()) {
        const EntityBundle* bundle = getEntityBundle(pending.back());
        pending.pop_back();
        if (!bundle || !bundle->registry) {
            continue;
        }
        auto components = bundle->registry->getComponentArray<BundleComponent>();
        for (size_t i = 0; i < components->size(); i++) {
            const std::string path = ProjectUtils::getBundlePathKey(components->getComponentFromIndex(i).path);
            if (!path.empty() && bundlePaths.insert(path).second) {
                pending.push_back(path);
            }
        }
    }
    return bundlePaths;
}

bool editor::Project::isInsideBundle(uint32_t sceneId, Entity entity, const std::unordered_set<std::string>& bundlePaths) const {
    const SceneProject* sceneProject = getScene(sceneId);
    if (!sceneProject || !sceneProject->scene || bundlePaths.empty()) {
        return false;
    }
    Scene* scene = sceneProject->scene;

    while (entity != NULL_ENTITY) {
        BundleComponent* component = scene->findComponent<BundleComponent>(entity);
        if (component && bundlePaths.count(ProjectUtils::getBundlePathKey(component->path)) > 0) {
            return true;
        }
        Transform* transform = scene->findComponent<Transform>(entity);
        if (transform && transform->parent != NULL_ENTITY) {
            entity = transform->parent;
        } else {
            // a member without a parent is still inside its instance, as under a root with no Transform
            const EntityBundle* bundle = getEntityBundle(findEntityBundlePathFor(sceneId, entity));
            const Entity root = bundle ? bundle->getRootEntity(sceneId, entity) : NULL_ENTITY;
            entity = (root != entity) ? root : NULL_ENTITY;
        }
    }

    return false;
}

bool editor::Project::canMoveBundleEntity(uint32_t sceneId, Entity source, Entity target, InsertionType type, std::string* reason) const {
    const SceneProject* sceneProject = getScene(sceneId);
    if (!sceneProject || !sceneProject->scene) {
        return true;
    }
    Scene* scene = sceneProject->scene;

    // an entity without a Transform has no parent, it only goes beside the target
    const bool hasTransform = scene->findComponent<Transform>(source) != nullptr;
    const Transform* targetTransform = scene->findComponent<Transform>(target);
    const Entity newParent = (type == InsertionType::INTO || !targetTransform) ? target : targetTransform->parent;

    if (hasTransform && isInsideBundle(sceneId, newParent, withNestedBundles(ProjectUtils::getBranchBundles(scene, source)))) {
        if (reason) *reason = "A bundle cannot be inside another instance of itself";
        return false;
    }

    // an instance root has no registry entity, moving it only changes this scene
    const EntityBundle* bundle = getEntityBundle(findEntityBundlePathFor(sceneId, source));
    if (!bundle || bundle->getRegistryEntity(sceneId, source) == NULL_ENTITY) {
        return true;
    }

    const bool sameInstance = bundle->getInstanceId(sceneId, newParent) == bundle->getInstanceId(sceneId, source);
    const bool isNestedRoot = hasTransform && scene->findComponent<BundleComponent>(newParent) && bundle->getRootEntity(sceneId, newParent) != newParent;
    if (!sameInstance || isNestedRoot) {
        if (reason) *reason = "Bundle members must stay inside their own instance";
        return false;
    }

    // without a hierarchy, the registry can only place it beside another member
    if (!hasTransform && bundle->getRegistryEntity(sceneId, target) == NULL_ENTITY) {
        if (reason) *reason = "Bundle members without a Transform only move beside other members";
        return false;
    }

    return true;
}

// The registry only has members, so the closest one stands for an instance root or a scene entity
static bool findBundleMoveTarget(const editor::EntityBundle& bundle, uint32_t sceneId, Scene* scene, Entity entity, Entity& target, editor::InsertionType& type) {
    const uint32_t instanceId = bundle.getInstanceId(sceneId, entity);
    auto isMember = [&](Entity candidate) {
        return bundle.getRegistryEntity(sceneId, candidate) != NULL_ENTITY && bundle.getInstanceId(sceneId, candidate) == instanceId;
    };

    if (!isMember(entity)) {
        return false;
    }
    if (isMember(target)) {
        return true;
    }

    Transform* targetTransform = scene->findComponent<Transform>(target);
    if (!targetTransform) {
        return false;
    }

    const Entity parent = (type == editor::InsertionType::INTO) ? target : targetTransform->parent;
    bool isAfterTarget = (type == editor::InsertionType::INTO);
    Entity previous = NULL_ENTITY;
    Entity next = NULL_ENTITY;

    auto transforms = scene->getComponentArray<Transform>();
    for (size_t i = 0; i < transforms->size() && next == NULL_ENTITY; i++) {
        Entity sibling = transforms->getEntity(i);
        if (transforms->getComponentFromIndex(i).parent != parent || sibling == entity) {
            continue;
        }
        if (sibling == target) {
            isAfterTarget = true;
        } else if (isMember(sibling)) {
            (isAfterTarget ? next : previous) = sibling;
        }
    }

    if (previous != NULL_ENTITY) {
        target = previous;
        type = editor::InsertionType::AFTER;
    } else if (next != NULL_ENTITY) {
        target = next;
        type = editor::InsertionType::BEFORE;
    } else {
        target = parent;
        type = editor::InsertionType::INTO;
    }
    return isMember(target);
}

editor::SharedMoveRecovery editor::Project::moveEntityFromBundle(uint32_t sceneId, Entity entity, Entity target, InsertionType type, bool moveItself){
    if (isScenePlaying(sceneId)) {
        return {};
    }

    fs::path filepath = findEntityBundlePathFor(sceneId, entity);
    if (filepath.empty()) {
        Out::error("Entity %u in scene %u is not part of any entity bundle", entity, sceneId);
        return {};
    }

    EntityBundle* bundle = getEntityBundle(filepath);
    uint32_t instanceId = bundle->getInstanceId(sceneId, entity);

    SceneProject* sceneProject = getScene(sceneId);
    if (!sceneProject || !findBundleMoveTarget(*bundle, sceneId, sceneProject->scene, entity, target, type)) {
        return {};
    }

    Entity registryEntity = bundle->getRegistryEntity(sceneId, entity);
    Entity registryTarget = bundle->getRegistryEntity(sceneId, target);
    if (registryEntity == NULL_ENTITY || registryTarget == NULL_ENTITY) {
        Out::error("Failed to find registry entities for bundle entities %u or %u in scene %u", entity, target, sceneId);
        return {};
    }

    SharedMoveRecovery recovery;

    Entity oldParent;
    size_t oldIndex;
    bool hasTransform;
    if (!ProjectUtils::moveEntityOrderByTarget(bundle->registry.get(), bundle->registryEntities, registryEntity, registryTarget, type, oldParent, oldIndex, hasTransform)) {
        return {};
    }
    std::string recoveryDefKey = std::to_string(NULL_PROJECT_SCENE);
    recovery[recoveryDefKey] = {oldParent, oldIndex, hasTransform};

    std::vector<uint32_t> staleBundleScenes;
    for (auto& [otherSceneId, sceneInstances] : bundle->instances) {
        SceneProject* otherScene = getScene(otherSceneId);
        if (!otherScene) {
            Out::error("Failed to find scene %u", otherSceneId);
            staleBundleScenes.push_back(otherSceneId);
            continue;
        }
        if (!otherScene->scene) {
            Out::error("Scene %u is not loaded", otherSceneId);
            staleBundleScenes.push_back(otherSceneId);
            continue;
        }
        for (auto& instance : sceneInstances) {
            if ((otherSceneId != sceneId) || (instance.instanceId != instanceId) || moveItself) {
                Entity otherEntity = bundle->getLocalEntity(otherSceneId, instance.instanceId, registryEntity);
                Entity otherTarget = bundle->getLocalEntity(otherSceneId, instance.instanceId, registryTarget);

                Entity otherOldParent;
                size_t otherOldIndex;
                bool otherHasTransform;
                if (otherEntity != NULL_ENTITY && otherTarget != NULL_ENTITY &&
                    ProjectUtils::moveEntityOrderByTarget(otherScene->scene, otherScene->entities, otherEntity, otherTarget, type, otherOldParent, otherOldIndex, otherHasTransform)) {
                    std::string recoveryKey = std::to_string(otherSceneId) + "_" + std::to_string(instance.instanceId);
                    recovery[recoveryKey] = {otherOldParent, otherOldIndex, otherHasTransform};

                    otherScene->isModified = true;
                }
            }
        }
    }
    for (uint32_t staleId : staleBundleScenes) {
        cleanupEntityBundlesForScene(staleId);
    }

    bundle->isModified = true;

    return recovery;
}

bool editor::Project::undoMoveEntityInBundle(uint32_t sceneId, Entity entity, const SharedMoveRecovery& recovery, bool moveItself){
    fs::path filepath = findEntityBundlePathFor(sceneId, entity);
    if (filepath.empty()) {
        Out::error("Entity %u in scene %u is not part of any entity bundle", entity, sceneId);
        return false;
    }

    EntityBundle* bundle = getEntityBundle(filepath);
    uint32_t instanceId = bundle->getInstanceId(sceneId, entity);

    Entity registryEntity = bundle->getRegistryEntity(sceneId, entity);
    if (registryEntity == NULL_ENTITY) {
        Out::error("Failed to find registry entity for bundle entity %u in scene %u", entity, sceneId);
        return false;
    }

    std::string recoveryDefKey = std::to_string(NULL_PROJECT_SCENE);
    if (recovery.find(recoveryDefKey) == recovery.end()) {
        Out::error("No recovery data provided for undoing move of entity %u in scene %u", entity, sceneId);
        return false;
    }
    ProjectUtils::moveEntityOrderByIndex(bundle->registry.get(), bundle->registryEntities, registryEntity, recovery.at(recoveryDefKey).oldParent, recovery.at(recoveryDefKey).oldIndex, recovery.at(recoveryDefKey).hasTransform);

    std::vector<uint32_t> staleBundleScenes;
    for (auto& [otherSceneId, sceneInstances] : bundle->instances) {
        SceneProject* otherScene = getScene(otherSceneId);
        if (!otherScene) {
            Out::error("Failed to find scene %u", otherSceneId);
            staleBundleScenes.push_back(otherSceneId);
            continue;
        }
        if (!otherScene->scene) {
            Out::error("Scene %u is not loaded", otherSceneId);
            staleBundleScenes.push_back(otherSceneId);
            continue;
        }
        // Inverting to get correct entity index
        for (auto it = sceneInstances.rbegin(); it != sceneInstances.rend(); ++it) {
            auto& instance = *it;
            if ((otherSceneId != sceneId) || (instance.instanceId != instanceId) || moveItself) {
                std::string recoveryKey = std::to_string(otherSceneId) + "_" + std::to_string(instance.instanceId);
                if (recovery.find(recoveryKey) != recovery.end()) {
                    Entity otherEntity = bundle->getLocalEntity(otherSceneId, instance.instanceId, registryEntity);
                    if (otherEntity != NULL_ENTITY) {
                        ProjectUtils::moveEntityOrderByIndex(otherScene->scene, otherScene->entities, otherEntity, recovery.at(recoveryKey).oldParent, recovery.at(recoveryKey).oldIndex, recovery.at(recoveryKey).hasTransform);
                    }
                }
            }
        }
    }
    for (uint32_t staleId : staleBundleScenes) {
        cleanupEntityBundlesForScene(staleId);
    }

    bundle->isModified = true;

    return true;
}

void editor::Project::collectInvolvedScenes(uint32_t sceneId, std::vector<uint32_t>& involvedSceneIds) {
    SceneProject* sceneProject = getScene(sceneId);
    if (!sceneProject) return;

    // Skip if already visited - also guards against cycles in the child-scene graph
    if (std::find(involvedSceneIds.begin(), involvedSceneIds.end(), sceneId) != involvedSceneIds.end()) {
        return;
    }
    involvedSceneIds.push_back(sceneId);

    for (const ChildSceneRef& childSceneRef : sceneProject->childScenes) {
        collectInvolvedScenes(childSceneRef.id, involvedSceneIds);
    }
}

void editor::Project::collectStartActiveScenes(uint32_t sceneId, std::vector<uint32_t>& activeSceneIds) {
    SceneProject* sceneProject = getScene(sceneId);
    if (!sceneProject) return;

    // Skip if already visited - also guards against cycles in the child-scene graph
    if (std::find(activeSceneIds.begin(), activeSceneIds.end(), sceneId) != activeSceneIds.end()) {
        return;
    }
    activeSceneIds.push_back(sceneId);

    for (const ChildSceneRef& childSceneRef : sceneProject->childScenes) {
        if (childSceneRef.startActive) {
            collectStartActiveScenes(childSceneRef.id, activeSceneIds);
        }
    }
}

bool editor::Project::isAnyScenePlaying() const{
    if (isPlaySessionActive()) {
        return true;
    }

    for (const auto& sceneProject : scenes) {
        if (sceneProject.playState != ScenePlayState::STOPPED) {
            return true;
        }
    }
    return false;
}

bool editor::Project::isScenePlaying(uint32_t sceneId) const{
    const SceneProject* sceneProject = getScene(sceneId);
    return sceneProject && !sceneProject->playStateSnapshot.IsNull();
}

bool editor::Project::isPlaySessionActive() const{
    // No lock: the log asks this from engine calls made under playSessionMutex
    return playSessionLive.load(std::memory_order_acquire);
}

void editor::Project::setActivePlaySession(std::shared_ptr<PlaySession> session){
    activePlaySession = std::move(session);
    playSessionLive.store(activePlaySession != nullptr, std::memory_order_release);
}

bool editor::Project::isGameInputActive() const{
    uint32_t mainSceneId;
    {
        std::scoped_lock lock(playSessionMutex);
        if (!activePlaySession) {
            return false;
        }
        mainSceneId = activePlaySession->mainSceneId;
    }
    for (const auto& sceneProject : scenes) {
        if (sceneProject.id == mainSceneId) {
            return sceneProject.playState == ScenePlayState::PLAYING &&
                !(sceneProject.sceneRender && sceneProject.sceneRender->isCameraDetached());
        }
    }
    return false;
}

bool editor::Project::isAnySceneSaving() const{
    for (const auto& sceneProject : scenes) {
        if (sceneProject.playState == ScenePlayState::SAVING) {
            return true;
        }
    }
    return false;
}

// Play startup runs until a cancel is done too
bool editor::Project::isAnySceneLoading() const{
    // and a stop until its cleanup has run
    if (stopCleanups > 0) {
        return true;
    }
    for (const auto& sceneProject : scenes) {
        if (sceneProject.playState == ScenePlayState::LOADING || sceneProject.playState == ScenePlayState::CANCELLING) {
            return true;
        }
    }
    return false;
}

bool editor::Project::isSceneTypeChanging() const{
    return sceneTypeChanges > 0;
}

bool editor::Project::isAnyModelLoading() const{
    return modelLoads > 0;
}

void editor::Project::addModelLoads(int count){
    modelLoads += count;
}

void editor::Project::failPlayStartup(const std::shared_ptr<PlaySession>& session, uint32_t sceneId, const std::string& message,
                                      const std::string& alertTitle, const std::string& alertMessage) {
    editor::getEditorHost().enqueueMainThreadTask([this, session, sceneId, message, alertTitle, alertMessage]() {
        if (session->cancelled.load(std::memory_order_acquire)) {
            session->startupThreadDone.store(true, std::memory_order_release);
            return;
        }

        if (!message.empty()) {
            Out::error("%s", message.c_str());
        }

        cleanupPlaySession(session);
        SceneManager::clearAll();
        BundleManager::clearAll();
        doriax::FunctionSubscribeGlobal::getCrashHandler() = nullptr;

        if (SceneProject* sceneProject = getScene(sceneId)) {
            sceneProject->playState = ScenePlayState::STOPPED;
        }

        {
            std::scoped_lock lock(playSessionMutex);
            if (activePlaySession == session) {
                setActivePlaySession(nullptr);
            }
        }

        session->startupThreadDone.store(true, std::memory_order_release);

        if (!alertTitle.empty()) {
            editor::getEditorHost().registerAlert(alertTitle, alertMessage);
        }
    });
}

bool editor::Project::saveSceneForPlayStartup(SceneProject* sceneProject) {
    if (!sceneProject || sceneProject->filepath.empty()) {
        return false;
    }

    return saveSceneFile(sceneProject, sceneProject->filepath, false);
}

void editor::Project::runPlayStartup(const std::shared_ptr<PlaySession>& session, uint32_t sceneId, const LocalBuildSettings& buildSettings) {
    auto isCancelled = [session]() {
        return session->cancelled.load(std::memory_order_acquire);
    };

    auto markStartupDone = [session]() {
        session->startupThreadDone.store(true, std::memory_order_release);
    };

    try {
        SceneProject* mainSceneProject = getScene(sceneId);
        if (!mainSceneProject) {
            failPlayStartup(session, sceneId, "Failed to find scene to start");
            return;
        }

        // scripts can load any sheet's image, scenes take its frames
        auto sheetsApplied = std::make_shared<std::promise<void>>();
        std::future<void> sheetsFuture = sheetsApplied->get_future();
        editor::getEditorHost().enqueueMainThreadTask([this, session, sheetsApplied, sheets = packSpriteSheets(getAssetsPath(), getImportPath(), {}, true, packsPowerOfTwo())]() {
            // a stop may have come with another project
            if (!session->cancelled.load(std::memory_order_acquire)) {
                applySpriteSheets(sheets);
            }
            sheetsApplied->set_value();
        });
        while (sheetsFuture.wait_for(std::chrono::milliseconds(10)) != std::future_status::ready) {
            if (isCancelled()) {
                markStartupDone();
                return;
            }
        }

        // Scripts can load any FBX by path. Its reloads land before the scenes are captured for Play,
        // once the loads in flight end, since those would bring the old file back.
        importFbxModels();
        const auto reloadDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        fs::path stillLoading;
        do {
            auto reloaded = std::make_shared<std::promise<fs::path>>();
            std::future<fs::path> reloadedFuture = reloaded->get_future();
            editor::getEditorHost().enqueueMainThreadTask([this, reloaded]() {
                checkModelFilesNow();
                reloaded->set_value(applyModelReloads(true));
            });
            while (reloadedFuture.wait_for(std::chrono::milliseconds(10)) != std::future_status::ready) {
                if (isCancelled()) {
                    markStartupDone();
                    return;
                }
            }
            stillLoading = reloadedFuture.get();
        } while (!stillLoading.empty() && std::chrono::steady_clock::now() < reloadDeadline);
        if (!stillLoading.empty()) {
            failPlayStartup(session, sceneId, "Cannot play: " + FileUtils::pathToUtf8(stillLoading.filename()) +
                " is still loading. Play again once it finishes.");
            return;
        }

        std::vector<uint32_t> involvedMainSceneIds;
        collectInvolvedScenes(sceneId, involvedMainSceneIds);

        updateBundleScriptsProperties();

        std::vector<editor::SceneBuildInfo> scenesToGenerate;
        for (SceneProject& currentSceneProject : scenes) {
            if (isCancelled()) {
                markStartupDone();
                return;
            }

            bool isInvolvedScene = std::find(involvedMainSceneIds.begin(), involvedMainSceneIds.end(), currentSceneProject.id) != involvedMainSceneIds.end();

            if (currentSceneProject.opened || (isInvolvedScene && currentSceneProject.scene)) {
                updateAllScriptsProperties(currentSceneProject.id);

                if (currentSceneProject.isModified && !currentSceneProject.filepath.empty()) {
                    if (!saveSceneForPlayStartup(&currentSceneProject)) {
                        failPlayStartup(session, sceneId, "Failed to save modified scene before play startup");
                        return;
                    }
                    // involved scenes are written below
                    if (!isInvolvedScene) {
                        writeSceneSource(&currentSceneProject);
                    }
                } else {
                    updateSceneCppScripts(&currentSceneProject);
                    updateSceneBundles(&currentSceneProject);
                }
            } else if (!currentSceneProject.scene && !currentSceneProject.filepath.empty() &&
                    (currentSceneProject.cppScripts.empty() || (!isInvolvedScene && !generator.hasSceneSource(currentSceneProject.id, currentSceneProject.name, getProjectInternalPath())))) {
                // SceneManager can load a closed scene while playing, so its scripts must be built too;
                // one never saved by the editor has no script list yet.
                // One a rename rewrote has no source, as its file changed
                const bool source = !isInvolvedScene && !generator.hasSceneSource(currentSceneProject.id, currentSceneProject.name, getProjectInternalPath());
                std::unique_ptr<SceneProject> probe;
                try {
                    probe.reset(createRuntimeCloneFromSource(&currentSceneProject));
                    if (source) {
                        syncSheetSprites(probe->scene);
                        writeSceneSource(probe.get());
                    }
                    updateSceneCppScripts(probe.get());
                    currentSceneProject.cppScripts = probe->cppScripts;
                } catch (const std::exception& e) {
                    Out::warning("Scripts of scene '%s' not collected: %s", currentSceneProject.name.c_str(), e.what());
                }
                if (probe) {
                    deleteSceneProject(probe.get());
                }
                // forget the bundle instances the probe registered
                if (source) {
                    cleanupEntityBundlesForScene(currentSceneProject.id);
                }
            }

            if (isInvolvedScene) {
                PlayRuntimeScene entry;
                entry.sourceSceneId = currentSceneProject.id;

                if (currentSceneProject.id == sceneId) {
                    entry.runtime = &currentSceneProject;
                    entry.ownedRuntime = false;
                } else {
                    entry.runtime = createRuntimeCloneFromSource(&currentSceneProject);
                    entry.ownedRuntime = true;
                    warnChildSceneCamera(entry.runtime);
                }

                if (!entry.runtime) {
                    failPlayStartup(session, sceneId, "Failed to create runtime scene for play startup");
                    return;
                }

                if (isCancelled()) {
                    if (entry.ownedRuntime) {
                        deleteSceneProject(entry.runtime);
                        delete entry.runtime;
                    }
                    markStartupDone();
                    return;
                }

                std::vector<BundleInstanceInfo> bundleInstances = generator.writeBundleSources(entityBundles, currentSceneProject.id, getProjectPath(), getProjectInternalPath());
                generator.writeSceneSource(entry.runtime->scene, entry.runtime->id, entry.runtime->name, entry.runtime->entities, getSceneCamera(entry.runtime), getProjectPath(), getProjectInternalPath(), bundleInstances, collectSceneResources(entry.runtime->id, entry.runtime->scene));

                {
                    std::scoped_lock lock(playSessionMutex);
                    session->runtimeScenes.push_back(entry);
                }
            }

            bool isMain = (sceneId == currentSceneProject.id);
            std::vector<uint32_t> involvedSceneIds;
            std::vector<uint32_t> activeSceneIds;
            collectInvolvedScenes(currentSceneProject.id, involvedSceneIds);
            collectStartActiveScenes(currentSceneProject.id, activeSceneIds);
            scenesToGenerate.push_back({currentSceneProject.id, currentSceneProject.name, involvedSceneIds, activeSceneIds, isMain});
        }

        if (isCancelled()) {
            markStartupDone();
            return;
        }

        registerSceneManager();
        registerBundleManager();

        if (isCancelled()) {
            markStartupDone();
            return;
        }

        std::vector<SceneScriptSource> mergedCppScripts = collectAllSceneCppScripts(true);
        std::vector<BundleSceneInfo> bundleBuildInfos = collectAllBundles();
        std::vector<NativePluginInfo> playPlugins = collectEnabledPlugins(true);
        generator.setPlugins(playPlugins);
        generator.setTextStyles(textStyles);
        generator.setInputActions(inputActions);
        generator.configure(scenesToGenerate, libName, mergedCppScripts, bundleBuildInfos, getProjectPath(), getProjectInternalPath(), getAssetsPath(), getLuaPath(), getBuildScriptDirs(), getCxxStandard(), scalingMode, textureStrategy, maxAnisotropy, canvasWidth, canvasHeight, vsyncEnabled, getWindowSettings(), loadingSettings, collectLogicLuaScripts(), vulkanUploadBudgetMiB);
        if (hasMissingSceneSources()) {
            generatedSourcesDirty.store(true);
        }

        // play regenerates the standalone project, so its shaders are ensured here too
        buildStandaloneShaderCache();

        if (isCancelled()) { markStartupDone(); return; }

        // C++ plugins build into the same library as the scripts
        const bool usesLibrary = !mergedCppScripts.empty() || generator.hasCppPluginsFor(NativePlugins::getHostPlatform());

        if (usesLibrary) {
            // Default needs a discoverable compatible kit; explicit kits may
            // live outside PATH and are ABI-checked by the generated CMake.
            const bool useDefaultKit = buildSettings.cCompiler.empty() && buildSettings.cxxCompiler.empty() && buildSettings.generator.empty();
            CMakeKit playKit;
            playKit.cCompiler = buildSettings.cCompiler;
            playKit.cxxCompiler = buildSettings.cxxCompiler;
            playKit.generator = buildSettings.generator;
            std::string missingTools = Generator::checkBuildTools(useDefaultKit, &playKit);
            if (!missingTools.empty()) {
                failPlayStartup(session, sceneId, "Cannot build C++ scripts: missing build tools", "Missing Build Tools",
                    "C++ scripts require build tools that were not found on your system:\n\n" + missingTools +
                    "\nPlease install the missing tools and try again.");
                return;
            }

            fs::path buildPath = getProjectInternalPath() / "build";
            generator.build(getProjectPath(), getProjectInternalPath(), buildPath, playKit.cCompiler, playKit.cxxCompiler, playKit.generator, buildSettings.buildJobs, buildSettings.debugInfo);
            generator.waitForBuildToComplete();

            if (isCancelled()) { markStartupDone(); return; }

            if (!generator.didLastBuildSucceed()) {
                failPlayStartup(session, sceneId, "C++ script build failed");
                return;
            }

            if (!conector.connect(buildPath, libName)) {
                failPlayStartup(session, sceneId, "Failed to connect to library");
                return;
            }
        }

        if (isCancelled()) { markStartupDone(); return; }

        // Final initialization runs on the main/GL thread so that script
        // constructors observing a current GL context behave correctly,
        // and so that finalizeStart is invoked from the UI thread.
        editor::getEditorHost().enqueueMainThreadTask(
            [this, session, sceneId, usesLibrary]() {
                if (session->cancelled.load(std::memory_order_acquire)) {
                    session->startupThreadDone.store(true, std::memory_order_release);
                    return;
                }

                SceneProject* sceneProject = getScene(sceneId);
                if (!sceneProject) {
                    cleanupPlaySession(session);
                    {
                        std::scoped_lock lock(playSessionMutex);
                        if (activePlaySession == session) setActivePlaySession(nullptr);
                    }
                    session->startupThreadDone.store(true, std::memory_order_release);
                    return;
                }

                // refreshSpriteSheets() waits for Stop
                syncSheetSprites(sceneProject->scene);

                // only here, the scene can be edited until now
                // with the nodes that models built as they loaded
                const size_t listedEntities = sceneProject->entities.size();
                sceneProject->playModelNodes = ProjectUtils::getUnlistedModelNodes(sceneProject->scene, sceneProject->entities);
                sceneProject->entities.insert(sceneProject->entities.end(), sceneProject->playModelNodes.begin(), sceneProject->playModelNodes.end());
                sceneProject->playStateSnapshot = Stream::encodeSceneProject(nullptr, sceneProject);
                sceneProject->entities.resize(listedEntities);
                CommandHandle::get(sceneId)->beginPlay();
                sceneProject->scene->getSystem<RenderSystem>()->clearRequestedShaders();
                sceneProject->playStateKeys = copyTrackKeys(sceneProject->scene);
                // Play reuses the edit-time Scene, so anything alive now is authored or engine
                // owned. Whatever appears later belongs to the play session.
                const std::vector<Entity> aliveBeforePlay = sceneProject->scene->getEntityList();
                sceneProject->playStateEntities = std::set<Entity>(aliveBeforePlay.begin(), aliveBeforePlay.end());
                keepPlayBundleInstances(sceneProject);
                session->dataTextures = TextureDataPool::getDataIds();

                std::vector<PlayRuntimeScene> runtimeScenesToInitialize;
                {
                    std::scoped_lock lock(playSessionMutex);
                    runtimeScenesToInitialize = session->runtimeScenes;
                }

                for (const auto& entry : runtimeScenesToInitialize) {
                    if (entry.runtime && entry.runtime->scene) {
                        SceneManager::setScenePtr(entry.sourceSceneId, entry.runtime->scene);
                    }
                }
                // all first: a script may load another scene's instance
                for (const auto& entry : runtimeScenesToInitialize) {
                    unloadOnDemandBundles(entry.runtime);
                }
                // C++ projects run Lua scripts too, through the plugin's initScripts
                LuaBinding::clearLoadedProjectModules();

                // Apply project display settings before scripts read the canvas size.
                editor::getEditorHost().applySceneViewSize(sceneId, true);
                // No view is active right after a scene is opened or reloaded,
                // and Play starts from an active one.
                if (!Engine::getFramebuffer() && sceneProject->sceneRender) {
                    sceneProject->sceneRender->activate();
                    editor::getEditorHost().resetLastActivatedScene();
                }
                Engine::setCanvasSize(canvasWidth, canvasHeight);
                Engine::setScalingMode(scalingMode);
                Engine::setTextureStrategy(textureStrategy);
                Engine::setResourceLoadingBudget(0.0f);
                Engine::systemViewChanged();

                // asyncLoading is only for exports, the editor always loads asynchronously
                if (getScene(loadingSettings.sceneId)) {
                    SceneManager::setLoadingScene(loadingSettings.sceneId);
                }
                SceneManager::setLoadingDelay(loadingSettings.delay);
                SceneManager::setLoadingTimeout(loadingSettings.timeout);
                const SplashSettings& splash = loadingSettings.splash;
                if (splash.enabled) {
                    SceneManager::showSplashScreen(splash.loadLogo(getProjectPath()), splash.background,
                                                   splash.duration, splash.fadeIn, splash.fadeOut);
                }
                // so Engine::onSceneLoaded fires, as for the exported start scene
                SceneManager::setCurrentScene(sceneId);

                // before any script, which may call them
                if (usesLibrary) {
                    conector.initPlugins();
                }

                // all first, as in an export: a copy has stale bundle poses
                for (const auto& entry : runtimeScenesToInitialize) {
                    prepareRuntimeScripts(entry);
                }

                // By index, and guarded: a script here can call addChildScene(), which
                // initializes another entry and appends to runtimeScenes. Initializing from
                // the snapshot above would then run a scene's scripts a second time.
                // None starts after a fault, in a plugin or in another scene.
                for (size_t i = 0; i < session->runtimeScenes.size() && !session->faulted; i++) {
                    PlayRuntimeScene& entry = session->runtimeScenes[i];
                    if (entry.initialized || entry.initializing) continue;
                    if (!entry.runtime || !entry.runtime->scene) continue;

                    entry.initializing = true;

                    Scene* scene = entry.runtime->scene;
                    if (usesLibrary) {
                        conector.init(scene);
                    } else {
                        LuaBinding::initializeLuaScripts(scene);
                    }

                    session->runtimeScenes[i].initializing = false;
                }

                finalizeStart(sceneProject, *session);
                session->startupSucceeded.store(true, std::memory_order_release);
                session->startupThreadDone.store(true, std::memory_order_release);
            });
    } catch (const std::exception& e) {
        failPlayStartup(session, sceneId, std::string("Failed to start scene: ") + e.what());
    }
}

std::shared_ptr<editor::Project::PlaySession> editor::Project::buildRuntimeSceneStack(uint32_t sceneId, std::vector<size_t>& stackIndices, bool asChild) {
    std::shared_ptr<PlaySession> session;
    {
        std::scoped_lock lock(playSessionMutex);
        session = activePlaySession;
    }
    if (!session || session->cancelled.load(std::memory_order_acquire)) return nullptr;

    std::vector<uint32_t> involvedSceneIds;
    collectInvolvedScenes(sceneId, involvedSceneIds);

    for (uint32_t invSceneId : involvedSceneIds) {
        size_t entryIndex = (size_t)-1;
        {
            std::scoped_lock lock(playSessionMutex);
            auto it = std::find_if(session->runtimeScenes.begin(), session->runtimeScenes.end(),
                [invSceneId](const PlayRuntimeScene& entry) {
                    return entry.sourceSceneId == invSceneId;
                });

            if (it != session->runtimeScenes.end()) {
                entryIndex = std::distance(session->runtimeScenes.begin(), it);
            } else {
                SceneProject* sourceScene = getScene(invSceneId);
                if (sourceScene) {
                    PlayRuntimeScene newEntry;
                    newEntry.sourceSceneId = invSceneId;
                    newEntry.runtime = createRuntimeCloneFromSource(sourceScene);
                    newEntry.ownedRuntime = true;
                    if (invSceneId != sceneId || asChild) {
                        warnChildSceneCamera(newEntry.runtime);
                    }

                    if (newEntry.runtime) {
                        session->runtimeScenes.push_back(newEntry);
                        entryIndex = session->runtimeScenes.size() - 1;
                    }
                }
            }
        }

        if (entryIndex != (size_t)-1) {
            stackIndices.push_back(entryIndex);
        }
    }

    // Register all runtime scenes so cross-scene entity references can resolve
    for (size_t entryIndex : stackIndices) {
        PlayRuntimeScene& entry = session->runtimeScenes[entryIndex];
        if (entry.runtime && entry.runtime->scene) {
            SceneManager::setScenePtr(entry.sourceSceneId, entry.runtime->scene);
        }
    }
    // all first: a script may load another scene's instance
    for (size_t entryIndex : stackIndices) {
        unloadOnDemandBundles(session->runtimeScenes[entryIndex].runtime);
    }
    // world poses and boxes before any init() reads them
    for (size_t entryIndex : stackIndices) {
        prepareRuntimeScripts(session->runtimeScenes[entryIndex]);
    }

    for (size_t entryIndex : stackIndices) {
        PlayRuntimeScene& entry = session->runtimeScenes[entryIndex];
        if (entry.initialized || entry.initializing || !entry.runtime || !entry.runtime->scene) {
            continue;
        }

        // Scripts can add another stack, which re-enters this function and pushes into
        // runtimeScenes. The flag stops it initializing this scene a second time, and the
        // entry is read again by index because the push invalidates references into it.
        entry.initializing = true;

        Scene* scene = entry.runtime->scene;
        if (conector.isLibraryConnected()) {
            conector.init(scene);
        }else{
            LuaBinding::initializeLuaScripts(scene);
        }

        session->runtimeScenes[entryIndex].initializing = false;
        prepareRuntimeScene(session->runtimeScenes[entryIndex]);
    }

    return session;
}

// Drops the session's copies of a stack about to load, so they are cloned again from their files
void editor::Project::retireRuntimeStack(uint32_t sceneId) {
    std::shared_ptr<PlaySession> session;
    {
        std::scoped_lock lock(playSessionMutex);
        session = activePlaySession;
    }
    if (!session || session->cancelled.load(std::memory_order_acquire)) return;

    std::vector<uint32_t> involvedSceneIds;
    collectInvolvedScenes(sceneId, involvedSceneIds);

    for (uint32_t invSceneId : involvedSceneIds) {
        const SceneProject* sourceScene = getScene(invSceneId);
        if (!sourceScene || sourceScene->filepath.empty()) continue;

        size_t entryIndex = (size_t)-1;
        {
            std::scoped_lock lock(playSessionMutex);
            auto it = std::find_if(session->runtimeScenes.begin(), session->runtimeScenes.end(),
                [invSceneId](const PlayRuntimeScene& entry) {
                    return entry.sourceSceneId == invSceneId;
                });
            if (it != session->runtimeScenes.end()) {
                entryIndex = std::distance(session->runtimeScenes.begin(), it);
            }
        }
        if (entryIndex == (size_t)-1) continue;

        PlayRuntimeScene& entry = session->runtimeScenes[entryIndex];
        // Still shown, like the loading scene
        if (entry.initializing || !entry.runtime || !entry.runtime->scene || Engine::isSceneRunning(entry.runtime->scene)) continue;

        Scene* scene = entry.runtime->scene;
        // Before the scripts go, with the entities they own
        std::set<ShaderKey> shaderKeys;
        collectSceneShaderKeys(entry.runtime, shaderKeys, true);
        if (entry.initialized) {
            entry.initialized = false;
            SceneManager::removeScenePtr(invSceneId);
            scene->getSystem<AudioSystem>()->stopSceneSounds();

            // No lock here, script destructors can call back into the editor
            if (conector.isLibraryConnected()) {
                conector.cleanup(scene);
            } else {
                LuaBinding::cleanupLuaScripts(scene);
            }
        }

        // Spawned bundles go too, as on Stop, or their tracking clashes with the next copy's ids
        BundleManager::destroyAllInstances(scene);

        // Read again, the destructors may have added entries and moved the vector
        std::scoped_lock lock(playSessionMutex);
        PlayRuntimeScene& retired = session->runtimeScenes[entryIndex];
        session->retiredShaderKeys[invSceneId].insert(shaderKeys.begin(), shaderKeys.end());
        if (retired.ownedRuntime) {
            SceneProject* runtime = retired.runtime;
            session->runtimeScenes.erase(session->runtimeScenes.begin() + entryIndex);
            editor::getEditorHost().enqueueMainThreadTask([this, runtime]() {
                deleteSceneProject(runtime);
                delete runtime;
            });
        } else {
            // The scene open in the editor stays in the session, so Stop restores it
            retired.sourceSceneId = NULL_PROJECT_SCENE;
        }
    }
}

void editor::Project::registerSceneManager() {
    SceneManager::clearAll();
    for (SceneProject& sceneProject : scenes) {
        std::vector<uint32_t> stackSceneIds;
        collectStartActiveScenes(sceneProject.id, stackSceneIds);

        SceneManager::registerScene(sceneProject.id, sceneProject.name, [this, sceneId = sceneProject.id]() {
            // As in an exported game, a loaded stack starts again from its files
            retireRuntimeStack(sceneId);

            std::vector<size_t> currentStackIndices;
            std::shared_ptr<PlaySession> session = buildRuntimeSceneStack(sceneId, currentStackIndices);
            if (!session) return;

            std::vector<uint32_t> activeSceneIds;
            collectStartActiveScenes(sceneId, activeSceneIds);

            std::vector<size_t> activeStackIndices;
            for (uint32_t activeSceneId : activeSceneIds) {
                auto it = std::find_if(session->runtimeScenes.begin(), session->runtimeScenes.end(),
                    [activeSceneId](const PlayRuntimeScene& entry) {
                        return entry.sourceSceneId == activeSceneId;
                    });

                if (it != session->runtimeScenes.end()) {
                    activeStackIndices.push_back(std::distance(session->runtimeScenes.begin(), it));
                }
            }

            for (size_t entryIndex : activeStackIndices) {
                PlayRuntimeScene& entry = session->runtimeScenes[entryIndex];
                if (!entry.runtime || !entry.runtime->scene) {
                    continue;
                }

                if (entry.sourceSceneId == sceneId) {
                    Engine::setScene(entry.runtime->scene);
                } else {
                    Engine::addSceneLayer(entry.runtime->scene);
                }
            }

            // Scenes no longer in the current stack
            std::vector<uint32_t> preservedSceneIds;
            std::vector<size_t> staleIndices;
            {
                std::scoped_lock lock(playSessionMutex);
                for (const PlayRuntimeScene& entry : session->runtimeScenes) {
                    if (entry.runtime && entry.runtime->scene && Engine::isSceneRunning(entry.runtime->scene)) {
                        collectInvolvedScenes(entry.sourceSceneId, preservedSceneIds);
                    }
                }

                for (size_t i = 0; i < session->runtimeScenes.size(); i++) {
                    PlayRuntimeScene& entry = session->runtimeScenes[i];
                    if (!entry.initialized || !entry.runtime || !entry.runtime->scene) continue;
                    if (std::find(currentStackIndices.begin(), currentStackIndices.end(), i) != currentStackIndices.end()) continue;

                    // a script added this scene's stack while this one was loading, so it
                    // stays - along with the involved scenes that stack did not display
                    if (std::find(preservedSceneIds.begin(), preservedSceneIds.end(), entry.sourceSceneId) != preservedSceneIds.end()) continue;

                    entry.initialized = false;
                    staleIndices.push_back(i);
                }
            }

            // Outside the lock: a C++ script destructor can call back into the editor and
            // would deadlock on it. Nothing is held across the call for the same reason
            // runtimeScenes is re-read by index above.
            for (size_t entryIndex : staleIndices) {
                // a destructor in an earlier pass may have added this stack back
                if (session->runtimeScenes[entryIndex].initialized) continue;

                uint32_t sourceSceneId = session->runtimeScenes[entryIndex].sourceSceneId;
                Scene* scene = session->runtimeScenes[entryIndex].runtime->scene;

                // The exported load function deletes these scenes and drops their pointers,
                // so getScenePtr() must not resolve them here either, and their sounds stop
                SceneManager::removeScenePtr(sourceSceneId);
                scene->getSystem<AudioSystem>()->stopSceneSounds();

                if (conector.isLibraryConnected()) {
                    conector.cleanup(scene);
                } else {
                    LuaBinding::cleanupLuaScripts(scene);
                }
            }
        }, [this, sceneId = sceneProject.id]() {
            // SceneManager::addChildScene() puts the scenes on screen
            std::vector<size_t> stackIndices;
            buildRuntimeSceneStack(sceneId, stackIndices, true);
        }, stackSceneIds, [this, sceneId = sceneProject.id]() {
            return collectPlaySceneResources(sceneId);
        });
    }
}

// The Play copy when the session built one, else the open scene, else a probe of its file
ResourceList editor::Project::collectPlaySceneResources(uint32_t sceneId) {
    Scene* runtimeScene = nullptr;
    {
        std::scoped_lock lock(playSessionMutex);
        if (activePlaySession) {
            for (const PlayRuntimeScene& entry : activePlaySession->runtimeScenes) {
                if (entry.sourceSceneId == sceneId && entry.runtime && entry.runtime->scene) {
                    runtimeScene = entry.runtime->scene;
                    break;
                }
            }
        }
    }
    if (runtimeScene) {
        return collectSceneResources(sceneId, runtimeScene);
    }

    SceneProject* sceneProject = getScene(sceneId);
    if (!sceneProject) {
        return {};
    }
    if (sceneProject->scene) {
        return collectSceneResources(sceneId, sceneProject->scene);
    }

    ResourceList resources;
    std::unique_ptr<SceneProject> probe;
    try {
        probe.reset(createRuntimeCloneFromSource(sceneProject));
        resources = collectSceneResources(sceneId, probe->scene);
    } catch (const std::exception& e) {
        Out::warning("Files of scene '%s' not preloaded: %s", sceneProject->name.c_str(), e.what());
    }
    if (probe) {
        deleteSceneProject(probe.get());
    }
    // forget the bundle instances the probe registered
    cleanupEntityBundlesForScene(sceneId);

    return resources;
}

editor::SceneProject* editor::Project::findSceneProjectByScene(Scene* scene) {
    for (auto& sp : scenes) {
        if (sp.scene == scene) return &sp;
    }
    std::scoped_lock lock(playSessionMutex);
    if (activePlaySession) {
        for (auto& entry : activePlaySession->runtimeScenes) {
            if (entry.runtime && entry.runtime->scene == scene) {
                return entry.runtime;
            }
        }
    }
    return nullptr;
}

void editor::Project::registerBundleManager() {
    BundleManager::clearAll();

    // spawned instances run their scripts like the scene does
    BundleManager::setScriptCallbacks(
        [this](Scene* scene) {
            if (conector.isLibraryConnected()) {
                conector.init(scene);
            } else {
                LuaBinding::initializeLuaScripts(scene);
            }
        },
        [this](Scene* scene, Entity entity) {
            if (conector.isLibraryConnected()) {
                conector.cleanupEntity(scene, entity);
            } else {
                LuaBinding::cleanupLuaScripts(scene, entity);
            }
        });

    uint32_t bundleId = 0;
    for (const auto& [bundlePath, bundle] : entityBundles) {
        // Same set the standalone build compiles, see collectAllBundles
        if (bundle.instances.empty() && !isStandaloneBundle(bundlePath)) {
            continue;
        }

        bundleId++;
        fs::path capturableBundlePath = bundlePath;
        fs::path noExt = bundlePath;
        noExt.replace_extension();
        std::string bundleName = noExt.generic_string();

        // Determine if root needs Transform based on bundle's top-level entities
        bool hasTopLevelTransform = false;
        if (bundle.registry) {
            std::vector<Entity> topLevelEntities = getTopLevelEntities(bundle.registry.get(), bundle.registryEntities);
            for (Entity topLevelEntity : topLevelEntities) {
                if (bundle.registry->getSignature(topLevelEntity).test(bundle.registry->getComponentId<Transform>())) {
                    hasTopLevelTransform = true;
                    break;
                }
            }
        }

        BundleManager::registerBundle(bundleId, bundleName,
            // Factory: create bundle instance via importEntityBundle
            [this, capturableBundlePath, hasTopLevelTransform](Scene* scene, Entity root) -> bool {
                SceneProject* sceneProject = findSceneProjectByScene(scene);
                if (!sceneProject) return false;

                EntityBundle* existingBundle = getEntityBundle(capturableBundlePath);
                if (existingBundle) {
                    const EntityBundle::Instance* existing = existingBundle->getInstance(sceneProject->id, root);
                    if (existing && existing->rootEntity == root) {
                        Out::error("BundleManager: root entity %u already hosts bundle '%s'",
                            root, capturableBundlePath.string().c_str());
                        return false;
                    }
                }

                const std::string oldName = scene->getEntityName(root);
                const bool addedBundle = !scene->findComponent<BundleComponent>(root);
                const bool addedTransform = hasTopLevelTransform && !scene->findComponent<Transform>(root);
                const std::vector<Entity> entitiesSnapshot = sceneProject->entities;

                // BundleManager destroys the entities created by the import, this only has to
                // undo what the factory itself changed on the root plus the instance metadata
                auto restoreRoot = [&]() {
                    removeBundleInstanceTracking(sceneProject, root);
                    if (scene->isEntityCreated(root)) {
                        scene->setEntityName(root, oldName);
                        if (addedBundle)
                            scene->removeComponent<BundleComponent>(root);
                        if (addedTransform)
                            scene->removeComponent<Transform>(root);
                    }
                    sceneProject->entities = entitiesSnapshot;
                };

                if (oldName.empty()) {
                    // the plain stem, not a unique one: a "Bundle 2" is a name the same script
                    // would not find in the export, which names the root by the stem
                    std::string rootName = capturableBundlePath.stem().string();
                    if (rootName.empty())
                        rootName = "Bundle";
                    scene->setEntityName(root, rootName);
                }

                if (addedBundle) {
                    BundleComponent bundleComp;
                    bundleComp.name = capturableBundlePath.stem().string();
                    bundleComp.path = capturableBundlePath.string();
                    scene->addComponent<BundleComponent>(root, bundleComp);
                }

                if (addedTransform)
                    scene->addComponent<Transform>(root, {});

                if (std::find(sceneProject->entities.begin(), sceneProject->entities.end(), root) == sceneProject->entities.end())
                    sceneProject->entities.push_back(root);

                try {
                    importEntityBundle(sceneProject, &sceneProject->entities, capturableBundlePath, root, false);
                } catch (const std::exception& e) {
                    Out::error("BundleManager: import of '%s' failed: %s",
                        capturableBundlePath.string().c_str(), e.what());
                    restoreRoot();
                    return false;
                } catch (...) {
                    Out::error("BundleManager: import of '%s' failed",
                        capturableBundlePath.string().c_str());
                    restoreRoot();
                    return false;
                }

                EntityBundle* bundle = getEntityBundle(capturableBundlePath);
                const EntityBundle::Instance* instance = bundle ? bundle->getInstance(sceneProject->id, root) : nullptr;
                if (instance && instance->rootEntity == root)
                    return true;

                restoreRoot();
                return false;
            },
            // Destroyer: remove bundle instance via unimportEntityBundle
            [this, capturableBundlePath](Scene* scene, Entity root, bool keepRoot) -> bool {
                SceneProject* sceneProject = findSceneProjectByScene(scene);
                if (!sceneProject) return false;

                EntityBundle* bundle = getEntityBundle(capturableBundlePath);
                if (!bundle) return false;

                const EntityBundle::Instance* instance = bundle->getInstance(sceneProject->id, root);
                if (!instance || instance->rootEntity != root) return false;

                std::vector<Entity> members;
                for (const auto& m : instance->members)
                    members.push_back(m.localEntity);
                bool wasModified = sceneProject->isModified;
                bool result = unimportEntityBundle(sceneProject, capturableBundlePath, root, members, keepRoot);
                sceneProject->isModified = wasModified;
                return result;
            },
            // Resources: the files of the bundle as it is now
            [this, capturableBundlePath]() -> ResourceList {
                return collectBundleResources(entityBundles, capturableBundlePath);
            }
        );
    }
}

// Once, on the editor's scene: Play copies share its records
void editor::Project::keepPlayBundleInstances(SceneProject* sceneProject) {
    SceneProject* editorScene = getScene(sceneProject->id);
    if (!editorScene) {
        editorScene = sceneProject;
    }
    if (!editorScene->playBundleInstances.empty()) {
        return;
    }
    for (const auto& [bundlePath, bundle] : entityBundles) {
        auto instances = bundle.instances.find(sceneProject->id);
        if (instances != bundle.instances.end()) {
            editorScene->playBundleInstances[bundlePath] = instances->second;
        }
    }
    // removing a camera member clears it there too
    editorScene->playMainCamera = editorScene->mainCamera;
}

// Play starts like an export: on-demand instances are only a root
void editor::Project::unloadOnDemandBundles(SceneProject* sceneProject) {
    // once per Play: again, it would save the unloaded state
    if (!sceneProject || !sceneProject->scene || !sceneProject->playBundleEntities.empty()) {
        return;
    }
    Scene* scene = sceneProject->scene;

    // top-level only: a nested one follows the bundle holding it
    std::vector<std::pair<fs::path, Entity>> roots;
    auto bundles = scene->getComponentArray<BundleComponent>();
    for (size_t i = 0; i < bundles->size(); i++) {
        const BundleComponent& component = bundles->getComponentFromIndex(i);
        const Entity root = bundles->getEntity(i);
        if (component.onDemand && findEntityBundlePathFor(sceneProject->id, root) == fs::path(component.path)) {
            roots.push_back({component.path, root});
        }
    }
    if (roots.empty()) {
        return;
    }

    sceneProject->playBundleEntities = sceneProject->entities;
    keepPlayBundleInstances(sceneProject);

    // a Play copy shares the id: most members here wins
    auto findInstance = [&](const fs::path& bundlePath, Entity root) -> const EntityBundle::Instance* {
        EntityBundle* bundle = getEntityBundle(bundlePath);
        if (!bundle || !bundle->instances.count(sceneProject->id)) {
            return nullptr;
        }
        const EntityBundle::Instance* found = nullptr;
        size_t foundHere = 0;
        for (const auto& instance : bundle->instances.at(sceneProject->id)) {
            if (instance.rootEntity != root) {
                continue;
            }
            size_t here = std::count_if(instance.members.begin(), instance.members.end(), [&](const EntityBundle::EntityMember& member) {
                // one without Transform has no branch to check
                const Entity entity = member.localEntity;
                return scene->isEntityCreated(entity) && (!scene->findComponent<Transform>(entity) || scene->isParentOf(root, entity));
            });
            if (!found || here >= foundHere) {
                found = &instance;
                foundHere = here;
            }
        }
        return found;
    };

    const bool wasModified = sceneProject->isModified;
    for (const auto& [bundlePath, root] : roots) {
        const EntityBundle::Instance* instance = findInstance(bundlePath, root);
        if (!instance) {
            continue;
        }
        std::vector<Entity> members;
        for (const auto& member : instance->members) {
            members.push_back(member.localEntity);
        }
        unimportEntityBundle(sceneProject, bundlePath, root, members, true);
    }

    // as in an export, what pointed at a member points at nothing
    std::unordered_map<Entity, Entity> unloaded;
    for (Entity entity : sceneProject->playBundleEntities) {
        if (!scene->isEntityCreated(entity)) {
            unloaded[entity] = NULL_ENTITY;
        }
    }
    remapEntityProperties(scene, sceneProject->entities, unloaded, false);

    sceneProject->isModified = wasModified;
}

// The list Play started with, now the snapshot is back, plus what was added since
void editor::Project::restorePlayBundleEntities(SceneProject* sceneProject) {
    if (!sceneProject || sceneProject->playBundleEntities.empty()) {
        return;
    }
    std::vector<Entity> entities = std::move(sceneProject->playBundleEntities);
    sceneProject->playBundleEntities.clear();
    const std::set<Entity> before(entities.begin(), entities.end());
    for (Entity entity : sceneProject->entities) {
        if (before.count(entity) == 0 && sceneProject->scene->isEntityCreated(entity)) {
            entities.push_back(entity);
        }
    }
    sceneProject->entities = std::move(entities);
    // the members' scripts left the scene's list with them
    updateSceneCppScripts(sceneProject);
}

// Bundles that the user imported while playing stay after Stop, with the members they still have
void editor::Project::keepImportedInstances(SceneProject* sceneProject) {
    if (!sceneProject->scene) {
        return;
    }
    std::set<Entity> oldRoots;
    for (const auto& [bundlePath, instances] : sceneProject->playBundleInstances) {
        for (const auto& instance : instances) {
            oldRoots.insert(instance.rootEntity);
        }
    }
    const std::set<Entity> authored(sceneProject->entities.begin(), sceneProject->entities.end());
    for (const auto& [bundlePath, bundle] : entityBundles) {
        auto instances = bundle.instances.find(sceneProject->id);
        if (instances == bundle.instances.end()) {
            continue;
        }
        for (EntityBundle::Instance instance : instances->second) {
            if (oldRoots.count(instance.rootEntity) > 0 || authored.count(instance.rootEntity) == 0) {
                continue;
            }
            // a Play copy of the scene has its id too
            const BundleComponent* root = sceneProject->scene->findComponent<BundleComponent>(instance.rootEntity);
            if (!root || fs::path(root->path) != bundlePath) {
                continue;
            }
            auto& members = instance.members;
            members.erase(std::remove_if(members.begin(), members.end(), [&](const EntityBundle::EntityMember& member) {
                return authored.count(member.localEntity) == 0;
            }), members.end());
            sceneProject->playBundleInstances[bundlePath].push_back(std::move(instance));
        }
    }
}

// The snapshot restored the members' ids: the tracking fits
void editor::Project::restorePlayBundleInstances(SceneProject* sceneProject) {
    if (sceneProject->playBundleInstances.empty()) {
        return;
    }
    keepImportedInstances(sceneProject);
    for (auto& [bundlePath, bundle] : entityBundles) {
        bundle.instances.erase(sceneProject->id);
    }
    for (auto& [bundlePath, instances] : sceneProject->playBundleInstances) {
        if (EntityBundle* bundle = getEntityBundle(bundlePath)) {
            bundle->instances[sceneProject->id] = std::move(instances);
        }
    }
    sceneProject->playBundleInstances.clear();
    if (sceneProject->mainCamera == NULL_ENTITY) {
        sceneProject->mainCamera = sceneProject->playMainCamera;
    }
    sceneProject->playMainCamera = NULL_ENTITY;
    updateSceneBundles(sceneProject);
}

void editor::Project::start(uint32_t sceneId) {
    if (pluginWait.active) {
        Out::warning("Cannot start: Play waits for programs of plugins");
        return;
    }
    // startPlay() tells why it can't
    const SceneProject* sceneProject = getScene(sceneId);
    if (!sceneProject || !sceneProject->scene || isPlaySessionActive() || debugger.isActive()) {
        startPlay(sceneId);
        return;
    }
    // Play saves the modified ones
    for (const SceneProject& modified : scenes) {
        if (modified.scene && modified.isModified && isSceneFileChanged(modified)) {
            askSceneOverwrite(modified, [this, sceneId]() { start(sceneId); }, nullptr);
            return;
        }
    }
    if (AppSettings::getOutputClearOnPlay()) {
        if (OutputWindow* output = Out::getOutputWindow()) {
            output->clear();
        }
    }
    editor::getEditorHost().saveAllCodeEditors();
    preparePlay(sceneId, false);
}

void editor::Project::preparePlay(uint32_t sceneId, bool debug) {
    SceneProject* sceneProject = getScene(sceneId);
    const std::string path = sceneProject ? FileUtils::pathToGenericUtf8(sceneProject->filepath) : "";
    pluginWait = PluginWait();
    pluginWait.active = true;
    pluginWait.debug = debug;
    pluginWait.sceneId = sceneId;
    editor::getEditorHost().takePluginPlayStop();
    const std::string stopped = editor::getEditorHost().runPluginEvent("beforePlay", {path, debug ? "debug" : "play"});
    if (pluginWait.stop.empty()) pluginWait.stop = stopped;
    if (!debug && sceneProject && sceneProject->playState == ScenePlayState::STOPPED) {
        sceneProject->playState = ScenePlayState::LOADING;
    }
    updatePluginWait();
}

bool editor::Project::isWaitingForPlugins() const {
    return pluginWait.active;
}

void editor::Project::updatePluginWait() {
    if (!pluginWait.active) return;
    if (pluginWait.stop.empty()) pluginWait.stop = editor::getEditorHost().takePluginPlayStop();
    if (pluginWait.stop.empty() && !editor::getEditorHost().getPluginPlayRuns().empty()) return;
    const PluginWait wait = pluginWait;
    endPluginWait();
    if (!wait.stop.empty()) {
        Out::error("Cannot start: %s", wait.stop.c_str());
    } else if (wait.debug) {
        startDebugRun(wait.sceneId);
    } else {
        startPlay(wait.sceneId);
    }
}

void editor::Project::endPluginWait() {
    const PluginWait wait = pluginWait;
    pluginWait = PluginWait();
    editor::getEditorHost().cancelPluginPlayRuns();
    SceneProject* sceneProject = getScene(wait.sceneId);
    if (!wait.debug && sceneProject && sceneProject->playState == ScenePlayState::LOADING) {
        sceneProject->playState = ScenePlayState::STOPPED;
    }
}

bool editor::Project::stopFromPlugin(const std::string& reason) {
    if (pluginWait.active) {
        if (pluginWait.stop.empty()) pluginWait.stop = reason;
        return true;
    }
    if (debugger.isActive()) {
        Out::error("%s", reason.c_str());
        stopDebug();
        return true;
    }
    uint32_t sceneId = 0;
    {
        std::scoped_lock lock(playSessionMutex);
        if (!activePlaySession) return false;
        sceneId = activePlaySession->mainSceneId;
    }
    Out::error("%s", reason.c_str());
    stop(sceneId);
    return true;
}

void editor::Project::startPlay(uint32_t sceneId) {
    // a scene type change, a new model, a save or a stop lands first
    if (isSceneTypeChanging() || isAnyModelLoading() || isAnySceneSaving() || stopCleanups > 0) {
        editor::getEditorHost().enqueueMainThreadTask([this, sceneId]() { startPlay(sceneId); });
        return;
    }

    SceneProject* sceneProject = getScene(sceneId);
    if (!sceneProject) {
        Out::error("Failed to find scene %u to start", sceneId);
        return;
    }
    if (!sceneProject->scene) {
        Out::error("Scene '%s' is not open, it cannot start", sceneProject->name.c_str());
        return;
    }

    {
        std::scoped_lock lock(playSessionMutex);
        if (activePlaySession) {
            Out::warning("Cannot start: a play session is already active");
            return;
        }
    }
    if (debugger.isActive()) {
        Out::warning("Cannot start: a scene runs with the debugger");
        return;
    }
    debugger.dropStaleBreakpoints();
    if (debugger.hasBreakpoints()) {
        Out::info("Breakpoints do not stop a scene that plays in the editor: use Debug (Ctrl+F5)");
    }

    auto session = std::make_shared<PlaySession>();
    session->mainSceneId = sceneId;
    playCapacities = getExportCapacities();

    doriax::FunctionSubscribeGlobal::getCrashHandler() = 
        [this, session, sceneId](const std::string& tag, const std::string& errorInfo) {
            // Log the scene and entity context
            SceneProject* sceneProject = getScene(sceneId);
            std::string sceneName = sceneProject ? sceneProject->name : "Unknown";

            Out::log(LogType::Error, LogSource::Project, "Script crash in scene '" + sceneName + "' (ID: " + std::to_string(sceneId)
                + ")\nLocation: " + tag + "\nError: " + errorInfo);

            // the jump out of a crash skips the cleanup of a destroy,
            // and this scene goes on being edited after Stop
            if (sceneProject && sceneProject->scene) {
                sceneProject->scene->resetDestroyState();
            }

            // already stopping
            if (sceneProject && sceneProject->playState == ScenePlayState::CANCELLING) {
                return;
            }

            session->faulted = true;

            // 1. Pause immediately.
            // This sets a flag to prevent the Engine from starting the NEXT frame update.
            pause(sceneId);

            // 2. Stop between frames, once the stack unwinds.
            // Destroying the scene while code inside it still runs would crash.
            editor::getEditorHost().enqueueMainThreadTask([this, sceneId]() { stop(sceneId); });
        };

    {
        std::scoped_lock lock(playSessionMutex);
        setActivePlaySession(session);
    }

    editor::getEditorHost().stopTransientPreviews();

    // Exit any editor camera preview before starting: covers the owned-runtime path
    // where the source scene's render never enters play mode, so stopping wouldn't
    // otherwise drop the user back out of the preview view.
    if (sceneProject->sceneRender){
        sceneProject->sceneRender->clearPreviewCamera();
    }
    // a parent drawing it inline may have set its view camera, the game draws from its own
    releaseInlineViewCamera(sceneProject);

    sceneProject->playState = ScenePlayState::LOADING;
    editor::getEditorHost().requestScenePlayFocus(sceneId);

    // runtime clones of 3D scenes without a camera start from these viewports
    for (SceneProject& openScene : scenes) {
        if (openScene.sceneType == SceneType::SCENE_3D) {
            storeEditorCameraState(&openScene);
        }
    }

    // Read on the UI thread: the startup thread must not race the settings dialog
    const LocalBuildSettings buildSettings = AppSettings::getBuildSettings(getProjectPath() / "project.yaml");

    std::thread startupThread([this, session, sceneId, buildSettings]() {
        runPlayStartup(session, sceneId, buildSettings);
    });
    startupThread.detach();
}

void editor::Project::pause(uint32_t sceneId) {
    if (debugger.isActive()) {
        debugger.pause();
        return;
    }

    SceneProject* sceneProject = getScene(sceneId);
    if (!sceneProject) {
        Out::error("Failed to find scene %u to pause", sceneId);
        return;
    }

    std::shared_ptr<PlaySession> session;
    {
        std::scoped_lock lock(playSessionMutex);
        session = activePlaySession;
    }

    if (session && session->mainSceneId == sceneId) {
        if (sceneProject->playState == ScenePlayState::PLAYING) {
            // first, as a fault in these calls pauses again
            sceneProject->playState = ScenePlayState::PAUSED;
            // held keys are let go while scripts still hear it
            Engine::systemFocusLost();
            Engine::onPause.call();
            NativePlugin::pausePlugins();

            std::vector<PlayRuntimeScene> runtimeScenesCopy;
            {
                std::scoped_lock lock(playSessionMutex);
                runtimeScenesCopy = session->runtimeScenes;
            }

            for (const auto& entry : runtimeScenesCopy) {
                if (!entry.runtime) continue;
                pauseEngineScene(entry.runtime->scene, true);
            }
            Engine::pauseGameEvents(true);
        }
        return;
    }

    Engine::onPause.call();
    NativePlugin::pausePlugins();
}

void editor::Project::resume(uint32_t sceneId) {
    if (debugger.isActive()) {
        debugger.resume();
        return;
    }

    SceneProject* sceneProject = getScene(sceneId);
    if (!sceneProject) {
        Out::error("Failed to find scene %u to resume", sceneId);
        return;
    }

    std::shared_ptr<PlaySession> session;
    {
        std::scoped_lock lock(playSessionMutex);
        session = activePlaySession;
    }

    if (session && session->mainSceneId == sceneId) {
        if (sceneProject->playState == ScenePlayState::PAUSED && !session->faulted) {
            NativePlugin::resumePlugins();
            if (!session->faulted) Engine::onResume.call();
            // stays paused until the Stop that follows
            if (session->faulted) return;

            std::vector<PlayRuntimeScene> runtimeScenesCopy;
            {
                std::scoped_lock lock(playSessionMutex);
                runtimeScenesCopy = session->runtimeScenes;
            }

            for (const auto& entry : runtimeScenesCopy) {
                if (!entry.runtime) continue;
                pauseEngineScene(entry.runtime->scene, false);
            }
            Engine::pauseGameEvents(false);
            sceneProject->playState = ScenePlayState::PLAYING;
            editor::getEditorHost().requestScenePlayFocus(sceneId);
        }
        return;
    }

    NativePlugin::resumePlugins();
    Engine::onResume.call();
}

void editor::Project::stop(uint32_t sceneId) {
    if (pluginWait.active) {
        endPluginWait();
        return;
    }
    if (debugger.isActive()) {
        stopDebug();
        return;
    }

    SceneProject* sceneProject = getScene(sceneId);
    if (!sceneProject) {
        Out::error("Failed to find scene %u to stop", sceneId);
        return;
    }

    if (sceneProject->playState == ScenePlayState::STOPPED) {
        Out::warning("Scene %u is not currently playing", sceneId);
        return;
    }

    if (sceneProject->playState == ScenePlayState::CANCELLING) {
        return;
    }

    std::shared_ptr<PlaySession> session;
    {
        std::scoped_lock lock(playSessionMutex);
        session = activePlaySession;
    }

    if (!session) {
        Out::warning("No active play session for scene %u", sceneId);
        return;
    }

    if (session->mainSceneId != sceneId) {
        Out::warning("Scene %u is not the main scene of the active play session", sceneId);
        return;
    }

    session->cancelled.store(true, std::memory_order_release);
    sceneProject->playState = ScenePlayState::CANCELLING;

    const bool startupSucceededAtStop = session->startupSucceeded.load(std::memory_order_acquire);
    if (startupSucceededAtStop) {
        // Notify scripts/engine before tearing the runtime down so that
        // shutdown handlers still see a valid engine state.
        Engine::onViewDestroyed.call();
        Engine::onShutdown.call();
        Engine::pauseGameEvents(true);
        Engine::clearAllSubscriptions(true);
    }

    // Request cancellation asynchronously (returns a future we can wait on later if needed)
    auto cancelFuture = generator.cancelBuild();

    std::thread finalizeStopThread([this, session, sceneId, startupSucceededAtStop, cancelFuture = std::move(cancelFuture)]() mutable {
        if (cancelFuture.valid()) {
            cancelFuture.wait();
        }
        generator.waitForBuildToComplete();

        // Wait for the connect/startup thread to finish to avoid races
        while (!session->startupThreadDone.load(std::memory_order_acquire)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }

        // All teardown happens on the main/GL thread so that script
        // destructors and engine resource cleanup run with a valid GL context.
        editor::getEditorHost().enqueueMainThreadTask([this, session, sceneId, startupSucceededAtStop]() {
            SceneProject* mainSceneProject = getScene(sceneId);
            const bool startupSucceeded = session->startupSucceeded.load(std::memory_order_acquire);

            if (startupSucceeded && !startupSucceededAtStop) {
                Engine::onViewDestroyed.call();
                Engine::onShutdown.call();
                Engine::pauseGameEvents(true);
                Engine::clearAllSubscriptions(true);
            }

            std::vector<PlayRuntimeScene> runtimeScenes;
            std::map<uint32_t, std::set<ShaderKey>> playShaderKeys;
            {
                std::scoped_lock lock(playSessionMutex);
                runtimeScenes = session->runtimeScenes;
                playShaderKeys = session->retiredShaderKeys;
            }

            // Before the scripts go, with the entities they own
            if (startupSucceeded) {
                for (const auto& entry : runtimeScenes) {
                    if (entry.runtime && entry.sourceSceneId != NULL_PROJECT_SCENE) {
                        collectSceneShaderKeys(entry.runtime, playShaderKeys[entry.sourceSceneId], true);
                    }
                }
            }

            const bool libraryConnected = conector.isLibraryConnected();
            if (libraryConnected) {
                for (const auto& entry : runtimeScenes) {
                    if (entry.runtime) conector.cleanup(entry.runtime->scene);
                }
            } else if (startupSucceeded) {
                for (const auto& entry : runtimeScenes) {
                    if (entry.runtime) LuaBinding::cleanupLuaScripts(entry.runtime->scene);
                }
            }

            // What the scripts registered and did not remove is dropped here, while the code
            // behind those callbacks is still loaded
            for (const auto& entry : runtimeScenes) {
                if (entry.runtime && entry.runtime->scene) Engine::clearComponentSubscriptions(entry.runtime->scene);
            }

            // plugins end before their library; nothing carries over
            NativePlugin::reset();
            if (libraryConnected) {
                conector.disconnect();
            }

            if (startupSucceeded) {
                finalizeStop(mainSceneProject, runtimeScenes, playShaderKeys, session->started);
                forgetPlayTextures(*session);
            } else {
                cleanupPlaySession(session);
                SceneManager::clearAll();
                BundleManager::clearAll();
                editor::getEditorHost().resetLastActivatedScene();
                if (mainSceneProject) {
                    mainSceneProject->playState = ScenePlayState::STOPPED;
                }
            }

            // the plugins and scripts ended above still needed it
            doriax::FunctionSubscribeGlobal::getCrashHandler() = nullptr;

            {
                std::scoped_lock lock(playSessionMutex);
                if (activePlaySession == session) setActivePlaySession(nullptr);
            }
        });
    });
    finalizeStopThread.detach();
}

void editor::Project::startDebug(uint32_t sceneId) {
    if (debugger.isActive() || isAnyScenePlaying() || pluginWait.active) {
        return;
    }
    if (AppSettings::getOutputClearOnPlay() && Out::getOutputWindow()) {
        Out::getOutputWindow()->clear();
    }
    editor::getEditorHost().saveAllCodeEditors();
    preparePlay(sceneId ? sceneId : getSelectedSceneId(), true);
}

void editor::Project::startDebugRun(uint32_t sceneId) {
    // a scene type change, a new model or a save lands first
    if (isSceneTypeChanging() || isAnyModelLoading() || isAnySceneSaving()) {
        editor::getEditorHost().enqueueMainThreadTask([this, sceneId]() { startDebugRun(sceneId); });
        return;
    }
    if (debugger.isActive() || isAnyScenePlaying()) {
        return;
    }

    const LocalBuildSettings build = AppSettings::getBuildSettings(getProjectPath() / "project.yaml");
    const bool useDefaultKit = build.cCompiler.empty() && build.cxxCompiler.empty() && build.generator.empty();
    CMakeKit kit;
    kit.cCompiler = build.cCompiler;
    kit.cxxCompiler = build.cxxCompiler;
    kit.generator = build.generator;
    const std::string missingTools = Generator::checkBuildTools(useDefaultKit, &kit);
    if (!missingTools.empty()) {
        editor::getEditorHost().registerAlert("Missing Build Tools",
            "Debugging a scene builds the project, with build tools that were not found on your system:\n\n" + missingTools +
            "\nPlease install the missing tools and try again.");
        return;
    }

    // scripts can load any sheet's image, scenes take its frames
    applySpriteSheets(packSpriteSheets(getAssetsPath(), getImportPath(), {}, true, packsPowerOfTwo()));

    // open scenes run as they are in the editor, saved or not
    for (SceneProject& sceneProject : scenes) {
        if (sceneProject.scene) {
            updateAllScriptsProperties(sceneProject.id);
            updateSceneCppScripts(&sceneProject);
            updateSceneBundles(&sceneProject);
        }
    }
    // and the closed ones as their files are now
    std::string unmade = findUnmadeScript();
    debugScene = sceneId;
    const bool written = unmade.empty() && writeGeneratedSources(true, &unmade);
    debugScene = 0;
    if (!unmade.empty()) {
        Out::error("Cannot debug: %s", unmade.c_str());
        return;
    }
    if (!written) {
        return;
    }

    const fs::path buildPath = getProjectInternalPath() / "externalbuild";
#ifdef _WIN32
    const fs::path executable = buildPath / (libName + ".exe");
#else
    const fs::path executable = buildPath / libName;
#endif
    const std::string command = "\"" + executable.string() + "\" " + LuaDebugger::ARGUMENT;

    // gdb or lldb comes along when there is C++ to debug
    debugger.dropStaleBreakpoints();
    const bool nativeScripts = debugger.hasNativeBreakpoints() || !collectAllSceneCppScripts().empty()
        || generator.hasCppPluginsFor(NativePlugins::getHostPlatform());
    std::string nativeAdapter;
    if (nativeScripts && build.debugInfo != ScriptDebugInfo::NONE) {
        nativeAdapter = NativeDebugger::findAdapter(kit.cxxCompiler);
    }
    if (nativeAdapter.empty() && debugger.hasNativeBreakpoints()) {
        Out::warning("C++ breakpoints are off: %s", build.debugInfo == ScriptDebugInfo::NONE ? "Debug Info is None in the Editor Settings"
                                                                                           : "no gdb or lldb-dap was found for the compiler");
    }

    getSourceMaps();
    debugger.start(command, getProjectPath(), [this, buildPath, kit, build]() {
        // scripts can load any FBX by path
        importFbxModels();
        buildStandaloneShaderCache();
        generator.build(getProjectPath(), getProjectInternalPath(), buildPath, kit.cCompiler, kit.cxxCompiler, kit.generator, build.buildJobs, build.debugInfo, false);
        // a stop that came before the build began cancelled nothing
        if (debugger.isStopRequested()) {
            generator.cancelBuild().wait();
        }
        generator.waitForBuildToComplete();
        return generator.didLastBuildSucceed();
    }, nativeAdapter);
}

void editor::Project::stopDebug() {
    if (pluginWait.active) {
        endPluginWait();
        return;
    }
    const bool building = debugger.getState() == ScriptDebugger::State::BUILDING;
    debugger.stop();
    if (building) {
        // the future waits for the build to end, away from the UI
        std::thread([cancelled = generator.cancelBuild()]() {}).detach();
    }
}

bool editor::Project::isDebugging() const {
    return debugger.isActive();
}

editor::SourceMaps& editor::Project::getSourceMaps() {
    std::vector<fs::path> roots = getScriptOutputPaths(false);
    roots.insert(roots.begin(), getLuaPath());
    sourceMaps.setRoots(roots);
    return sourceMaps;
}

editor::ScriptDebugger& editor::Project::getDebugger() {
    return debugger;
}

editor::ScenePlayState editor::Project::getControlState(const SceneProject* sceneProject) const {
    if (pluginWait.active) return ScenePlayState::LOADING;
    switch (debugger.getState()) {
        case ScriptDebugger::State::BUILDING: return ScenePlayState::LOADING;
        case ScriptDebugger::State::RUNNING: return ScenePlayState::PLAYING;
        case ScriptDebugger::State::STOPPED: return ScenePlayState::PAUSED;
        default: return sceneProject ? sceneProject->playState : ScenePlayState::STOPPED;
    }
}

void editor::Project::stopActivePlay() {
    uint32_t mainSceneId;
    {
        std::scoped_lock lock(playSessionMutex);
        if (!activePlaySession) {
            return;
        }
        mainSceneId = activePlaySession->mainSceneId;
    }
    stop(mainSceneId);
}

void editor::Project::toggleCameraDetached(uint32_t sceneId) {
    SceneProject* sceneProject = getScene(sceneId);
    if (!sceneProject || !sceneProject->sceneRender) {
        return;
    }

    sceneProject->sceneRender->setCameraDetached(!sceneProject->sceneRender->isCameraDetached());
    sceneProject->needUpdateRender = true;
}

void editor::Project::waitForPlaySessionToFinish() {
    // Wait for the detached finalizeStop thread to complete
    // so that all cleanup finishes before the app tears down.
    // Also pump the main-thread task queue, because finalizeStop
    // is now enqueued there and the caller (closeWindow) is on
    // the main thread — without pumping we would deadlock.
    while (true) {
        {
            std::scoped_lock lock(playSessionMutex);
            if (!activePlaySession && stopCleanups == 0) {
                return;
            }
        }
        editor::getEditorHost().processMainThreadTasks();
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
}

std::vector<Scene*> editor::Project::getRunningRuntimeLayers(uint32_t sceneId, Scene*& mainScene) {
    std::vector<Scene*> runningLayers;
    mainScene = nullptr;
    const SceneProject* sceneProject = getScene(sceneId);

    std::scoped_lock lock(playSessionMutex);
    if (!activePlaySession || activePlaySession->mainSceneId != sceneId) {
        return runningLayers;
    }
    if (!activePlaySession->startupSucceeded.load(std::memory_order_acquire)) {
        return runningLayers;
    }

    if (activePlaySession->hasStoredScenes) {
        activePlaySession->hasStoredScenes = false;
        std::swap(mainScene, activePlaySession->storedMainScene);
        runningLayers.swap(activePlaySession->storedLayers);
        return runningLayers;
    }

    Scene* engineMainScene = Engine::getMainScene();
    for (const auto& entry : activePlaySession->runtimeScenes) {
        SceneProject* runtimeProject = entry.runtime;
        // A reload of the played scene runs a copy of it, only the open scene itself is left out
        if (!runtimeProject || !runtimeProject->scene || runtimeProject == sceneProject) {
            continue;
        }
        if (runtimeProject->scene == engineMainScene) {
            mainScene = engineMainScene;
        } else if (Engine::isSceneRunning(runtimeProject->scene)) {
            runningLayers.push_back(runtimeProject->scene);
        }
    }

    return runningLayers;
}

const editor::SceneProject* editor::Project::getRuntimeScene(const Scene* scene) const {
    std::scoped_lock lock(playSessionMutex);
    if (!scene || !activePlaySession) {
        return nullptr;
    }
    for (const auto& entry : activePlaySession->runtimeScenes) {
        if (entry.runtime && entry.runtime->scene == scene) {
            return entry.runtime;
        }
    }
    return nullptr;
}

// Another viewport is about to take the engine, which drops the scenes Play shows
void editor::Project::storeRuntimeScenes(uint32_t sceneId) {
    Scene* mainScene = nullptr;
    std::vector<Scene*> layers = getRunningRuntimeLayers(sceneId, mainScene);

    std::scoped_lock lock(playSessionMutex);
    if (activePlaySession && activePlaySession->mainSceneId == sceneId && (mainScene || !layers.empty())) {
        activePlaySession->hasStoredScenes = true;
        activePlaySession->storedMainScene = mainScene;
        activePlaySession->storedLayers = std::move(layers);
    }
}

void editor::Project::debugSceneHierarchy(){
    if (SceneProject* sceneProject = getSelectedScene()){
        printf("Debug scene: %s\n", sceneProject->name.c_str());
        auto transforms = sceneProject->scene->getComponentArray<Transform>();
        for (int i = 0; i < transforms->size(); i++){
            auto transform = transforms->getComponentFromIndex(i);
            printf("Transform %i - Entity: %i - Parent: %i: %s\n", i, transforms->getEntity(i), transform.parent, sceneProject->scene->getEntityName(transforms->getEntity(i)).c_str());
        }
        printf("\n");
    }
}
