// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#include "ModelLoadCmd.h"

#include "Stream.h"
#include "Out.h"
#include "util/ProjectUtils.h"
#include "util/ScopedRedoEntityIds.h"
#include "Engine.h"
#include "subsystem/MeshSystem.h"
#include "Backend.h"
#include <algorithm>
#include <cstdlib>
#include <fstream>
#include <map>
#include <set>
#include <unordered_map>
#include <unordered_set>

using namespace doriax;

editor::ModelLoadCmd::ModelLoadCmd(Project* project, uint32_t sceneId, Entity entity, const std::string& modelPath){
    this->project = project;
    this->sceneId = sceneId;
    this->entity = entity;
    this->modelPath = modelPath;

    this->wasModified = project->getScene(sceneId)->isModified;
}

editor::ModelLoadCmd::ModelLoadCmd(Project* project, uint32_t sceneId, Entity entity, const std::string& modelPath, bool mergeStaticMeshes)
    : ModelLoadCmd(project, sceneId, entity, modelPath) {
    hasMergeStaticMeshesOverride = true;
    mergeStaticMeshesOverride = mergeStaticMeshes;
}

editor::ModelLoadCmd::ModelLoadCmd(Project* project, uint32_t sceneId, const std::string& entityName, const Vector3& position, const std::string& modelPath){
    this->project = project;
    this->sceneId = sceneId;
    this->entity = NULL_ENTITY;
    this->modelPath = modelPath;

    this->wasModified = project->getScene(sceneId)->isModified;

    createEntityCmd = new CreateEntityCmd(project, sceneId, entityName, EntityCreationType::MODEL);
    createEntityCmd->addProperty<Vector3>(ComponentType::Transform, "position", position);
}

editor::ModelLoadCmd::ModelLoadCmd(Project* project, uint32_t sceneId, const std::string& entityName, Entity parent, const Vector3& position, const Quaternion& rotation, const Vector3& scale, const std::string& modelPath){
    this->project = project;
    this->sceneId = sceneId;
    this->entity = NULL_ENTITY;
    this->modelPath = modelPath;

    this->wasModified = project->getScene(sceneId)->isModified;

    createEntityCmd = new CreateEntityCmd(project, sceneId, entityName, EntityCreationType::MODEL, parent);
    createEntityCmd->setQuiet(true);
    createEntityCmd->addProperty<Vector3>(ComponentType::Transform, "position", position);
    createEntityCmd->addProperty<Quaternion>(ComponentType::Transform, "rotation", rotation);
    createEntityCmd->addProperty<Vector3>(ComponentType::Transform, "scale", scale);
}

editor::ModelLoadCmd::~ModelLoadCmd(){
    if (cancelFlag) cancelFlag->store(true);
    if (asyncPending){
        Scene* scene = project->getScene(sceneId)->scene;
        scene->getSystem<MeshSystem>()->cancelAsyncModelLoad(entity, modelPath);
        setLoading(false);
    }
    if (oldSubEntitiesDeleteCmd) {
        delete oldSubEntitiesDeleteCmd;
        oldSubEntitiesDeleteCmd = nullptr;
    }
    if (createEntityCmd) {
        delete createEntityCmd;
        createEntityCmd = nullptr;
    }
}

std::vector<Entity> editor::ModelLoadCmd::collectModelDeleteRoots(Scene* scene, const ModelComponent& model) {
    std::vector<Entity> roots;
    roots.insert(roots.end(), model.animations.begin(), model.animations.end());

    if (!model.nodesIdMapping.empty()) {
        // Nodes still under a model node go with it; a part the user moved out is its own root
        std::vector<Entity> nodeRoots;
        for (const auto& node : model.nodesIdMapping) {
            Transform* transform = scene->findComponent<Transform>(node.second);
            if (transform && !ProjectUtils::isModelNode(model, transform->parent)) {
                nodeRoots.push_back(node.second);
            }
        }
        // Undo restores each root at its old transform index, so earlier roots must come first
        std::sort(nodeRoots.begin(), nodeRoots.end(), [scene](Entity a, Entity b) {
            return ProjectUtils::getTransformIndex(scene, a) < ProjectUtils::getTransformIndex(scene, b);
        });
        roots.insert(roots.end(), nodeRoots.begin(), nodeRoots.end());
        return roots;
    }

    if (model.skeleton != NULL_ENTITY) {
        roots.push_back(model.skeleton);
    }
    for (const auto* mapping : {&model.meshNodesMapping, &model.emptyNodesMapping}) {
        for (const auto& node : *mapping) {
            roots.push_back(node.second);
        }
    }
    return roots;
}

bool editor::ModelLoadCmd::isMappedMeshNode(const ModelComponent& model, Entity entity) {
    for (const auto& node : model.meshNodesMapping) {
        if (node.second == entity) {
            return true;
        }
    }
    return false;
}

editor::ModelLoadCmd::NodeRef editor::ModelLoadCmd::makeNodeRef(const ModelComponent& model, int nodeIndex, bool bone) {
    // Use the file's name even if the user renamed the entity; unnamed nodes use their index.
    return {nodeIndex, MeshSystem::getModelNodeName(model, nodeIndex), bone};
}

Entity editor::ModelLoadCmd::findModelNode(const ModelComponent& model, const NodeRef& ref) {
    if (ref.index < 0) {
        return NULL_ENTITY;
    }

    // The flat path keeps parts, bones and empties in their own maps, and a re-export can switch paths
    const auto& own = !model.nodesIdMapping.empty() ? model.nodesIdMapping : ref.bone ? model.bonesIdMapping : model.meshNodesMapping;
    std::vector<std::pair<int, Entity>> nodes(own.begin(), own.end());
    nodes.insert(nodes.end(), model.emptyNodesMapping.begin(), model.emptyNodesMapping.end());
    // Same index and name first, then the name alone, then the index alone.
    auto sameIndex = std::find_if(nodes.begin(), nodes.end(), [&](const auto& node) { return node.first == ref.index; });
    if (sameIndex != nodes.end() && MeshSystem::getModelNodeName(model, ref.index) == ref.name) {
        return sameIndex->second;
    }
    if (!ref.name.empty()) {
        for (const auto& node : nodes) {
            if (MeshSystem::getModelNodeName(model, node.first) == ref.name) {
                return node.second;
            }
        }
    }
    return sameIndex != nodes.end() ? sameIndex->second : NULL_ENTITY;
}

