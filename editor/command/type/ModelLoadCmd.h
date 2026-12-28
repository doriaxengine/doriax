// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#pragma once

#include "command/Command.h"
#include "command/type/DeleteEntityCmd.h"
#include "command/type/CreateEntityCmd.h"
#include "Project.h"
#include "math/Vector3.h"
#include "math/Quaternion.h"
#include "subsystem/MeshSystem.h"
#include "yaml-cpp/yaml.h"

#include <atomic>
#include <filesystem>
#include <memory>
#include <optional>
#include <set>
#include <unordered_map>
#include <unordered_set>

namespace doriax::editor{

    class ModelLoadCmd: public Command{

    public:
        // A node hierarchy is rebuilt rather than refreshed, so what the user arranged on it is
        // recorded and put back by node name once the new nodes exist.
        struct NodeRef {
            int index = -1;
            std::string name;
            bool bone = false; // a joint, which the flat skin path keeps apart from a mesh at the same index
        };
        struct LocalPose {
            Vector3 position;
            Quaternion rotation;
            Vector3 scale;
        };
        // An entity the user hung on a model node; parked at the model while the node is rebuilt
        struct ParkedEntity {
            Entity entity = NULL_ENTITY;
            Entity oldParent = NULL_ENTITY;
            NodeRef parent;
            LocalPose pose;
        };
        // What the instances of a bundle share, by its path and registry entity
        typedef std::set<std::pair<std::filesystem::path, Entity>> BundleParts;

    private:
        YAML::Node oldTransform;
        YAML::Node oldMesh;
        YAML::Node oldModel;
        DeleteEntityCmd* oldSubEntitiesDeleteCmd = nullptr;
        // a bundle member's runtime nodes, which no delete command can restore
        bool oldRuntimeNodesDestroyed = false;
        CreateEntityCmd* createEntityCmd = nullptr;
        Entity firstRunIds = NULL_ENTITY;

        Project* project;
        uint32_t sceneId;
        Entity entity;

        std::string modelPath;
        bool hasMergeStaticMeshesOverride = false;
        bool mergeStaticMeshesOverride = false;
        bool mergeStaticMeshesChanged = false;

        ModifiedMark wasModified;
        bool isNewModel = false;
        bool reuseHierarchy = false;
        bool asyncPending = false;
        bool restored = false; // the load failed and the old model is back
        std::shared_ptr<std::atomic<bool>> cancelFlag;

        // Parts the reload keeps, so undo only removes the ones it created
        std::vector<Entity> reusedEntities;
        // Clips and tracks before the reload, a kept model gains the others
        std::optional<MeshSystem::ModelTrackSources> oldSources;
        // Kept parts and tracks that are as the file has them, which follow its changes
        std::unordered_set<Entity> fileParts;
        std::unordered_set<Entity> fileTracks;
        std::vector<std::pair<Entity, LocalPose>> oldPoses;
        // What the model had of the file's root transform, once the old file is known
        bool oldRootKnown = false;
        std::optional<Matrix4> oldRoot;
        bool rootMoved = false;
        std::shared_ptr<BundleParts> movedBundleParts = std::make_shared<BundleParts>();

        // An imported part the user moved away from where the file puts it
        struct MovedPart {
            NodeRef part;
            Entity userParent = NULL_ENTITY; // a local group or the model itself
            NodeRef nodeParent;              // when it was dropped on another model node
            LocalPose pose;
        };
        std::vector<ParkedEntity> parkedEntities;
        std::vector<MovedPart> movedParts;
        // Another file has other nodes, so the parked entities stay on the model
        bool sameModelFile = false;

        // The generated mesh entities are destroyed before the load, so their submesh edits and
        // settings are taken aside here. The edits are empty when the asset itself changed, the
        // settings are always kept for the runtime nodes an undo builds again.
        MeshSystem::SubmeshOverrides savedSubmeshOverrides;
        MeshSystem::MeshSettingsByNode savedMeshSettings;

        static bool isMappedMeshNode(const ModelComponent& model, Entity entity);
        static NodeRef makeNodeRef(const ModelComponent& model, int nodeIndex, bool bone);
        static std::unordered_map<Entity, NodeRef> mapModelNodes(Scene* scene, const ModelComponent& model);
        static Entity findModelNode(const ModelComponent& model, const NodeRef& ref);
        static void attachLocal(Scene* scene, Entity child, Entity parent, const LocalPose& pose);

        bool checkPartEdits(SceneProject* sceneProject, ModelComponent& model);
        void followFile(Scene* scene, ModelComponent& model);
        void followRootTransform(Scene* scene, const std::vector<Entity>& entities);
        void setPartPose(Scene* scene, Entity part, const LocalPose& pose);
        void shareInBundle(Entity part, ComponentType type, const std::vector<std::string>& properties);
        void shareFileInBundle();
        void recordArrangement(SceneProject* sceneProject, const ModelComponent& model, bool parts);
        void restoreArrangement(SceneProject* sceneProject, const ModelComponent& model);

        ResourceLoadState tryLoad();
        void finalizeLoad();
        void clearModel();
        void setLoading(bool loading);
        void schedulePoll();
        void restoreTransform(Scene* scene);
        void restoreMesh(Scene* scene);
        void removeAddedParts(SceneProject* sceneProject);
        void restoreModel(SceneProject* sceneProject);
        void rebuildRuntimeNodes(SceneProject* sceneProject);

    public:
        ModelLoadCmd(Project* project, uint32_t sceneId, Entity entity, const std::string& modelPath);
        ModelLoadCmd(Project* project, uint32_t sceneId, Entity entity, const std::string& modelPath, bool mergeStaticMeshes);
        ModelLoadCmd(Project* project, uint32_t sceneId, const std::string& entityName, const Vector3& position, const std::string& modelPath);
        // Terrain object placement: created quiet, under `parent`, with a local transform
        ModelLoadCmd(Project* project, uint32_t sceneId, const std::string& entityName, Entity parent, const Vector3& position, const Quaternion& rotation, const Vector3& scale, const std::string& modelPath);
        ~ModelLoadCmd() override;

        static std::vector<Entity> collectModelDeleteRoots(Scene* scene, const ModelComponent& model);
        // The entities the user hung on the nodes of a model, moved to the model and back
        static std::vector<ParkedEntity> collectAttachments(SceneProject* sceneProject, Entity modelEntity, const ModelComponent& model);
        static void parkEntities(SceneProject* sceneProject, Entity modelEntity, const std::vector<ParkedEntity>& parked);
        static void unparkEntities(SceneProject* sceneProject, const std::vector<ParkedEntity>& parked);
        // Onto the nodes of a rebuilt model, by node reference
        static void attachToNodes(Scene* scene, const ModelComponent& model, const std::vector<ParkedEntity>& parked);
        // Builds the nodes of a model again now, once its old ones are destroyed, with the settings
        // they had
        static bool rebuildNodes(Scene* scene, Entity entity, const MeshSystem::MeshSettingsByNode& settings);

        // One list for the instances of a bundle, whose parts move once
        void setMovedBundleParts(const std::shared_ptr<BundleParts>& parts) { movedBundleParts = parts; }

        bool execute() override;
        void undo() override;

        bool mergeWith(Command* otherCommand) override;

        Entity getEntity() const { return entity; }
    };

}
