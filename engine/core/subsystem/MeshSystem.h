// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#ifndef MESHSYSTEM_H
#define MESHSYSTEM_H

#include "SubSystem.h"


#include "component/MeshComponent.h"
#include "component/ModelComponent.h"
#include "component/SkinComponent.h"
#include "component/Skin2DComponent.h"
#include "component/SpriteComponent.h"
#include "component/MeshPolygonComponent.h"
#include "component/CameraComponent.h"
#include "component/InstancedMeshComponent.h"
#include "component/TerrainComponent.h"
#include "component/TilemapComponent.h"
#include "component/Transform.h"
#include "component/KeyframeTracksComponent.h"
#include "component/TranslateTracksComponent.h"
#include "component/RotateTracksComponent.h"
#include "component/ScaleTracksComponent.h"
#include "component/MorphTracksComponent.h"
#include "math/Ray.h"
#include "thread/ResourceLoad.h"

#include <functional>
#include <future>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <unordered_map>

namespace tinygltf {
    struct Accessor;
    struct Image;
    class Model;
    class TinyGLTF;
}

namespace doriax{

    struct VertexBoxes;

    // Keys a GLTF animation channel gives its track
    struct DORIAX_API ModelTrackKeys{
        std::string path;
        KeyframeTracksComponent keyframe;
        TranslateTracksComponent translate;
        RotateTracksComponent rotate;
        ScaleTracksComponent scale;
        MorphTracksComponent morph;
    };

    class DORIAX_API MeshSystem : public SubSystem {

    private:
        struct AsyncModelLoadResult;
        typedef std::unordered_map<std::string, PendingResourceLoad<std::shared_future<std::shared_ptr<AsyncModelLoadResult>>>> async_model_loads_t;

        static std::mutex& getAsyncModelMutex();
        static async_model_loads_t& getPendingModelLoads();

        // Files that already failed to load, so createOrUpdateModel stops retrying them.
        std::set<std::string> failedModelLoads;

        // One instanced entity per chunk, so each is culled on its own AABB. Slots are recycled as
        // the ring follows the camera: a chunk that stays in it keeps its mesh and its instances.
        struct TerrainFoliageChunk{
            Entity entity = NULL_ENTITY;
            int chunkX = 0;
            int chunkZ = 0;
            bool assigned = false; //false until the slot holds the resolve of the coordinate above
            bool meshLoaded = false;
        };

        struct TerrainFoliageInstances{
            std::vector<TerrainFoliageChunk> chunks; //grid indexed by wrapped coordinates
            std::string loadedMeshPath;
            bool loadFailed = false;
            float chunkSize = 0; //the size the slot coordinates are in
            bool needUpdate = true;
            bool pending = false;
        };

        Entity foliagePreviewEntity = NULL_ENTITY;

        // Resolve of each terrain's foliageLayers. Kept here so the authored component stays copiable.
        std::unordered_map<Entity, std::vector<TerrainFoliageInstances>> terrainFoliage;

        static bool keepGLTFImage(tinygltf::Image* image, const int index, std::string* err, std::string* warn, int reqWidth, int reqHeight, const unsigned char* bytes, int size, void* userData);
        static void decodeGLTFImage(tinygltf::Image& image, size_t index, int maxDimension);
        template<typename Fn>
        static void parallelForIndexed(size_t count, Fn&& fn, size_t maxWorkers = 0);
        static void decodeGLTFImagesParallel(tinygltf::Model& model, int maxDimension);
        static std::shared_ptr<std::array<TextureData,6>> buildGLTFTextureFaces(tinygltf::Model& model, int textureIndex);

        bool createMeshPolygon(MeshPolygonComponent& polygon, MeshComponent& mesh, const Skin2DComponent* skin = NULL, SkinComponent* palette = NULL);
        bool createTilemap(TilemapComponent& tilemap, MeshComponent& mesh);

        void changeFlipY(bool& flipY, CameraComponent& camera, MeshComponent& mesh);

        // Mesh aux
        std::vector<float> getCylinderSideNormals(float baseRadius, float topRadius, float height, float slices);
        std::vector<float> buildUnitCircleVertices(float slices);

