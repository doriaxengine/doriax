// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#pragma once

#include "lua.hpp"

#include <string>
#include <filesystem>
#include <set>
#include <unordered_set>
#include <vector>

#include "LuaBridge.h"
#include "Out.h"

#include "Project.h"
#include "script/ScriptProperty.h"

#include "texture/Texture.h"
#include "ecs/Entity.h"
#include "render/Render.h"

#include "command/Command.h"

namespace doriax::editor {

class MultiPropertyCmd;

class ProjectUtils {
public:

    static Entity getLockedEntityParent(Scene* scene, Entity entity);
    static bool isEntityLocked(Scene* scene, Entity entity);
    // Model and foliage parts, to check a whole tree in one pass
    static std::unordered_set<Entity> getOwnedEntities(Scene* scene);
    static bool isEntityLocked(Scene* scene, Entity entity, const std::unordered_set<Entity>& ownedEntities);
    static Entity getParentModel(Scene* scene, Entity entity);
    // Model owning the imported parts an entity is or contains, never a model itself
    static Entity getModelBranchOwner(Scene* scene, Entity entity);
    // Any entity the loader generated for the model: nodes, parts, bones, skeleton
    static bool isModelNode(const ModelComponent& model, Entity entity);
    static bool canEditModelBranch(Scene* scene, Entity entity, std::string* reason = nullptr);
    static bool hasCustomMeshParenting(Scene* scene, Entity model);
    static Entity getEffectiveParent(Scene* scene, Entity entity);
    static bool canMoveLockedEntityOrder(Scene* scene, Entity source, Entity target, InsertionType type, std::string* reason = nullptr);
    // Bundle paths are compared in this form, whatever separator they were saved with
    static std::string getBundlePathKey(std::string path);
    // Paths of the bundles an entity and its children are instances of
    static std::unordered_set<std::string> getBranchBundles(Scene* scene, Entity entity);
    static std::string makeUniqueEntityName(const std::string& baseName, const std::unordered_set<std::string>& existingNames);
    // unique among siblings; a 2D bone also among the bones of its rig
    static std::string makeUniqueEntityName(Scene* scene, const std::vector<Entity>& entities, Entity parent, const std::string& baseName, const std::unordered_set<Entity>& ignoredEntities = {}, bool bone = false);

    static size_t getTransformIndex(EntityRegistry* registry, Entity entity);
    static size_t getEntityOrderIndex(EntityRegistry* registry, const std::vector<Entity>& entities, Entity entity);
    static void sortEntitiesByTransformOrder(EntityRegistry* registry, std::vector<Entity>& entities);
    static std::vector<Entity> getTransformOrder(EntityRegistry* registry);
    static void sortTransformsByEntityOrder(EntityRegistry* registry, const std::vector<Entity>& entities);

    static bool moveEntityOrderByTarget(EntityRegistry* registry, std::vector<Entity>& entities, Entity source, Entity target, InsertionType type, Entity& oldParent, size_t& oldIndex, bool& hasTransform);
    static void moveEntityOrderByIndex(EntityRegistry* registry, std::vector<Entity>& entities, Entity source, Entity parent, size_t index, bool hasTransform);
    static void moveEntityOrderByTransform(EntityRegistry* registry, std::vector<Entity>& entities, Entity source, Entity parent);

    static void addEntityComponent(EntityRegistry* registry, Entity entity, ComponentType componentType, std::vector<Entity>& entities, YAML::Node componentNode = YAML::Node());
    static YAML::Node removeEntityComponent(EntityRegistry* registry, Entity entity, ComponentType componentType, std::vector<Entity>& entities, bool encodeComponent = false);
    static void reconcileTrackedEntities(EntityRegistry* registry, std::vector<Entity>& entities, Project* project = nullptr, uint32_t sceneId = NULL_PROJECT_SCENE);
    static Entity findLayoutParent(EntityRegistry* registry, Entity entity);