// The local is kept: an offset from a bone is the user's placement, the file drives the rest
void editor::ModelLoadCmd::attachLocal(Scene* scene, Entity child, Entity parent, const LocalPose& pose) {
    scene->addEntityChild(parent, child, false);
    Transform& transform = scene->getComponent<Transform>(child);
    transform.position = pose.position;
    transform.rotation = pose.rotation;
    transform.scale = pose.scale;
    transform.needUpdate = true;
}

std::unordered_map<Entity, editor::ModelLoadCmd::NodeRef> editor::ModelLoadCmd::mapModelNodes(Scene* scene, const ModelComponent& model) {
    std::unordered_map<Entity, NodeRef> modelNodes;
    for (const auto& node : model.nodesIdMapping) {
        modelNodes.emplace(node.second, makeNodeRef(model, node.first, scene->findComponent<BoneComponent>(node.second) != nullptr));
    }
    for (const auto* mapping : {&model.meshNodesMapping, &model.emptyNodesMapping}) {
        for (const auto& node : *mapping) {
            modelNodes.emplace(node.second, makeNodeRef(model, node.first, false));
        }
    }
    for (const auto& bone : model.bonesIdMapping) {
        modelNodes.emplace(bone.second, makeNodeRef(model, bone.first, true));
    }
    return modelNodes;
}

std::vector<editor::ModelLoadCmd::ParkedEntity> editor::ModelLoadCmd::collectAttachments(SceneProject* sceneProject, Entity modelEntity, const ModelComponent& model) {
    Scene* scene = sceneProject->scene;
    std::unordered_map<Entity, NodeRef> modelNodes = mapModelNodes(scene, model);

    std::vector<ParkedEntity> attachments;
    for (Entity candidate : sceneProject->entities) {
        Transform* transform = scene->findComponent<Transform>(candidate);
        if (!transform || candidate == modelEntity || modelNodes.count(candidate)) {
            continue;
        }
        auto parent = modelNodes.find(transform->parent);
        if (parent == modelNodes.end()) {
            continue;
        }
        ParkedEntity parked;
        parked.entity = candidate;
        parked.oldParent = transform->parent;
        parked.parent = parent->second;
        parked.pose = {transform->position, transform->rotation, transform->scale};
        attachments.push_back(parked);
    }
    return attachments;
}

static bool isAtPose(const Transform& transform, const Matrix4& pose) {
    Vector3 position, scale;
    Quaternion rotation;
    pose.decompose(position, scale, rotation);
    return transform.position.distance(position) <= 1e-4f * (1.0f + position.length()) &&
        transform.scale.distance(scale) <= 1e-4f * (1.0f + scale.length()) &&
        std::abs(transform.rotation.dot(rotation)) >= 1.0f - 1e-5f;
}

// Entities of a scene that the file of a closed scene points at, NULL_ENTITY if it may be any
static const std::set<Entity>& getFileReferences(const fs::path& file, uint32_t sceneId) {
    // every instance of a changed model asks, the file is read once
    static std::map<std::pair<fs::path, uint32_t>, std::pair<fs::file_time_type, std::set<Entity>>> known;
    std::error_code ec;
    const fs::file_time_type time = fs::last_write_time(file, ec);
    auto [entry, added] = known.try_emplace({file, sceneId});
    std::set<Entity>& references = entry->second.second;
    if (!added && entry->second.first == time) {
        return references;
    }
    entry->second.first = time;
    references.clear();

    // a script property has its value some lines above its sceneId
    std::ifstream stream(file, std::ios::binary);
    const std::string scene = "sceneId: " + std::to_string(sceneId);
    Entity value = NULL_ENTITY;
    for (std::string line; std::getline(stream, line);) {
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        const size_t key = line.find_first_not_of(" -");
        if (key == std::string::npos) {
            continue;
        }
        if (line.find('-') < key) {
            value = NULL_ENTITY;
        }
        if (line.compare(key, 7, "value: ") == 0) {
            value = static_cast<Entity>(std::strtoul(line.c_str() + key + 7, nullptr, 10));
        } else if (line.compare(key, std::string::npos, scene) == 0) {
            references.insert(value);
        }
    }
    return references;
}

// A script, joint or clip of the user that points at a part, also from another scene
static bool arePartsReferenced(editor::Project* project, uint32_t sceneId, const ModelComponent& model) {
    std::vector<Entity> own;
    editor::ProjectUtils::collectModelEntities(project->getScene(sceneId)->scene, model, own);
    if (own.empty()) {
        return false;
    }
    const std::unordered_set<Entity> parts(own.begin(), own.end());

    for (uint32_t relatedId : project->getRelatedScenes(sceneId)) {
        const editor::SceneProject* sceneProject = project->getScene(relatedId);
        const bool sameScene = relatedId == sceneId;
        Scene* scene = sceneProject->scene;
        if (!scene) {
            if (sceneProject->filepath.empty()) {
                continue;
            }
            const std::set<Entity>& references = getFileReferences(project->getProjectPath() / sceneProject->filepath, sceneId);
            if (references.count(NULL_ENTITY) || std::any_of(own.begin(), own.end(), [&](Entity part) { return references.count(part) > 0; })) {
                return true;
            }
            continue;
        }
        for (Entity candidate : sceneProject->entities) {
            if (sameScene && parts.count(candidate)) {
                continue;
            }
            for (editor::ComponentType type : editor::Catalog::findComponents(scene, candidate)) {
                // a model refers to its own nodes, the others to no entity
                if (type == editor::ComponentType::ModelComponent || type == editor::ComponentType::MeshComponent || type == editor::ComponentType::Transform) {
                    continue;
                }
                for (const auto& [name, property] : editor::Catalog::findEntityProperties(scene, candidate, type)) {
                    Entity target = NULL_ENTITY;
                    if (property.ref && property.type == editor::PropertyType::Entity && sameScene) {
                        target = *static_cast<Entity*>(property.ref);
                    } else if (property.ref && property.type == editor::PropertyType::EntityReference) {
                        const EntityReference& reference = *static_cast<EntityReference*>(property.ref);
                        target = reference.sceneId == (sameScene ? 0 : sceneId) ? reference.entity : NULL_ENTITY;
                    }
                    if (target != NULL_ENTITY && parts.count(target)) {
                        return true;
                    }
                }
            }
        }
    }
    return false;
}