        // Model
        static std::string readFileToString(const char* filename);
        static void setObjFileReader();
        static bool fileExists(const std::string &abs_filename, void *);
        static bool readWholeFile(std::vector<unsigned char> *out, std::string *err, const std::string &filepath, void *);
        static bool getFileSizeInBytes(size_t *filesize_out, std::string *err, const std::string &filepath, void *userdata);
        // An FBX is read from its imported .glb, with texture URIs still relative to the FBX
        static bool loadGLTFFile(tinygltf::TinyGLTF& loader, tinygltf::Model* model, std::string* err, std::string* warn, const std::string& filename);
        // The GLTF clip or node of that name, -1 if none or repeated
        template<typename T>
        static int findUniqueGLTFName(const std::vector<T>& values, const std::string& name);
        static bool getGLTFChannelKeys(const ModelComponent& model, int animation, int channel, ModelTrackKeys& keys);
        static std::string getAsyncModelLoadScenePrefix(const Scene* scene);
        static std::string getAsyncModelLoadKey(const Scene* scene, const std::string& filename);
        std::string getAsyncModelLoadKey(const std::string& filename) const;
        static ResourceLoadState pollOrStartAsyncModelLoad(const Scene* scene, const std::string& filename, bool obj, std::shared_ptr<AsyncModelLoadResult>& result);
        static void cancelAsyncModelLoadByKey(const std::string& key);
        // ends in a few frames unless another model asks for it
        static void releaseModelLoad(const std::string& key);
        void releaseModelLoad(ModelComponent& model);
        static bool isAsyncModelLoadPending(const Scene* scene, const std::string& filename);
        static bool isModelPreloading(const std::string& filename);
        // no result once finished means the file is in ModelPool
        ResourceLoadState requestModelFile(const std::string& filename, bool obj, std::shared_ptr<AsyncModelLoadResult>& result);
        static bool loadOBJFile(const std::string& filename, ObjModelData& data, std::string& warn, std::string& err);
        static std::shared_ptr<AsyncModelLoadResult> loadModelFileOnWorker(const std::string& filename, bool obj, const ResourceLoadToken* token);
        // the build then only looks up what it needs of the vertices
        static void prepareGLTFGeometry(const std::shared_ptr<tinygltf::Model>& model);
        static std::shared_ptr<void> poolModelResult(const std::string& poolKey, const AsyncModelLoadResult& result);
        static std::vector<std::string> getModelSourceFiles(const std::string& poolKey, const tinygltf::Model* model);
        bool buildGLTF(Entity entity, const std::string& filename, const std::shared_ptr<AsyncModelLoadResult>& asyncResult, bool skipEntities, bool changeRootTransform);
        bool buildOBJ(Entity entity, const std::string& filename, const std::shared_ptr<AsyncModelLoadResult>& asyncResult);
        template<typename T>
        static bool isValidGLTFIndex(int index, const std::vector<T>& values) {
            return index >= 0 && static_cast<size_t>(index) < values.size();
        }
        static void applyDefaultGLTFMaterial(Material& material);
        static void applyDefaultObjMaterial(Submesh& submesh);
        static void applySubmeshOverride(const Submesh& saved, Submesh& submesh);
        void addSubmeshAttribute(Submesh& submesh, const std::string& bufferName, AttributeType attribute, unsigned int elements, AttributeDataType dataType, size_t size, size_t offset, bool normalized);
        // null when the view is not in the file's data
        static unsigned char* getGLTFViewData(tinygltf::Model& model, int bufferViewIndex);
        static bool getGLTFDataType(int componentType, AttributeDataType& dataType);
        bool loadGLTFBuffer(int bufferViewIndex, MeshComponent& mesh, ModelComponent& model, const int stride, std::vector<std::string>& loadedBuffers);
        int convertGLTFByteIndicesToShort(const tinygltf::Accessor& indexAccessor, ModelComponent& model);
        static int materializeGLTFSparseAccessor(tinygltf::Accessor& accessor, tinygltf::Model& model);
        // Everything else reads positions, normals, tangents, UVs and animation keys as floats
        static void convertGLTFAccessorToFloat(tinygltf::Accessor& accessor, tinygltf::Model& model, std::map<std::pair<int, int>, int>& floatViews);
        int bakeGLTFTransformedAttribute(const tinygltf::Accessor& accessor, const Matrix4& matrix, const Matrix3& normalMatrix, bool isNormal, ModelComponent& model);
        int bakeGLTFTransformedTangent(const tinygltf::Accessor& accessor, const Matrix3& tangentMatrix, ModelComponent& model);
        // The bake helpers need float positions, normals and tangents, and no morph targets
        bool canBakeGLTFMesh(const ModelComponent& model, int meshIndex, std::string* reason = nullptr) const;
        int convertGLTFColorToVec4(const tinygltf::Accessor& accessor, ModelComponent& model);
        bool loadGLTFTexture(int textureIndex, ModelComponent& model, Texture& texture, const std::string& textureName);
        std::string getBufferName(int bufferViewIndex, ModelComponent& model);
        static Matrix4 getGLTFNodeMatrix(int nodeIndex, const ModelComponent& model);
        static Matrix4 getGLTFMeshGlobalMatrix(int nodeIndex, const ModelComponent& model, const std::map<int, int>& nodesParent);
        static std::map<int, int> getGLTFNodeParents(const ModelComponent& model);
        // The scene root, or the first mesh
        static int getGLTFTransformNode(const ModelComponent& model);
        Matrix4 getGLTFInverseBindMatrix(const ModelComponent& model, int skinIndex, size_t jointIndex);
        // Only the nodes without an entity
        bool buildGLTFNodeHierarchy(Entity entity, ModelComponent& model, const std::map<int, int>& nodesParent, std::vector<Entity>& createdMeshes);
        // Entities left without a node stay in the scene, dropped from the mapping
        void remapNodesByName(const ModelComponent& model, NothrowMap<int, Entity>& mapping, const std::vector<int>& nodes) const;
        void remapModelNodes(ModelComponent& model, const std::vector<int>& meshNodes) const;
        // A named node with no mesh or joint at or below it, as an author marks a grip or a seat
        struct EmptyNode{
            int node = -1;
            Entity parent = NULL_ENTITY; //of the nearest node that has one, else the model
            Matrix4 pose;
        };
        static std::vector<EmptyNode> getGLTFEmptyNodes(Entity entity, const ModelComponent& model);
        void buildGLTFEmptyNodes(Entity entity, ModelComponent& model);
        void buildGLTFSkinBindings(Entity entity, ModelComponent& model);
        Entity findModelClip(const ModelComponent& model, const std::string& name) const;
        Entity generateSketetalStructure(Entity entity, ModelComponent& model, int nodeIndex, int skinIndex);
        static TextureFilter convertFilter(int filter);
        TextureWrap convertWrap(int wrap);