    // --- Virtual children utilities ---
    static Entity getVirtualParent(Scene* scene, Entity entity);
    static std::vector<Entity> getVirtualChildren(Scene* scene, const std::vector<Entity>& parentEntities, const std::unordered_set<Entity>& excludedEntities = {});

    // --- Ownership cascade utilities ---
    static std::vector<Entity> getOwnedCascadeEntities(EntityRegistry* registry, Entity owner, ComponentType componentType);

    // --- Lua script utilities ---
    static ScriptPropertyValue luaValueToScriptPropertyValue(lua_State* L, int idx, ScriptPropertyType type);
    static void loadLuaScriptProperties(ScriptEntry& entry, const std::string& luaPath);
    static void loadLuaScriptPropertiesFromString(ScriptEntry& entry, const std::string& scriptContent, const std::string& chunkName);

    static void collectModelEntities(EntityRegistry* scene, const ModelComponent& model, std::vector<Entity>& out);
    // The nodes that the models of a scene built as they loaded
    static std::vector<Entity> getUnlistedModelNodes(EntityRegistry* scene, const std::vector<Entity>& entities);
    // A mesh made again without its geometry gets it from the model's file
    static void reloadLostModelMeshes(EntityRegistry* scene);
    // Also the runtime nodes of a bundle member, which DeleteEntityCmd cannot see
    static bool destroyModelNodes(EntityRegistry* scene, ModelComponent& model);
    // The ones the scene does not list, which a delete command does not see
    static void destroyUntrackedModelNodes(EntityRegistry* scene, const ModelComponent& model, const std::vector<Entity>& entities);
    static void clearModelNodes(ModelComponent& model);
    // The target takes the nodes that are in the map, with the ids it gives them
    static void copyModelNodes(const ModelComponent& source, ModelComponent& target, const std::unordered_map<Entity, Entity>& entityMap);
    // Those a changed file added to a model with saved nodes, each load makes them
    static bool removeUntrackedModelNodes(ModelComponent& model, const std::vector<Entity>& entities);
    // Nodes made in the editor are tracked and saved, a bundle member builds them when it loads
    static bool hasTrackedModelEntities(EntityRegistry* scene, const ModelComponent& model, const std::vector<Entity>& entities);
    // Nodes built by the load, as the scene has only the file
    static bool hasUntrackedModelEntities(EntityRegistry* scene, const ModelComponent& model, const std::vector<Entity>& entities);

    // True when a model root has no renderable submeshes of its own while its
    // generated model children do. Components that only render same-entity mesh
    // data (such as InstancedMeshComponent) cannot render that root directly.
    static bool hasModelMeshChildrenWithoutRootGeometry(EntityRegistry* registry, Entity entity);

    static void collectEntities(const YAML::Node& entityNode, std::vector<Entity>& allEntities);

    // Engine class wrapping an entity, used to generate C++ that names it (subclass
    // script parents, DPROPERTY members). Every class here is declared in the flat
    // header "<name>.h" and has a (Scene*, Entity) constructor.
    struct EntityClassInfo {
        std::string name;           // e.g. "Terrain", declared in "Terrain.h"
        bool derivesObject = false; // has doriax::Object API (getPosition, setPosition, ...)
        bool derivesMesh = false;   // has doriax::Mesh API (setColor, ...), implies derivesObject
    };
    static EntityClassInfo getEntityClassInfo(Scene* scene, Entity entity);

    // Returns entity type name (e.g. "Mesh", "Camera", "Light") based on its components
    static std::string getEntityTypeName(Scene* scene, Entity entity);

    static void removeDynamicInstmesh(Entity entity, const YAML::Node& savedComponents, EntityRegistry* registry);

    // Keeps the action settings edited during a preview in its restore snapshot
    static void updateActionPreviewSnapshot(Entity entity, YAML::Node& components, EntityRegistry* registry);