// What the scene has of the file, which may have changed while closed
static MeshSystem::ModelTrackSources getSceneTrackSources(Scene* scene, const ModelComponent& model) {
    MeshSystem::ModelTrackSources sources = MeshSystem::getModelTrackSources(model);
    if (model.animationTracksMapping.empty() && !model.animations.empty()) {
        return sources; // saved by v0.8.5
    }

    std::set<std::string> newClips;
    for (auto source = sources.begin(); source != sources.end();) {
        const auto& [clip, node, path] = *source;
        ModelTrackKeys keys;
        if (!path.empty() && !model.animationTracksMapping.count(*source) && MeshSystem::getModelTrackKeys(model, clip, node, path, keys)) {
            newClips.insert(clip);
            source = sources.erase(source);
        } else {
            ++source;
        }
    }
    for (const auto& [source, track] : model.animationTracksMapping) {
        newClips.erase(std::get<0>(source));
    }
    for (Entity clip : model.animations) {
        newClips.erase(scene->getEntityName(clip));
    }
    for (const std::string& clip : newClips) {
        sources.erase({clip, "", ""});
    }
    return sources;
}

// Whether a rebuild of the parts would lose what the user made of them. Notes the ones that
// are as the file has them, which follow it when they are kept.
bool editor::ModelLoadCmd::checkPartEdits(SceneProject* sceneProject, ModelComponent& model) {
    Scene* scene = sceneProject->scene;
    const bool flat = model.nodesIdMapping.empty();
    bool edited = (flat && ProjectUtils::hasCustomMeshParenting(scene, entity)) ||
        (project->isEntityInBundle(sceneId, entity) && ProjectUtils::hasTrackedModelEntities(scene, model, sceneProject->entities)) ||
        arePartsReferenced(project, sceneId, model);

    for (const auto& [part, pose] : scene->getSystem<MeshSystem>()->getModelNodePoses(entity, model)) {
        if (isAtPose(scene->getComponent<Transform>(part), pose)) {
            fileParts.insert(part);
        } else if (flat && !scene->findComponent<BoneComponent>(part)) { // a clip moves the others
            edited = true;
        }
    }

    for (const auto& node : mapModelNodes(scene, model)) {
        for (ComponentType type : Catalog::findComponents(scene, node.first)) {
            edited = edited || (type != ComponentType::Transform && type != ComponentType::MeshComponent &&
                type != ComponentType::SkinComponent && type != ComponentType::BoneComponent);
        }
    }

    if (model.gltfModel && !model.animationTracksMapping.empty()) {
        fileTracks = Stream::getModelBackedTracks(scene, nullptr, entity);
        for (const auto& [source, track] : model.animationTracksMapping) {
            edited = edited || (scene->isEntityCreated(track.entity) && !fileTracks.count(track.entity));
        }
    }
    return edited;
}

void editor::ModelLoadCmd::shareInBundle(Entity part, ComponentType type, const std::vector<std::string>& properties) {
    if (project->isEntityInBundle(sceneId, part)) {
        project->bundlePropertyChanged(sceneId, part, type, properties);
    }
}

void editor::ModelLoadCmd::setPartPose(Scene* scene, Entity part, const LocalPose& pose) {
    Transform& transform = scene->getComponent<Transform>(part);
    transform.position = pose.position;
    transform.rotation = pose.rotation;
    transform.scale = pose.scale;
    transform.needUpdate = true;
    shareInBundle(part, ComponentType::Transform, {"position", "rotation", "scale"});
}

// A first clip or a second mesh takes the file's root transform from the model to the parts
void editor::ModelLoadCmd::followRootTransform(Scene* scene, const std::vector<Entity>& entities) {
    const ModelComponent& model = scene->getComponent<ModelComponent>(entity);
    const std::optional<Matrix4> newRoot = MeshSystem::getModelRootTransform(model);
    if (!oldRootKnown || !model.gltfModel || oldRoot.has_value() == newRoot.has_value()) {
        return;
    }
    const Matrix4 change = newRoot ? *newRoot : oldRoot->inverse();
    if (change == Matrix4()) {
        return;
    }

    rootMoved = true;
    for (Entity moved : entities) {
        Transform* transform = scene->findComponent<Transform>(moved);
        if (!transform || (moved != entity && transform->parent != entity)) {
            continue;
        }
        const LocalPose old = {transform->position, transform->rotation, transform->scale};
        const fs::path bundlePath = project->findEntityBundlePathFor(sceneId, moved);
        const EntityBundle* bundle = project->getEntityBundle(bundlePath);
        const Entity shared = bundle && !bundle->hasComponentOverride(sceneId, moved, ComponentType::Transform)
            ? bundle->getRegistryEntity(sceneId, moved) : NULL_ENTITY;
        if (shared == NULL_ENTITY) {
            oldPoses.push_back({moved, old});
        } else if (!movedBundleParts->insert({bundlePath, shared}).second) {
            continue; // by another instance
        }
        const Matrix4 local = Matrix4::translateMatrix(old.position) * old.rotation.getRotationMatrix() * Matrix4::scaleMatrix(old.scale);
        LocalPose pose;
        (moved == entity ? local * change : change.inverse() * local).decompose(pose.position, pose.scale, pose.rotation);
        setPartPose(scene, moved, pose);
    }
}