        // Terrain
        size_t getTerrainGridArraySize(int rootGridSize, int levels);
        void getTerrainHeightRangeArea(TerrainComponent& terrain, float x, float z, float w, float h, float& minHeight, float& maxHeight);
        void createPlaneNodeSubmesh(unsigned int submeshIndex, TerrainComponent& terrain, MeshComponent& mesh, int width, int height, int widthSegments, int heightSegments);
        void resetTerrainToUnbuilt(TerrainComponent& terrain, MeshComponent& mesh);
        bool createTerrain(TerrainComponent& terrain, MeshComponent& mesh);
        void createTerrainNode(TerrainComponent& terrain, float x, float y, float size, int lodDepth);
        void updateTerrainAutoRanges(TerrainComponent& terrain);

        Entity createFoliageEntity(unsigned int capacity);
        void destroyFoliageEntity(TerrainFoliageChunk& chunk);
        void destroyFoliageInstances(TerrainFoliageInstances& instances);
        void destroyTerrainFoliage(Entity entity);
        bool loadFoliageMesh(Entity entity, const std::string& path);
        float sampleFoliageDensity(TerrainComponent& terrain, TerrainFoliageLayer& layer, float localX, float localZ);
        void appendFoliageCell(TerrainComponent& terrain, TerrainFoliageLayer& layer, int cellX, int cellZ, std::vector<InstanceData>& instances);
        void updateFoliageLayer(TerrainComponent& terrain, TerrainFoliageLayer& layer, TerrainFoliageInstances& instances, const Vector3& viewLocal, bool preview);
        void updateTerrainFoliage(Entity entity, TerrainComponent& terrain, Transform& transform);

        void prepareMeshBounds(Entity entity, MeshComponent& mesh, bool uiCamera);

        struct VertexStream {
            Buffer* buffer = nullptr;
            Attribute attribute;
        };
        // of the vertices and of the ones each bone moves
        static std::shared_ptr<const VertexBoxes> getVertexBoxes(const std::shared_ptr<tinygltf::Model>& gltfModel, VertexStream& position, const VertexStream& boneId, const VertexStream& boneWeight);