    // with repeat, linear filtering bleeds the opposite edge into the border
    static Texture edgeClampedTexture(const std::string& path);
    // sprites, tilemaps, polygons and UI default to clamped textures
    static bool isEdgeClampedSlot(Scene* scene, Entity entity, ComponentType component, const std::string& property);
    // A new image for a texture property, see isEdgeClampedSlot; "" clears it
    static Texture slotTexture(Scene* scene, Entity entity, ComponentType component, const std::string& property, const std::string& path);

    // the image files a glTF or an OBJ names, beside itself or in
    // folder, as the import of an FBX names them from the FBX. With dataOnly,
    // those its materials do not read as a color
    static std::vector<std::filesystem::path> getModelImages(const std::filesystem::path& modelFile, const std::filesystem::path& folder = {}, bool dataOnly = false);

    // a sprite with no frame takes the first one
    static void addSheetFramesCmds(Project* project, uint32_t sceneId, Entity entity, const PackedSheet& packed,
                                   const std::vector<const SheetFrame*>& frames, MultiPropertyCmd* multiCmd);
    // a frame property of a UI image or of a state of its button
    struct UIFrame{
        ComponentType component;
        std::string property;
        SpriteFrameData* frame;
        std::string textureProperty; // whose sheet it is from
        std::string sheetPath; // "" for a plain texture
    };
    static std::vector<UIFrame> getUIFrames(EntityRegistry* registry, Entity entity);
    // no frame for the whole texture, or for the frame of the image in a button state
    static void addUIFrameCmds(Project* project, uint32_t sceneId, Entity entity, ComponentType component, const std::string& property,
                               const SheetFrame* frame, MultiPropertyCmd* multiCmd);
    // the frames a Sprite Animation of the sprite or UI image counts, an image without them has the ones of its sheet
    static std::vector<SpriteFrameData> getAnimationFrames(Project* project, EntityRegistry* registry, Entity target);
    // the targets of the Sprite Animations
    static std::set<Entity> getAnimatedEntities(EntityRegistry* registry);
    // an image has to hold the frames that its animations count
    static void addAnimationFramesCmd(Project* project, uint32_t sceneId, Entity target, MultiPropertyCmd* multiCmd);
    // the property with the texture a UI object shows, a button writes its own over the one of the image
    static std::pair<ComponentType, std::string> getShownTexture(EntityRegistry* registry, Entity entity);
    // the sheet of that texture, whatever the state of the button
    static std::string getShownSheet(EntityRegistry* registry, Entity entity);
    // a UI image leaves the frames of the sheet it had
    static void addTextureCmds(Project* project, uint32_t sceneId, Entity entity, ComponentType component, const std::string& property,
                               const Texture& texture, MultiPropertyCmd* multiCmd, std::function<void()> onValueChanged = nullptr);

    // The axles of the wheels under it, and a body when it has none. False with no wheels
    static bool addVehicle3DCmds(Project* project, uint32_t sceneId, Entity entity, MultiPropertyCmd* multiCmd);

    // The 2D bones under the roots, roots included, parents first
    static std::vector<Entity> getBones2DUnder(Scene* scene, const std::vector<Entity>& roots);
    // Bones bound with no rest pose take the one they have
    static void addMissingBone2DRests(Project* project, uint32_t sceneId, Entity skeleton, MultiPropertyCmd* multiCmd);
    // A grid over the bounds of the points, empty with none
    static std::vector<PolygonPoint> getPolygonGrid(const std::vector<PolygonPoint>& points, unsigned int columns, unsigned int rows);

    // Fills a Texture with the editor built-in default skybox cubemap.
    static void setDefaultSkyTexture(Texture& outTexture);