// The kept parts and clips the user did not change take what the file has now
void editor::ModelLoadCmd::followFile(Scene* scene, ModelComponent& model) {
    std::shared_ptr<MeshSystem> meshSys = scene->getSystem<MeshSystem>();
    for (const auto& [part, matrix] : meshSys->getModelNodePoses(entity, model)) {
        const Transform& transform = scene->getComponent<Transform>(part);
        LocalPose pose;
        matrix.decompose(pose.position, pose.scale, pose.rotation);
        if (BoneComponent* bone = scene->findComponent<BoneComponent>(part)) {
            bone->bindPosition = pose.position;
            bone->bindRotation = pose.rotation;
            bone->bindScale = pose.scale;
        }
        if (fileParts.count(part) && !isAtPose(transform, matrix)) {
            oldPoses.push_back({part, {transform.position, transform.rotation, transform.scale}});
            setPartPose(scene, part, pose);
        }
        if (Body3DComponent* body = scene->findComponent<Body3DComponent>(part)) {
            body->needReloadBody = true;
        }
    }

    std::unordered_set<Entity> clips;
    for (const auto& [source, track] : model.animationTracksMapping) {
        const auto& [animation, node, path] = source;
        ModelTrackKeys keys;
        if (!fileTracks.count(track.entity) || !MeshSystem::getModelTrackKeys(model, animation, node, path, keys)) {
            continue;
        }
        // the first frame of a track is the one the import made
        ActionFrame* frame = nullptr;
        for (Entity clip : model.animations) {
            AnimationComponent* component = scene->findComponent<AnimationComponent>(clip);
            for (size_t i = 0; component && !frame && i < component->actions.size(); i++) {
                if (component->actions[i].action == track.entity) {
                    frame = &component->actions[i];
                    frame->duration = keys.keyframe.times.back();
                    clips.insert(clip);
                }
            }
        }
        meshSys->clearModelTrackKeys(track.entity);
        meshSys->setModelTrackKeys(track.entity, keys);
        for (ComponentType type : Catalog::findComponents(scene, track.entity)) {
            if (type != ComponentType::ActionComponent) {
                shareInBundle(track.entity, type, {});
            }
        }
    }
    for (Entity clip : clips) {
        shareInBundle(clip, ComponentType::AnimationComponent, {});
    }
}

void editor::ModelLoadCmd::recordArrangement(SceneProject* sceneProject, const ModelComponent& model, bool parts) {
    parkedEntities = collectAttachments(sceneProject, entity, model);
    if (!parts) {
        return;
    }

    Scene* scene = sceneProject->scene;
    std::unordered_map<Entity, NodeRef> modelNodes = mapModelNodes(scene, model);
    std::map<int, Entity> defaults = scene->getSystem<MeshSystem>()->getModelNodeDefaultParents(entity, model);
    for (const auto& node : model.meshNodesMapping) {
        Transform* transform = scene->findComponent<Transform>(node.second);
        auto defaultParent = defaults.find(node.first);
        if (!transform || defaultParent == defaults.end() || transform->parent == defaultParent->second) {
            continue;
        }
        MovedPart moved;
        moved.part = makeNodeRef(model, node.first, false);
        auto parent = modelNodes.find(transform->parent);
        if (parent != modelNodes.end()) {
            moved.nodeParent = parent->second;
        } else {
            moved.userParent = transform->parent;
        }
        moved.pose = {transform->position, transform->rotation, transform->scale};
        movedParts.push_back(moved);
    }
}

void editor::ModelLoadCmd::parkEntities(SceneProject* sceneProject, Entity modelEntity, const std::vector<ParkedEntity>& parked) {
    if (parked.empty()) return;
    Scene* scene = sceneProject->scene;
    for (const ParkedEntity& entry : parked) {
        if (scene->isEntityCreated(entry.entity)) {
            scene->addEntityChild(modelEntity, entry.entity, true);
        }
    }
    ProjectUtils::sortEntitiesByTransformOrder(scene, sceneProject->entities);
}

void editor::ModelLoadCmd::unparkEntities(SceneProject* sceneProject, const std::vector<ParkedEntity>& parked) {
    if (parked.empty()) return;
    Scene* scene = sceneProject->scene;
    for (const ParkedEntity& entry : parked) {
        if (scene->isEntityCreated(entry.entity) && scene->isEntityCreated(entry.oldParent)) {
            attachLocal(scene, entry.entity, entry.oldParent, entry.pose);
        }
    }
    ProjectUtils::sortEntitiesByTransformOrder(scene, sceneProject->entities);
}

void editor::ModelLoadCmd::attachToNodes(Scene* scene, const ModelComponent& model, const std::vector<ParkedEntity>& parked) {
    for (const ParkedEntity& entry : parked) {
        if (!scene->isEntityCreated(entry.entity)) {
            continue;
        }
        Entity parent = findModelNode(model, entry.parent);
        if (parent == NULL_ENTITY) {
            Out::warning("Node %d '%s' is no longer in '%s', '%s' was moved to the model", entry.parent.index,
                entry.parent.name.c_str(), model.filename.c_str(), scene->getEntityName(entry.entity).c_str());
            continue;
        }
        attachLocal(scene, entry.entity, parent, entry.pose);
    }
}