    public:
        // each polygon point weighed by the 2D bones near it at rest
        static std::vector<Skin2DBone> generateSkin2DBones(Scene* scene, Entity entity, Entity skeleton);
        static std::vector<Skin2DBone> generateSkin2DBones(Scene* scene, Entity entity, Entity skeleton, const std::vector<PolygonPoint>& points);
        // a skin's frame: its skeleton, or the parent of a bone one
        static Entity getSkin2DFrame(Scene* scene, Entity skeleton);
        // a model's bone of that name, else any entity of it under owner
        static Entity findBone(Scene* scene, Entity owner, const std::string& name);
        // a bone's rest in the frame, entities with no rest as they are
        static Matrix4 getBone2DRestMatrix(Scene* scene, Entity bone, Entity frame);
        // the four bones that move a point and their share, as drawn
        static void getSkin2DInfluences(const Skin2DComponent& skin, size_t point, float ids[4], float weights[4]);
        // polygon points as a grid, so bones have points to bend
        static std::vector<PolygonPoint> generatePolygonGrid(float width, float height, unsigned int columns, unsigned int rows);

        MeshSystem(Scene* scene);
        virtual ~MeshSystem();

        // the quad spans (-pivot) to (size - pivot) in local space
        static Vector2 getSpritePivot(const SpriteComponent& sprite, float width, float height, bool uiCamera);
        static void getSpriteQuad(const SpriteComponent& sprite, float width, float height, bool uiCamera, Vector2& min, Vector2& max);
        // Frames are authored in pixels, textureRect is in UV space
        static void setSpriteFrameRect(MeshComponent& mesh, SpriteComponent& sprite, Rect frameRect);
        // the rect and the region a trimmed frame fills
        static void setSpriteFrame(MeshComponent& mesh, SpriteComponent& sprite, const SpriteFrameData& frame);
        static void setSpriteFrameRegion(SpriteComponent& sprite, Rect region);
        // the frames of an animated rect are rects of its submesh
        static bool isTileFrameValid(const TilemapComponent& tilemap, int rectId, int frameId);
        // the frame of a rect at a time in seconds, itself when not animated
        static int getShownTileRect(const TilemapComponent& tilemap, int rectId, double time, double* nextFrameTime = nullptr);
        // true when a frame of another size needs the sprite rebuilt for its texture scale factor
        static bool changesSpriteInset(const SpriteComponent& sprite, const Rect& oldRect, const Rect& newRect);

        bool setFoliagePreviewEntity(Entity entity);
        bool hasPendingFoliageUpdates() const;

        // Foliage ownership, for editor shader collection and selection.
        std::vector<Entity> getFoliageEntities(Entity terrainEntity) const;
        Entity getFoliageOwner(Entity foliageEntity) const;
        // Loads the map the placement reads, false while it is on its way
        bool loadFoliageDensity(TerrainFoliageLayer& layer);
        // Instances in terrain-local space, drawn or not, of the cells within reach of a place
        void getFoliageInstances(TerrainComponent& terrain, TerrainFoliageLayer& layer, const Vector3& center, float reach, std::vector<InstanceData>& instances);
        // Nearest instance within reach of a world point. Layer -1 looks at the solid ones
        FoliageInstance findFoliage(Entity terrainEntity, const Vector3& worldPoint, float reach, int layer);
        // Reloads the foliage chunks drawn from a model file that changed on disk
        void reloadFoliageMesh(const std::string& filename);
        // Retries the failed loads of a file that appeared or changed on disk
        void retryFailedModelLoads(const std::string& filename);

        void createPlane(MeshComponent& mesh, float width=1, float depth=1, unsigned int tiles=1, unsigned int segments=1);
        void createWall(MeshComponent& mesh, float width=1, float height=1, unsigned int tiles=1);
        void createBox(MeshComponent& mesh, float width=1, float height=1, float depth=1, unsigned int tiles=1);
        void createSphere(MeshComponent& mesh, float radius=1, unsigned int slices=36, unsigned int stacks=18);
        void createCylinder(MeshComponent& mesh, float baseRadius=1, float topRadius=1, float height=2, unsigned int slices=36, unsigned int stacks=18);
        void createCapsule(MeshComponent& mesh, float baseRadius=1, float topRadius=1, float height=2, unsigned int slices=36, unsigned int stacks=18);
        void createTorus(MeshComponent& mesh, float radius=1, float ringRadius=0.5, unsigned int sides=36, unsigned int rings=16);
        bool canMergeStaticModel(const ModelComponent& model, std::string* reason = nullptr) const;
        bool canEditModelHierarchy(const ModelComponent& model, std::string* reason = nullptr) const;
        // Whether a part or local group can move without breaking the model's animation.
        bool canEditModelPart(const ModelComponent& model, Entity part, std::string* reason = nullptr) const;
        // Where the file puts each node (by glTF index): its parent's entity, or the model on the flat path
        std::map<int, Entity> getModelNodeDefaultParents(Entity modelEntity, const ModelComponent& model) const;
        // The local pose the file gives each node that is under the parent the file gives it
        std::map<Entity, Matrix4> getModelNodePoses(Entity modelEntity, ModelComponent& model);
        // Made by an earlier load, a new one keeps them
        bool hasModelParts(const ModelComponent& model) const;
        // The transform an import moves from the scene root to the model, if its parts don't have it
        static std::optional<Matrix4> getModelRootTransform(const ModelComponent& model);
        // The glTF node name, empty when the file has none or the model is not loaded
        static std::string getModelNodeName(const ModelComponent& model, int nodeIdx);
        bool hasCustomMeshParenting(Entity modelEntity, const ModelComponent& model) const;