    // a template shader file, and one written under shaders/
    static std::string getShaderTemplate(ShaderType shaderType);
    static std::string writeShaderTemplate(const std::filesystem::path& projectRoot, const std::string& desiredName, ShaderType shaderType);
    // a shader graph template, and one written under shaders/
    static std::string getShaderGraphTemplate(ShaderType shaderType);
    static std::string writeShaderGraphTemplate(const std::filesystem::path& projectRoot, const std::string& desiredName, ShaderType shaderType);
    // a function graph passing one value through
    static std::string getShaderFunctionTemplate();
    // a script graph with the two events most scripts start from
    static std::string getLogicGraphTemplate();
    // a logic graph's language: its own, else the project's
    static LogicLanguage getLogicLanguage(const Project* project, const GraphDocument& graph);
    static LogicLanguage getLogicLanguage(const Project* project, const std::filesystem::path& graph);
    // a graph as the project writes it
    static GraphResult compileLogicGraph(const Project* project, const GraphDocument& graph, const std::filesystem::path& path);
    // a graph's hidden script; empty outside the Lua directory
    static std::filesystem::path getLogicScriptPath(const Project* project, const std::filesystem::path& graph, LogicLanguage language = LogicLanguage::LUA);
    // the graph a C++ script was written from, empty for any other file
    static std::filesystem::path findLogicGraph(const Project* project, const std::filesystem::path& script);
    static bool writeLogicScript(const Project* project, const std::filesystem::path& graph, const std::string& graphText, const GraphResult& compiled,
                                 LogicLanguage language, std::string& error);
    // the script of a deleted or moved graph, or folder
    static void removeLogicScript(const Project* project, const std::filesystem::path& graph);
    // writes the script when the graph or compiler changed; empty when none
    static std::filesystem::path buildLogicScript(const Project* project, const std::filesystem::path& graph, std::string* error = nullptr);
    // a project copy of an engine shader file
    static std::string copyEngineShaderToProject(const std::filesystem::path& projectRoot, const std::string& enginePath, const std::string& desiredName);
    // the engine's shader files of a type; project files win
    static std::vector<std::string> getEngineShaders(ShaderType shaderType);
    static bool isEngineShader(const std::string& path);
    // a shader file from the project, else the engine library
    static bool readShaderSource(const std::filesystem::path& projectRoot, const std::string& path, std::string& source);
    // the shader a component draws with, its own or the scene's
    static std::string getComponentShader(Scene* scene, ComponentType cpType, ShaderType shaderType, Entity entity, int submesh = -1);

    // Builds a MultiPropertyCmd that removes tile at tileIndex from a TilemapComponent.
    // Returns the command (caller must add it to CommandHandle) or nullptr if invalid.
    static Command* buildDeleteTileCmd(Project* project, uint32_t sceneId, Entity entity, unsigned int tileIndex);

    // Builds a PropertyCmd that removes the instances at the indices from an InstancedMeshComponent.
    // Returns the command (caller must add it to CommandHandle) or nullptr if invalid.
    static Command* buildDeleteInstancesCmd(Project* project, uint32_t sceneId, Entity entity, std::vector<int> indices);

    // Builds a PropertyCmd that duplicates the instance at instanceIndex in an InstancedMeshComponent.
    // Returns the command (caller must add it to CommandHandle) or nullptr if invalid.
    static Command* buildDuplicateInstanceCmd(Project* project, uint32_t sceneId, Entity entity, unsigned int instanceIndex);

    // Builds a MultiPropertyCmd that duplicates tile at tileIndex in a TilemapComponent.
    // The new tile is placed with a small offset. Returns nullptr if invalid or array is full.
    static Command* buildDuplicateTileCmd(Project* project, uint32_t sceneId, Entity entity, unsigned int tileIndex);

    // Adds the change of all tile animation frames to the command
    static void setTileFrames(MultiPropertyCmd* multiCmd, Project* project, uint32_t sceneId, Entity entity, const TilemapComponent& tilemap, std::vector<TileFrameData> frames);
    // Same, with the frames moved to the new rect indices, -1 drops them
    static void remapTileFrames(MultiPropertyCmd* multiCmd, Project* project, uint32_t sceneId, Entity entity, const TilemapComponent& tilemap, const std::vector<int>& rectRemap);
};

} // namespace doriax::editor