void editor::ModelLoadCmd::restoreArrangement(SceneProject* sceneProject, const ModelComponent& model) {
    if (parkedEntities.empty() && movedParts.empty()) return;
    Scene* scene = sceneProject->scene;
    std::shared_ptr<MeshSystem> meshSys = scene->getSystem<MeshSystem>();

    attachToNodes(scene, model, parkedEntities);

    // Validate against the complete new hierarchy before detaching any parts.
    struct Placement {
        Entity part;
        Entity parent;
        Entity defaultParent;
        const MovedPart* moved;
    };
    std::vector<Placement> placements;
    std::unordered_set<Entity> placedParts;
    for (const MovedPart& moved : movedParts) {
        Entity part = findModelNode(model, moved.part);
        Entity parent = moved.userParent != NULL_ENTITY ? moved.userParent : findModelNode(model, moved.nodeParent);
        std::string reason;
        if (part == NULL_ENTITY || !isMappedMeshNode(model, part)) {
            reason = "it is no longer a mesh part";
        } else if (placedParts.count(part)) {
            reason = "another saved part already matched this node";
        } else if (meshSys->canEditModelPart(model, part, &reason) && (parent == NULL_ENTITY || !scene->isEntityCreated(parent))) {
            reason = "its parent is gone";
        }
        if (!reason.empty()) {
            Out::warning("Mesh part %d '%s' of '%s' stays where the file puts it: %s", moved.part.index,
                moved.part.name.c_str(), model.filename.c_str(), reason.c_str());
            continue;
        }
        placedParts.insert(part);
        placements.push_back({part, parent, scene->getComponent<Transform>(part).parent, &moved});
    }
    // Detach all accepted parts so reversing a parent/child arrangement is independent of index order.
    for (const Placement& placement : placements) {
        scene->addEntityChild(entity, placement.part, false);
    }
    for (const Placement& placement : placements) {
        if (placement.part == placement.parent || scene->isParentOf(placement.part, placement.parent)) {
            Out::warning("Cannot restore mesh part %d '%s' of '%s': it would contain its parent",
                placement.moved->part.index, placement.moved->part.name.c_str(), model.filename.c_str());
            // Back to where the loader put it, unless that is now below the part as well
            if (!scene->isParentOf(placement.part, placement.defaultParent)) {
                scene->addEntityChild(placement.defaultParent, placement.part, false);
            }
            continue;
        }
        attachLocal(scene, placement.part, placement.parent, placement.moved->pose);
    }

    ProjectUtils::sortEntitiesByTransformOrder(scene, sceneProject->entities);
}

ResourceLoadState editor::ModelLoadCmd::tryLoad(){
    Scene* scene = project->getScene(sceneId)->scene;
    Entity firstIds = firstRunIds;
    ScopedRedoEntityIds redoIds(*scene, firstIds);
    std::shared_ptr<MeshSystem> meshSys = scene->getSystem<MeshSystem>();
    const ResourceLoadState state = meshSys->loadModel(entity, modelPath, MeshSystem::isObjFile(modelPath), Engine::isAsyncLoading(), reuseHierarchy, isNewModel);
    if (state == ResourceLoadState::Finished){
        if (reuseHierarchy && oldSources){
            ModelComponent& model = scene->getComponent<ModelComponent>(entity);
            const MeshSystem::ModelTrackSources sources = MeshSystem::getModelTrackSources(model);
            if (!project->isEntityInBundle(sceneId, entity)){
                meshSys->createModelClips(entity, model, *oldSources);
            }else if (!std::includes(oldSources->begin(), oldSources->end(), sources.begin(), sources.end())){
                Out::warning("New clips or tracks of '%s' are not added to '%s', which is in a bundle: insert the model into the bundle again",
                    modelPath.c_str(), scene->getEntityName(entity).c_str());
            }
        }
        firstRunIds = firstIds;
    }
    return state;
}

void editor::ModelLoadCmd::finalizeLoad(){
    SceneProject* sceneProject = project->getScene(sceneId);
    Scene* scene = sceneProject->scene;

    ModelComponent& newModel = scene->getComponent<ModelComponent>(entity);
    newModel.needUpdateModel = false;

    // asked together with another file, which only now is known
    std::string reason;
    if (newModel.mergeStaticMeshes && !scene->getSystem<MeshSystem>()->canMergeStaticModel(newModel, &reason)) {
        Out::warning("Model '%s' is not merged: %s", newModel.filename.c_str(), reason.c_str());
        newModel.mergeStaticMeshes = false;
        newModel.loadedMergeStaticMeshes = false;
    }

    const std::vector<Entity> oldEntities = sceneProject->entities;
    // those of a file that follows a bundle are not saved, each load makes them
    const EntityBundle* bundle = project->getEntityBundle(project->findEntityBundlePathFor(sceneId, entity));
    std::vector<Entity> newSubEntities;
    if (!bundle || (!reuseHierarchy && !bundle->isComponentShared(sceneId, entity, ComponentType::ModelComponent))) {
        ProjectUtils::collectModelEntities(scene, newModel, newSubEntities);
    }
    for (const auto& e : newSubEntities){
        if (std::find(sceneProject->entities.begin(), sceneProject->entities.end(), e) == sceneProject->entities.end()){
            sceneProject->entities.push_back(e);
        }
    }
    // Nodes come in file order, which often lists children before their parents
    ProjectUtils::sortEntitiesByTransformOrder(scene, sceneProject->entities);

    if (sameModelFile) {
        restoreArrangement(sceneProject, newModel);
        followRootTransform(scene, oldEntities);
    }
    if (reuseHierarchy) {
        followFile(scene, newModel);

        // a kept part the file lost is a plain entity, but not if no list has it
        std::vector<Entity> kept = sceneProject->entities;
        ProjectUtils::collectModelEntities(scene, newModel, kept);
        for (Entity part : reusedEntities) {
            if (std::find(kept.begin(), kept.end(), part) == kept.end() && scene->isEntityCreated(part)) scene->destroyEntity(part);
        }
    }

    // Put back on whichever mesh the primitive ended up in, which a merge change moves.
    scene->getSystem<MeshSystem>()->applySubmeshOverrides(savedSubmeshOverrides, entity, newModel);
    if (sameModelFile && !reuseHierarchy) {
        scene->getSystem<MeshSystem>()->applyMeshSettings(savedMeshSettings, entity, newModel);
    }

    sceneProject->isModified = true;
    shareFileInBundle();
}