        // Canonical form of a model path: the same file spelled in different ways maps to one key.
        static std::string getModelFilenameKey(const std::string& filename);
        static bool isObjFile(const std::string& filename);
        // The .glb the editor imports an FBX into
        static std::string getImportedModelPath(const std::string& filename);

        // Submesh edits (Submesh::overrideFields) carried across a load, keyed by the ordinal of
        // the primitive that built each one. The loaders do this themselves; it is public for the
        // editor, which destroys the generated mesh entities before reloading.
        struct SubmeshOverrides{
            // whose the ordinals are
            struct Part{
                Entity entity;
                int node;
                std::string name;
                unsigned int first;
                unsigned int count;
            };
            std::vector<Part> parts; // none when merged
            std::map<unsigned int, Submesh> submeshes;
        };
        SubmeshOverrides collectSubmeshOverrides(Entity entity, const ModelComponent& model) const;
        void applySubmeshOverrides(const SubmeshOverrides& overrides, Entity entity, const ModelComponent& model) const;
        std::vector<std::pair<MeshComponent*, unsigned int>> getSubmeshRuns(Entity entity, const ModelComponent& model) const;
        std::vector<SubmeshOverrides::Part> getSubmeshParts(const ModelComponent& model) const;

        // The settings of a model's meshes that its file does not give, carried across a reload
        // like the submesh edits. Keyed by each part's node index and the file's name for it, and
        // by -1 for the model's, as its getters read them. Another file is a fresh import.
        struct MeshSettings{
            bool receiveLights;
            bool receiveIBL;
            bool castShadows;
            bool receiveShadows;
            bool shadowsBillboard;
            bool renderInReflectionProbes;
            bool transparent;
            bool autoTransparency;
            bool lodEnabled;
            float lodBias;
            float vertexOffsetMax;
            float sortOffset;
            // what setShader and its values gave each material, in their order
            struct MaterialShader{
                std::string shader;
                ShaderUniformValues shaderUniforms;
                ShaderTextureValues shaderTextures;
            };
            std::vector<MaterialShader> shaders;
        };
        typedef std::map<std::pair<int, std::string>, MeshSettings> MeshSettingsByNode;
        MeshSettingsByNode collectMeshSettings(Entity entity, const ModelComponent& model, const std::string& filename) const;
        void applyMeshSettings(const MeshSettingsByNode& settings, Entity entity, const ModelComponent& model) const;

        // The meshes of a model with the named morph target, and its index in each
        std::vector<std::pair<MeshComponent*, int>> findMorphTargets(Entity entity, const ModelComponent& model, const std::string& name) const;

        // Loading while an asynchronous load reads the file or waits for a later frame
        ResourceLoadState loadModel(Entity entity, const std::string filename, bool obj, bool asyncLoad, bool skipEntities, bool changeRootTransform);
        bool loadGLTF(Entity entity, const std::string filename, bool asyncLoad=false, bool skipEntities=false, bool changeRootTransform=true);
        // False when the clip has no channel for that node and path
        static bool getModelTrackKeys(const ModelComponent& model, const std::string& animation, const std::string& node, const std::string& path, ModelTrackKeys& keys);
        void setModelTrackKeys(Entity track, ModelTrackKeys& keys);
        void clearModelTrackKeys(Entity track);
        // Clip, node and path of each track in the file, and each clip with no node or path
        typedef std::set<std::tuple<std::string, std::string, std::string>> ModelTrackSources;
        static ModelTrackSources getModelTrackSources(const ModelComponent& model);
        // The clips and tracks of the file that are not in known
        void createModelClips(Entity entity, ModelComponent& model, const ModelTrackSources& known = {});
        bool loadOBJ(Entity entity, const std::string filename, bool asyncLoad=false);