void editor::ModelLoadCmd::shareFileInBundle(){
    if (!project->isEntityInBundle(sceneId, entity)) return;

    std::vector<std::string> properties = {"filename"};
    if (mergeStaticMeshesChanged) properties.push_back("mergeStaticMeshes");
    project->bundlePropertyChanged(sceneId, entity, ComponentType::ModelComponent, properties);
    if (!sameModelFile || mergeStaticMeshesChanged) project->bundleModelNodesChanged(sceneId, entity);
}

// No file: the entity keeps all but the model
void editor::ModelLoadCmd::clearModel(){
    SceneProject* sceneProject = project->getScene(sceneId);
    Scene* scene = sceneProject->scene;

    ModelComponent& model = scene->getComponent<ModelComponent>(entity);
    const bool hadFile = !model.filename.empty();
    ProjectUtils::clearModelNodes(model);
    // the file data goes, as when the component is removed
    scene->getSystem<MeshSystem>()->destroyModel(model);
    model.needUpdateModel = false;

    // the file built the mesh and skin of the entity itself
    if (hadFile && scene->findComponent<MeshComponent>(entity)){
        scene->removeComponent<MeshComponent>(entity);
    }
    if (hadFile && scene->findComponent<SkinComponent>(entity)){
        scene->removeComponent<SkinComponent>(entity);
    }

    sceneProject->isModified = true;
    if (project->isEntityInBundle(sceneId, entity)){
        project->bundlePropertyChanged(sceneId, entity, ComponentType::ModelComponent, {"filename"});
    }
}

// saves and Play wait for it
void editor::ModelLoadCmd::setLoading(bool loading){
    if (asyncPending != loading) project->addModelLoads(loading ? 1 : -1);
    asyncPending = loading;
}

void editor::ModelLoadCmd::schedulePoll(){
    auto cancel = cancelFlag;
    Backend::getApp().enqueueMainThreadTask([this, cancel]() {
        if (cancel->load()) return;
        // deleted, or given another file since
        const ModelComponent* model = project->getScene(sceneId)->scene->findComponent<ModelComponent>(entity);
        if (!model || model->loadingFilename != modelPath){
            setLoading(false);
            return;
        }
        const ResourceLoadState state = tryLoad();
        if (state == ResourceLoadState::Loading){
            schedulePoll();
            return;
        }
        setLoading(false);
        if (state == ResourceLoadState::Finished){
            finalizeLoad();
            return;
        }
        SceneProject* sceneProject = project->getScene(sceneId);
        if (isNewModel){
            sceneProject->scene->getComponent<ModelComponent>(entity).filename.clear();
        }else{
            restoreModel(sceneProject);
            restored = true;
        }
        sceneProject->isModified = true;
    });
}

bool editor::ModelLoadCmd::execute(){
    restored = false;

    // An FBX loads from its import, created here the first time
    if (!modelPath.empty() && !project->prepareModelFile(modelPath)) {
        return false;
    }

    if (createEntityCmd) {
        if (!createEntityCmd->execute()) {
            return false;
        }
        entity = createEntityCmd->getEntity();
    }

    SceneProject* sceneProject = project->getScene(sceneId);
    Scene* scene = sceneProject->scene;

    Signature signature = scene->getSignature(entity);
    if (!signature.test(scene->getComponentId<Transform>())){
        Out::error("Entity %lu does not have a Transform component", entity);
        return false;
    }
    if (!signature.test(scene->getComponentId<ModelComponent>())){
        Out::error("Entity %lu does not have a ModelComponent", entity);
        return false;
    }
    // an instance takes its nodes from the bundle
    if (modelPath.empty() && project->isEntityInBundle(sceneId, entity)){
        Out::warning("Cannot clear the model file of an entity in a bundle");
        return false;
    }

    Transform& transform = scene->getComponent<Transform>(entity);
    MeshComponent* mesh = scene->findComponent<MeshComponent>(entity);
    ModelComponent& model = scene->getComponent<ModelComponent>(entity);

    // of the file it has: the load itself refuses another one that can't merge
    if (hasMergeStaticMeshesOverride && mergeStaticMeshesOverride &&
            MeshSystem::getModelFilenameKey(model.filename) == MeshSystem::getModelFilenameKey(modelPath)) {
        std::string reason;
        if (!scene->getSystem<MeshSystem>()->canMergeStaticModel(model, &reason)) {
            Out::warning("Cannot merge static model '%s': %s", model.filename.c_str(), reason.c_str());
            return false;
        }
        if (ProjectUtils::hasCustomMeshParenting(scene, entity)) {
            Out::warning("Cannot merge static model '%s': reset the mesh parenting first", model.filename.c_str());
            return false;
        }
    }

    // Save old component state
    const bool firstExecution = !oldModel.IsMap();
    if (firstExecution) {
        // also while its first file still loads
        isNewModel = model.filename.empty() ||
            (!model.needUpdateModel && model.loadedFilename.empty() && !model.loadingFilename.empty());
    }
    oldTransform = Stream::encodeTransform(transform);
    oldMesh = mesh ? Stream::encodeMeshComponent(*mesh, false, false) : YAML::Node();
    oldModel = Stream::encodeModelComponent(model);

    // This is an import option for the current model asset, not an entity-wide preference.
    // A regular file assignment therefore returns to the default hierarchy behavior; the
    // explicit Structure action is the only path that opts a model into static merging.
    const bool requestedMergeStaticMeshes = hasMergeStaticMeshesOverride
        ? mergeStaticMeshesOverride
        : false;
    mergeStaticMeshesChanged = model.mergeStaticMeshes != requestedMergeStaticMeshes;

    sameModelFile = MeshSystem::getModelFilenameKey(model.filename) == MeshSystem::getModelFilenameKey(modelPath);

    // Only a reload that would throw away what the user made of the parts keeps them and
    // refreshes their geometry in place. Everything else rebuilds, so node changes still apply.
    if (firstExecution) {
        reuseHierarchy = sameModelFile && !mergeStaticMeshesChanged && checkPartEdits(sceneProject, model);
    }
    oldRootKnown = model.gltfModel != nullptr;
    oldRoot = MeshSystem::getModelRootTransform(model);
    rootMoved = false;

    if (firstExecution && reuseHierarchy) {
        ProjectUtils::collectModelEntities(scene, model, reusedEntities);
        if (model.gltfModel) {
            oldSources = getSceneTrackSources(scene, model);
        }
    } else if (reuseHierarchy) {
        // after an undo the scene has loaded some of them, with other ids
        removeAddedParts(sceneProject);
    }

    // A different asset is a fresh import and its own materials win. Reloading the same file keeps
    // the submesh edits, taken now because the meshes holding them are deleted below. A reuse keeps
    // those meshes, so the loader restores them and these ordinals would be the pre-remap ones.
    if (sameModelFile && !reuseHierarchy) {
        savedSubmeshOverrides = scene->getSystem<MeshSystem>()->collectSubmeshOverrides(entity, model);
    } else if (!sameModelFile && mesh) {
        for (unsigned int i = 0; i < mesh->numSubmeshes; i++) {
            mesh->submeshes[i].overrideFields = 0;
        }
    }
    // The settings go back on a reload of the same file, and on the runtime nodes an undo builds
    // again. Only the first run has the parsed glTF to name their nodes, so a redo keeps them.
    if (firstExecution) {
        savedMeshSettings = scene->getSystem<MeshSystem>()->collectMeshSettings(entity, model, model.filename);
    }

    // Rebuilt nodes get the user's arrangement back by node name. Only the first run has the
    // parsed glTF to name the nodes; a redo reuses what it recorded. Runtime nodes have no delete
    // snapshot, so the entities on them are also kept when the file changes.
    if (firstExecution && !reuseHierarchy && (sameModelFile || !ProjectUtils::hasTrackedModelEntities(scene, model, sceneProject->entities))) {
        recordArrangement(sceneProject, model, sameModelFile);
    } else if (firstExecution && modelPath.empty()) {
        // a cleared model keeps them, under itself
        parkedEntities = collectAttachments(sceneProject, entity, model);
    }
    parkEntities(sceneProject, entity, parkedEntities);

    std::vector<Entity> oldSubEntityRoots;
    if (!reuseHierarchy) {
        oldSubEntityRoots = collectModelDeleteRoots(scene, model);
    }
    if (!oldSubEntityRoots.empty()) {
        oldSubEntitiesDeleteCmd = new DeleteEntityCmd(project, sceneId, oldSubEntityRoots, true);
        if (!oldSubEntitiesDeleteCmd->execute()) {
            delete oldSubEntitiesDeleteCmd;
            oldSubEntitiesDeleteCmd = nullptr;
            unparkEntities(sceneProject, parkedEntities);
            return false;
        }
    }

    // Clear stale model data before loading new model
    oldRuntimeNodesDestroyed = false;
    if (!reuseHierarchy) {
        oldRuntimeNodesDestroyed = ProjectUtils::destroyModelNodes(scene, model);
    }
    model.mergeStaticMeshes = requestedMergeStaticMeshes;
    model.needUpdateModel = false; // the update would load the old file

    if (modelPath.empty()){
        clearModel();
        return true;
    }

    const ResourceLoadState state = tryLoad();
    if (state == ResourceLoadState::Finished){
        finalizeLoad();
        return true;
    }

    if (state == ResourceLoadState::Loading){
        // Load is in progress on a worker thread — accept the command and finalize when ready
        model.filename = modelPath; // what a save or a copy meanwhile keeps
        setLoading(true);
        sceneProject->isModified = true;
        cancelFlag = std::make_shared<std::atomic<bool>>(false);
        schedulePoll();
        return true;
    }

    // Failed at once — restore old state
    restoreTransform(scene);
    restoreMesh(scene);
    scene->getComponent<ModelComponent>(entity) = Stream::decodeModelComponent(oldModel);
    if (oldSubEntitiesDeleteCmd) {
        oldSubEntitiesDeleteCmd->undo();
        delete oldSubEntitiesDeleteCmd;
        oldSubEntitiesDeleteCmd = nullptr;
    }
    rebuildRuntimeNodes(sceneProject);
    unparkEntities(sceneProject, parkedEntities);
    if (createEntityCmd) {
        createEntityCmd->undo();
    }
    return false;
}

// The parent is not encoded, so it stays
void editor::ModelLoadCmd::restoreTransform(Scene* scene){
    Transform& transform = scene->getComponent<Transform>(entity);
    transform = Stream::decodeTransform(oldTransform, &transform);
}

// The load adds or removes the model's own mesh, so this puts back whichever it had
void editor::ModelLoadCmd::restoreMesh(Scene* scene){
    MeshComponent* mesh = scene->findComponent<MeshComponent>(entity);
    if (!oldMesh.IsMap()){
        if (mesh){
            scene->removeComponent<MeshComponent>(entity);
        }
    }else if (mesh){
        *mesh = Stream::decodeMeshComponent(oldMesh);
    }else{
        scene->addComponent<MeshComponent>(entity, Stream::decodeMeshComponent(oldMesh));
    }
}