        // Parses a model file into ModelPool without a scene, for SceneManager::preloadScene().
        // False while it loads; data then holds the model, or stays empty when it failed.
        static bool preloadModel(const std::string& filename, std::shared_ptr<void>& data);
        static void cancelPreloadModel(const std::string& filename);
        // Drops a preloaded model and its images from the pools, unless a scene uses them
        static void releasePreloadedModel(const std::string& filename);
        // Drops the cached parse and images of a file that changed on disk, even while in use
        static void invalidateModelFile(const std::string& filename);
        // Parses a changed file in place of its cached model, which stays when the parse fails
        static bool reparseModelFile(const std::string& filename);
        // The same parse on any thread: returns the swap for the main one, which gives the cached model,
        // or nothing when it fails. files gets what it was read from.
        static std::function<std::shared_ptr<void>()> parseModelFile(const std::string& filename, std::vector<std::string>* files = nullptr);
        // What a cached model was read from: its file, and the buffers and images a .gltf links
        static std::vector<std::string> getModelSourceFiles(const std::string& filename);

        // Caps the resolution glTF images are decoded to on the CALLING thread (0 = full resolution).
        // Used by the thumbnail worker so previews don't decode/upload full-size 4K maps.
        static void setImageDecodeMaxDimension(int dimension);

        void createInstancedMesh(Entity entity);
        void removeInstancedMesh(Entity entity);
        bool hasInstancedMesh(Entity entity) const;

        void clearMeshNodeMapping(ModelComponent& model);
        // false if there is no model, a callback of its parts may destroy it too
        bool destroyModelParts(Entity entity);
        void destroyModel(ModelComponent& model);

        void resetModelToBindPose(Entity entity, ModelComponent& model);

        bool raycastTerrainSurface(const Ray& ray, TerrainComponent& terrain, Transform& transform, Vector3& worldPoint);
        // Height and normal in terrain-local space, the surface the foliage scatter uses
        void sampleTerrainSurface(TerrainComponent& terrain, float localX, float localZ, float& height, Vector3& normal);
        // the same in world space, where the terrain is now, loading the height map if it is still missing
        void getTerrainSurface(Entity entity, float x, float z, float& height, Vector3& normal);

        bool hasPendingAsyncModelLoads() const;
        void cancelAsyncModelLoads();
        static void cancelAllAsyncModelLoads();
        // called each frame
        static void cancelReleasedModelLoads();
        bool isAsyncModelLoadPending(Entity entity, const std::string& filename) const;
        void cancelAsyncModelLoad(Entity entity, const std::string& filename);

        bool createSprite(SpriteComponent& sprite, MeshComponent& mesh, CameraComponent& camera);
        bool createOrUpdateSprite(SpriteComponent& sprite, MeshComponent& mesh);
        // boxes before the first update, for scripts' init()
        void prepareBounds();
        void prepareBounds(const std::vector<Entity>& entities);
        // vertex data on the CPU, so not still waiting to be built or loaded
        static bool hasGeometry(const MeshComponent& mesh);
        bool createOrUpdateTerrain(TerrainComponent& terrain, MeshComponent& mesh, Transform& transform);
        bool createOrUpdateMeshPolygon(MeshPolygonComponent& polygon, MeshComponent& mesh, const Skin2DComponent* skin = NULL, SkinComponent* palette = NULL);
        bool createOrUpdateTilemap(TilemapComponent& tilemap, MeshComponent& mesh);
        bool createOrUpdateModel(Entity entity, ModelComponent& model);

        static bool readAttributeElement(Buffer* buffer, const Attribute& attribute, unsigned int index, unsigned int element, float& out);
        // with the model its instances share the boxes of its vertices
        void calculateMeshAABB(MeshComponent& mesh, SkinComponent* skin = nullptr, const std::shared_ptr<tinygltf::Model>& gltfModel = nullptr);

        void load() override;
        void draw() override;
        void destroy() override;
        void update(double dt) override;

        void onComponentAdded(Entity entity, ComponentId componentId) override;
        void onComponentRemoved(Entity entity, ComponentId componentId) override;
    };

}

#endif //MESHSYSTEM_H