// Runtime nodes have no snapshot, the restored file builds them again
void editor::ModelLoadCmd::rebuildRuntimeNodes(SceneProject* sceneProject){
    if (!oldRuntimeNodesDestroyed) return;
    oldRuntimeNodesDestroyed = false;

    // with the listed parts back, the load makes the others
    Scene* scene = sceneProject->scene;
    if (ProjectUtils::hasTrackedModelEntities(scene, scene->getComponent<ModelComponent>(entity), sceneProject->entities)) {
        return;
    }

    if (rebuildNodes(sceneProject->scene, entity, savedMeshSettings)) {
        restoreArrangement(sceneProject, sceneProject->scene->getComponent<ModelComponent>(entity));
    }
}

bool editor::ModelLoadCmd::rebuildNodes(Scene* scene, Entity entity, const MeshSystem::MeshSettingsByNode& settings){
    // The mapping points at the destroyed nodes, and the update retries a failed load
    ModelComponent& model = scene->getComponent<ModelComponent>(entity);
    ProjectUtils::clearModelNodes(model);
    model.loadedFilename.clear();
    model.needUpdateModel = true;

    const std::string filename = model.filename;
    std::shared_ptr<MeshSystem> meshSys = scene->getSystem<MeshSystem>();
    const bool loaded = MeshSystem::isObjFile(filename)
        ? meshSys->loadOBJ(entity, filename)
        : meshSys->loadGLTF(entity, filename, false, false, false);
    if (loaded) {
        ModelComponent& loadedModel = scene->getComponent<ModelComponent>(entity);
        loadedModel.needUpdateModel = false;
        meshSys->applyMeshSettings(settings, entity, loadedModel);
    }
    return loaded;
}

void editor::ModelLoadCmd::undo(){
    SceneProject* sceneProject = project->getScene(sceneId);
    Scene* scene = sceneProject->scene;

    if (restored) {
        sceneProject->isModified = wasModified;
        return;
    }

    ModelComponent& model = scene->getComponent<ModelComponent>(entity);
    if (cancelFlag) cancelFlag->store(true);
    // this load, or one the scene started since
    if (!model.loadingFilename.empty()) {
        scene->getSystem<MeshSystem>()->cancelAsyncModelLoad(entity, model.loadingFilename);
    }
    // not after a failed load, the user may have moved it since
    if (isNewModel) restoreTransform(scene);
    restoreModel(sceneProject);
    if (rootMoved) {
        // the file stays the new one, and what is back follows it
        const ModelComponent& restoredModel = scene->getComponent<ModelComponent>(entity);
        if (restoredModel.needUpdateModel) {
            std::shared_ptr<MeshSystem> meshSys = scene->getSystem<MeshSystem>();
            meshSys->loadModel(entity, modelPath, false, false, meshSys->hasModelParts(restoredModel), false);
        }
        followRootTransform(scene, sceneProject->entities);
        oldPoses.clear();
    }

    sceneProject->isModified = wasModified;
    shareFileInBundle();

    if (createEntityCmd) {
        createEntityCmd->undo();
        entity = NULL_ENTITY;
    }
}

// The kept parts stay, without what the file added to them
void editor::ModelLoadCmd::removeAddedParts(SceneProject* sceneProject){
    Scene* scene = sceneProject->scene;
    const ModelComponent& model = scene->getComponent<ModelComponent>(entity);
    const std::vector<Entity> clips = model.animations;

    std::vector<Entity> added;
    ProjectUtils::collectModelEntities(scene, model, added);
    added.erase(std::remove_if(added.begin(), added.end(), [this](Entity part) {
        return std::find(reusedEntities.begin(), reusedEntities.end(), part) != reusedEntities.end();
    }), added.end());
    if (added.empty()) {
        return;
    }
    // a delete command does not see those the scene made
    scene->destroyEntities(added);
    ProjectUtils::reconcileTrackedEntities(scene, sceneProject->entities, project, sceneId);

    for (Entity clip : clips) {
        if (AnimationComponent* animation = scene->findComponent<AnimationComponent>(clip)) {
            std::vector<ActionFrame>& actions = animation->actions;
            actions.erase(std::remove_if(actions.begin(), actions.end(), [&](const ActionFrame& frame) {
                return std::find(added.begin(), added.end(), frame.action) != added.end();
            }), actions.end());
        }
    }
}

// Takes out what the load built and puts back the model it replaced
void editor::ModelLoadCmd::restoreModel(SceneProject* sceneProject){
    Scene* scene = sceneProject->scene;
    ModelComponent& model = scene->getComponent<ModelComponent>(entity);

    // Still in flight, it has created no sub-entities yet
    if (!asyncPending) {
        // The attached entities sit on nodes this load created, which are removed below
        parkEntities(sceneProject, entity, parkedEntities);

        if (reuseHierarchy) {
            removeAddedParts(sceneProject);
        } else {
            std::vector<Entity> newSubEntityRoots = collectModelDeleteRoots(scene, model);
            if (!newSubEntityRoots.empty()) {
                DeleteEntityCmd newSubEntitiesDeleteCmd(project, sceneId, newSubEntityRoots, true);
                newSubEntitiesDeleteCmd.execute();
            }
            ProjectUtils::destroyModelNodes(scene, model); // those not listed
        }
    }

    setLoading(false);

    for (auto old = oldPoses.rbegin(); old != oldPoses.rend(); ++old) {
        setPartPose(scene, old->first, old->second);
    }
    oldPoses.clear();

    // Restore old components
    restoreMesh(scene);
    scene->getComponent<ModelComponent>(entity) = Stream::decodeModelComponent(oldModel);

    if (oldSubEntitiesDeleteCmd) {
        oldSubEntitiesDeleteCmd->undo();
        delete oldSubEntitiesDeleteCmd;
        oldSubEntitiesDeleteCmd = nullptr;
    }
    rebuildRuntimeNodes(sceneProject);
    unparkEntities(sceneProject, parkedEntities);
}

bool editor::ModelLoadCmd::mergeWith(editor::Command* otherCommand){
    return false;
}
