// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#include "MeshSystem.h"

#include "Scene.h"
#include "Engine.h"
#include "System.h"
#include "buffer/InterleavedBuffer.h"
#include "io/FileData.h"
#include "io/Data.h"
#include "io/ResourcePack.h"
#include "pool/ModelPool.h"
#include "pool/TexturePool.h"
#include "pool/TextureDataPool.h"
#include "thread/ResourceLoadingBudget.h"
#include "thread/ResourceProgress.h"
#include "thread/ThreadPoolManager.h"
#include "subsystem/RenderSystem.h"
#include "texture/WebPImage.h"
#include "util/Angle.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <limits>
#include <numeric>
#include <set>
#include <sstream>
#include <thread>
#include <utility>
#include "tiny_obj_loader.h"
#include "tiny_gltf.h"
#include "stb_image_resize2.h"
#include "pool/ObjModelData.h"

#ifdef __EMSCRIPTEN_PTHREADS__
#include <emscripten/threading.h>
#endif

using namespace doriax;

namespace {
    thread_local int g_imageDecodeMaxDimension = 0;

    // One tile that made it into a tilemap vertex buffer, in vertex-buffer order.
    struct TilemapAcceptedTile{
        unsigned int vertexBase; // first vertex of the tile quad
        unsigned int submeshId;
        unsigned int chunk;
        AABB aabb;               // local-space quad bounds
    };

    // Emits the index data of an already-built tilemap vertex buffer, grouping the
    // quads into a spatial grid so the renderer can frustum-cull parts of a large map
    // instead of submitting every tile. Vertices keep their tile order: only the index
    // order changes, which makes each (submesh, chunk) pair one contiguous run of
    // indices that a single draw call can address.
    void buildTilemapChunks(TilemapComponent& tilemap, std::vector<TilemapAcceptedTile>& tiles, std::vector<std::vector<uint16_t>>& indexMap){
        const unsigned int numSubmeshes = (unsigned int)indexMap.size();

        tilemap.chunks.clear();
        tilemap.chunkStart.assign(numSubmeshes + 1, 0);

        unsigned int chunksPerAxis = 1;
        if (tiles.size() >= TILEMAP_MIN_CHUNKED_TILES && tilemap.width > 0 && tilemap.height > 0){
            chunksPerAxis = (unsigned int)std::ceil(std::sqrt((double)tiles.size() / TILEMAP_CHUNK_TARGET_TILES));
            chunksPerAxis = std::clamp(chunksPerAxis, 1u, (unsigned int)MAX_TILEMAP_CHUNKS_PER_AXIS);
        }

        // tiles were clamped to non-negative local coords, so the grid spans
        // (0,0)..(width,height) and a tile is placed by the chunk of its center
        const float chunkWidth = (float)tilemap.width / chunksPerAxis;
        const float chunkHeight = (float)tilemap.height / chunksPerAxis;

        for (TilemapAcceptedTile& tile : tiles){
            const Vector3 center = tile.aabb.getCenter();
            unsigned int cx = (chunkWidth > 0) ? (unsigned int)(center.x / chunkWidth) : 0;
            unsigned int cy = (chunkHeight > 0) ? (unsigned int)(center.y / chunkHeight) : 0;
            tile.chunk = (std::min(cy, chunksPerAxis - 1) * chunksPerAxis) + std::min(cx, chunksPerAxis - 1);
        }

        // Groups the tiles by submesh, and by chunk within it, so both are contiguous
        // index runs. Stable, so tiles of the same chunk keep their tile order.
        std::stable_sort(tiles.begin(), tiles.end(), [](const TilemapAcceptedTile& a, const TilemapAcceptedTile& b){
            if (a.submeshId != b.submeshId)
                return a.submeshId < b.submeshId;
            return a.chunk < b.chunk;
        });

        size_t t = 0;
        for (unsigned int s = 0; s < numSubmeshes; s++){
            tilemap.chunkStart[s] = (unsigned int)tilemap.chunks.size();

            // tiles of a submesh are contiguous once sorted, so a submesh without
            // tiles just leaves indexMap[s] empty and gets no chunk
            while (t < tiles.size() && tiles[t].submeshId == s){
                const unsigned int chunk = tiles[t].chunk;

                TilemapChunk range;
                range.offset = (unsigned int)indexMap[s].size();

                while (t < tiles.size() && tiles[t].submeshId == s && tiles[t].chunk == chunk){
                    const uint16_t base = (uint16_t)tiles[t].vertexBase;
                    indexMap[s].push_back(base + 0);
                    indexMap[s].push_back(base + 1);
                    indexMap[s].push_back(base + 2);
                    indexMap[s].push_back(base + 0);
                    indexMap[s].push_back(base + 2);
                    indexMap[s].push_back(base + 3);

                    range.aabb.merge(tiles[t].aabb);
                    t++;
                }

                range.count = (unsigned int)indexMap[s].size() - range.offset;
                tilemap.chunks.push_back(range);
            }
        }
        tilemap.chunkStart[numSubmeshes] = (unsigned int)tilemap.chunks.size();
    }
}

struct MeshSystem::AsyncModelLoadResult {
    bool obj = false;
    bool success = false;
    uint64_t buildId = 0;
    std::string filename;
    std::string warn;
    std::string err;
    std::shared_ptr<tinygltf::Model> gltfModel;
    std::shared_ptr<ObjModelData> objModel;
    // Texture pixels copied on the worker thread (id -> pooled face array), handed to
    // TextureDataPool on the main thread so the heavy memcpy stays off it.
    std::vector<std::pair<std::string, std::shared_ptr<std::array<TextureData,6>>>> prebuiltTextures;
};

std::mutex& MeshSystem::getAsyncModelMutex(){
    static std::mutex* mutex = new std::mutex();
    return *mutex;
}

MeshSystem::async_model_loads_t& MeshSystem::getPendingModelLoads(){
    static async_model_loads_t* loads = new async_model_loads_t();
    return *loads;
}

std::string MeshSystem::getModelFilenameKey(const std::string& filename){
    // FileData resolves project-relative and asset:// paths exactly as the file
    // loader does. This keeps the model/texture pools from treating the same
    // file as separate absolute and relative resources.
    return std::filesystem::path(FileData::getSystemPath(filename)).lexically_normal().generic_string();
}

static std::string getModelExtension(const std::string& filename){
    std::string ext = FileData::getFilePathExtension(filename);
    std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c){ return static_cast<char>(std::tolower(c)); });
    return ext;
}

bool MeshSystem::isObjFile(const std::string& filename){
    return getModelExtension(filename) == "obj";
}

std::string MeshSystem::getImportedModelPath(const std::string& filename){
    const std::string importedPath = FileData::getImportedPath(FileData::getSystemPath(filename));
    return (importedPath.empty() ? filename : importedPath) + ".glb";
}

// Key texture storage by image source and sampler, not glTF texture index: glTF files
// often point several texture entries at one image, which keying by index duplicated.
static std::string gltfTextureDedupKey(const std::string& modelKey, const tinygltf::Model& model, int textureIndex){
    int source = -1;
    int sampler = -1;
    if (textureIndex >= 0 && static_cast<size_t>(textureIndex) < model.textures.size()){
        source = model.textures[textureIndex].source;
        sampler = model.textures[textureIndex].sampler;
    }
    return modelKey + "|gltf-image|" + std::to_string(source) + "|s" + std::to_string(sampler);
}

MeshSystem::MeshSystem(Scene* scene): SubSystem(scene){
    signature.set(scene->getComponentId<MeshComponent>());
}

MeshSystem::~MeshSystem(){
    cancelAsyncModelLoads();
}

void MeshSystem::setImageDecodeMaxDimension(int dimension){
    g_imageDecodeMaxDimension = dimension;
}

void MeshSystem::applyDefaultGLTFMaterial(Material& material) {
    material = Material();
    // glTF's default is metallic
    material.metallicFactor = 1.0f;
}

void MeshSystem::applyDefaultObjMaterial(Submesh& submesh) {
    submesh.attributes.clear();
    submesh.material = Material();
    submesh.material.alphaMode = MaterialAlphaMode::ALPHA_OPAQUE;
    submesh.textureShadow = false;
}

// Where each of a model's meshes starts in the primitive numbering a merged load produces. The
// submeshes are filled in ascending node order and then reversed, so a node's primitives form one
// run and the runs come in descending node order. The root mesh owns the numbering, and exists
// only when the model is merged or single-node.
std::vector<std::pair<MeshComponent*, unsigned int>> MeshSystem::getSubmeshRuns(Entity entity, const ModelComponent& model) const {
    std::vector<std::pair<MeshComponent*, unsigned int>> runs;

    if (MeshComponent* mesh = scene->findComponent<MeshComponent>(entity)) {
        runs.emplace_back(mesh, 0);
    }

    unsigned int base = 0;
    for (auto node = model.meshNodesMapping.rbegin(); node != model.meshNodesMapping.rend(); ++node) {
        if (MeshComponent* mesh = scene->findComponent<MeshComponent>(node->second)) {
            runs.emplace_back(mesh, base);
            base += mesh->numSubmeshes;
        }
    }

    return runs;
}

// each part under its name in the file, or the entity's
std::vector<MeshSystem::SubmeshOverrides::Part> MeshSystem::getSubmeshParts(const ModelComponent& model) const {
    std::vector<SubmeshOverrides::Part> parts;

    unsigned int first = 0;
    for (auto node = model.meshNodesMapping.rbegin(); node != model.meshNodesMapping.rend(); ++node) {
        if (MeshComponent* mesh = scene->findComponent<MeshComponent>(node->second)) {
            const std::string name = getModelNodeName(model, node->first);
            parts.push_back({node->second, node->first, name.empty() ? scene->getEntityName(node->second) : name, first, mesh->numSubmeshes});
            first += mesh->numSubmeshes;
        }
    }

    return parts;
}

// Edited submeshes taken aside before a load rewrites them, under the ordinal of the primitive
// that built each one so they are found again wherever the load puts them.
MeshSystem::SubmeshOverrides MeshSystem::collectSubmeshOverrides(Entity entity, const ModelComponent& model) const {
    SubmeshOverrides overrides;

    for (auto const& [mesh, base] : getSubmeshRuns(entity, model)) {
        for (unsigned int i = 0; i < mesh->numSubmeshes; i++) {
            if (mesh->submeshes[i].overrideFields != 0) {
                overrides.submeshes.emplace(base + i, mesh->submeshes[i]);
            }
        }
    }
    if (!overrides.submeshes.empty()) {
        overrides.parts = getSubmeshParts(model);
    }

    return overrides;
}

// The saved one of each part, used once: a kept entity first, then the name, then the node of a renamed part
static std::vector<const MeshSystem::SubmeshOverrides::Part*> findSavedParts(const MeshSystem::SubmeshOverrides& overrides, const std::vector<MeshSystem::SubmeshOverrides::Part>& parts) {
    std::set<std::string> names;
    for (const auto& part : parts) {
        if (!part.name.empty()) names.insert(part.name);
    }

    std::vector<const MeshSystem::SubmeshOverrides::Part*> found(parts.size(), nullptr);
    std::set<const MeshSystem::SubmeshOverrides::Part*> used;
    auto find = [&](auto matches) {
        for (size_t i = 0; i < parts.size(); i++) {
            for (size_t s = 0; !found[i] && s < overrides.parts.size(); s++) {
                const auto& saved = overrides.parts[s];
                if (matches(saved, parts[i]) && used.insert(&saved).second) found[i] = &saved;
            }
        }
    };

    find([](const auto& saved, const auto& part) { return saved.entity == part.entity; });
    find([](const auto& saved, const auto& part) { return saved.node == part.node && saved.name == part.name; });
    find([](const auto& saved, const auto& part) { return saved.name == part.name; });
    find([&](const auto& saved, const auto& part) { return saved.node == part.node && names.count(saved.name) == 0; });
    return found;
}

// Puts the edited fields back on the meshes the load rebuilt.
void MeshSystem::applySubmeshOverrides(const SubmeshOverrides& overrides, Entity entity, const ModelComponent& model) const {
    if (overrides.submeshes.empty()) {
        return;
    }

    auto apply = [&](Entity part, unsigned int first, unsigned int count) {
        MeshComponent* mesh = scene->findComponent<MeshComponent>(part);
        for (unsigned int i = 0; mesh && i < std::min(count, mesh->numSubmeshes); i++) {
            auto found = overrides.submeshes.find(first + i);
            if (found != overrides.submeshes.end()) {
                applySubmeshOverride(found->second, mesh->submeshes[i]);
            }
        }
    };

    apply(entity, 0, std::numeric_limits<unsigned int>::max());

    const std::vector<SubmeshOverrides::Part> parts = getSubmeshParts(model);
    const std::vector<const SubmeshOverrides::Part*> savedParts = findSavedParts(overrides, parts);
    for (size_t i = 0; i < parts.size(); i++) {
        // merged until now, only the order tells them apart
        const SubmeshOverrides::Part* saved = overrides.parts.empty() ? &parts[i] : savedParts[i];
        if (saved) {
            apply(parts[i].entity, saved->first, saved->count);
        }
    }
}

void MeshSystem::applySubmeshOverride(const Submesh& saved, Submesh& submesh) {
    const uint32_t fields = saved.overrideFields;

    Material& material = submesh.material;
    const Material& savedMaterial = saved.material;

    if (fields & SubmeshOverride_BaseColorFactor) material.baseColorFactor = savedMaterial.baseColorFactor;
    if (fields & SubmeshOverride_MetallicFactor)  material.metallicFactor  = savedMaterial.metallicFactor;
    if (fields & SubmeshOverride_RoughnessFactor) material.roughnessFactor = savedMaterial.roughnessFactor;
    if (fields & SubmeshOverride_AlphaCutoff)     material.alphaCutoff     = savedMaterial.alphaCutoff;
    if (fields & SubmeshOverride_FoliageTransmission) material.foliageTransmission = savedMaterial.foliageTransmission;
    if (fields & SubmeshOverride_EmissiveFactor)  material.emissiveFactor  = savedMaterial.emissiveFactor;
    if (fields & SubmeshOverride_AlphaMode)       material.alphaMode       = savedMaterial.alphaMode;
    if (fields & SubmeshOverride_MaterialName)    material.name            = savedMaterial.name;
    if (fields & SubmeshOverride_Shader)          material.shader          = savedMaterial.shader;
    if (fields & SubmeshOverride_ShaderUniforms)  material.shaderUniforms  = savedMaterial.shaderUniforms;
    if (fields & SubmeshOverride_ShaderTextures)  material.shaderTextures  = savedMaterial.shaderTextures;

    if (fields & SubmeshOverride_BaseColorTexture) {
        material.baseColorTexture = savedMaterial.baseColorTexture;
        material.baseColorTexCoord = savedMaterial.baseColorTexCoord;
    }
    if (fields & SubmeshOverride_EmissiveTexture) {
        material.emissiveTexture = savedMaterial.emissiveTexture;
        material.emissiveTexCoord = savedMaterial.emissiveTexCoord;
    }
    if (fields & SubmeshOverride_MetallicRoughnessTexture) {
        material.metallicRoughnessTexture = savedMaterial.metallicRoughnessTexture;
        material.metallicRoughnessTexCoord = savedMaterial.metallicRoughnessTexCoord;
    }
    if (fields & SubmeshOverride_OcclusionTexture) {
        material.occlusionTexture = savedMaterial.occlusionTexture;
        material.occlusionTexCoord = savedMaterial.occlusionTexCoord;
    }
    if (fields & SubmeshOverride_NormalTexture) {
        material.normalTexture = savedMaterial.normalTexture;
        material.normalTexCoord = savedMaterial.normalTexCoord;
    }

    if (fields & SubmeshOverride_FaceCulling)   submesh.faceCulling   = saved.faceCulling;
    if (fields & SubmeshOverride_TextureShadow) submesh.textureShadow = saved.textureShadow;
    if (fields & SubmeshOverride_PrimitiveType) submesh.primitiveType = saved.primitiveType;

    submesh.overrideFields = fields;
    submesh.needUpdateTexture = true;
}

static MeshSystem::MeshSettings getMeshSettings(const MeshComponent& mesh) {
    MeshSystem::MeshSettings settings = {mesh.receiveLights, mesh.receiveIBL, mesh.castShadows, mesh.receiveShadows, mesh.shadowsBillboard,
            mesh.renderInReflectionProbes, mesh.transparent, mesh.autoTransparency, mesh.lodEnabled, mesh.lodBias,
            mesh.vertexOffsetMax, mesh.sortOffset, {}};
    // a mesh not built yet holds what it was given in its first material
    for (unsigned int i = 0; i < std::max(mesh.numSubmeshes, 1u); i++){
        const Material& material = mesh.submeshes[i].material;
        settings.shaders.push_back({material.shader, material.shaderUniforms, material.shaderTextures});
    }
    return settings;
}

static void setMeshSettings(const MeshSystem::MeshSettings& settings, MeshComponent& mesh) {
    mesh.receiveLights = settings.receiveLights;
    mesh.receiveIBL = settings.receiveIBL;
    mesh.castShadows = settings.castShadows;
    mesh.receiveShadows = settings.receiveShadows;
    mesh.shadowsBillboard = settings.shadowsBillboard;
    mesh.renderInReflectionProbes = settings.renderInReflectionProbes;
    mesh.transparent = settings.transparent;
    mesh.autoTransparency = settings.autoTransparency;
    mesh.lodEnabled = settings.lodEnabled;
    mesh.lodBias = settings.lodBias;
    mesh.vertexOffsetMax = settings.vertexOffsetMax;
    mesh.sortOffset = settings.sortOffset;
    // shader settings given before loading, per material
    const bool each = settings.shaders.size() == mesh.numSubmeshes;
    bool shared = !settings.shaders.empty();
    for (size_t i = 1; i < settings.shaders.size(); i++){
        shared = shared && settings.shaders[i].shader == settings.shaders[0].shader;
    }
    if (!each && !shared)
        return;
    for (unsigned int i = 0; i < mesh.numSubmeshes; i++){
        Material& material = mesh.submeshes[i].material;
        const MeshSystem::MeshSettings::MaterialShader& saved = settings.shaders[each ? i : 0];
        if (saved.shader.empty() && saved.shaderUniforms.empty() && saved.shaderTextures.empty())
            continue;
        if (material.shader.empty())
            material.shader = saved.shader;
        // values only with the shader they were set for
        if (material.shader != saved.shader)
            continue;
        if (material.shaderUniforms.empty())
            material.shaderUniforms = saved.shaderUniforms;
        if (material.shaderTextures.empty())
            material.shaderTextures = saved.shaderTextures;
        mesh.submeshes[i].needUpdateTexture = true;
        mesh.needUpdateShaderUniforms = true;
        mesh.needReload = true;
    }
}

MeshSystem::MeshSettingsByNode MeshSystem::collectMeshSettings(Entity entity, const ModelComponent& model, const std::string& filename) const {
    MeshSettingsByNode settings;

    if (!model.loadedFilename.empty() && model.loadedFilename != getModelFilenameKey(filename)) {
        return settings;
    }

    // The model's own mesh, or its first part
    auto runs = getSubmeshRuns(entity, model);
    if (!runs.empty()) {
        settings.emplace(std::make_pair(-1, std::string()), getMeshSettings(*runs[0].first));
    }
    for (const auto& node : model.meshNodesMapping) {
        if (MeshComponent* mesh = scene->findComponent<MeshComponent>(node.second)) {
            settings.emplace(std::make_pair(node.first, getModelNodeName(model, node.first)), getMeshSettings(*mesh));
        }
    }

    return settings;
}

// Like the restored attachments: same index and name, then the name, then the index
static MeshSystem::MeshSettingsByNode::const_iterator findNodeSettings(const MeshSystem::MeshSettingsByNode& settings, int node, const std::string& name, const std::set<std::string>& names) {
    auto found = settings.find({node, name});
    if (found == settings.end() && !name.empty()) {
        found = std::find_if(settings.begin(), settings.end(), [&](const auto& saved) { return saved.first.second == name; });
    }
    if (found == settings.end()) {
        found = std::find_if(settings.begin(), settings.end(), [&](const auto& saved) { return saved.first.first == node && names.count(saved.first.second) == 0; });
    }
    return found;
}

// A part takes what was saved for its node, any other mesh the model's
void MeshSystem::applyMeshSettings(const MeshSettingsByNode& settings, Entity entity, const ModelComponent& model) const {
    auto modelSettings = settings.find({-1, ""});
    if (modelSettings == settings.end()) {
        return;
    }

    if (MeshComponent* mesh = scene->findComponent<MeshComponent>(entity)) {
        setMeshSettings(modelSettings->second, *mesh);
    }
    std::set<std::string> names;
    for (const auto& node : model.meshNodesMapping) {
        const std::string name = getModelNodeName(model, node.first);
        if (!name.empty()) names.insert(name);
    }
    for (const auto& node : model.meshNodesMapping) {
        if (MeshComponent* mesh = scene->findComponent<MeshComponent>(node.second)) {
            auto found = findNodeSettings(settings, node.first, getModelNodeName(model, node.first), names);
            setMeshSettings((found != settings.end() ? found : modelSettings)->second, *mesh);
        }
    }
}

std::vector<std::pair<MeshComponent*, int>> MeshSystem::findMorphTargets(Entity entity, const ModelComponent& model, const std::string& name) const {
    std::vector<std::pair<MeshComponent*, int>> targets;

    if (MeshComponent* mesh = scene->findComponent<MeshComponent>(entity)) {
        auto found = model.morphNameMapping.find(name);
        if (found != model.morphNameMapping.end() && found->second < MAX_MORPHTARGETS) {
            targets.emplace_back(mesh, found->second);
        }
        return targets;
    }
    if (!model.gltfModel) {
        return targets;
    }

    // Each part numbers its own targets
    for (const auto& node : model.meshNodesMapping) {
        MeshComponent* mesh = scene->findComponent<MeshComponent>(node.second);
        if (!mesh || !isValidGLTFIndex(node.first, model.gltfModel->nodes)) {
            continue;
        }
        int meshIndex = model.gltfModel->nodes[node.first].mesh;
        if (!isValidGLTFIndex(meshIndex, model.gltfModel->meshes)) {
            continue;
        }
        const tinygltf::Value& extras = model.gltfModel->meshes[meshIndex].extras;
        if (!extras.Has("targetNames") || !extras.Get("targetNames").IsArray()) {
            continue;
        }
        const tinygltf::Value& names = extras.Get("targetNames");
        for (int t = 0; t < static_cast<int>(names.Size()) && t < MAX_MORPHTARGETS; t++) {
            if (names.Get(t).IsString() && names.Get(t).Get<std::string>() == name) {
                targets.emplace_back(mesh, t);
            }
        }
    }

    return targets;
}

Vector2 MeshSystem::getSpritePivot(const SpriteComponent& sprite, float width, float height, bool uiCamera){
    PivotPreset preset = sprite.pivotPreset;
    Vector2 pivotPos = Vector2(0, 0);

    if (preset == PivotPreset::CUSTOM){
        pivotPos.x = width * sprite.pivot.x;
        pivotPos.y = height * sprite.pivot.y;
    }else if (preset == PivotPreset::BOTTOM_RIGHT){
        pivotPos.x = width;
    }else if (preset == PivotPreset::TOP_RIGHT){
        pivotPos.x = width;
        pivotPos.y = height;
    }else if (preset == PivotPreset::TOP_LEFT){
        pivotPos.y = height;
    }else if (preset == PivotPreset::TOP_CENTER){
        pivotPos.x = width / 2.0;
        pivotPos.y = height;
    }else if (preset == PivotPreset::BOTTOM_CENTER){
        pivotPos.x = width / 2.0;
    }else if (preset == PivotPreset::RIGHT_CENTER){
        pivotPos.x = width;
        pivotPos.y = height / 2.0;
    }else if (preset == PivotPreset::LEFT_CENTER){
        pivotPos.y = height / 2.0;
    }else if (preset == PivotPreset::CENTER){
        pivotPos.x = width / 2.0;
        pivotPos.y = height / 2.0;
    }

    if (uiCamera){
        pivotPos.y = height - pivotPos.y;
    }

    return pivotPos;
}

// a trimmed frame fills only its region of the quad
void MeshSystem::getSpriteQuad(const SpriteComponent& sprite, float width, float height, bool uiCamera, Vector2& min, Vector2& max){
    Vector2 pivot = getSpritePivot(sprite, width, height, uiCamera);
    const Rect& region = sprite.frameRegion;
    // as changeFlipY sets it, which bounds come before
    const bool flipY = sprite.automaticFlipY ? !uiCamera : sprite.flipY;
    // image rows run up when flipped
    float regionY = flipY ? 1.0f - region.getY() - region.getHeight() : region.getY();
    min = Vector2(width * region.getX() - pivot.x, height * regionY - pivot.y);
    max = Vector2(width * (region.getX() + region.getWidth()) - pivot.x, height * (regionY + region.getHeight()) - pivot.y);
}

// by index: data() would mark every slot as reached
static void reverseSubmeshes(MeshComponent& mesh){
    for (unsigned int s = 0; s < mesh.numSubmeshes / 2; s++){
        std::swap(mesh.submeshes[s], mesh.submeshes[mesh.numSubmeshes - 1 - s]);
    }
}

// flat meshes draw both sides: a UI camera is y-down, which reverses their winding
static void disableFaceCulling(MeshComponent& mesh){
    for (unsigned int s = 0; s < mesh.numSubmeshes; s++){
        if (mesh.submeshes[s].faceCulling){
            mesh.submeshes[s].faceCulling = false;
            // the pipelines hold the cull mode
            if (mesh.loaded)
                mesh.needReload = true;
        }
    }
}

// a rect without a submesh of its own uses the first one
static unsigned int getTileSubmesh(const TileRectData& rectData, const MeshComponent& mesh){
    return (rectData.submeshId >= 0 && (unsigned int)rectData.submeshId < mesh.numSubmeshes) ? rectData.submeshId : 0;
}

// the texture of the first submesh when its own is empty
static Texture* getTileTexture(unsigned int submeshId, MeshComponent& mesh){
    Texture& texture = mesh.submeshes[submeshId].material.baseColorTexture;
    Texture& mainTexture = mesh.submeshes[0].material.baseColorTexture;
    return !texture.empty() ? &texture : (!mainTexture.empty() ? &mainTexture : nullptr);
}

// changes with the texture sizes, which pixel rects are normalized by
static uint64_t getTexturesKey(const MeshComponent& mesh){
    uint64_t key = mesh.numSubmeshes;
    for (unsigned int s = 0; s < mesh.numSubmeshes; s++){
        const Texture& texture = mesh.submeshes[s].material.baseColorTexture;
        for (uint64_t value : {(uint64_t)texture.empty(), (uint64_t)texture.getWidth(), (uint64_t)texture.getHeight()}){
            key = (key ^ value) * 1099511628211ull;
        }
    }
    return key;
}

bool MeshSystem::isTileFrameValid(const TilemapComponent& tilemap, int rectId, int frameId){
    return frameId >= 0 && (unsigned int)frameId < tilemap.numTilesRect &&
        std::max(tilemap.tilesRect[frameId].submeshId, 0) == std::max(tilemap.tilesRect[rectId].submeshId, 0);
}

int MeshSystem::getShownTileRect(const TilemapComponent& tilemap, int rectId, double time, double* nextFrameTime){
    int64_t duration = 0;
    unsigned int count = 0;
    for (unsigned int i = 0; i < tilemap.numFrames; i++){
        if (tilemap.frames[i].rectId == rectId){
            duration += std::max(tilemap.frames[i].time, 0);
            count++;
        }
    }

    const int64_t now = static_cast<int64_t>(time * 1000);
    int64_t left = duration > 0 ? now % duration : 0;
    for (unsigned int i = 0; i < tilemap.numFrames; i++){
        const TileFrameData& frame = tilemap.frames[i];
        if (frame.rectId != rectId)
            continue;

        if (duration > 0 && left >= frame.time){
            left -= std::max(frame.time, 0);
            continue;
        }

        if (nextFrameTime && duration > 0 && count > 1)
            *nextFrameTime = std::min(*nextFrameTime, static_cast<double>(now + frame.time - left));

        return isTileFrameValid(tilemap, rectId, frame.frameId) ? frame.frameId : rectId;
    }

    return rectId;
}

bool MeshSystem::createSprite(SpriteComponent& sprite, MeshComponent& mesh, CameraComponent& camera){
    // Check texture loading state BEFORE clearing the buffer to avoid leaving
    // the mesh with an empty vertex buffer when the texture is still loading.
    Texture& mainTexture = mesh.submeshes[0].material.baseColorTexture;
    // before the first load, see RenderSystem::loadMesh
    mainTexture.setAlphaBorderAuto(true);

    unsigned int texWidth = 0;
    unsigned int texHeight = 0;

    if (!mainTexture.empty()){
        // A sprite refresh only needs the source dimensions. File-backed
        // textures retain those after their CPU pixels are released, while
        // load() would decode and resize the whole image again. This matters
        // especially for large sprite sheets which are already GPU-resident.
        texWidth = mainTexture.getWidth();
        texHeight = mainTexture.getHeight();

        if (texWidth == 0 || texHeight == 0){
            TextureLoadResult texResult = mainTexture.load();
            if (texResult.state == ResourceLoadState::Finished){
                texWidth = mainTexture.getWidth();
                texHeight = mainTexture.getHeight();
            }else if (texResult.state == ResourceLoadState::Loading){
                return false;
            }
        }
    }

    mesh.submeshes[0].primitiveType = PrimitiveType::TRIANGLES;
    mesh.submeshes[0].hasTextureRect = true;
    mesh.submeshes[0].textureShadow = true;
    mesh.numSubmeshes = 1;
    disableFaceCulling(mesh);

    mesh.buffer.clear();
    mesh.buffer.addAttribute(AttributeType::POSITION, 3);
    mesh.buffer.addAttribute(AttributeType::TEXCOORD1, 2);
    mesh.buffer.addAttribute(AttributeType::NORMAL, 3);
    mesh.buffer.addAttribute(AttributeType::TANGENT, 4);
    mesh.buffer.addAttribute(AttributeType::COLOR, 4);

    mesh.buffer.setUsage(BufferUsage::DYNAMIC);

    Attribute* attVertex = mesh.buffer.getAttribute(AttributeType::POSITION);

    if (texWidth == 0 || texHeight == 0){
        texWidth = sprite.width;
        texHeight = sprite.height;
    }

    if (sprite.width == 0 && sprite.height == 0){
        sprite.width = texWidth;
        sprite.height = texHeight;
    }

    Vector2 quadMin, quadMax;
    getSpriteQuad(sprite, sprite.width, sprite.height, camera.type == CameraType::CAMERA_UI, quadMin, quadMax);

    mesh.buffer.addVector3(attVertex, Vector3(quadMin.x, quadMin.y, 0));
    mesh.buffer.addVector3(attVertex, Vector3(quadMax.x, quadMin.y, 0));
    mesh.buffer.addVector3(attVertex, Vector3(quadMax.x, quadMax.y, 0));
    mesh.buffer.addVector3(attVertex, Vector3(quadMin.x, quadMax.y, 0));

    Attribute* attTexcoord = mesh.buffer.getAttribute(AttributeType::TEXCOORD1);

    float texCutRatioW = 0;
    float texCutRatioH = 0;
    if (texWidth != 0 && texHeight != 0){
        // in texels of the frame, as the shader scales these UVs by the texture rect
        // (mirrored frames have a negative width)
        const Rect& rect = mesh.submeshes[0].textureRect;
        float rectWidth = std::fabs(rect.getWidth()) > 0.0f ? std::fabs(rect.getWidth()) : 1.0f;
        float rectHeight = std::fabs(rect.getHeight()) > 0.0f ? std::fabs(rect.getHeight()) : 1.0f;
        texCutRatioW = sprite.textureScaleFactor / (texWidth * rectWidth);
        texCutRatioH = sprite.textureScaleFactor / (texHeight * rectHeight);
    }

    if (!sprite.flipY){ 
        mesh.buffer.addVector2(attTexcoord, Vector2(texCutRatioW, texCutRatioH));
        mesh.buffer.addVector2(attTexcoord, Vector2(1.0-texCutRatioW, texCutRatioH));
        mesh.buffer.addVector2(attTexcoord, Vector2(1.0-texCutRatioW, 1.0-texCutRatioH));
        mesh.buffer.addVector2(attTexcoord, Vector2(texCutRatioW, 1.0-texCutRatioH));
    }else{
        mesh.buffer.addVector2(attTexcoord, Vector2(texCutRatioW, 1.0-texCutRatioH));
        mesh.buffer.addVector2(attTexcoord, Vector2(1.0-texCutRatioW, 1.0-texCutRatioH));
        mesh.buffer.addVector2(attTexcoord, Vector2(1.0-texCutRatioW, texCutRatioH));
        mesh.buffer.addVector2(attTexcoord, Vector2(texCutRatioW, texCutRatioH));
    }

    Attribute* attNormal = mesh.buffer.getAttribute(AttributeType::NORMAL);

    mesh.buffer.addVector3(attNormal, Vector3(0.0f, 0.0f, 1.0f));
    mesh.buffer.addVector3(attNormal, Vector3(0.0f, 0.0f, 1.0f));
    mesh.buffer.addVector3(attNormal, Vector3(0.0f, 0.0f, 1.0f));
    mesh.buffer.addVector3(attNormal, Vector3(0.0f, 0.0f, 1.0f));

    // flat +Z quad with u along +X: constant tangent, so normal maps work with the
    // 2D light path. Handedness (w) follows the V direction, which flipY inverts.
    Attribute* attTangent = mesh.buffer.getAttribute(AttributeType::TANGENT);
    Vector4 tangent = Vector4(1.0f, 0.0f, 0.0f, sprite.flipY ? -1.0f : 1.0f);

    mesh.buffer.addVector4(attTangent, tangent);
    mesh.buffer.addVector4(attTangent, tangent);
    mesh.buffer.addVector4(attTangent, tangent);
    mesh.buffer.addVector4(attTangent, tangent);

    Attribute* attColor = mesh.buffer.getAttribute(AttributeType::COLOR);

    mesh.buffer.addVector4(attColor, Vector4(1.0f, 1.0f, 1.0f, 1.0f));
    mesh.buffer.addVector4(attColor, Vector4(1.0f, 1.0f, 1.0f, 1.0f));
    mesh.buffer.addVector4(attColor, Vector4(1.0f, 1.0f, 1.0f, 1.0f));
    mesh.buffer.addVector4(attColor, Vector4(1.0f, 1.0f, 1.0f, 1.0f));


    static const uint16_t indices_array[] = {
        0,  1,  2,
        0,  2,  3,
    };

    mesh.indices.clear();

    mesh.indices.setValues(
        0, mesh.indices.getAttribute(AttributeType::INDEX),
        6, (char*)&indices_array[0], sizeof(uint16_t));

    calculateMeshAABB(mesh);

    if (mesh.loaded)
        mesh.needUpdateBuffer = true; // buffer is not immutable

    return true;
}

bool MeshSystem::createMeshPolygon(MeshPolygonComponent& polygon, MeshComponent& mesh, const Skin2DComponent* skin, SkinComponent* palette){
    mesh.submeshes[0].primitiveType = PrimitiveType::TRIANGLE_STRIP;
    mesh.numSubmeshes = 1;
    disableFaceCulling(mesh);

    mesh.buffer.clear();
    mesh.buffer.addAttribute(AttributeType::POSITION, 3);
    mesh.buffer.addAttribute(AttributeType::TEXCOORD1, 2);
    mesh.buffer.addAttribute(AttributeType::NORMAL, 3);
    mesh.buffer.addAttribute(AttributeType::TANGENT, 4);
    mesh.buffer.addAttribute(AttributeType::COLOR, 4);
    if (skin){
        mesh.buffer.addAttribute(AttributeType::BONEIDS, 4);
        mesh.buffer.addAttribute(AttributeType::BONEWEIGHTS, 4);
    }
    polygon.skinned = skin != NULL;
    // each bone's points, so the bounds follow only what it moves
    if (palette){
        palette->bonesAABB.assign(palette->bonesMatrix.size(), AABB());
    }

    // flat +Z polygon with u along +X (see texcoord generation below); handedness
    // (w) follows the V direction, which flipY inverts
    Vector4 tangent = Vector4(1.0f, 0.0f, 0.0f, polygon.flipY ? -1.0f : 1.0f);

    for (int i = 0; i < polygon.points.size(); i++){
        mesh.buffer.addVector3(AttributeType::POSITION, polygon.points[i].position);
        mesh.buffer.addVector3(AttributeType::NORMAL, Vector3(0.0f, 0.0f, 1.0f));
        mesh.buffer.addVector4(AttributeType::TANGENT, tangent);
        mesh.buffer.addVector4(AttributeType::COLOR, polygon.points[i].color);

        if (skin){
            float ids[4];
            float weights[4];
            getSkin2DInfluences(*skin, i, ids, weights);
            mesh.buffer.addVector4(AttributeType::BONEIDS, Vector4(ids[0], ids[1], ids[2], ids[3]));
            mesh.buffer.addVector4(AttributeType::BONEWEIGHTS, Vector4(weights[0], weights[1], weights[2], weights[3]));
            for (int k = 0; palette && k < 4; k++){
                const size_t bone = (size_t)ids[k];
                if (weights[k] > 0.0f && bone < palette->bonesAABB.size()){
                    palette->bonesAABB[bone].merge(polygon.points[i].position);
                }
            }
        }
    }

    // Generation texcoords
    float min_X = std::numeric_limits<float>::max();
    float max_X = std::numeric_limits<float>::lowest();
    float min_Y = std::numeric_limits<float>::max();
    float max_Y = std::numeric_limits<float>::lowest();

    Attribute* attVertex = mesh.buffer.getAttribute(AttributeType::POSITION);

    for (unsigned int i = 0; i < mesh.buffer.getCount(); i++){
        min_X = fmin(min_X, mesh.buffer.getFloat(attVertex, i, 0));
        min_Y = fmin(min_Y, mesh.buffer.getFloat(attVertex, i, 1));
        max_X = fmax(max_X, mesh.buffer.getFloat(attVertex, i, 0));
        max_Y = fmax(max_Y, mesh.buffer.getFloat(attVertex, i, 1));
    }

    if (polygon.points.empty()){
        min_X = max_X = min_Y = max_Y = 0.0f;
    }
    // a flat polygon has no extent to spread its texture over
    double k_X = (max_X > min_X) ? 1.0 / (max_X - min_X) : 0.0;
    double k_Y = (max_Y > min_Y) ? 1.0 / (max_Y - min_Y) : 0.0;

    float u = 0;
    float v = 0;

    for ( unsigned int i = 0; i < mesh.buffer.getCount(); i++){
        u = (mesh.buffer.getFloat(attVertex, i, 0) - min_X) * k_X;
        v = (mesh.buffer.getFloat(attVertex, i, 1) - min_Y) * k_Y;
        if (polygon.flipY) {
            mesh.buffer.addVector2(AttributeType::TEXCOORD1, Vector2(u, 1.0 - v));
        }else{
            mesh.buffer.addVector2(AttributeType::TEXCOORD1, Vector2(u, v));
        }
    }

    polygon.width = (int)(max_X - min_X);
    polygon.height = (int)(max_Y - min_Y);

    // the count a reload draws, kept from the first load otherwise
    mesh.vertexCount = mesh.buffer.getCount();

    calculateMeshAABB(mesh);

    if (mesh.loaded)
        mesh.needReload = true;

    return true;
}

std::vector<PolygonPoint> MeshSystem::generatePolygonGrid(float width, float height, unsigned int columns, unsigned int rows){
    std::vector<PolygonPoint> points;
    columns = std::max(columns, 1u);
    rows = std::max(rows, 1u);

    // one triangle strip a row, joined by repeating the points between them
    for (unsigned int r = 0; r < rows; r++){
        const float bottom = height * r / rows;
        const float top = height * (r + 1) / rows;
        for (unsigned int c = 0; c <= columns; c++){
            const float x = width * c / columns;
            PolygonPoint lower{Vector3(x, bottom, 0.0f), Vector4(1.0f, 1.0f, 1.0f, 1.0f)};
            PolygonPoint upper{Vector3(x, top, 0.0f), Vector4(1.0f, 1.0f, 1.0f, 1.0f)};
            if (c == 0 && r > 0){
                points.push_back(lower);
            }
            points.push_back(lower);
            points.push_back(upper);
            if (c == columns && r + 1 < rows){
                points.push_back(upper);
            }
        }
    }

    return points;
}

Entity MeshSystem::findBone(Scene* scene, Entity owner, const std::string& name){
    if (name.empty()){
        return NULL_ENTITY;
    }
    if (ModelComponent* model = scene->findComponent<ModelComponent>(owner)){
        auto bone = model->bonesNameMapping.find(name);
        if (bone != model->bonesNameMapping.end() && scene->isEntityCreated(bone->second) && scene->isParentOf(owner, bone->second)){
            return bone->second;
        }
    }
    return scene->findEntity(name, owner);
}

Entity MeshSystem::getSkin2DFrame(Scene* scene, Entity skeleton){
    // a bone as skeleton bends the skin too, from above it
    if (scene->findComponent<Bone2DComponent>(skeleton)){
        Transform* transform = scene->findComponent<Transform>(skeleton);
        return transform ? transform->parent : NULL_ENTITY;
    }
    return skeleton;
}

Matrix4 MeshSystem::getBone2DRestMatrix(Scene* scene, Entity bone, Entity frame){
    Matrix4 rest;
    for (Entity current = bone; current != NULL_ENTITY && current != frame; ){
        Transform* transform = scene->findComponent<Transform>(current);
        if (!transform){
            break;
        }
        Bone2DComponent* bone2d = scene->findComponent<Bone2DComponent>(current);
        if (bone2d && bone2d->hasRest){
            rest = Matrix4::translateMatrix(bone2d->restPosition) * bone2d->restRotation.getRotationMatrix() *
                Matrix4::scaleMatrix(bone2d->restScale) * rest;
        }else{
            rest = Matrix4::translateMatrix(transform->position) * transform->rotation.getRotationMatrix() *
                Matrix4::scaleMatrix(transform->scale) * rest;
        }
        current = transform->parent;
    }
    return rest;
}

void MeshSystem::getSkin2DInfluences(const Skin2DComponent& skin, size_t point, float ids[4], float weights[4]){
    for (int k = 0; k < 4; k++){
        ids[k] = 0.0f;
        weights[k] = 0.0f;
    }
    // its four strongest bones
    const size_t numBones = std::min(skin.bones.size(), (size_t)(MAX_BONES - 1));
    for (size_t b = 0; b < numBones; b++){
        float weight = point < skin.bones[b].weights.size() ? skin.bones[b].weights[point] : 0.0f;
        float id = (float)b;
        for (int k = 0; k < 4 && weight > 0.0f; k++){
            if (weight > weights[k]){
                std::swap(weight, weights[k]);
                std::swap(id, ids[k]);
            }
        }
    }
    const float total = weights[0] + weights[1] + weights[2] + weights[3];
    if (total > 0.0f){
        for (int k = 0; k < 4; k++){
            weights[k] /= total;
        }
    }else{
        // unweighted, it takes the slot after the bones, never moved
        ids[0] = (float)numBones;
        weights[0] = 1.0f;
    }
}

std::vector<Skin2DBone> MeshSystem::generateSkin2DBones(Scene* scene, Entity entity, Entity skeleton){
    MeshPolygonComponent* polygon = scene->findComponent<MeshPolygonComponent>(entity);
    if (!polygon){
        return std::vector<Skin2DBone>();
    }
    return generateSkin2DBones(scene, entity, skeleton, polygon->points);
}

std::vector<Skin2DBone> MeshSystem::generateSkin2DBones(Scene* scene, Entity entity, Entity skeleton, const std::vector<PolygonPoint>& points){
    std::vector<Skin2DBone> bones;

    Transform* meshTransform = scene->findComponent<Transform>(entity);
    Transform* skeletonTransform = scene->findComponent<Transform>(skeleton);
    if (!meshTransform || !skeletonTransform){
        return bones;
    }
    RenderSystem* render = scene->getSystem<RenderSystem>().get();
    render->updateTransformChain(entity);
    render->updateTransformChain(skeleton);

    // measured in the frame the skin bends in
    const Entity frame = getSkin2DFrame(scene, skeleton);
    Transform* frameTransform = frame != NULL_ENTITY ? scene->findComponent<Transform>(frame) : NULL;
    const Matrix4 frameMatrix = frameTransform ? frameTransform->modelMatrix : Matrix4();
    if (std::fabs(frameMatrix.determinant()) < 1e-12f){
        return bones;
    }

    // each bone as a segment in that frame, at rest
    struct Segment{
        Vector3 start;
        Vector3 end;
    };
    std::vector<Segment> segments;
    auto transforms = scene->getComponentArray<Transform>();
    for (int i = 0; i < transforms->size(); i++){
        Entity bone = transforms->getEntity(i);
        Bone2DComponent* bone2d = scene->findComponent<Bone2DComponent>(bone);
        const std::string name = scene->getEntityName(bone);
        if (!bone2d || name.empty()){
            continue;
        }
        bool under = bone == skeleton;
        for (Entity current = bone; current != NULL_ENTITY && !under; ){
            Transform* transform = scene->findComponent<Transform>(current);
            current = transform ? transform->parent : NULL_ENTITY;
            under = current == skeleton;
        }
        if (!under){
            continue;
        }
        // found by name, a second bone of a name would never be
        bool taken = false;
        for (const Skin2DBone& other : bones){
            taken = taken || other.bone == name;
        }
        if (taken){
            Log::warn("Two 2D bones under '%s' are named '%s', only the first is bound", scene->getEntityName(skeleton).c_str(), name.c_str());
            continue;
        }

        const Matrix4 rest = getBone2DRestMatrix(scene, bone, frame);
        Skin2DBone skinBone;
        skinBone.bone = name;
        skinBone.weights.assign(points.size(), 0.0f);
        bones.push_back(skinBone);
        segments.push_back({rest * Vector3::ZERO, rest * Vector3(bone2d->length, 0.0f, 0.0f)});
        if (bones.size() >= MAX_BONES - 1){
            break;
        }
    }

    // one softening for the rig, so long and short bones share a joint
    float meanLength2 = 0.0f;
    for (const Segment& segment : segments){
        const Vector3 axis = segment.end - segment.start;
        meanLength2 += (axis.x * axis.x + axis.y * axis.y) / segments.size();
    }
    const float soft = std::max(meanLength2 * 1e-4f, 1e-12f);

    const Matrix4 toFrame = frameMatrix.inverse() * meshTransform->modelMatrix;
    std::vector<float> weights(bones.size());
    for (size_t p = 0; p < points.size(); p++){
        const Vector3 point = toFrame * points[p].position;
        float strongest = 0.0f;
        for (size_t b = 0; b < bones.size(); b++){
            const Vector3 axis = segments[b].end - segments[b].start;
            const float length2 = axis.x * axis.x + axis.y * axis.y;
            float t = length2 > 0.0f ? ((point.x - segments[b].start.x) * axis.x + (point.y - segments[b].start.y) * axis.y) / length2 : 0.0f;
            t = std::min(std::max(t, 0.0f), 1.0f);
            const float dx = point.x - (segments[b].start.x + axis.x * t);
            const float dy = point.y - (segments[b].start.y + axis.y * t);
            // falls off fast, so a point belongs to the bones right by it
            const float closeness = 1.0f / (dx * dx + dy * dy + soft);
            weights[b] = closeness * closeness;
            strongest = std::max(strongest, weights[b]);
        }
        float total = 0.0f;
        for (size_t b = 0; b < bones.size(); b++){
            if (weights[b] < strongest * 0.05f){
                weights[b] = 0.0f;
            }
            total += weights[b];
        }
        for (size_t b = 0; b < bones.size() && total > 0.0f; b++){
            bones[b].weights[p] = weights[b] / total;
        }
    }

    return bones;
}

bool MeshSystem::createTilemap(TilemapComponent& tilemap, MeshComponent& mesh){
    // Pre-check all tile textures BEFORE clearing the buffer to avoid leaving
    // the mesh with an empty vertex buffer when textures are still loading.
    //
    // Only force a CPU load while the texture dimensions are still unknown: tile
    // meshes only need the texture width/height (for UV normalization), never the
    // pixel data. Those dimensions survive releaseDataAfterLoad, so once a texture
    // has loaded once getWidth() keeps returning them without touching the pool.
    // Calling load() unconditionally would instead re-read every already-uploaded
    // (and released) tile texture from disk on each rebuild, spinning an endless
    // load loop.
    // before the first load, see RenderSystem::loadMesh
    for (int s = 0; s < mesh.numSubmeshes; s++){
        mesh.submeshes[s].material.baseColorTexture.setAlphaBorderAuto(true);
    }

    unsigned int preReserveTiles = tilemap.reserveTiles;
    for (int i = 0; i < (int)tilemap.numTiles; i++){
        if (tilemap.tiles[i].width == 0 && tilemap.tiles[i].height == 0 && preReserveTiles == 0){
            continue;
        }
        if (tilemap.tiles[i].rectId < 0 || (unsigned int)tilemap.tiles[i].rectId >= tilemap.numTilesRect){
            continue;
        }
        if (preReserveTiles > 0){
            preReserveTiles--;
        }
        Texture* tileTexture = getTileTexture(getTileSubmesh(tilemap.tilesRect[tilemap.tiles[i].rectId], mesh), mesh);
        if (tileTexture && tileTexture->getWidth() == 0){
            TextureLoadResult texResult = tileTexture->load();
            if (texResult.state == ResourceLoadState::Loading){
                return false;
            }
        }
    }

    mesh.submeshes[0].primitiveType = PrimitiveType::TRIANGLES;
    mesh.submeshes[0].hasTextureRect = true;
    disableFaceCulling(mesh);

    mesh.buffer.clear();
    mesh.buffer.addAttribute(AttributeType::POSITION, 3);
    mesh.buffer.addAttribute(AttributeType::TEXCOORD1, 2);
    mesh.buffer.addAttribute(AttributeType::NORMAL, 3);
    mesh.buffer.addAttribute(AttributeType::TANGENT, 4);
    mesh.buffer.addAttribute(AttributeType::COLOR, 4);

    mesh.buffer.setUsage(BufferUsage::DYNAMIC);

    // Chunking reorders the index data whenever a tile crosses a chunk boundary, so
    // the indices must be updatable like the vertices — an immutable index buffer is
    // skipped by the needUpdateBuffer upload and would leave the GPU on the old order
    // while the chunk offsets already describe the new one.
    const bool indexUsageChanged = mesh.indices.getUsage() != BufferUsage::DYNAMIC;
    mesh.indices.setUsage(BufferUsage::DYNAMIC);

    tilemap.width = 0;
    tilemap.height = 0;

    std::vector<std::vector<uint16_t>> indexMap;
    indexMap.resize(mesh.numSubmeshes);

    std::vector<TilemapAcceptedTile> acceptedTiles;
    acceptedTiles.reserve(tilemap.numTiles);

    const double time = scene->getSystem<RenderSystem>()->getAnimationTime();
    std::vector<int> shownRects(tilemap.numTilesRect, -1);
    tilemap.nextFrameTime = std::numeric_limits<double>::infinity();

    unsigned int numTiles = 0;
    unsigned int reserveTiles = tilemap.reserveTiles;

    for (int i = 0; i < (int)tilemap.numTiles; i++){

        if (tilemap.tiles[i].width == 0 && tilemap.tiles[i].height == 0 && reserveTiles == 0){
            continue;
        }

        if (tilemap.tiles[i].rectId < 0 || (unsigned int)tilemap.tiles[i].rectId >= tilemap.numTilesRect){
            continue;
        }

        // A quad past this point can no longer be addressed by the 16-bit index
        // buffer, so stop instead of wrapping vertex indices into other tiles.
        if (numTiles >= MAX_TILEMAP_RENDERED_TILES){
            Log::error("Tilemap exceeds the maximum of %i rendered tiles, remaining tiles were dropped", MAX_TILEMAP_RENDERED_TILES);
            break;
        }

        if (reserveTiles > 0){
            reserveTiles--;
        }

        numTiles++;

        // Clamp tile position to non-negative — negative local coords are not supported
        if (tilemap.tiles[i].position.x < 0) tilemap.tiles[i].position.x = 0;
        if (tilemap.tiles[i].position.y < 0) tilemap.tiles[i].position.y = 0;

        Attribute* attVertex = mesh.buffer.getAttribute(AttributeType::POSITION);
        mesh.buffer.addVector3(attVertex, Vector3(tilemap.tiles[i].position.x, tilemap.tiles[i].position.y, 0));
        mesh.buffer.addVector3(attVertex, Vector3(tilemap.tiles[i].position.x + tilemap.tiles[i].width, tilemap.tiles[i].position.y, 0));
        mesh.buffer.addVector3(attVertex, Vector3(tilemap.tiles[i].position.x + tilemap.tiles[i].width, tilemap.tiles[i].position.y + tilemap.tiles[i].height, 0));
        mesh.buffer.addVector3(attVertex, Vector3(tilemap.tiles[i].position.x, tilemap.tiles[i].position.y + tilemap.tiles[i].height, 0));

        if (tilemap.width < tilemap.tiles[i].position.x + tilemap.tiles[i].width)
            tilemap.width = static_cast<unsigned int>(tilemap.tiles[i].position.x + tilemap.tiles[i].width);
        if (tilemap.height < tilemap.tiles[i].position.y + tilemap.tiles[i].height)
            tilemap.height = static_cast<unsigned int>(tilemap.tiles[i].position.y + tilemap.tiles[i].height);

        const TileData& tile = tilemap.tiles[i];
        const unsigned int submeshId = getTileSubmesh(tilemap.tilesRect[tile.rectId], mesh);
        if (shownRects[tile.rectId] < 0){
            shownRects[tile.rectId] = getShownTileRect(tilemap, tile.rectId, time, &tilemap.nextFrameTime);
        }
        Rect tileRect = tilemap.tilesRect[shownRects[tile.rectId]].rect;

        Texture* tileTexture = getTileTexture(submeshId, mesh);

        unsigned int texWidth = 0;
        unsigned int texHeight = 0;
        if (tileTexture){
            // Dimensions are retained even after releaseDataAfterLoad frees the
            // pixel buffer, so read them directly instead of forcing a reload.
            texWidth = tileTexture->getWidth();
            texHeight = tileTexture->getHeight();
            if (texWidth != 0 && texHeight != 0){
                tileRect = tileRect.normalized(texWidth, texHeight);
            }
        }

        float texCutRatioW = 0;
        float texCutRatioH = 0;
        if (texWidth != 0 && texHeight != 0){
            texCutRatioW = 1.0 / texWidth * tilemap.textureScaleFactor;
            texCutRatioH = 1.0 / texHeight * tilemap.textureScaleFactor;
        }

        const float left = tileRect.getX() + texCutRatioW;
        const float right = tileRect.getX() + tileRect.getWidth() - texCutRatioW;
        const float top = tileRect.getY() + texCutRatioH;
        const float bottom = tileRect.getY() + tileRect.getHeight() - texCutRatioH;
        const bool flipV = tilemap.flipY != tile.flipV;

        Attribute* attTexcoord = mesh.buffer.getAttribute(AttributeType::TEXCOORD1);
        for (int v = 0; v < 4; v++){
            bool atRight = (v == 1 || v == 2) != tile.flipH;
            bool atBottom = (v >= 2) != flipV;
            if (tile.flipD){
                std::swap(atRight, atBottom);
            }
            mesh.buffer.addVector2(attTexcoord, Vector2(atRight ? right : left, atBottom ? bottom : top));
        }

        Attribute* attNormal = mesh.buffer.getAttribute(AttributeType::NORMAL);
        mesh.buffer.addVector3(attNormal, Vector3(0.0f, 0.0f, 1.0f));
        mesh.buffer.addVector3(attNormal, Vector3(0.0f, 0.0f, 1.0f));
        mesh.buffer.addVector3(attNormal, Vector3(0.0f, 0.0f, 1.0f));
        mesh.buffer.addVector3(attNormal, Vector3(0.0f, 0.0f, 1.0f));

        // flat +Z tiles with u along +X, or along Y with a diagonal flip;
        // handedness (w) follows the V direction, which the flips invert
        const float dirX = tile.flipH ? -1.0f : 1.0f;
        const float dirY = flipV ? -1.0f : 1.0f;
        Attribute* attTangent = mesh.buffer.getAttribute(AttributeType::TANGENT);
        Vector4 tangent = tile.flipD ? Vector4(0.0f, dirY, 0.0f, -dirX * dirY) : Vector4(dirX, 0.0f, 0.0f, dirX * dirY);
        mesh.buffer.addVector4(attTangent, tangent);
        mesh.buffer.addVector4(attTangent, tangent);
        mesh.buffer.addVector4(attTangent, tangent);
        mesh.buffer.addVector4(attTangent, tangent);

        Attribute* attColor = mesh.buffer.getAttribute(AttributeType::COLOR);
        mesh.buffer.addVector4(attColor, Vector4(1.0f, 1.0f, 1.0f, 1.0f));
        mesh.buffer.addVector4(attColor, Vector4(1.0f, 1.0f, 1.0f, 1.0f));
        mesh.buffer.addVector4(attColor, Vector4(1.0f, 1.0f, 1.0f, 1.0f));
        mesh.buffer.addVector4(attColor, Vector4(1.0f, 1.0f, 1.0f, 1.0f));

        // Indices must address the vertex buffer by the tile's position in it, which
        // only matches the loop counter while no tile is skipped — an invalidated
        // rectId or an empty tile past the reserve budget shifts every later tile.
        const unsigned int vertexBase = (numTiles - 1) * 4;
        const float tileX = tilemap.tiles[i].position.x;
        const float tileY = tilemap.tiles[i].position.y;
        acceptedTiles.push_back({vertexBase, submeshId, 0,
            AABB(Vector3(tileX, tileY, 0), Vector3(tileX + tilemap.tiles[i].width, tileY + tilemap.tiles[i].height, 0))});

    }

    buildTilemapChunks(tilemap, acceptedTiles, indexMap);

    // Each submesh's index range is baked into its GPU bindings (offset) and vertex
    // count when the mesh loads, so any change in how the tiles are spread over the
    // submeshes needs a reload — even when the total tile count stayed the same,
    // like a tile switching to a rect of a different texture.
    std::vector<size_t> previousIndexCounts(mesh.numSubmeshes, 0);
    for (int i = 0; i < mesh.numSubmeshes; i++){
        auto indexAttribute = mesh.submeshes[i].attributes.find(AttributeType::INDEX);
        if (indexAttribute != mesh.submeshes[i].attributes.end()){
            previousIndexCounts[i] = indexAttribute->second.getCount();
        }
    }

    mesh.indices.clear();

    for (int i = 0; i < mesh.numSubmeshes; i++){
        addSubmeshAttribute(mesh.submeshes[i], "indices", AttributeType::INDEX, 1, AttributeDataType::UNSIGNED_SHORT, indexMap[i].size(), mesh.indices.getCount() * sizeof(uint16_t), false);

        // a submesh without indices draws nothing (see RenderSystem::loadMesh)
        if (indexMap[i].size() > 0){
            mesh.indices.setValues(mesh.indices.getCount(), mesh.indices.getAttribute(AttributeType::INDEX), indexMap[i].size(), (char*)&indexMap[i].front(), sizeof(uint16_t));
            mesh.indices.setRenderAttributes(false);
        }
    }

    calculateMeshAABB(mesh);

    if (mesh.loaded){
        bool indexLayoutChanged = tilemap.renderedTiles != numTiles;
        for (int i = 0; i < mesh.numSubmeshes && !indexLayoutChanged; i++){
            indexLayoutChanged = previousIndexCounts[i] != indexMap[i].size();
        }

        // a GPU buffer keeps the usage it was created with, so a mesh already loaded
        // with immutable indices has to reload before it can be updated
        if (indexLayoutChanged || indexUsageChanged){
            mesh.needReload = true;
        }else{
            mesh.needUpdateBuffer = true; // buffer is not immutable
        }
    }
    tilemap.renderedTiles = numTiles;
    tilemap.texturesKey = getTexturesKey(mesh);

    return true;
}

void MeshSystem::changeFlipY(bool& flipY, CameraComponent& camera, MeshComponent& mesh){
    // framebuffer textures need no special case: offscreen passes render with a
    // Y-flipped projection on GL, so they are top-left origin on every backend
    flipY = false;
    if (camera.type != CameraType::CAMERA_UI){
        flipY = !flipY;
    }
}

// An async texture load has no size yet, so the frame is kept in pixels and converted
// by createOrUpdateSprite once the size arrives
void MeshSystem::setSpriteFrameRect(MeshComponent& mesh, SpriteComponent& sprite, Rect frameRect){
    // The first slot exists before createSprite sets numSubmeshes, so scripts can
    // select a frame while configuring a newly constructed sprite.

    sprite.pixelFrameRect = frameRect.isNormalized() ? Rect() : frameRect;

    if (!frameRect.isNormalized()){
        Texture& texture = mesh.submeshes[0].material.baseColorTexture;

        if (!texture.empty() && texture.getWidth() == 0 && texture.getHeight() == 0){
            texture.load();
        }

        if (texture.getWidth() == 0 || texture.getHeight() == 0){
            sprite.needUpdateFrameRect = true;
            return;
        }

        frameRect = frameRect.normalized(texture.getWidth(), texture.getHeight());
    }

    // a held frame is written every update
    if (!sprite.needUpdateFrameRect && mesh.submeshes[0].textureRect == frameRect){
        return;
    }

    if (changesSpriteInset(sprite, mesh.submeshes[0].textureRect, frameRect)){
        sprite.needUpdateSprite = true;
    }

    sprite.needUpdateFrameRect = false;
    mesh.submeshes[0].textureRect = frameRect;
    sprite.needUpdateBatch = true;
}

void MeshSystem::setSpriteFrame(MeshComponent& mesh, SpriteComponent& sprite, const SpriteFrameData& frame){
    setSpriteFrameRegion(sprite, frame.region);
    setSpriteFrameRect(mesh, sprite, frame.rect);
}

void MeshSystem::setSpriteFrameRegion(SpriteComponent& sprite, Rect region){
    if (sprite.frameRegion != region){
        sprite.frameRegion = region;
        sprite.needUpdateSprite = true;
    }
}

// createSprite sizes the inset by the frame, mirrored frames only flip the sign
bool MeshSystem::changesSpriteInset(const SpriteComponent& sprite, const Rect& oldRect, const Rect& newRect){
    if (sprite.textureScaleFactor == 0)
        return false;

    return std::fabs(newRect.getWidth()) != std::fabs(oldRect.getWidth()) ||
           std::fabs(newRect.getHeight()) != std::fabs(oldRect.getHeight());
}

std::vector<float> MeshSystem::getCylinderSideNormals(float baseRadius, float topRadius, float height, float slices){
    float sectorStep = 2 * M_PI / slices;
    float sectorAngle;  // radian

    // compute the normal vector at 0 degree first
    // tanA = (baseRadius-topRadius) / height
    float yAngle = atan2(baseRadius - topRadius, height);
    float x0 = cos(yAngle);     // nx
    float y0 = sin(yAngle);     // ny
    float z0 = 0;               // nz

    // rotate (x0,y0,z0) per sector angle
    std::vector<float> normals;
    for(int i = 0; i <= slices; ++i)
    {
        sectorAngle = i * sectorStep;
        normals.push_back(sin(sectorAngle)*x0);    // nx
        normals.push_back(y0);                     // ny
        normals.push_back(-cos(sectorAngle)*x0);   // nz
    }

    return normals;
}

// generate 3D vertices of a unit circle on XZ plane
std::vector<float> MeshSystem::buildUnitCircleVertices(float slices){
    float sectorStep = 2 * M_PI / slices;
    float sectorAngle;  // radian

    std::vector<float> unitCircleVertices;

    for(int i = 0; i <= slices; ++i){
        sectorAngle = i * sectorStep;
        unitCircleVertices.push_back(sin(sectorAngle));  // x
        unitCircleVertices.push_back(0);                 // y
        unitCircleVertices.push_back(-cos(sectorAngle)); // z
    }

    return unitCircleVertices;
}

std::string MeshSystem::readFileToString(const char* filename){
    Data filedata;

    if (filedata.open(filename) != FileErrors::FILEDATA_OK){
        Log::error("Model file not found: %s", filename);
        return "";
    }
    filedata.seek(0);
    return filedata.readString(filedata.length());
}

bool MeshSystem::fileExists(const std::string &abs_filename, void *) {
    // tinygltf checks here before loading external buffers and images
    if (ResourcePack::contains(abs_filename)) {
        return true;
    }

    File df;
    return df.open(abs_filename.c_str()) == FileErrors::FILEDATA_OK;
}

bool MeshSystem::loadGLTFFile(tinygltf::TinyGLTF& loader, tinygltf::Model* model, std::string* err, std::string* warn, const std::string& filename){
    const std::string ext = getModelExtension(filename);
    bool loaded = false;
    if (ext == "fbx"){
        std::vector<unsigned char> data;
        loaded = readWholeFile(&data, err, getImportedModelPath(filename), nullptr) && !data.empty() &&
            loader.LoadBinaryFromMemory(model, err, warn, data.data(), static_cast<unsigned int>(data.size()), FileData::getBaseDir(filename));
    }else if (ext == "glb"){
        loaded = loader.LoadBinaryFromFile(model, err, warn, filename);
    }else{
        loaded = loader.LoadASCIIFromFile(model, err, warn, filename);
    }

    // a texture with no other image than a WebP
    for (tinygltf::Texture& texture : model->textures){
        const auto webp = texture.extensions.find("EXT_texture_webp");
        if (texture.source < 0 && webp != texture.extensions.end() && webp->second.Get("source").IsInt()){
            texture.source = webp->second.Get("source").GetNumberAsInt();
        }
    }

    std::set<std::string> extensions(model->extensionsRequired.begin(), model->extensionsRequired.end());
    // often listed by models that move no UV, and not required by gltfpack, which scales them
    extensions.erase("KHR_texture_transform");
    for (const tinygltf::Material& material : model->materials){
        const tinygltf::PbrMetallicRoughness& pbr = material.pbrMetallicRoughness;
        for (const tinygltf::ExtensionMap* texture : {&pbr.baseColorTexture.extensions, &pbr.metallicRoughnessTexture.extensions,
                &material.normalTexture.extensions, &material.occlusionTexture.extensions, &material.emissiveTexture.extensions}){
            const auto transform = texture->find("KHR_texture_transform");
            if (transform != texture->end() && (transform->second.Has("offset") || transform->second.Has("scale") || transform->second.Has("rotation"))){
                extensions.insert(transform->first);
            }
        }
    }
    for (const char* supported : {"KHR_mesh_quantization", "KHR_materials_emissive_strength", "EXT_texture_webp"}){
        extensions.erase(supported);
    }
    for (const std::string& extension : extensions){
        (*warn) += "Extension not supported, the model may look wrong: " + extension + "\n";
    }

    // colors, joints and weights are bound as they are
    std::map<std::pair<int, int>, int> floatViews;
    auto convertAttributes = [model, &floatViews](const std::map<std::string, int>& attributes){
        for (const auto& [name, accessor] : attributes){
            const bool converts = name == "POSITION" || name == "NORMAL" || name == "TANGENT" || name.rfind("TEXCOORD_", 0) == 0;
            if (converts && isValidGLTFIndex(accessor, model->accessors)){
                convertGLTFAccessorToFloat(model->accessors[accessor], *model, floatViews);
            }
        }
    };
    for (const tinygltf::Mesh& mesh : model->meshes){
        for (const tinygltf::Primitive& primitive : mesh.primitives){
            convertAttributes(primitive.attributes);
            for (const auto& target : primitive.targets){
                convertAttributes(target);
            }
        }
    }
    for (const tinygltf::Animation& animation : model->animations){
        for (const tinygltf::AnimationSampler& sampler : animation.samplers){
            if (isValidGLTFIndex(sampler.output, model->accessors)){
                convertGLTFAccessorToFloat(model->accessors[sampler.output], *model, floatViews);
            }
        }
    }
    return loaded;
}

// Keeps the encoded bytes for decodeGLTFImage. SetImagesAsIs would warn of each WebP.
bool MeshSystem::keepGLTFImage(tinygltf::Image* image, const int, std::string*, std::string*, int, int, const unsigned char* bytes, int size, void*){
    image->image.assign(bytes, bytes + size);
    return true;
}

bool MeshSystem::readWholeFile(std::vector<unsigned char> *out, std::string *err, const std::string &filepath, void *) {
    Data filedata;

    if (filedata.open(filepath.c_str()) != FileErrors::FILEDATA_OK){
        if (err) {
            (*err) += "File open error : " + filepath + "\n";
        }
        Log::error("Model file not found: %s", filepath.c_str());
        return false;
    }

    filedata.seek(0);
    std::istringstream f(filedata.readString(filedata.length()));

    if (!f) {
        if (err) {
            (*err) += "File open error : " + filepath + "\n";
        }
        return false;
    }

    f.seekg(0, f.end);
    size_t sz = static_cast<size_t>(f.tellg());
    f.seekg(0, f.beg);

    if (int(sz) < 0) {
        if (err) {
            (*err) += "Invalid file size : " + filepath +
                      " (does the path point to a directory?)";
        }
        return false;
    } else if (sz == 0) {
        if (err) {
            (*err) += "File is empty : " + filepath + "\n";
        }
        return false;
    }

    out->resize(sz);
    f.read(reinterpret_cast<char *>(&out->at(0)),
           static_cast<std::streamsize>(sz));
    //f.close();

    return true;
}

bool MeshSystem::getFileSizeInBytes(size_t *filesize_out, std::string *err, const std::string &filepath, void *userdata) {
  (void)userdata;

    Data filedata;

    if (filedata.open(filepath.c_str()) != FileErrors::FILEDATA_OK){
        if (err) {
            (*err) += "File open error : " + filepath + "\n";
        }
        Log::error("Model file not found: %s", filepath.c_str());
        return false;
    }

    (*filesize_out) = static_cast<size_t>(filedata.length());

    return true;
}

std::string MeshSystem::getAsyncModelLoadScenePrefix(const Scene* scene){
    std::ostringstream key;
    key << reinterpret_cast<uintptr_t>(scene) << '|';
    return key.str();
}

std::string MeshSystem::getAsyncModelLoadKey(const Scene* scene, const std::string& filename){
    std::ostringstream key;
    key << getAsyncModelLoadScenePrefix(scene) << getModelFilenameKey(filename);
    return key.str();
}

std::string MeshSystem::getAsyncModelLoadKey(const std::string& filename) const{
    return getAsyncModelLoadKey(scene, filename);
}

bool MeshSystem::isAsyncModelLoadPending(const Scene* scene, const std::string& filename){
    const std::string key = getAsyncModelLoadKey(scene, filename);
    std::lock_guard<std::mutex> lock(getAsyncModelMutex());
    return getPendingModelLoads().count(key) > 0;
}

bool MeshSystem::isModelPreloading(const std::string& filename){
    return isAsyncModelLoadPending(nullptr, filename);
}

bool MeshSystem::hasPendingAsyncModelLoads() const{
    const std::string scenePrefix = getAsyncModelLoadScenePrefix(scene);
    std::lock_guard<std::mutex> lock(getAsyncModelMutex());
    auto& pendingModelLoads = getPendingModelLoads();
    for (const auto& [key, load] : pendingModelLoads) {
        if (key.rfind(scenePrefix, 0) == 0) {
            return true;
        }
    }
    return false;
}

void MeshSystem::cancelAsyncModelLoads(){
    const std::string scenePrefix = getAsyncModelLoadScenePrefix(scene);
    std::lock_guard<std::mutex> lock(getAsyncModelMutex());
    auto& pendingModelLoads = getPendingModelLoads();
    for (auto it = pendingModelLoads.begin(); it != pendingModelLoads.end();) {
        if (it->first.rfind(scenePrefix, 0) == 0) {
            it->second.cancel();
            it = pendingModelLoads.erase(it);
        } else {
            ++it;
        }
    }
}

void MeshSystem::cancelAllAsyncModelLoads(){
    cancelAllLoads(getPendingModelLoads(), getAsyncModelMutex());
}

void MeshSystem::cancelReleasedModelLoads(){
    std::lock_guard<std::mutex> lock(getAsyncModelMutex());
    cancelReleasedLoads(getPendingModelLoads());
}

bool MeshSystem::isAsyncModelLoadPending(Entity entity, const std::string& filename) const{
    (void)entity;
    const std::string key = getAsyncModelLoadKey(filename);
    std::lock_guard<std::mutex> lock(getAsyncModelMutex());
    auto& pendingModelLoads = getPendingModelLoads();
    return pendingModelLoads.find(key) != pendingModelLoads.end();
}

void MeshSystem::cancelAsyncModelLoad(Entity entity, const std::string& filename){
    (void)entity;
    cancelAsyncModelLoadByKey(getAsyncModelLoadKey(filename));
}

void MeshSystem::cancelAsyncModelLoadByKey(const std::string& key){
    std::lock_guard<std::mutex> lock(getAsyncModelMutex());
    auto& pendingModelLoads = getPendingModelLoads();
    auto it = pendingModelLoads.find(key);
    if (it != pendingModelLoads.end()) {
        it->second.cancel();
        pendingModelLoads.erase(it);
    }
}

void MeshSystem::releaseModelLoad(const std::string& key){
    std::lock_guard<std::mutex> lock(getAsyncModelMutex());
    auto& pendingModelLoads = getPendingModelLoads();
    auto it = pendingModelLoads.find(key);
    if (it != pendingModelLoads.end()) {
        it->second.release();
    }
}

// the file it was still loading
void MeshSystem::releaseModelLoad(ModelComponent& model){
    if (!model.loadingFilename.empty()){
        releaseModelLoad(getAsyncModelLoadKey(model.loadingFilename));
        model.loadingFilename.clear();
    }
}

// Decodes one image that keepGLTFImage left still encoded in image.image.
void MeshSystem::decodeGLTFImage(tinygltf::Image& image, size_t index, int maxDimension) {
    if (image.image.empty()) {
        return; // no encoded bytes (e.g. external/unsupported image)
    }

    // Decode with tinygltf's own decoder (default RGBA8/16) so results match the serial path.
    std::vector<unsigned char> encoded = std::move(image.image);
    image.image.clear();
    std::string err;
    std::string warn;
    if (WebPImage::isWebP(encoded.data(), encoded.size())) {
        unsigned char* pixels = WebPImage::decode(encoded.data(), encoded.size(), image.width, image.height);
        if (!pixels) {
            Log::error("Failed to decode GLTF image %zu: damaged or animated WebP", index);
            return;
        }
        image.image.assign(pixels, pixels + static_cast<size_t>(image.width) * image.height * 4);
        image.component = 4;
        image.bits = 8;
        image.pixel_type = TINYGLTF_COMPONENT_TYPE_UNSIGNED_BYTE;
        std::free(pixels);
    } else if (!tinygltf::LoadImageData(&image, static_cast<int>(index), &err, &warn, 0, 0,
                                        encoded.data(), static_cast<int>(encoded.size()), nullptr)) {
        Log::error("Failed to decode GLTF image %zu: %s", index, err.c_str());
        return;
    }

    // Downscale oversized maps for preview renders. Only 8-bit images are handled; 16-bit is rare
    // and left full-size. The transient full-size buffer is freed when this returns.
    if (maxDimension > 0 && image.bits == 8 && image.component >= 1 &&
            (image.width > maxDimension || image.height > maxDimension)) {
        const int comp = image.component;
        const double scale = static_cast<double>(maxDimension) / std::max(image.width, image.height);
        const int nw = std::max(1, static_cast<int>(std::lround(image.width * scale)));
        const int nh = std::max(1, static_cast<int>(std::lround(image.height * scale)));
        std::vector<unsigned char> resized(static_cast<size_t>(nw) * nh * comp);
        const stbir_pixel_layout layout = (comp == 4) ? STBIR_RGBA : (comp == 3) ? STBIR_RGB :
                                          (comp == 2) ? STBIR_RA : STBIR_1CHANNEL;
        if (stbir_resize_uint8_linear(image.image.data(), image.width, image.height, 0,
                                      resized.data(), nw, nh, 0, layout)) {
            image.image = std::move(resized);
            image.width = nw;
            image.height = nh;
        }
    }
}

// Runs fn(0..count-1) across a few threads, pulling indices off a shared counter so heavy items
// spread across workers instead of landing in one fixed range.
//
// NOTE: this deliberately uses std::async, not ThreadPoolManager. Background model parsing already
// runs on a ThreadPoolManager worker, so enqueuing onto that bounded pool and blocking could
// deadlock when several models load at once.
template<typename Fn>
void MeshSystem::parallelForIndexed(size_t count, Fn&& fn, size_t maxWorkers) {
    if (count == 0) {
        return;
    }

    const unsigned int hw = std::thread::hardware_concurrency();
    size_t workers = std::max<size_t>(1, std::min<size_t>(count, hw ? hw : 4));
    if (maxWorkers > 0) {
        workers = std::min(workers, maxWorkers);
    }
#ifdef __EMSCRIPTEN_PTHREADS__
    // a browser starts no thread while its main one waits
    if (emscripten_is_main_browser_thread()) {
        workers = 1;
    }
#endif

    std::atomic<size_t> next{0};
    auto worker = [&]() {
        for (size_t i = next.fetch_add(1); i < count; i = next.fetch_add(1)) {
            fn(i);
        }
    };

    if (workers == 1) {
        worker();
        return;
    }

    std::vector<std::future<void>> futures;
    for (size_t w = 1; w < workers; w++) {
        futures.push_back(std::async(std::launch::async, worker));
    }
    worker(); // the calling thread participates too
    for (auto& future : futures) {
        future.get();
    }
}

// glTF embedded images are decoded serially inside LoadBinaryFromFile, which dominates load time
// for texture-heavy models. Instead the loader is put in "as is" mode (it stores the still-encoded
// bytes), and this decodes them across a few threads afterwards.
void MeshSystem::decodeGLTFImagesParallel(tinygltf::Model& model, int maxDimension) {
    parallelForIndexed(model.images.size(), [&model, maxDimension](size_t i) {
        decodeGLTFImage(model.images[i], i, maxDimension);
    });
}

// Copies one decoded glTF texture's pixels into a pooled face array (the malloc + memcpy that
// otherwise stalls the main thread). Mirrors the ownership dance in loadGLTFTexture: build the
// TextureData with dataOwned=false, then mark the stored copy owned so there is a single owner.
std::shared_ptr<std::array<TextureData,6>> MeshSystem::buildGLTFTextureFaces(tinygltf::Model& model, int textureIndex) {
    if (textureIndex < 0 || static_cast<size_t>(textureIndex) >= model.textures.size()) {
        return nullptr;
    }
    const tinygltf::Texture& tex = model.textures[textureIndex];
    if (tex.source < 0 || static_cast<size_t>(tex.source) >= model.images.size()) {
        return nullptr;
    }
    const tinygltf::Image& image = model.images[tex.source];
    if (image.width <= 0 || image.height <= 0 || image.component <= 0 || image.image.empty()) {
        return nullptr;
    }
    const size_t imageSize = static_cast<size_t>(image.component) * image.width * image.height;
    if (image.image.size() < imageSize) {
        return nullptr;
    }
    ColorFormat colorFormat;
    if (image.component == 1) {
        colorFormat = ColorFormat::RED;
    } else if (image.component == 4) {
        colorFormat = ColorFormat::RGBA;
    } else {
        return nullptr; // renders only support 8bpp and 32bpp
    }

    unsigned char* imageCopy = static_cast<unsigned char*>(std::malloc(imageSize));
    if (!imageCopy) {
        return nullptr;
    }
    std::memcpy(imageCopy, image.image.data(), imageSize);

    auto faces = std::make_shared<std::array<TextureData,6>>();
    faces->at(0) = TextureData(image.width, image.height, static_cast<unsigned int>(imageSize), colorFormat, image.component, imageCopy);
    faces->at(0).setDataOwned(true); // single owner; copies above are shallow with dataOwned=false
    if (Engine::isAsyncLoading() && isValidGLTFIndex(tex.sampler, model.samplers) &&
            Texture::usesMipmaps(convertFilter(model.samplers[tex.sampler].minFilter))) {
        faces->at(0).generateMipmaps();
    }
    return faces;
}

void MeshSystem::setObjFileReader(){
    // once, since models load on several threads
    static std::once_flag set;
    std::call_once(set, [](){
        tinyobj::FileReader::externalFunc = readFileToString;
    });
}

bool MeshSystem::loadOBJFile(const std::string& filename, ObjModelData& data, std::string& warn, std::string& err){
    setObjFileReader();
    const std::string baseDir = FileData::getBaseDir(filename);
    const bool loaded = tinyobj::LoadObj(&data.attrib, &data.shapes, &data.materials, &warn, &err, filename.c_str(), baseDir.c_str());
    // a file that cannot be read parses as an empty one
    if (loaded && data.shapes.empty()){
        err += "The file is missing or has no geometry";
        return false;
    }
    return loaded;
}

std::shared_ptr<MeshSystem::AsyncModelLoadResult> MeshSystem::loadModelFileOnWorker(const std::string& filename, bool obj, const ResourceLoadToken* token){
    // no token for a parse on the calling thread
    const uint64_t buildId = token ? token->buildId : 0;
    auto cancelled = [token](){ return token && token->cancelled; };
    auto result = std::make_shared<AsyncModelLoadResult>();
    result->obj = obj;
    result->filename = filename;
    result->buildId = buildId;

    if (cancelled()){
        return result;
    }

    try {
        ResourceProgress::updateProgress(buildId, 0.1f);

        if (obj){
            result->objModel = std::make_shared<ObjModelData>();
            result->success = loadOBJFile(filename, *result->objModel, result->warn, result->err);
        }else{
            result->gltfModel = std::make_shared<tinygltf::Model>();

            tinygltf::TinyGLTF loader;
            loader.SetFsCallbacks({&fileExists, &tinygltf::ExpandFilePath, &readWholeFile, &tinygltf::WriteWholeFile, &getFileSizeInBytes});
            loader.SetImageLoader(&keepGLTFImage, nullptr); // decoded in parallel below

            result->success = loadGLTFFile(loader, result->gltfModel.get(), &result->err, &result->warn, filename);
            if (result->success) {
                // a preload leaves the other cores to the game
                const size_t maxWorkers = (token && token->priority == TaskPriority::Low) ? 1 : 0;
                parallelForIndexed(result->gltfModel->images.size(), [&](size_t i) {
                    if (!cancelled()) decodeGLTFImage(result->gltfModel->images[i], i, 0); // background loads are full resolution
                }, maxWorkers);

                // Pre-copy texture pixels on the worker thread so the main-thread build only
                // does pool lookups, keyed to match loadGLTFTexture.
                const std::string modelKey = getModelFilenameKey(filename);
                const size_t textureCount = result->gltfModel->textures.size();

                // One copy per dedup key, not per image source: each key is a separate
                // TexturePool id needing its own upload, and the pixels are freed after it.
                std::vector<std::string> texKeys(textureCount);
                std::unordered_map<std::string, std::shared_ptr<std::array<TextureData,6>>> facesByKey;
                std::vector<int> keyReps; // texture index building each unique key
                for (size_t i = 0; i < textureCount; i++) {
                    if (result->gltfModel->textures[i].source < 0) continue;
                    texKeys[i] = gltfTextureDedupKey(modelKey, *result->gltfModel, static_cast<int>(i));
                    if (facesByKey.emplace(texKeys[i], nullptr).second) {
                        keyReps.push_back(static_cast<int>(i));
                    }
                }

                // Build into a plain vector: workers touch only their own slot, never the map.
                std::vector<std::shared_ptr<std::array<TextureData,6>>> builtFaces(keyReps.size());
                parallelForIndexed(keyReps.size(), [&](size_t j) {
                    if (!cancelled()) builtFaces[j] = buildGLTFTextureFaces(*result->gltfModel, keyReps[j]);
                }, maxWorkers);
                for (size_t j = 0; j < keyReps.size(); j++) {
                    facesByKey[texKeys[keyReps[j]]] = std::move(builtFaces[j]);
                }

                result->prebuiltTextures.resize(textureCount);
                for (size_t i = 0; i < textureCount; i++) {
                    if (texKeys[i].empty()) continue;
                    auto it = facesByKey.find(texKeys[i]);
                    if (it != facesByKey.end() && it->second) {
                        result->prebuiltTextures[i] = { texKeys[i], it->second };
                    }
                }

                // on the main thread it would only move the work to this frame
                if (Engine::isAsyncLoading() && !cancelled()) {
                    prepareGLTFGeometry(result->gltfModel);
                }
            }
        }

        if (!result->err.empty() || !result->success){
            ResourceProgress::failBuild(buildId);
            return result;
        }

        ResourceProgress::updateProgress(buildId, 0.3f);
    } catch (const std::exception& e) {
        result->success = false;
        result->err = e.what();
        ResourceProgress::failBuild(buildId);
    }

    return result;
}

ResourceLoadState MeshSystem::pollOrStartAsyncModelLoad(const Scene* scene, const std::string& filename, bool obj, std::shared_ptr<AsyncModelLoadResult>& result){
    const std::string key = getAsyncModelLoadKey(scene, filename);

    std::shared_future<std::shared_ptr<AsyncModelLoadResult>> future;
    uint64_t buildId;
    {
        std::lock_guard<std::mutex> lock(getAsyncModelMutex());
        auto& pendingModelLoads = getPendingModelLoads();
        auto it = pendingModelLoads.find(key);
        if (it == pendingModelLoads.end()){
            auto& load = pendingModelLoads[key];
            std::filesystem::path filePath(filename);
            ResourceProgress::startBuild(load.token->buildId, ResourceType::Model, filePath.filename().string());

            load.future = ThreadPoolManager::getInstance().enqueueLoad(load.token,
                [filename, obj, token = load.token]() {
                    return MeshSystem::loadModelFileOnWorker(filename, obj, token.get());
                }
            ).share();

            return ResourceLoadState::Loading;
        }

        it->second.poll();
        future = it->second.future;
        buildId = it->second.token->buildId;
    }

    if (!future.valid()){
        std::lock_guard<std::mutex> lock(getAsyncModelMutex());
        auto& pendingModelLoads = getPendingModelLoads();
        pendingModelLoads.erase(key);
        ResourceProgress::failBuild(buildId);
        return ResourceLoadState::Failed;
    }

    if (future.wait_for(std::chrono::seconds(0)) != std::future_status::ready || !ResourceLoadingBudget::canProcess()){
        return ResourceLoadState::Loading;
    }

    result = future.get();
    {
        std::lock_guard<std::mutex> lock(getAsyncModelMutex());
        auto& pendingModelLoads = getPendingModelLoads();
        pendingModelLoads.erase(key);
    }

    if (!result){
        ResourceProgress::failBuild(buildId);
        return ResourceLoadState::Failed;
    }

    if (!result->warn.empty()){
        if (obj){
            Log::warn("Loading OBJ model (%s): %s", filename.c_str(), result->warn.c_str());
        }else{
            Log::warn("Loading GLTF model (%s): %s", filename.c_str(), result->warn.c_str());
        }
    }

    if (!result->err.empty()){
        if (obj){
            Log::error("Can't load OBJ model (%s): %s", filename.c_str(), result->err.c_str());
        }else{
            Log::error("Can't load GLTF model (%s): %s", filename.c_str(), result->err.c_str());
        }
    }

    if (!result->success){
        if (!obj && result->err.empty()){
            Log::verbose("Failed to load glTF: %s", filename.c_str());
        }
        return ResourceLoadState::Failed;
    }

    return ResourceLoadState::Finished;
}

bool MeshSystem::preloadModel(const std::string& filename, std::shared_ptr<void>& data){
    // parsing on this thread would stall the game
    if (!Engine::isDeferredLoading()){
        return true;
    }

    const std::string poolKey = getModelFilenameKey(filename);
    const bool obj = isObjFile(filename);

    if (obj){
        if (auto cached = ModelPool::getObj(poolKey)){
            data = cached;
            return true;
        }
    }else if (auto cached = ModelPool::getGLTF(poolKey)){
        data = cached;
        return true;
    }

    if (!Engine::isAsyncLoading()){
        // without workers, in the frame budget
        if (!ResourceLoadingBudget::canProcess()){
            return false;
        }
        ResourceLoadingBudget::Scope budget;
        if (const auto swap = parseModelFile(filename)){
            data = swap();
        }
        return true;
    }

    std::shared_ptr<AsyncModelLoadResult> result;
    const ResourceLoadState state = pollOrStartAsyncModelLoad(nullptr, filename, obj, result);
    if (state != ResourceLoadState::Finished){
        return state == ResourceLoadState::Failed;
    }

    // the worker leaves the build open for the scene that uses the model
    ResourceProgress::completeBuild(result->buildId);

    data = poolModelResult(poolKey, *result);
    return true;
}

ResourceLoadState MeshSystem::requestModelFile(const std::string& filename, bool obj, std::shared_ptr<AsyncModelLoadResult>& result){
    // a preload of the file fills ModelPool, parsing it here too would double the work
    if (isModelPreloading(filename)){
        std::shared_ptr<void> data;
        if (!preloadModel(filename, data)){
            return ResourceLoadState::Loading;
        }
        if (!data){
            return ResourceLoadState::Failed;
        }
    }

    // If parsed data is already cached, skip the async background-thread entirely.
    const std::string poolKey = getModelFilenameKey(filename);
    if (obj ? ModelPool::getObj(poolKey) != nullptr : ModelPool::getGLTF(poolKey) != nullptr){
        releaseModelLoad(getAsyncModelLoadKey(filename)); // another scene's ended first
        return ResourceLoadState::Finished;
    }

    return pollOrStartAsyncModelLoad(scene, filename, obj, result);
}

void MeshSystem::prepareGLTFGeometry(const std::shared_ptr<tinygltf::Model>& model){
    // as the build binds it
    auto getStream = [&](const tinygltf::Primitive& primitive, const char* name, ExternalBuffer& buffer) -> VertexStream {
        auto it = primitive.attributes.find(name);
        if (it == primitive.attributes.end() || !isValidGLTFIndex(it->second, model->accessors)) return {};

        const tinygltf::Accessor& accessor = model->accessors[it->second];
        unsigned char* data = getGLTFViewData(*model, accessor.bufferView);
        AttributeDataType dataType;
        if (!data || !getGLTFDataType(accessor.componentType, dataType)) return {};

        const tinygltf::BufferView& view = model->bufferViews[accessor.bufferView];
        buffer.setData(data, view.byteLength);
        buffer.setStride(accessor.ByteStride(view));
        return {&buffer, Attribute(dataType, "", accessor.type, accessor.byteOffset, accessor.count, false, false)};
    };

    for (int i = 0; i < static_cast<int>(model->bufferViews.size()); i++){
        if (model->bufferViews[i].target != 0 && getGLTFViewData(*model, i)){
            ModelPool::getBufferHash(model, i);
        }
    }

    for (const tinygltf::Node& node : model->nodes){
        if (!isValidGLTFIndex(node.mesh, model->meshes)) continue;

        const bool skinned = isValidGLTFIndex(node.skin, model->skins);
        for (const tinygltf::Primitive& primitive : model->meshes[node.mesh].primitives){
            ExternalBuffer buffers[3];
            VertexStream position = getStream(primitive, "POSITION", buffers[0]);
            if (!position.buffer || position.attribute.getDataType() != AttributeDataType::FLOAT) continue;

            getVertexBoxes(model, position,
                skinned ? getStream(primitive, "JOINTS_0", buffers[1]) : VertexStream(),
                skinned ? getStream(primitive, "WEIGHTS_0", buffers[2]) : VertexStream());
        }
    }
}

std::shared_ptr<void> MeshSystem::poolModelResult(const std::string& poolKey, const AsyncModelLoadResult& result){
    if (result.obj){
        return ModelPool::addObj(poolKey, result.objModel);
    }

    std::shared_ptr<void> data = ModelPool::addGLTF(poolKey, result.gltfModel);
    // as loadGLTF does, so the scene finds the textures pooled
    for (const auto& prebuilt : result.prebuiltTextures){
        if (prebuilt.second){
            TextureDataPool::put(prebuilt.first, prebuilt.second);
        }
    }
    return data;
}

bool MeshSystem::reparseModelFile(const std::string& filename){
    const auto swap = parseModelFile(filename);
    if (!swap){
        return false;
    }

    swap();
    return true;
}

std::function<std::shared_ptr<void>()> MeshSystem::parseModelFile(const std::string& filename, std::vector<std::string>* files){
    const std::string poolKey = getModelFilenameKey(filename);
    const bool obj = isObjFile(filename);
    std::shared_ptr<AsyncModelLoadResult> result = loadModelFileOnWorker(filename, obj, nullptr);
    if (!result->warn.empty()){
        Log::warn("Loading model (%s): %s", filename.c_str(), result->warn.c_str());
    }
    if (!result->success || !result->err.empty()){
        Log::error("Can't load model (%s): %s", filename.c_str(), result->err.c_str());
        return nullptr;
    }

    if (files){
        *files = getModelSourceFiles(poolKey, result->gltfModel.get());
    }
    return [poolKey, result](){
        invalidateModelFile(poolKey);
        return poolModelResult(poolKey, *result);
    };
}

std::vector<std::string> MeshSystem::getModelSourceFiles(const std::string& filename){
    const std::string poolKey = getModelFilenameKey(filename);
    return getModelSourceFiles(poolKey, ModelPool::getGLTF(poolKey).get());
}

std::vector<std::string> MeshSystem::getModelSourceFiles(const std::string& poolKey, const tinygltf::Model* model){
    const std::string baseDir = poolKey.substr(0, poolKey.find_last_of('/') + 1);
    std::vector<std::string> files = {poolKey};
    auto addLinked = [&](const std::string& path){
        const std::string file = getModelFilenameKey(baseDir + path);
        if (std::find(files.begin(), files.end(), file) == files.end()){
            files.push_back(file);
        }
    };

    if (isObjFile(poolKey)){
        // exporters name it after the model
        addLinked(poolKey.substr(baseDir.length(), poolKey.find_last_of('.') - baseDir.length()) + ".mtl");
        return files;
    }

    if (!model){
        return files;
    }
    auto addUri = [&](const std::string& uri){
        std::string path;
        if (!uri.empty() && !tinygltf::IsDataURI(uri) && tinygltf::URIDecode(uri, &path, nullptr)){
            addLinked(path);
        }
    };
    for (const tinygltf::Buffer& buffer : model->buffers){
        addUri(buffer.uri);
    }
    for (const tinygltf::Image& image : model->images){
        addUri(image.uri);
    }
    return files;
}

void MeshSystem::cancelPreloadModel(const std::string& filename){
    // a scene may still wait for it
    releaseModelLoad(getAsyncModelLoadKey(nullptr, filename));
}

void MeshSystem::invalidateModelFile(const std::string& filename){
    const std::string poolKey = getModelFilenameKey(filename);
    std::shared_ptr<tinygltf::Model> model = ModelPool::getGLTF(poolKey);
    if (model){
        for (size_t i = 0; i < model->textures.size(); i++){
            if (model->textures[i].source >= 0){
                const std::string id = gltfTextureDedupKey(poolKey, *model, static_cast<int>(i));
                TextureDataPool::invalidate(id);
                TexturePool::invalidate(id);
            }
        }
    }
    ModelPool::invalidate(poolKey);
}

void MeshSystem::releasePreloadedModel(const std::string& filename){
    const std::string poolKey = getModelFilenameKey(filename);
    if (isObjFile(filename)){
        ModelPool::removeObj(poolKey);
        return;
    }

    std::shared_ptr<tinygltf::Model> model = ModelPool::getGLTF(poolKey);
    if (!model){
        return;
    }

    std::vector<std::string> textureIds;
    for (size_t i = 0; i < model->textures.size(); i++){
        if (model->textures[i].source >= 0){
            textureIds.push_back(gltfTextureDedupKey(poolKey, *model, static_cast<int>(i)));
        }
    }

    model.reset();
    ModelPool::removeGLTF(poolKey);
    // a scene using the model keeps its images too
    if (ModelPool::getGLTF(poolKey)){
        return;
    }

    for (const std::string& id : textureIds){
        TextureDataPool::remove(id);
    }
}

void MeshSystem::addSubmeshAttribute(Submesh& submesh, const std::string& bufferName, AttributeType attribute, unsigned int elements, AttributeDataType dataType, size_t size, size_t offset, bool normalized){
    Attribute attData;

    attData.setBufferName(bufferName);
    attData.setDataType(dataType);
    attData.setElements(elements);
    attData.setCount(size);
    attData.setOffset(offset);
    attData.setNormalized(normalized);

    submesh.attributes[attribute] = attData;
}

unsigned char* MeshSystem::getGLTFViewData(tinygltf::Model& model, int bufferViewIndex){
    if (!isValidGLTFIndex(bufferViewIndex, model.bufferViews)) {
        return nullptr;
    }

    const tinygltf::BufferView& view = model.bufferViews[bufferViewIndex];
    if (!isValidGLTFIndex(view.buffer, model.buffers)) {
        return nullptr;
    }

    std::vector<unsigned char>& data = model.buffers[view.buffer].data;
    if (view.byteOffset > data.size() || view.byteLength > data.size() - view.byteOffset) {
        return nullptr;
    }

    return data.data() + view.byteOffset;
}

bool MeshSystem::getGLTFDataType(int componentType, AttributeDataType& dataType){
    switch (componentType) {
        case TINYGLTF_COMPONENT_TYPE_BYTE: dataType = AttributeDataType::BYTE; return true;
        case TINYGLTF_COMPONENT_TYPE_UNSIGNED_BYTE: dataType = AttributeDataType::UNSIGNED_BYTE; return true;
        case TINYGLTF_COMPONENT_TYPE_SHORT: dataType = AttributeDataType::SHORT; return true;
        case TINYGLTF_COMPONENT_TYPE_UNSIGNED_SHORT: dataType = AttributeDataType::UNSIGNED_SHORT; return true;
        case TINYGLTF_COMPONENT_TYPE_UNSIGNED_INT: dataType = AttributeDataType::UNSIGNED_INT; return true;
        case TINYGLTF_COMPONENT_TYPE_FLOAT: dataType = AttributeDataType::FLOAT; return true;
        default: return false;
    }
}

bool MeshSystem::loadGLTFBuffer(int bufferViewIndex, MeshComponent& mesh, ModelComponent& model, const int stride, std::vector<std::string>& loadedBuffers){
    unsigned char* data = model.gltfModel ? getGLTFViewData(*model.gltfModel, bufferViewIndex) : nullptr;
    if (!data) {
        Log::error("Invalid GLTF buffer view %i", bufferViewIndex);
        return false;
    }

    const tinygltf::BufferView &bufferView = model.gltfModel->bufferViews[bufferViewIndex];
    const std::string name = getBufferName(bufferViewIndex, model);

    if (std::find(loadedBuffers.begin(), loadedBuffers.end(), name) == loadedBuffers.end() && bufferView.target != 0) {
        if (!mesh.eBuffers.validIndex(static_cast<int>(mesh.numExternalBuffers))){
            Log::error("External buffer limit reached for GLTF model");
            return false;
        }

        loadedBuffers.push_back(name);

        if (bufferView.target == 34962) { //GL_ARRAY_BUFFER
            mesh.eBuffers[mesh.numExternalBuffers].setType(BufferType::VERTEX_BUFFER);
        } else if (bufferView.target == 34963) { //GL_ELEMENT_ARRAY_BUFFER
            mesh.eBuffers[mesh.numExternalBuffers].setType(BufferType::INDEX_BUFFER);
        }

        mesh.eBuffers[mesh.numExternalBuffers].setData(data, bufferView.byteLength);
        mesh.eBuffers[mesh.numExternalBuffers].setStride(stride);
        mesh.eBuffers[mesh.numExternalBuffers].setName(name);
        mesh.eBuffers[mesh.numExternalBuffers].setRenderAttributes(false);
        mesh.eBuffers[mesh.numExternalBuffers].getRender()->setContentHash(ModelPool::getBufferHash(model.gltfModel, bufferViewIndex));

        mesh.numExternalBuffers++;

        return true;
    }

    return false;
}

int MeshSystem::convertGLTFByteIndicesToShort(const tinygltf::Accessor& indexAccessor, ModelComponent& model){
    // Sokol (and most modern backends) have no 8-bit index format, so 8-bit GLTF indices
    // are expanded to 16-bit into a synthetic buffer/bufferView appended to the model.
    // The model's buffers vector is reserved up-front by the caller so this append never
    // reallocates and invalidates pointers already handed to external buffers.
    if (!model.gltfModel || !isValidGLTFIndex(indexAccessor.bufferView, model.gltfModel->bufferViews)) {
        return -1;
    }

    const tinygltf::BufferView& srcView = model.gltfModel->bufferViews[indexAccessor.bufferView];
    if (!isValidGLTFIndex(srcView.buffer, model.gltfModel->buffers)) {
        return -1;
    }

    const std::vector<unsigned char>& srcData = model.gltfModel->buffers[srcView.buffer].data;
    const size_t srcOffset = srcView.byteOffset + indexAccessor.byteOffset;
    const size_t count = indexAccessor.count;

    // 8-bit indices are tightly packed (one byte each).
    if (srcOffset > srcData.size() || count > srcData.size() - srcOffset) {
        Log::error("GLTF byte index range out of bounds");
        return -1;
    }

    tinygltf::Buffer newBuffer;
    newBuffer.data.resize(count * sizeof(uint16_t));
    uint16_t* dst = reinterpret_cast<uint16_t*>(newBuffer.data.data());
    for (size_t k = 0; k < count; k++) {
        dst[k] = static_cast<uint16_t>(srcData[srcOffset + k]);
    }
    model.gltfModel->buffers.push_back(std::move(newBuffer));
    const int newBufferIndex = static_cast<int>(model.gltfModel->buffers.size()) - 1;

    tinygltf::BufferView newView;
    newView.buffer = newBufferIndex;
    newView.byteOffset = 0;
    newView.byteLength = count * sizeof(uint16_t);
    newView.byteStride = 0;
    newView.target = 34963; // GL_ELEMENT_ARRAY_BUFFER
    newView.name = "byteindex_synth";
    model.gltfModel->bufferViews.push_back(std::move(newView));

    return static_cast<int>(model.gltfModel->bufferViews.size()) - 1;
}

int MeshSystem::materializeGLTFSparseAccessor(tinygltf::Accessor& accessor, tinygltf::Model& model){
    // A sparse accessor may omit bufferView entirely; in that case its dense base is all zeroes.
    // GPU vertex buffers cannot consume the sparse index/value representation directly, so expand
    // it once into a tightly packed synthetic buffer and update the cached tinygltf accessor. The
    // updated accessor is then reused by later instances of the same pooled model.
    if (!accessor.sparse.isSparse) {
        return accessor.bufferView;
    }

    const int componentSize = tinygltf::GetComponentSizeInBytes(static_cast<uint32_t>(accessor.componentType));
    const int componentCount = tinygltf::GetNumComponentsInType(static_cast<uint32_t>(accessor.type));
    if (componentSize <= 0 || componentCount <= 0 || accessor.count == 0 ||
            accessor.count > std::numeric_limits<size_t>::max() / static_cast<size_t>(componentSize * componentCount)) {
        Log::warn("Cannot materialize invalid sparse GLTF accessor");
        return -1;
    }

    const size_t elementSize = static_cast<size_t>(componentSize) * static_cast<size_t>(componentCount);
    const size_t denseSize = accessor.count * elementSize;
    tinygltf::Buffer denseBuffer;
    denseBuffer.data.assign(denseSize, 0);

    auto validViewRange = [&](const tinygltf::BufferView& view, size_t relativeOffset, size_t bytes) -> bool {
        if (!isValidGLTFIndex(view.buffer, model.buffers) ||
                relativeOffset > view.byteLength || bytes > view.byteLength - relativeOffset) {
            return false;
        }
        const std::vector<unsigned char>& data = model.buffers[view.buffer].data;
        return view.byteOffset <= data.size() && relativeOffset <= data.size() - view.byteOffset &&
               bytes <= data.size() - view.byteOffset - relativeOffset;
    };

    // Copy the optional dense base while removing any source byte stride.
    if (accessor.bufferView >= 0) {
        if (!isValidGLTFIndex(accessor.bufferView, model.bufferViews)) {
            Log::warn("Sparse GLTF accessor has invalid base buffer view %i", accessor.bufferView);
            return -1;
        }
        const tinygltf::BufferView& baseView = model.bufferViews[accessor.bufferView];
        const int baseStride = accessor.ByteStride(baseView);
        if (baseStride < static_cast<int>(elementSize) ||
                accessor.count - 1 > (std::numeric_limits<size_t>::max() - elementSize) / static_cast<size_t>(baseStride)) {
            Log::warn("Sparse GLTF accessor has invalid base stride");
            return -1;
        }
        const size_t baseBytes = (accessor.count - 1) * static_cast<size_t>(baseStride) + elementSize;
        if (!validViewRange(baseView, accessor.byteOffset, baseBytes)) {
            Log::warn("Sparse GLTF accessor base range is out of bounds");
            return -1;
        }
        const std::vector<unsigned char>& baseData = model.buffers[baseView.buffer].data;
        const unsigned char* base = baseData.data() + baseView.byteOffset + accessor.byteOffset;
        for (size_t i = 0; i < accessor.count; i++) {
            std::memcpy(denseBuffer.data.data() + i * elementSize,
                        base + i * static_cast<size_t>(baseStride), elementSize);
        }
    } else if (accessor.bufferView != -1) {
        Log::warn("Sparse GLTF accessor has invalid base buffer view %i", accessor.bufferView);
        return -1;
    }

    const tinygltf::Accessor::Sparse& sparse = accessor.sparse;
    if (sparse.count <= 0 || static_cast<size_t>(sparse.count) > accessor.count ||
            !isValidGLTFIndex(sparse.indices.bufferView, model.bufferViews) ||
            !isValidGLTFIndex(sparse.values.bufferView, model.bufferViews)) {
        Log::warn("Sparse GLTF accessor has invalid sparse metadata");
        return -1;
    }

    size_t indexSize = 0;
    if (sparse.indices.componentType == TINYGLTF_COMPONENT_TYPE_UNSIGNED_BYTE) {
        indexSize = sizeof(uint8_t);
    } else if (sparse.indices.componentType == TINYGLTF_COMPONENT_TYPE_UNSIGNED_SHORT) {
        indexSize = sizeof(uint16_t);
    } else if (sparse.indices.componentType == TINYGLTF_COMPONENT_TYPE_UNSIGNED_INT) {
        indexSize = sizeof(uint32_t);
    } else {
        Log::warn("Sparse GLTF accessor has invalid index component type %i", sparse.indices.componentType);
        return -1;
    }

    const size_t sparseCount = static_cast<size_t>(sparse.count);
    if (sparseCount > std::numeric_limits<size_t>::max() / elementSize ||
            sparseCount > std::numeric_limits<size_t>::max() / indexSize) {
        Log::warn("Sparse GLTF accessor size overflows");
        return -1;
    }

    const tinygltf::BufferView& indexView = model.bufferViews[sparse.indices.bufferView];
    const tinygltf::BufferView& valueView = model.bufferViews[sparse.values.bufferView];
    if (!validViewRange(indexView, sparse.indices.byteOffset, sparseCount * indexSize) ||
            !validViewRange(valueView, sparse.values.byteOffset, sparseCount * elementSize)) {
        Log::warn("Sparse GLTF accessor index/value range is out of bounds");
        return -1;
    }

    const std::vector<unsigned char>& indexData = model.buffers[indexView.buffer].data;
    const std::vector<unsigned char>& valueData = model.buffers[valueView.buffer].data;
    const unsigned char* indices = indexData.data() + indexView.byteOffset + sparse.indices.byteOffset;
    const unsigned char* values = valueData.data() + valueView.byteOffset + sparse.values.byteOffset;

    for (size_t i = 0; i < sparseCount; i++) {
        uint32_t denseIndex = 0;
        std::memcpy(&denseIndex, indices + i * indexSize, indexSize);
        if (denseIndex >= accessor.count) {
            Log::warn("Sparse GLTF accessor index %u is out of bounds", denseIndex);
            return -1;
        }
        std::memcpy(denseBuffer.data.data() + static_cast<size_t>(denseIndex) * elementSize,
                    values + i * elementSize, elementSize);
    }

    model.buffers.push_back(std::move(denseBuffer));
    const int denseBufferIndex = static_cast<int>(model.buffers.size()) - 1;

    tinygltf::BufferView denseView;
    denseView.buffer = denseBufferIndex;
    denseView.byteOffset = 0;
    denseView.byteLength = denseSize;
    denseView.byteStride = 0;
    denseView.target = 34962; // GL_ARRAY_BUFFER
    denseView.name = "sparse_accessor_synth";
    model.bufferViews.push_back(std::move(denseView));
    const int denseViewIndex = static_cast<int>(model.bufferViews.size()) - 1;

    accessor.bufferView = denseViewIndex;
    accessor.byteOffset = 0;
    accessor.sparse.isSparse = false;
    accessor.sparse.count = 0;
    return denseViewIndex;
}

void MeshSystem::convertGLTFAccessorToFloat(tinygltf::Accessor& accessor, tinygltf::Model& model, std::map<std::pair<int, int>, int>& floatViews){
    AttributeDataType dataType;
    if (!getGLTFDataType(accessor.componentType, dataType) || dataType == AttributeDataType::FLOAT || dataType == AttributeDataType::UNSIGNED_INT) {
        return;
    }
    if (accessor.sparse.isSparse && materializeGLTFSparseAccessor(accessor, model) < 0) {
        return;
    }
    const unsigned char* data = getGLTFViewData(model, accessor.bufferView);
    if (!data || accessor.count == 0) {
        return;
    }

    const tinygltf::BufferView& view = model.bufferViews[accessor.bufferView];
    const int componentCount = tinygltf::GetNumComponentsInType(static_cast<uint32_t>(accessor.type));
    const int componentSize = tinygltf::GetComponentSizeInBytes(static_cast<uint32_t>(accessor.componentType));
    const int stride = accessor.ByteStride(view);
    const size_t elementSize = static_cast<size_t>(componentCount) * componentSize;
    if (componentCount <= 0 || stride < static_cast<int>(elementSize) ||
            view.byteLength < elementSize || accessor.byteOffset > view.byteLength - elementSize ||
            accessor.count - 1 > (view.byteLength - elementSize - accessor.byteOffset) / stride) {
        Log::error("GLTF quantized range out of bounds");
        return;
    }

    auto toFloat = [&](const unsigned char* source) -> float {
        float value, limit;
        if (dataType == AttributeDataType::BYTE) {
            value = static_cast<int8_t>(*source);
            limit = 127.0f;
        } else if (dataType == AttributeDataType::UNSIGNED_BYTE) {
            value = *source;
            limit = 255.0f;
        } else {
            uint16_t bits;
            std::memcpy(&bits, source, sizeof(bits));
            const bool isSigned = dataType == AttributeDataType::SHORT;
            value = isSigned ? static_cast<int16_t>(bits) : bits;
            limit = isSigned ? 32767.0f : 65535.0f;
        }
        return accessor.normalized ? std::max(value / limit, -1.0f) : value;
    };

    std::vector<float> values;
    values.reserve(accessor.count * componentCount);
    for (size_t i = 0; i < accessor.count; i++) {
        for (int c = 0; c < componentCount; c++) {
            values.push_back(toFloat(data + accessor.byteOffset + i * stride + c * componentSize));
        }
    }

    // what shared a view still does, as each view takes a buffer of the mesh
    const auto [shared, added] = floatViews.try_emplace({accessor.bufferView, componentCount}, static_cast<int>(model.bufferViews.size()));
    if (added) {
        tinygltf::BufferView floatView;
        floatView.buffer = static_cast<int>(model.buffers.size());
        floatView.target = view.target;
        floatView.name = "float_synth";
        model.buffers.emplace_back();
        model.bufferViews.push_back(std::move(floatView));
    }
    tinygltf::BufferView& floatView = model.bufferViews[shared->second];
    std::vector<unsigned char>& floats = model.buffers[floatView.buffer].data;
    const size_t offset = floats.size();
    floats.resize(offset + values.size() * sizeof(float));
    std::memcpy(floats.data() + offset, values.data(), floats.size() - offset);
    floatView.byteLength = floats.size();

    accessor.bufferView = shared->second;
    accessor.byteOffset = offset;
    accessor.componentType = TINYGLTF_COMPONENT_TYPE_FLOAT;
    accessor.normalized = false;
}

int MeshSystem::bakeGLTFTransformedAttribute(const tinygltf::Accessor& accessor, const Matrix4& matrix, const Matrix3& normalMatrix, bool isNormal, ModelComponent& model){
    // Bakes a node's world transform into a copy of a POSITION/NORMAL attribute, into a synthetic
    // tightly-packed FLOAT VEC3 buffer/view. Used by flattened previews and static merged models.
    // Caller must reserve buffers/bufferViews up-front.
    if (!model.gltfModel || !isValidGLTFIndex(accessor.bufferView, model.gltfModel->bufferViews)) {
        return -1;
    }
    if (accessor.componentType != TINYGLTF_COMPONENT_TYPE_FLOAT || accessor.type != TINYGLTF_TYPE_VEC3) {
        return -1; // only float vec3 positions/normals are baked
    }

    const tinygltf::BufferView& srcView = model.gltfModel->bufferViews[accessor.bufferView];
    if (!isValidGLTFIndex(srcView.buffer, model.gltfModel->buffers)) {
        return -1;
    }
    const std::vector<unsigned char>& srcData = model.gltfModel->buffers[srcView.buffer].data;

    const size_t count = accessor.count;
    const int stride = accessor.ByteStride(srcView);
    if (count == 0 || stride < static_cast<int>(3 * sizeof(float))) {
        return -1;
    }
    const size_t base = srcView.byteOffset + accessor.byteOffset;
    if (base + (count - 1) * static_cast<size_t>(stride) + 3 * sizeof(float) > srcData.size()) {
        Log::error("GLTF baked attribute range out of bounds");
        return -1;
    }

    tinygltf::Buffer newBuffer;
    newBuffer.data.resize(count * 3 * sizeof(float));
    float* dst = reinterpret_cast<float*>(newBuffer.data.data());
    for (size_t i = 0; i < count; i++) {
        const float* src = reinterpret_cast<const float*>(srcData.data() + base + i * static_cast<size_t>(stride));
        Vector3 v(src[0], src[1], src[2]);
        Vector3 r = isNormal ? (normalMatrix * v).normalized() : (matrix * v);
        dst[i * 3 + 0] = r.x;
        dst[i * 3 + 1] = r.y;
        dst[i * 3 + 2] = r.z;
    }
    model.gltfModel->buffers.push_back(std::move(newBuffer));
    const int newBufferIndex = static_cast<int>(model.gltfModel->buffers.size()) - 1;

    tinygltf::BufferView newView;
    newView.buffer = newBufferIndex;
    newView.byteOffset = 0;
    newView.byteLength = count * 3 * sizeof(float);
    newView.byteStride = 0; // tightly packed
    newView.target = 34962; // GL_ARRAY_BUFFER
    newView.name = "baked_attr_synth";
    model.gltfModel->bufferViews.push_back(std::move(newView));

    return static_cast<int>(model.gltfModel->bufferViews.size()) - 1;
}

int MeshSystem::bakeGLTFTransformedTangent(const tinygltf::Accessor& accessor, const Matrix3& tangentMatrix, ModelComponent& model){
    // A tangent is a surface direction, so it transforms with the linear matrix. Normals use
    // inverse-transpose instead. This pairing preserves orthogonality under non-uniform scale:
    // dot(M * tangent, inverse(transpose(M)) * normal) == dot(tangent, normal).
    if (!model.gltfModel || !isValidGLTFIndex(accessor.bufferView, model.gltfModel->bufferViews)) {
        return -1;
    }
    if (accessor.componentType != TINYGLTF_COMPONENT_TYPE_FLOAT || accessor.type != TINYGLTF_TYPE_VEC4) {
        return -1;
    }

    const tinygltf::BufferView& srcView = model.gltfModel->bufferViews[accessor.bufferView];
    if (!isValidGLTFIndex(srcView.buffer, model.gltfModel->buffers)) {
        return -1;
    }
    const std::vector<unsigned char>& srcData = model.gltfModel->buffers[srcView.buffer].data;

    const size_t count = accessor.count;
    const int stride = accessor.ByteStride(srcView);
    if (count == 0 || stride < static_cast<int>(4 * sizeof(float))) {
        return -1;
    }
    const size_t base = srcView.byteOffset + accessor.byteOffset;
    if (base + (count - 1) * static_cast<size_t>(stride) + 4 * sizeof(float) > srcData.size()) {
        Log::error("GLTF baked tangent range out of bounds");
        return -1;
    }

    const float handedness = tangentMatrix.determinant() < 0.0f ? -1.0f : 1.0f;
    tinygltf::Buffer newBuffer;
    newBuffer.data.resize(count * 4 * sizeof(float));
    float* dst = reinterpret_cast<float*>(newBuffer.data.data());
    for (size_t i = 0; i < count; i++) {
        const float* src = reinterpret_cast<const float*>(srcData.data() + base + i * static_cast<size_t>(stride));
        Vector3 tangent = (tangentMatrix * Vector3(src[0], src[1], src[2])).normalized();
        dst[i * 4 + 0] = tangent.x;
        dst[i * 4 + 1] = tangent.y;
        dst[i * 4 + 2] = tangent.z;
        dst[i * 4 + 3] = src[3] * handedness;
    }
    model.gltfModel->buffers.push_back(std::move(newBuffer));
    const int newBufferIndex = static_cast<int>(model.gltfModel->buffers.size()) - 1;

    tinygltf::BufferView newView;
    newView.buffer = newBufferIndex;
    newView.byteOffset = 0;
    newView.byteLength = count * 4 * sizeof(float);
    newView.byteStride = 0;
    newView.target = 34962; // GL_ARRAY_BUFFER
    newView.name = "baked_tangent_synth";
    model.gltfModel->bufferViews.push_back(std::move(newView));

    return static_cast<int>(model.gltfModel->bufferViews.size()) - 1;
}

int MeshSystem::convertGLTFColorToVec4(const tinygltf::Accessor& accessor, ModelComponent& model){
    // Widens a normalized integer VEC3 COLOR_0 into a synthetic tightly-packed VEC4 of the same
    // component type, with an opaque alpha. Sokol has no UBYTE3N/USHORT3N to bind those directly,
    // while a float VEC3 binds as-is. Caller must reserve buffers/bufferViews up-front.
    if (!model.gltfModel || !isValidGLTFIndex(accessor.bufferView, model.gltfModel->bufferViews)) {
        return -1;
    }
    if (accessor.type != TINYGLTF_TYPE_VEC3) {
        return -1;
    }
    if (accessor.componentType != TINYGLTF_COMPONENT_TYPE_UNSIGNED_BYTE &&
            accessor.componentType != TINYGLTF_COMPONENT_TYPE_UNSIGNED_SHORT) {
        return -1;
    }
    const int componentSize = tinygltf::GetComponentSizeInBytes(static_cast<uint32_t>(accessor.componentType));

    const tinygltf::BufferView& srcView = model.gltfModel->bufferViews[accessor.bufferView];
    if (!isValidGLTFIndex(srcView.buffer, model.gltfModel->buffers)) {
        return -1;
    }
    const std::vector<unsigned char>& srcData = model.gltfModel->buffers[srcView.buffer].data;

    const size_t count = accessor.count;
    const int stride = accessor.ByteStride(srcView);
    if (count == 0 || stride < 3 * componentSize) {
        return -1;
    }
    const size_t base = srcView.byteOffset + accessor.byteOffset;
    if (base + (count - 1) * static_cast<size_t>(stride) + 3 * static_cast<size_t>(componentSize) > srcData.size()) {
        Log::error("GLTF vertex color range out of bounds");
        return -1;
    }

    const size_t colorSize = 3 * static_cast<size_t>(componentSize);
    const size_t elementSize = 4 * static_cast<size_t>(componentSize);
    tinygltf::Buffer newBuffer;
    newBuffer.data.resize(count * elementSize);
    for (size_t i = 0; i < count; i++) {
        unsigned char* dst = newBuffer.data.data() + i * elementSize;
        memcpy(dst, srcData.data() + base + i * static_cast<size_t>(stride), colorSize);
        memset(dst + colorSize, 0xFF, componentSize); // all bits set is 1.0 once normalized
    }
    model.gltfModel->buffers.push_back(std::move(newBuffer));
    const int newBufferIndex = static_cast<int>(model.gltfModel->buffers.size()) - 1;

    tinygltf::BufferView newView;
    newView.buffer = newBufferIndex;
    newView.byteOffset = 0;
    newView.byteLength = count * elementSize;
    newView.byteStride = 0; // tightly packed
    newView.target = 34962; // GL_ARRAY_BUFFER
    newView.name = "color_vec4_synth";
    model.gltfModel->bufferViews.push_back(std::move(newView));

    return static_cast<int>(model.gltfModel->bufferViews.size()) - 1;
}

void MeshSystem::remapNodesByName(const ModelComponent& model, NothrowMap<int, Entity>& mapping, const std::vector<int>& nodes) const {
    std::map<int, Entity> previous;
    for (const auto& node : mapping) {
        if (scene->isEntityCreated(node.second)) {
            previous.insert(node);
        }
    }
    mapping.clear();

    auto claim = [&](int nodeIdx, std::map<int, Entity>::iterator entry) {
        mapping[nodeIdx] = entry->second;
        previous.erase(entry);
    };

    // Same index and name first, so an unchanged file keeps every pairing it had
    std::vector<int> unpaired;
    for (int nodeIdx : nodes) {
        auto sameIndex = previous.find(nodeIdx);
        if (sameIndex != previous.end() && scene->getEntityName(sameIndex->second) == model.gltfModel->nodes[nodeIdx].name) {
            claim(nodeIdx, sameIndex);
        } else {
            unpaired.push_back(nodeIdx);
        }
    }

    std::vector<int> unmatched;
    for (int nodeIdx : unpaired) {
        const std::string& nodeName = model.gltfModel->nodes[nodeIdx].name;
        auto match = previous.end();
        if (!nodeName.empty()) {
            match = std::find_if(previous.begin(), previous.end(), [&](const auto& entry) {
                return scene->getEntityName(entry.second) == nodeName;
            });
        }
        if (match != previous.end()) {
            claim(nodeIdx, match);
        } else {
            unmatched.push_back(nodeIdx);
        }
    }

    // Nodes without a name, and parts the user renamed, have only the index left
    for (int nodeIdx : unmatched) {
        auto match = previous.find(nodeIdx);
        if (match != previous.end()) {
            claim(nodeIdx, match);
        }
    }

    for (const auto& [nodeIdx, part] : previous) {
        Log::warn("Model part '%s' is no longer in '%s' and became a plain entity",
            scene->getEntityName(part).c_str(), model.filename.c_str());
    }
}

void MeshSystem::remapModelNodes(ModelComponent& model, const std::vector<int>& meshNodes) const {
    if (model.nodesIdMapping.empty()) {
        remapNodesByName(model, model.meshNodesMapping, meshNodes);

        std::set<int> joints; // skins can share them
        for (const auto& skin : model.gltfModel->skins) {
            for (int joint : skin.joints) {
                if (isValidGLTFIndex(joint, model.gltfModel->nodes)) joints.insert(joint);
            }
        }
        remapNodesByName(model, model.bonesIdMapping, {joints.begin(), joints.end()});
        return;
    }

    std::vector<int> nodes(model.gltfModel->nodes.size());
    std::iota(nodes.begin(), nodes.end(), 0);
    remapNodesByName(model, model.nodesIdMapping, nodes);

    // meshes and bones are some of these entities
    for (auto* mapping : {&model.meshNodesMapping, &model.bonesIdMapping}) {
        std::set<Entity> entities;
        for (const auto& node : *mapping) entities.insert(node.second);
        mapping->clear();
        for (const auto& node : model.nodesIdMapping) {
            if (entities.count(node.second)) mapping->insert(node);
        }
    }
}

bool MeshSystem::canEditModelHierarchy(const ModelComponent& model, std::string* reason) const {
    auto reject = [reason](const char* message) {
        if (reason) *reason = message;
        return false;
    };

    if (!model.gltfModel || model.needUpdateModel) {
        return reject("Model data is not loaded yet");
    }
    if (model.mergeStaticMeshes || model.meshNodesMapping.empty()) {
        return reject("The model does not have separate mesh parts");
    }

    if (reason) reason->clear();
    return true;
}

bool MeshSystem::canEditModelPart(const ModelComponent& model, Entity part, std::string* reason) const {
    auto reject = [reason](const char* message) {
        if (reason) *reason = message;
        return false;
    };
    if (reason) reason->clear();

    if (scene->findComponent<BoneComponent>(part)) {
        return reject("Joints cannot be reparented");
    }
    for (const auto& bone : model.bonesIdMapping) {
        // a script can destroy one
        if (scene->isEntityCreated(bone.second) && scene->isParentOf(part, bone.second)) {
            return reject("Parts holding joints cannot be reparented");
        }
    }
    if (!model.gltfModel) {
        return true;
    }

    const std::vector<tinygltf::Node>& nodes = model.gltfModel->nodes;
    std::vector<bool> animated(nodes.size(), false);
    for (const auto& animation : model.gltfModel->animations) {
        for (const auto& channel : animation.channels) {
            if (channel.target_path != "weights" && isValidGLTFIndex(channel.target_node, nodes)) {
                animated[channel.target_node] = true;
            }
        }
    }
    std::vector<int> parents(nodes.size(), -1);
    for (size_t i = 0; i < nodes.size(); i++) {
        for (int child : nodes[i].children) {
            if (isValidGLTFIndex(child, nodes)) {
                parents[child] = static_cast<int>(i);
            }
        }
    }
    // Keyframes are local to the glTF parent, so the file's ancestry is what matters, not
    // where the user put the part
    auto inheritsAnimation = [&](int nodeIdx) {
        for (size_t depth = 0; depth < nodes.size() && parents[nodeIdx] >= 0; depth++) {
            nodeIdx = parents[nodeIdx];
            if (animated[nodeIdx]) {
                return true;
            }
        }
        return false;
    };

    for (const auto& meshNode : model.meshNodesMapping) {
        if (!isValidGLTFIndex(meshNode.first, nodes) || !scene->isEntityCreated(meshNode.second)) {
            continue;
        }
        if (meshNode.second == part && animated[meshNode.first]) {
            return reject("Animated parts cannot be reparented");
        }
        // Skinning ignores the mesh transform, but a rigid mesh would lose the animation it inherits
        if (nodes[meshNode.first].skin < 0 && (meshNode.second == part || scene->isParentOf(part, meshNode.second))
                && inheritsAnimation(meshNode.first)) {
            return reject("Parts inheriting animation cannot be reparented");
        }
    }

    return true;
}

bool MeshSystem::hasModelParts(const ModelComponent& model) const {
    // a mapping can outlive its entities
    for (const auto* mapping : {&model.bonesIdMapping, &model.meshNodesMapping, &model.emptyNodesMapping}) {
        for (const auto& node : *mapping) {
            if (scene->isEntityCreated(node.second)) return true;
        }
    }
    return std::any_of(model.animations.begin(), model.animations.end(), [this](Entity clip) { return scene->isEntityCreated(clip); });
}

std::optional<Matrix4> MeshSystem::getModelRootTransform(const ModelComponent& model) {
    if (!model.gltfModel || !model.nodesIdMapping.empty()) {
        return std::nullopt;
    }
    int meshNodes = 0;
    bool skinned = false;
    for (const tinygltf::Node& node : model.gltfModel->nodes) {
        if (node.mesh >= 0) {
            meshNodes++;
            skinned = skinned || node.skin >= 0;
        }
    }
    if (meshNodes > 1 && !skinned) {
        return std::nullopt;
    }
    return getGLTFMeshGlobalMatrix(getGLTFTransformNode(model), model, getGLTFNodeParents(model));
}

std::string MeshSystem::getModelNodeName(const ModelComponent& model, int nodeIdx) {
    if (!model.gltfModel || !isValidGLTFIndex(nodeIdx, model.gltfModel->nodes)) {
        return "";
    }
    return model.gltfModel->nodes[nodeIdx].name;
}

std::map<int, Entity> MeshSystem::getModelNodeDefaultParents(Entity modelEntity, const ModelComponent& model) const {
    std::map<int, Entity> parents;
    for (const auto& node : model.meshNodesMapping) {
        parents[node.first] = modelEntity;
    }
    for (const auto& node : model.nodesIdMapping) {
        parents[node.first] = modelEntity;
    }
    if (model.gltfModel) {
        for (const auto& node : model.nodesIdMapping) {
            if (isValidGLTFIndex(node.first, model.gltfModel->nodes)) {
                for (int child : model.gltfModel->nodes[node.first].children) {
                    parents[child] = node.second;
                }
            }
        }
        if (model.nodesIdMapping.empty()) {
            for (const EmptyNode& empty : getGLTFEmptyNodes(modelEntity, model)) {
                parents[empty.node] = empty.parent;
            }
        }
    }
    return parents;
}

std::map<Entity, Matrix4> MeshSystem::getModelNodePoses(Entity modelEntity, ModelComponent& model) {
    std::map<Entity, Matrix4> poses;
    if (!model.gltfModel) {
        return poses;
    }

    const std::vector<tinygltf::Node>& nodes = model.gltfModel->nodes;
    std::map<int, Entity> defaults = getModelNodeDefaultParents(modelEntity, model);
    auto addPose = [&](int nodeIdx, Entity node, const Matrix4& pose) {
        Transform* transform = scene->findComponent<Transform>(node);
        auto defaultParent = defaults.find(nodeIdx);
        if (transform && isValidGLTFIndex(nodeIdx, nodes) && (defaultParent == defaults.end() || transform->parent == defaultParent->second)) {
            poses[node] = pose;
        }
    };

    if (!model.nodesIdMapping.empty()) {
        for (const auto& node : model.nodesIdMapping) {
            addPose(node.first, node.second, getGLTFNodeMatrix(node.first, model));
        }
        return poses;
    }

    const std::map<int, int> nodesParent = getGLTFNodeParents(model);
    for (const auto& node : model.meshNodesMapping) {
        // the skeleton moves a skinned part, which stays at the model
        const bool skinned = isValidGLTFIndex(node.first, nodes) && nodes[node.first].skin >= 0;
        addPose(node.first, node.second, skinned ? Matrix4() : getGLTFMeshGlobalMatrix(node.first, model, nodesParent));
    }
    for (const auto& bone : model.bonesIdMapping) {
        addPose(bone.first, bone.second, getGLTFNodeMatrix(bone.first, model));
    }
    for (const EmptyNode& empty : getGLTFEmptyNodes(modelEntity, model)) {
        auto node = model.emptyNodesMapping.find(empty.node);
        if (node != model.emptyNodesMapping.end()) {
            addPose(empty.node, node->second, empty.pose);
        }
    }
    return poses;
}

bool MeshSystem::hasCustomMeshParenting(Entity modelEntity, const ModelComponent& model) const {
    std::map<int, Entity> defaults = getModelNodeDefaultParents(modelEntity, model);
    for (const auto& node : model.meshNodesMapping) {
        Transform* transform = scene->findComponent<Transform>(node.second);
        auto defaultParent = defaults.find(node.first);
        if (transform && defaultParent != defaults.end() && transform->parent != defaultParent->second) {
            return true;
        }
    }
    return false;
}

bool MeshSystem::canBakeGLTFMesh(const ModelComponent& model, int meshIndex, std::string* reason) const {
    auto reject = [reason](const char* message) {
        if (reason) *reason = message;
        return false;
    };

    if (!isValidGLTFIndex(meshIndex, model.gltfModel->meshes)) {
        return reject("The model contains an invalid mesh reference");
    }

    for (const tinygltf::Primitive& primitive : model.gltfModel->meshes[meshIndex].primitives) {
        if (!primitive.targets.empty()) {
            return reject("Models with morph targets cannot be merged as static geometry");
        }
        for (const auto& attribute : primitive.attributes) {
            if (attribute.first != "POSITION" && attribute.first != "NORMAL" && attribute.first != "TANGENT") {
                continue;
            }
            if (!isValidGLTFIndex(attribute.second, model.gltfModel->accessors)) {
                return reject("The model contains an invalid vertex attribute");
            }
            const tinygltf::Accessor& accessor = model.gltfModel->accessors[attribute.second];
            const int expectedType = attribute.first == "TANGENT" ? TINYGLTF_TYPE_VEC4 : TINYGLTF_TYPE_VEC3;
            if (accessor.componentType != TINYGLTF_COMPONENT_TYPE_FLOAT || accessor.type != expectedType) {
                return reject("A position, normal, or tangent attribute cannot be transformed safely");
            }
        }
    }

    return true;
}

bool MeshSystem::canMergeStaticModel(const ModelComponent& model, std::string* reason) const {
    auto reject = [reason](const char* message) {
        if (reason) *reason = message;
        return false;
    };

    if (!model.gltfModel) {
        return reject("Model data is not loaded yet");
    }

    size_t meshNodeCount = 0;
    size_t primitiveCount = 0;
    for (const tinygltf::Node& node : model.gltfModel->nodes) {
        if (node.mesh < 0) continue;
        meshNodeCount++;
        if (node.skin >= 0) {
            return reject("Skinned models cannot be merged as static geometry");
        }
        if (!canBakeGLTFMesh(model, node.mesh, reason)) {
            return false;
        }
        primitiveCount += model.gltfModel->meshes[node.mesh].primitives.size();
    }
    if (meshNodeCount < 2) {
        return reject("The model does not have multiple mesh nodes to merge");
    }
    if (primitiveCount == 0) {
        return reject("The model has no mesh primitives to merge");
    }
    if (!HybridArray<Submesh, MAX_SUBMESHES>::validIndex(static_cast<int>(primitiveCount - 1))) {
        return reject("The merged model would exceed the root mesh submesh limit");
    }
    if (!model.gltfModel->animations.empty()) {
        return reject("Animated models cannot be merged as static geometry");
    }

    if (reason) reason->clear();
    return true;
}

bool MeshSystem::loadGLTFTexture(int textureIndex, ModelComponent& model, Texture& texture, const std::string& textureName){
    texture = Texture();

    if (textureIndex >= 0){
        if (!model.gltfModel || !isValidGLTFIndex(textureIndex, model.gltfModel->textures)) {
            Log::warn("Invalid GLTF texture index %i: %s", textureIndex, textureName.c_str());
            return true;
        }

        tinygltf::Texture &tex = model.gltfModel->textures[textureIndex];
        if (!isValidGLTFIndex(tex.source, model.gltfModel->images)) {
            Log::warn("Invalid GLTF image index %i for texture %i: %s", tex.source, textureIndex, textureName.c_str());
            return true;
        }

        tinygltf::Image &image = model.gltfModel->images[tex.source];
        if (image.width <= 0 || image.height <= 0 || image.component <= 0 || image.image.empty()) {
            Log::warn("Invalid GLTF image data for texture: %s", textureName.c_str());
            return true;
        }

        size_t imageSize = image.component * image.width * image.height; //in bytes
        if (image.image.size() < imageSize) {
            Log::warn("Incomplete GLTF image data for texture: %s", textureName.c_str());
            return true;
        }

        ColorFormat colorFormat;
        if (image.component == 1){
            colorFormat = ColorFormat::RED;
        }else if (image.component == 4){
            colorFormat = ColorFormat::RGBA;
        }else{
            Log::warn("Not compatible image %s: Renders only support 8bpp and 32bpp", textureName.c_str());
            return true;
        }

        const std::string modelKey = getModelFilenameKey(model.filename);
        std::string id = gltfTextureDedupKey(modelKey, *model.gltfModel, textureIndex);
        // smaller images, not for the scenes
        if (g_imageDecodeMaxDimension > 0 && ModelPool::getGLTF(modelKey) != model.gltfModel) {
            id += "|preview";
        }

        auto existingData = TextureDataPool::get(id);
        const bool canReuse = existingData && existingData->at(0).getData() && existingData->at(0).getSize() >= imageSize;
        if (canReuse) {
            texture.setId(id);
        } else {
            unsigned char* imageCopy = static_cast<unsigned char*>(std::malloc(imageSize));
            if (!imageCopy) {
                Log::error("Out of memory while copying GLTF texture data for %s", textureName.c_str());
                return false;
            }

            std::memcpy(imageCopy, image.image.data(), imageSize);
            TextureData textureData(image.width, image.height, imageSize, colorFormat, image.component, imageCopy);

            texture.setData(id, textureData);

            TextureData& pooledData = texture.getData();
            if (pooledData.getData() == imageCopy) {
                pooledData.setDataOwned(true);
            } else {
                std::free(imageCopy);
            }
        }

        if (tex.sampler >= 0 && isValidGLTFIndex(tex.sampler, model.gltfModel->samplers)){
            tinygltf::Sampler &sampler = model.gltfModel->samplers[tex.sampler];
            texture.setMinFilter(convertFilter(sampler.minFilter));
            texture.setMagFilter(convertFilter(sampler.magFilter));
            texture.setWrapU(convertWrap(sampler.wrapS));
            texture.setWrapV(convertWrap(sampler.wrapT));
        }else if (tex.sampler >= 0){
            Log::warn("Invalid GLTF sampler index %i for texture %i", tex.sampler, textureIndex);
        }
        // Free the pooled CPU copy after upload; the decoded pixels remain in the
        // ModelPool-retained gltfModel, which gives them again.
        texture.setReleaseDataAfterLoad(true);
        std::weak_ptr<tinygltf::Model> source = model.gltfModel;
        TextureDataPool::setSource(id, [source, textureIndex]() -> std::shared_ptr<std::array<TextureData,6>> {
            const std::shared_ptr<tinygltf::Model> gltfModel = source.lock();
            return gltfModel ? buildGLTFTextureFaces(*gltfModel, textureIndex) : nullptr;
        });
    }

    return true;
}

std::string MeshSystem::getBufferName(int bufferViewIndex, ModelComponent& model){
    if (!model.gltfModel || !isValidGLTFIndex(bufferViewIndex, model.gltfModel->bufferViews)) {
        return "buffer" + std::to_string(bufferViewIndex);
    }

    const tinygltf::BufferView &bufferView = model.gltfModel->bufferViews[bufferViewIndex];

    // glTF buffer view names are not required to be unique, so keep the view index
    // in the key with a delimiter to avoid accidental name+index collisions.
    if (!bufferView.name.empty())
        return bufferView.name + "#" + std::to_string(bufferViewIndex);
    else
        return "buffer" + std::to_string(bufferViewIndex);

}

Matrix4 MeshSystem::getGLTFNodeMatrix(int nodeIndex, const ModelComponent& model){
    if (!model.gltfModel || !isValidGLTFIndex(nodeIndex, model.gltfModel->nodes)) {
        return Matrix4();
    }

    tinygltf::Node node = model.gltfModel->nodes[nodeIndex];

    Matrix4 matrix;

    if (node.matrix.size() == 16){
        matrix = Matrix4(
                node.matrix[0],node.matrix[4],node.matrix[8], node.matrix[12],
                node.matrix[1],node.matrix[5],node.matrix[9], node.matrix[13],
                node.matrix[2],node.matrix[6],node.matrix[10],node.matrix[14],
                node.matrix[3],node.matrix[7],node.matrix[11],node.matrix[15]);
    }else{

        Vector3 translation;
        Vector3 scale;
        Quaternion rotation;

        if (node.translation.size() == 3){
            translation = Vector3(node.translation[0], node.translation[1], node.translation[2]);
        }else{
            translation = Vector3(0.0, 0.0, 0.0);
        }
        if (node.rotation.size() == 4){
            rotation = Quaternion(node.rotation[3], node.rotation[0], node.rotation[1], node.rotation[2]);
        }else{
            rotation = Quaternion(1.0, 0.0, 0.0, 0.0);
        }
        if (node.scale.size() == 3){
            scale = Vector3(node.scale[0], node.scale[1], node.scale[2]);
        }else{
            scale = Vector3(1.0, 1.0, 1.0);
        }

        Matrix4 scaleMatrix = Matrix4::scaleMatrix(scale);
        Matrix4 translateMatrix = Matrix4::translateMatrix(translation);
        Matrix4 rotationMatrix = rotation.getRotationMatrix();

        matrix = translateMatrix * rotationMatrix * scaleMatrix;
    }

    return matrix;
}

Matrix4 MeshSystem::getGLTFMeshGlobalMatrix(int nodeIndex, const ModelComponent& model, const std::map<int, int>& nodesParent){

    if (!model.gltfModel || !isValidGLTFIndex(nodeIndex, model.gltfModel->nodes)) {
        return Matrix4();
    }

    Matrix4 matrix = getGLTFNodeMatrix(nodeIndex, model);

    int parent = -1;
    auto parentIt = nodesParent.find(nodeIndex);
    if (parentIt != nodesParent.end()) {
        parent = parentIt->second;
    }

    if (parent >= 0){
        return getGLTFMeshGlobalMatrix(parent, model, nodesParent) * matrix;
    }

    return matrix;
}

std::map<int, int> MeshSystem::getGLTFNodeParents(const ModelComponent& model){
    std::map<int, int> parents;
    const std::vector<tinygltf::Node>& nodes = model.gltfModel->nodes;
    for (size_t i = 0; i < nodes.size(); i++) {
        for (int child : nodes[i].children) {
            parents[child] = static_cast<int>(i);
        }
    }
    return parents;
}

int MeshSystem::getGLTFTransformNode(const ModelComponent& model){
    const tinygltf::Model& gltf = *model.gltfModel;
    const int sceneIdx = gltf.defaultScene >= 0 ? gltf.defaultScene : 0;
    if (isValidGLTFIndex(sceneIdx, gltf.scenes) && !gltf.scenes[sceneIdx].nodes.empty()) {
        return gltf.scenes[sceneIdx].nodes[0];
    }
    auto meshNode = std::find_if(gltf.nodes.begin(), gltf.nodes.end(), [](const tinygltf::Node& node) { return node.mesh >= 0; });
    return static_cast<int>(meshNode - gltf.nodes.begin());
}

std::vector<MeshSystem::EmptyNode> MeshSystem::getGLTFEmptyNodes(Entity entity, const ModelComponent& model){
    const std::vector<tinygltf::Node>& nodes = model.gltfModel->nodes;
    const std::map<int, int> parents = getGLTFNodeParents(model);
    auto parentOf = [&](int node) {
        auto parent = parents.find(node);
        return parent != parents.end() ? parent->second : -1;
    };

    std::set<int> used; // a mesh or a joint, or above one
    auto use = [&](int node) {
        while (node >= 0 && used.insert(node).second) {
            node = parentOf(node);
        }
    };
    for (size_t i = 0; i < nodes.size(); i++) {
        if (nodes[i].mesh >= 0) use(static_cast<int>(i));
    }
    for (const tinygltf::Skin& skin : model.gltfModel->skins) {
        for (int joint : skin.joints) use(joint);
    }

    const Matrix4 toModel = getModelRootTransform(model).value_or(Matrix4()).inverse();

    std::vector<EmptyNode> empties;
    for (int i = 0; i < static_cast<int>(nodes.size()); i++) {
        if (nodes[i].name.empty() || used.count(i)) {
            continue;
        }
        EmptyNode empty{i, NULL_ENTITY, getGLTFNodeMatrix(i, model)};
        for (int above = parentOf(i); above >= 0 && empty.parent == NULL_ENTITY; above = parentOf(above)) {
            for (const auto* mapping : {&model.emptyNodesMapping, &model.meshNodesMapping, &model.bonesIdMapping}) {
                auto kept = mapping->find(above);
                // a skinned part stays at the model, whatever the pose of its node
                if (kept != mapping->end() && nodes[above].skin < 0) {
                    empty.parent = kept->second;
                }
            }
            if (empty.parent == NULL_ENTITY) {
                empty.pose = getGLTFNodeMatrix(above, model) * empty.pose;
            }
        }
        if (empty.parent == NULL_ENTITY) {
            empty.parent = entity;
            empty.pose = toModel * empty.pose;
        }
        empties.push_back(empty);
    }
    return empties;
}

void MeshSystem::buildGLTFEmptyNodes(Entity entity, ModelComponent& model){
    std::vector<int> nodes;
    for (const EmptyNode& empty : getGLTFEmptyNodes(entity, model)) {
        nodes.push_back(empty.node);
    }
    remapNodesByName(model, model.emptyNodesMapping, nodes);

    std::set<int> created;
    for (int node : nodes) {
        auto kept = model.emptyNodesMapping.find(node);
        if (kept != model.emptyNodesMapping.end() && scene->isEntityCreated(kept->second)) {
            continue; // by a reload
        }
        Entity nodeEntity = scene->createEntity();
        if (nodeEntity == NULL_ENTITY) {
            return;
        }
        scene->addComponent<Transform>(nodeEntity);
        scene->setEntityName(nodeEntity, model.gltfModel->nodes[node].name);
        model.emptyNodesMapping[node] = nodeEntity;
        created.insert(node);
    }

    // once more, one can be the parent of another
    for (const EmptyNode& empty : getGLTFEmptyNodes(entity, model)) {
        if (!created.count(empty.node)) {
            continue;
        }
        Entity nodeEntity = model.emptyNodesMapping[empty.node];
        Transform& transform = scene->getComponent<Transform>(nodeEntity);
        empty.pose.decompose(transform.position, transform.scale, transform.rotation);
        transform.needUpdate = true;
        scene->addEntityChild(empty.parent, nodeEntity, false);
    }
}

Matrix4 MeshSystem::getGLTFInverseBindMatrix(const ModelComponent& model, int skinIndex, size_t jointIndex){
    Matrix4 matrix;
    if (!model.gltfModel || !isValidGLTFIndex(skinIndex, model.gltfModel->skins))
        return matrix;

    const tinygltf::Skin& skin = model.gltfModel->skins[skinIndex];
    if (skin.inverseBindMatrices < 0 ||
            !isValidGLTFIndex(skin.inverseBindMatrices, model.gltfModel->accessors))
        return matrix;

    const tinygltf::Accessor& accessor = model.gltfModel->accessors[skin.inverseBindMatrices];
    if (accessor.componentType != TINYGLTF_COMPONENT_TYPE_FLOAT || accessor.type != TINYGLTF_TYPE_MAT4 ||
            jointIndex >= accessor.count || !isValidGLTFIndex(accessor.bufferView, model.gltfModel->bufferViews))
        return matrix;

    const tinygltf::BufferView& view = model.gltfModel->bufferViews[accessor.bufferView];
    if (!isValidGLTFIndex(view.buffer, model.gltfModel->buffers))
        return matrix;

    const std::vector<unsigned char>& data = model.gltfModel->buffers[view.buffer].data;
    const int byteStride = accessor.ByteStride(view);
    if (byteStride < static_cast<int>(sizeof(float) * 16))
        return matrix;

    const size_t offset = view.byteOffset + accessor.byteOffset + jointIndex * byteStride;
    if (offset > data.size() || sizeof(float) * 16 > data.size() - offset)
        return matrix;

    float values[16];
    std::memcpy(values, data.data() + offset, sizeof(values));
    return Matrix4(
        values[0], values[4], values[8], values[12],
        values[1], values[5], values[9], values[13],
        values[2], values[6], values[10], values[14],
        values[3], values[7], values[11], values[15]);
}

bool MeshSystem::buildGLTFNodeHierarchy(Entity entity, ModelComponent& model,
                                        const std::map<int, int>& nodesParent,
                                        std::vector<Entity>& createdMeshes){
    if (!model.gltfModel)
        return false;

    std::map<int, std::pair<int, size_t>> jointSlots;
    for (size_t skinIndex = 0; skinIndex < model.gltfModel->skins.size(); skinIndex++) {
        const tinygltf::Skin& skin = model.gltfModel->skins[skinIndex];
        for (size_t jointIndex = 0; jointIndex < skin.joints.size(); jointIndex++)
            jointSlots.emplace(skin.joints[jointIndex], std::make_pair(static_cast<int>(skinIndex), jointIndex));
    }

    std::set<int> createdNodes;
    for (size_t i = 0; i < model.gltfModel->nodes.size(); i++) {
        if (model.nodesIdMapping.count(static_cast<int>(i))) {
            continue; // kept by a reload
        }
        const tinygltf::Node& node = model.gltfModel->nodes[i];
        Entity nodeEntity = scene->createEntity();
        if (nodeEntity == NULL_ENTITY) {
            clearMeshNodeMapping(model);
            return false;
        }

        scene->addComponent<Transform>(nodeEntity);
        Transform& transform = scene->getComponent<Transform>(nodeEntity);
        getGLTFNodeMatrix(static_cast<int>(i), model).decompose(
            transform.position, transform.scale, transform.rotation);
        transform.needUpdate = true;

        scene->setEntityName(nodeEntity,
            node.name.empty() ? "Node " + std::to_string(i) : node.name);
        model.nodesIdMapping[static_cast<int>(i)] = nodeEntity;
        createdNodes.insert(static_cast<int>(i));

        if (node.mesh >= 0) {
            scene->addComponent<MeshComponent>(nodeEntity);
            model.meshNodesMapping[static_cast<int>(i)] = nodeEntity;
            createdMeshes.push_back(nodeEntity);
        }

        auto joint = jointSlots.find(static_cast<int>(i));
        if (joint != jointSlots.end()) {
            scene->addComponent<BoneComponent>(nodeEntity);
            BoneComponent& bone = scene->getComponent<BoneComponent>(nodeEntity);
            bone.index = static_cast<int>(joint->second.second);
            bone.model = entity;
            bone.bindPosition = transform.position;
            bone.bindRotation = transform.rotation;
            bone.bindScale = transform.scale;
            bone.offsetMatrix = getGLTFInverseBindMatrix(model, joint->second.first, joint->second.second);
            model.bonesIdMapping[static_cast<int>(i)] = nodeEntity;
            model.bonesNameMapping[scene->getEntityName(nodeEntity)] = nodeEntity;
        }
    }

    for (const auto& mappedNode : model.nodesIdMapping) {
        if (!createdNodes.count(mappedNode.first)) {
            continue;
        }
        auto parent = nodesParent.find(mappedNode.first);
        Entity parentEntity = entity;
        if (parent != nodesParent.end() && parent->second >= 0) {
            auto mappedParent = model.nodesIdMapping.find(parent->second);
            if (mappedParent != model.nodesIdMapping.end())
                parentEntity = mappedParent->second;
        }
        scene->addEntityChild(parentEntity, mappedNode.second, false);

        if (model.skeleton == NULL_ENTITY && model.bonesIdMapping.count(mappedNode.first) &&
                (parent == nodesParent.end() || !model.bonesIdMapping.count(parent->second)))
            model.skeleton = mappedNode.second;
    }

    return true;
}

void MeshSystem::buildGLTFSkinBindings(Entity entity, ModelComponent& model){
    model.skinBindings.clear();
    if (!model.gltfModel)
        return;

    for (size_t nodeIndex = 0; nodeIndex < model.gltfModel->nodes.size(); nodeIndex++) {
        const tinygltf::Node& node = model.gltfModel->nodes[nodeIndex];
        if (node.mesh < 0 || !isValidGLTFIndex(node.skin, model.gltfModel->skins))
            continue;

        Entity meshEntity = entity;
        auto mappedMesh = model.meshNodesMapping.find(static_cast<int>(nodeIndex));
        if (mappedMesh != model.meshNodesMapping.end())
            meshEntity = mappedMesh->second;

        const tinygltf::Skin& skin = model.gltfModel->skins[node.skin];
        ModelSkinBinding binding;
        binding.mesh = meshEntity;
        binding.joints.reserve(skin.joints.size());
        binding.inverseBindMatrices.reserve(skin.joints.size());

        for (size_t jointIndex = 0; jointIndex < skin.joints.size(); jointIndex++) {
            Entity jointEntity = NULL_ENTITY;
            auto mappedNode = model.nodesIdMapping.find(skin.joints[jointIndex]);
            if (mappedNode != model.nodesIdMapping.end()) {
                jointEntity = mappedNode->second;
            } else {
                auto mappedBone = model.bonesIdMapping.find(skin.joints[jointIndex]);
                if (mappedBone != model.bonesIdMapping.end())
                    jointEntity = mappedBone->second;
            }
            binding.joints.push_back(jointEntity);
            binding.inverseBindMatrices.push_back(getGLTFInverseBindMatrix(model, node.skin, jointIndex));
        }

        model.skinBindings.push_back(std::move(binding));
    }
}

Entity MeshSystem::generateSketetalStructure(Entity entity, ModelComponent& model, int nodeIndex, int skinIndex){
    if (!model.gltfModel || !isValidGLTFIndex(nodeIndex, model.gltfModel->nodes) || !isValidGLTFIndex(skinIndex, model.gltfModel->skins)) {
        return NULL_ENTITY;
    }

    const tinygltf::Node& node = model.gltfModel->nodes[nodeIndex];
    const tinygltf::Skin& skin = model.gltfModel->skins[skinIndex];

    int index = -1;

    for (int j = 0; j < skin.joints.size(); j++) {
        if (nodeIndex == skin.joints[j])
            index = j;
    }

    if (index < 0) {
        return NULL_ENTITY;
    }

    Matrix4 offsetMatrix = getGLTFInverseBindMatrix(model, skinIndex, index);

    Entity bone;

    auto kept = model.bonesIdMapping.find(nodeIndex);
    if (kept != model.bonesIdMapping.end()) {
        bone = kept->second;
    } else {
        // the scene's own pool, kept out of the saved list like mesh nodes
        bone = scene->createEntity();
        if (bone == NULL_ENTITY) {
            return NULL_ENTITY;
        }
        scene->addComponent<Transform>(bone);
        scene->addComponent<BoneComponent>(bone);

        Transform& bonetransform = scene->getComponent<Transform>(bone);
        BoneComponent& bonecomp = scene->getComponent<BoneComponent>(bone);

        bonecomp.index = index;
        scene->setEntityName(bone, node.name);

        Matrix4 matrix = getGLTFNodeMatrix(nodeIndex, model);
        matrix.decompose(bonecomp.bindPosition, bonecomp.bindScale, bonecomp.bindRotation);

        // move to bind
        bonetransform.position = bonecomp.bindPosition;
        bonetransform.rotation = bonecomp.bindRotation;
        bonetransform.scale = bonecomp.bindScale;

        bonecomp.offsetMatrix = offsetMatrix;
        bonecomp.model = entity;

        model.bonesNameMapping[scene->getEntityName(bone)] = bone;
        model.bonesIdMapping[nodeIndex] = bone;
    }

    for (size_t i = 0; i < node.children.size(); i++){
        if (!isValidGLTFIndex(node.children[i], model.gltfModel->nodes)) {
            continue;
        }

        const bool keptChild = model.bonesIdMapping.count(node.children[i]) > 0;
        Entity child = generateSketetalStructure(entity, model, node.children[i], skinIndex);
        if (child != NULL_ENTITY && !keptChild) {
            scene->addEntityChild(bone, child, false);
        }
    }

    return bone;
}

TextureFilter MeshSystem::convertFilter(int filter){
    if (filter==TINYGLTF_TEXTURE_FILTER_NEAREST){
        return TextureFilter::NEAREST;
    }else if (filter==TINYGLTF_TEXTURE_FILTER_LINEAR){
        return TextureFilter::LINEAR;
    }else if (filter==TINYGLTF_TEXTURE_FILTER_NEAREST_MIPMAP_NEAREST){
        return TextureFilter::NEAREST_MIPMAP_NEAREST;
    }else if (filter==TINYGLTF_TEXTURE_FILTER_LINEAR_MIPMAP_NEAREST){
        return TextureFilter::LINEAR_MIPMAP_NEAREST;
    }else if (filter==TINYGLTF_TEXTURE_FILTER_NEAREST_MIPMAP_LINEAR){
        return TextureFilter::NEAREST_MIPMAP_LINEAR;
    }else if (filter==TINYGLTF_TEXTURE_FILTER_LINEAR_MIPMAP_LINEAR){
        return TextureFilter::LINEAR_MIPMAP_LINEAR;
    }

    return TextureFilter::NEAREST;
}

TextureWrap MeshSystem::convertWrap(int wrap){
    if (wrap==TINYGLTF_TEXTURE_WRAP_REPEAT){
        return TextureWrap::REPEAT;
    }else if (wrap==TINYGLTF_TEXTURE_WRAP_CLAMP_TO_EDGE){
        return TextureWrap::CLAMP_TO_EDGE;
    }else if (wrap==TINYGLTF_TEXTURE_WRAP_MIRRORED_REPEAT){
        return TextureWrap::MIRRORED_REPEAT;
    }

    return TextureWrap::REPEAT;
}

// Bone ids and weights arrive as bytes, shorts or floats and the typed Buffer getters each
// assume a fixed element size. Normalization is undone in the shader, not here.
bool MeshSystem::readAttributeElement(Buffer* buffer, const Attribute& attribute, unsigned int index, unsigned int element, float& out){
    AttributeDataType dataType = attribute.getDataType();

    size_t typeSize = 4;
    if (dataType == AttributeDataType::BYTE || dataType == AttributeDataType::UNSIGNED_BYTE){
        typeSize = 1;
    }else if (dataType == AttributeDataType::SHORT || dataType == AttributeDataType::UNSIGNED_SHORT){
        typeSize = 2;
    }

    size_t pos = ((size_t)index * buffer->getStride()) + attribute.getOffset() + ((size_t)element * typeSize);
    if ((pos + typeSize) > buffer->getSize()){
        return false;
    }

    const unsigned char* data = buffer->getData() + pos;

    if (dataType == AttributeDataType::BYTE){
        int8_t value; memcpy(&value, data, typeSize); out = (float)value;
    }else if (dataType == AttributeDataType::UNSIGNED_BYTE){
        uint8_t value; memcpy(&value, data, typeSize); out = (float)value;
    }else if (dataType == AttributeDataType::SHORT){
        int16_t value; memcpy(&value, data, typeSize); out = (float)value;
    }else if (dataType == AttributeDataType::UNSIGNED_SHORT){
        uint16_t value; memcpy(&value, data, typeSize); out = (float)value;
    }else if (dataType == AttributeDataType::INT){
        int32_t value; memcpy(&value, data, typeSize); out = (float)value;
    }else if (dataType == AttributeDataType::UNSIGNED_INT){
        uint32_t value; memcpy(&value, data, typeSize); out = (float)value;
    }else{
        float value; memcpy(&value, data, typeSize); out = value;
    }

    return true;
}

std::shared_ptr<const VertexBoxes> MeshSystem::getVertexBoxes(const std::shared_ptr<tinygltf::Model>& gltfModel, VertexStream& position, const VertexStream& boneId, const VertexStream& boneWeight){
    const unsigned int count = position.attribute.getCount();
    unsigned int influences = 0;
    if (boneId.buffer && boneWeight.buffer){
        influences = std::min(boneId.attribute.getElements(), boneWeight.attribute.getElements());
    }

    auto compute = [&]() -> VertexBoxesRef {
        auto boxes = std::make_shared<VertexBoxes>();
        for (unsigned int v = 0; v < count; v++){
            const Vector3 vertex = position.buffer->getVector3(&position.attribute, v);
            boxes->all.merge(vertex);

            for (unsigned int e = 0; e < influences; e++){
                float weight = 0;
                float bone = 0;
                if (!readAttributeElement(boneWeight.buffer, boneWeight.attribute, v, e, weight)) continue;
                if (weight == 0) continue; // a zero weight never moves the vertex
                if (!readAttributeElement(boneId.buffer, boneId.attribute, v, e, bone)) continue;

                if (bone >= 0 && bone <= UINT16_MAX){
                    const size_t index = static_cast<size_t>(bone);
                    if (index >= boxes->bones.size())
                        boxes->bones.resize(index + 1);
                    boxes->bones[index].merge(vertex);
                }
            }
        }
        return boxes;
    };

    if (!gltfModel){
        return compute();
    }

    VertexRun run = {count, influences};
    size_t used = 2;
    auto addStream = [&](const VertexStream& stream){
        run[used++] = (size_t)stream.buffer->getData();
        run[used++] = stream.buffer->getSize();
        run[used++] = stream.buffer->getStride();
        run[used++] = stream.attribute.getOffset();
        run[used++] = (size_t)stream.attribute.getDataType();
    };
    addStream(position);
    if (influences > 0){
        addStream(boneId);
        addStream(boneWeight);
    }
    return ModelPool::getVertexBoxes(gltfModel, run, compute);
}

void MeshSystem::calculateMeshAABB(MeshComponent& mesh, SkinComponent* skin, const std::shared_ptr<tinygltf::Model>& gltfModel){
    std::map<std::string, Buffer*> buffers;

    if (mesh.buffer.getSize() > 0){
        buffers["vertices"] = &mesh.buffer;
    }
    for (int i = 0; i < mesh.numExternalBuffers; i++){
        buffers[mesh.eBuffers[i].getName()] = &mesh.eBuffers[i];
    }

    VertexStream position;

    for (auto const& buf : buffers){
        if (buf.second->getAttribute(AttributeType::POSITION)) {
            position = {buf.second, *buf.second->getAttribute(AttributeType::POSITION)};
        }
    }

    // not AABB::ZERO, a box at the origin that every merge would keep
    mesh.verticesAABB.setNull();
    if (skin)
        skin->bonesAABB.clear();
    mesh.skinnedAABB.setNull(); // reposed on the next RenderSystem update

    for (size_t i = 0; i < mesh.numSubmeshes; i++) {
        VertexStream boneId;
        VertexStream boneWeight;

        for (auto const& attr : mesh.submeshes[i].attributes){
            if (attr.first == AttributeType::POSITION){
                position = {buffers[attr.second.getBufferName()], attr.second};
            }else if (skin && attr.first == AttributeType::BONEIDS){
                boneId = {buffers[attr.second.getBufferName()], attr.second};
            }else if (skin && attr.first == AttributeType::BONEWEIGHTS){
                boneWeight = {buffers[attr.second.getBufferName()], attr.second};
            }
        }

        if (!position.buffer || position.attribute.getDataType() != AttributeDataType::FLOAT){
            // cannot create AABB of non float position vertex
            continue;
        }

        const VertexBoxesRef boxes = getVertexBoxes(gltfModel, position, boneId, boneWeight);
        mesh.verticesAABB.merge(boxes->all);

        // bounds of the vertices each bone influences, posed by RenderSystem
        if (boneId.buffer && boneWeight.buffer){
            if (skin->bonesAABB.empty())
                skin->bonesAABB.resize(skin->bonesMatrix.size());
            const size_t numBones = std::min(skin->bonesAABB.size(), boxes->bones.size());
            for (size_t b = 0; b < numBones; b++){
                skin->bonesAABB[b].merge(boxes->bones[b]);
            }
        }
    }

    if (mesh.verticesAABB.isNull()){
        mesh.verticesAABB = AABB::ZERO;
    }
    mesh.aabb = mesh.verticesAABB;

    mesh.needUpdateAABB = true;
}

void MeshSystem::createPlaneNodeSubmesh(unsigned int submeshIndex, TerrainComponent& terrain, MeshComponent& mesh, int width, int height, int widthSegments, int heightSegments){
    float width_half = (float)width / 2;
    float height_half = (float)height / 2;

    int gridX = widthSegments;
    int gridY = heightSegments;

    int gridX1 = gridX + 1;
    int gridY1 = gridY + 1;

    float segment_width = (float)width / gridX;
    float segment_height = (float)height / gridY;

    Attribute* attVertex = mesh.buffer.getAttribute(AttributeType::POSITION);
    Attribute* attNormal = mesh.buffer.getAttribute(AttributeType::NORMAL);

    Attribute* attIndice = mesh.indices.getAttribute(AttributeType::INDEX);

    int bufferCount = mesh.buffer.getCount();

    for (int iy = 0; iy < gridY1; iy++) {
        float y = iy * segment_height - height_half;
        for (int ix = 0; ix < gridX1; ix ++) {

            float x = ix * segment_width - width_half;

            mesh.buffer.addVector3(attVertex, Vector3(x, 0, -y));
            mesh.buffer.addVector3(attNormal, Vector3(0.0f, 1.0f, 0.0f));
        }
    }

    unsigned int bufferIndexCount = 0;
    unsigned int bufferIndexOffset = mesh.indices.getCount();

    for (int iy = 0; iy < gridY; iy++) {
        for (int ix = 0; ix < gridX; ix++) {

            int a = ix + gridX1 * iy;
            int b = ix + gridX1 * ( iy + 1 );
            int c = ( ix + 1 ) + gridX1 * ( iy + 1 );
            int d = ( ix + 1 ) + gridX1 * iy;

            mesh.indices.addUInt16(attIndice, a + bufferCount);
            mesh.indices.addUInt16(attIndice, d + bufferCount);
            mesh.indices.addUInt16(attIndice, b + bufferCount);

            mesh.indices.addUInt16(attIndice, b + bufferCount);
            mesh.indices.addUInt16(attIndice, d + bufferCount);
            mesh.indices.addUInt16(attIndice, c + bufferCount);

            bufferIndexCount += 6;

        }
    }

    addSubmeshAttribute(mesh.submeshes[submeshIndex], "indices", AttributeType::INDEX, 1, AttributeDataType::UNSIGNED_SHORT, bufferIndexCount, bufferIndexOffset * sizeof(uint16_t), false);
}

size_t MeshSystem::getTerrainGridArraySize(int rootGridSize, int levels){
    size_t size = 0;
    for (int i = 0; i<=(levels-1); i++){
        size += pow(4, i);
    }
    size = size * rootGridSize * rootGridSize;

    return size;
}

bool MeshSystem::raycastTerrainSurface(const Ray& ray, TerrainComponent& terrain, Transform& transform, Vector3& worldPoint){

    const unsigned char* pixels = nullptr;
    int width = 0;
    int height = 0;
    int channels = 0;
    int bytesPerChannel = 1;

    if (!terrain.heightMap.empty() && !terrain.heightMap.isFramebuffer()){
        terrain.heightMap.setHeightMapMode(true);
        terrain.heightMap.setReleaseDataAfterLoad(false);
        TextureLoadResult result = terrain.heightMap.load();
        if (result.state == ResourceLoadState::Finished && result.data && terrain.heightMap.getData().getData()){
            TextureData& heightData = terrain.heightMap.getData();
            pixels = static_cast<const unsigned char*>(heightData.getData());
            width = heightData.getWidth();
            height = heightData.getHeight();
            channels = heightData.getChannels();
            bytesPerChannel = TextureData::getBytesPerChannel(heightData.getColorFormat());
        }
    }

    auto sampleHeight = [&](float localX, float localZ, float& sampledHeight){
        if (terrain.terrainSize <= std::numeric_limits<float>::epsilon()){
            return false;
        }

        const float halfSize = terrain.terrainSize * 0.5f;
        if (localX < -halfSize || localX > halfSize || localZ < -halfSize || localZ > halfSize){
            return false;
        }

        sampledHeight = 0.0f;
        if (!pixels || width <= 0 || height <= 0 || channels <= 0){
            return true;
        }

        const float normalizedX = std::clamp((localX + halfSize) / terrain.terrainSize, 0.0f, 1.0f);
        const float normalizedZ = std::clamp((localZ + halfSize) / terrain.terrainSize, 0.0f, 1.0f);
        // texel centres at (i + 0.5) / size, as the terrain vertex shader samples them
        const float texelX = std::clamp(normalizedX * static_cast<float>(width) - 0.5f, 0.0f, static_cast<float>(width - 1));
        const float texelZ = std::clamp(normalizedZ * static_cast<float>(height) - 0.5f, 0.0f, static_cast<float>(height - 1));
        const int lowerX = std::clamp(static_cast<int>(std::floor(texelX)), 0, width - 1);
        const int lowerZ = std::clamp(static_cast<int>(std::floor(texelZ)), 0, height - 1);
        const int upperX = std::min(lowerX + 1, width - 1);
        const int upperZ = std::min(lowerZ + 1, height - 1);
        const float blendX = texelX - static_cast<float>(lowerX);
        const float blendZ = texelZ - static_cast<float>(lowerZ);

        auto samplePixel = [&](int sampleX, int sampleZ){
            const size_t texelIndex = static_cast<size_t>(sampleZ) * static_cast<size_t>(width) + static_cast<size_t>(sampleX);
            const size_t index = texelIndex * static_cast<size_t>(channels) * static_cast<size_t>(bytesPerChannel);
            if (bytesPerChannel >= 2){
                // 16-bit little-endian (native unsigned short) heightmap sample
                const unsigned int value = static_cast<unsigned int>(pixels[index]) |
                                           (static_cast<unsigned int>(pixels[index + 1]) << 8);
                return static_cast<float>(value) / 65535.0f;
            }
            return pixels[index] / 255.0f;
        };

        const float height00 = samplePixel(lowerX, lowerZ);
        const float height10 = samplePixel(upperX, lowerZ);
        const float height01 = samplePixel(lowerX, upperZ);
        const float height11 = samplePixel(upperX, upperZ);
        const float lowerBlend = height00 + (height10 - height00) * blendX;
        const float upperBlend = height01 + (height11 - height01) * blendX;
        sampledHeight = (lowerBlend + (upperBlend - lowerBlend) * blendZ) * terrain.maxHeight;
        return true;
    };

    Matrix4 inverseModel = transform.modelMatrix.inverse();
    Vector3 localOrigin = inverseModel * ray.getOrigin();
    Vector3 localEnd = inverseModel * (ray.getOrigin() + ray.getDirection());
    Ray localRay(localOrigin, localEnd - localOrigin);

    const float halfSize = terrain.terrainSize * 0.5f;
    const float surfaceMinHeight = std::min(0.0f, terrain.maxHeight);
    const float surfaceMaxHeight = std::max(0.0f, terrain.maxHeight);
    const Vector3 rayOrigin = localRay.getOrigin();
    const Vector3 rayDirection = localRay.getDirection();

    float rayEntry = 0.0f;
    float rayExit = 1.0f;
    auto clipAxis = [&](float axisOrigin, float axisDirection, float minValue, float maxValue){
        if (std::abs(axisDirection) <= std::numeric_limits<float>::epsilon()){
            return axisOrigin >= minValue && axisOrigin <= maxValue;
        }

        float nearParameter = (minValue - axisOrigin) / axisDirection;
        float farParameter = (maxValue - axisOrigin) / axisDirection;
        if (nearParameter > farParameter){
            std::swap(nearParameter, farParameter);
        }
        rayEntry = std::max(rayEntry, nearParameter);
        rayExit = std::min(rayExit, farParameter);
        return rayEntry <= rayExit;
    };

    if (!clipAxis(rayOrigin.x, rayDirection.x, -halfSize, halfSize) ||
        !clipAxis(rayOrigin.y, rayDirection.y, surfaceMinHeight, surfaceMaxHeight) ||
        !clipAxis(rayOrigin.z, rayDirection.z, -halfSize, halfSize)){
        return false;
    }

    auto signedDistanceToSurface = [&](float rayParameter, float& signedDistance, Vector3& point){
        point = localRay.getPoint(rayParameter);
        float sampledHeight = 0.0f;
        if (!sampleHeight(point.x, point.z, sampledHeight)){
            return false;
        }
        signedDistance = point.y - sampledHeight;
        return true;
    };

    const int raycastSteps = 160;
    const float surfaceEpsilon = std::max(0.001f, std::abs(surfaceMaxHeight - surfaceMinHeight) * 0.0005f);
    float previousParameter = rayEntry;
    float previousDistance = 0.0f;
    Vector3 previousPoint;
    if (!signedDistanceToSurface(previousParameter, previousDistance, previousPoint)){
        return false;
    }

    float closestDistance = previousDistance;
    Vector3 closestPoint = previousPoint;
    if (std::abs(previousDistance) <= surfaceEpsilon){
        closestDistance = 0.0f;
    }

    for (int sampleIndex = 1; sampleIndex <= raycastSteps; sampleIndex++){
        const float rayParameter = rayEntry + (rayExit - rayEntry) * (static_cast<float>(sampleIndex) / static_cast<float>(raycastSteps));
        float currentDistance = 0.0f;
        Vector3 currentPoint;
        if (!signedDistanceToSurface(rayParameter, currentDistance, currentPoint)){
            continue;
        }

        if (std::abs(currentDistance) < std::abs(closestDistance)){
            closestDistance = currentDistance;
            closestPoint = currentPoint;
        }

        const bool crossedSurface = (previousDistance <= 0.0f && currentDistance >= 0.0f) ||
                                    (previousDistance >= 0.0f && currentDistance <= 0.0f);
        if (crossedSurface){
            float lowerParameter = previousParameter;
            float upperParameter = rayParameter;
            float lowerDistance = previousDistance;
            for (int refineIndex = 0; refineIndex < 12; refineIndex++){
                const float midParameter = (lowerParameter + upperParameter) * 0.5f;
                float midDistance = 0.0f;
                Vector3 midPoint;
                if (!signedDistanceToSurface(midParameter, midDistance, midPoint)){
                    break;
                }
                const bool sameSide = (lowerDistance <= 0.0f && midDistance <= 0.0f) ||
                                      (lowerDistance >= 0.0f && midDistance >= 0.0f);
                if (sameSide){
                    lowerParameter = midParameter;
                    lowerDistance = midDistance;
                }else{
                    upperParameter = midParameter;
                }
            }
            closestPoint = localRay.getPoint((lowerParameter + upperParameter) * 0.5f);
            closestDistance = 0.0f;
            break;
        }

        previousParameter = rayParameter;
        previousDistance = currentDistance;
    }

    float localHeight = 0.0f;
    if (std::abs(closestDistance) > surfaceEpsilon * 4.0f || !sampleHeight(closestPoint.x, closestPoint.z, localHeight)){
        return false;
    }

    Vector3 localPoint(closestPoint.x, localHeight, closestPoint.z);
    worldPoint = transform.modelMatrix * localPoint;
    return true;
}

// Height range of an area of the heightmap, sampling every texel the vertex shader can
// read in it: a range shorter than the geometry makes node culling drop visible nodes.
void MeshSystem::getTerrainHeightRangeArea(TerrainComponent& terrain, float x, float z, float w, float h, float& minHeight, float& maxHeight){
    minHeight = 0.0f;
    maxHeight = 0.0f;

    if (w <= 0 || h <= 0 || terrain.terrainSize <= std::numeric_limits<float>::epsilon()){
        return;
    }

    // The heightmap may be empty, a framebuffer, or present-but-unloaded (a missing
    // or corrupt file leaves a null data pointer with needLoad already cleared).
    // Sample any of these as flat rather than dereferencing null data and crashing.
    if (terrain.heightMap.empty() || terrain.heightMap.isFramebuffer() || !terrain.heightMap.hasData()){
        return;
    }

    TextureData& textureData = terrain.heightMap.getData();
    const unsigned char* pixels = static_cast<const unsigned char*>(textureData.getData());
    const int width = textureData.getWidth();
    const int height = textureData.getHeight();
    const int channels = textureData.getChannels();
    const int bytesPerChannel = TextureData::getBytesPerChannel(textureData.getColorFormat());

    if (!pixels || width <= 0 || height <= 0 || channels <= 0){
        return;
    }

    auto sampleHeight = [&](int sampleX, int sampleZ){
        const size_t texelIndex = static_cast<size_t>(sampleZ) * static_cast<size_t>(width) + static_cast<size_t>(sampleX);
        const size_t index = texelIndex * static_cast<size_t>(channels) * static_cast<size_t>(bytesPerChannel);
        if (bytesPerChannel >= 2){
            // 16-bit little-endian (native unsigned short) heightmap sample
            const unsigned int value = static_cast<unsigned int>(pixels[index]) |
                                       (static_cast<unsigned int>(pixels[index + 1]) << 8);
            return terrain.maxHeight * static_cast<float>(value) / 65535.0f;
        }
        return terrain.maxHeight * pixels[index] / 255.0f;
    };

    // one texel of margin covers the bilinear filter of the vertices on the area border
    auto texelIndex = [&](float pos, int margin, int size){
        return std::clamp(static_cast<int>(std::floor(size * pos / terrain.terrainSize)) + margin, 0, size - 1);
    };

    const int firstX = texelIndex(x, -1, width);
    const int lastX = texelIndex(x + w, 1, width);
    const int firstZ = texelIndex(z, -1, height);
    const int lastZ = texelIndex(z + h, 1, height);

    minHeight = std::numeric_limits<float>::max();
    maxHeight = std::numeric_limits<float>::lowest();

    for (int j = firstZ; j <= lastZ; j++){
        for (int i = firstX; i <= lastX; i++){
            const float sampledHeight = sampleHeight(i, j);
            minHeight = std::min(minHeight, sampledHeight);
            maxHeight = std::max(maxHeight, sampledHeight);
        }
    }
}

void MeshSystem::createTerrainNode(TerrainComponent& terrain, float x, float y, float size, int lodDepth){
    TerrainNode& node = terrain.nodes[terrain.numNodes++];

    node.position = Vector2(x, y);
    node.size = size;

    node.currentRange = 0;
    node.resolution = terrain.resolution;

    float halfSize = size/2;

    if (lodDepth == 1){
        float terrainHalfSize = terrain.terrainSize / 2;
        float relativeX = x - halfSize + terrainHalfSize;
        float relativeY = y - halfSize + terrainHalfSize;

        node.hasChilds = false;

        getTerrainHeightRangeArea(terrain, relativeX, relativeY, size, size, node.minHeight, node.maxHeight);
    }else{
        float quarterSize = halfSize/2;

        node.childs[0] = terrain.numNodes;
        createTerrainNode(terrain, x - quarterSize, y - quarterSize, halfSize, lodDepth - 1);

        node.childs[1] = terrain.numNodes;
        createTerrainNode(terrain, x - quarterSize, y + quarterSize, halfSize, lodDepth - 1);

        node.childs[2] = terrain.numNodes;
        createTerrainNode(terrain, x + quarterSize, y - quarterSize, halfSize, lodDepth - 1);

        node.childs[3] = terrain.numNodes;
        createTerrainNode(terrain, x + quarterSize, y + quarterSize, halfSize, lodDepth - 1);

        node.hasChilds = true;

        node.maxHeight = std::max(std::max(terrain.nodes[node.childs[0]].maxHeight, terrain.nodes[node.childs[1]].maxHeight), std::max(terrain.nodes[node.childs[2]].maxHeight, terrain.nodes[node.childs[3]].maxHeight));
        node.minHeight = std::min(std::min(terrain.nodes[node.childs[0]].minHeight, terrain.nodes[node.childs[1]].minHeight), std::min(terrain.nodes[node.childs[2]].minHeight, terrain.nodes[node.childs[3]].minHeight));
    }
}

// Returns the terrain to the "unbuilt" state (the same one the empty-heightmap path
// produces). heightMapLoaded=false is what gates updateTerrain's LOD walk, so once a
// build is rejected or fails, no stale/undersized node tree or ranges array is ever
// indexed by terrainNodeLODSelect. Idempotent and safe whether or not a tree existed.
void MeshSystem::resetTerrainToUnbuilt(TerrainComponent& terrain, MeshComponent& mesh){
    terrain.heightMapLoaded = false;
    terrain.numNodes = 0;
    terrain.nodes.clear();
    for (int v = 0; v < MAX_TERRAIN_VIEWS; v++){
        for (int s = 0; s < 2; s++){
            terrain.views[v].nodesbuffer[s].clear();
        }
        terrain.views[v].needUpdateNodesBuffer = false;
    }
    mesh.verticesAABB = AABB::ZERO;
    mesh.aabb = AABB::ZERO;
    mesh.worldAABB = AABB::ZERO;
    mesh.needUpdateAABB = false;
    if (mesh.loaded || mesh.loadCalled){
        mesh.needReload = true;
    }
    terrain.needUpdateTerrain = false;
}

bool MeshSystem::createTerrain(TerrainComponent& terrain, MeshComponent& mesh){
    // Check heightmap loading state BEFORE clearing buffers to avoid leaving
    // the mesh with empty data when the heightmap is still loading.
    terrain.heightMap.setHeightMapMode(true);
    terrain.heightMap.setReleaseDataAfterLoad(false);

    if (!terrain.heightMap.empty()){
        TextureLoadResult texResult = terrain.heightMap.load();
        if (texResult.state == ResourceLoadState::Loading){
            return false;
        }
    }

    for (int v = 0; v < MAX_TERRAIN_VIEWS; v++){
        for (int s = 0; s < 2; s++){
            terrain.views[v].nodesbuffer[s].clear();
            terrain.views[v].nodesbuffer[s].addAttribute(AttributeType::TERRAINNODEPOSITION, 2, true);
            terrain.views[v].nodesbuffer[s].addAttribute(AttributeType::TERRAINNODESIZE, 1, true);
            terrain.views[v].nodesbuffer[s].addAttribute(AttributeType::TERRAINNODERANGE, 1, true);
            terrain.views[v].nodesbuffer[s].addAttribute(AttributeType::TERRAINNODERESOLUTION, 1, true);
            terrain.views[v].nodesbuffer[s].setRenderAttributes(true);
            terrain.views[v].nodesbuffer[s].setInstanceBuffer(true);
            terrain.views[v].nodesbuffer[s].setUsage(BufferUsage::STREAM);
        }
    }

    mesh.buffer.clear();
    mesh.buffer.addAttribute(AttributeType::POSITION, 3);
    mesh.buffer.addAttribute(AttributeType::NORMAL, 3);

    mesh.indices.clear();

    size_t idealSize = getTerrainGridArraySize(terrain.rootGridSize, terrain.levels);
    // createOrUpdateTerrain already caps idealSize; this catch is a last resort for a
    // genuine out-of-memory at an in-budget size, so the terrain fails to build (and
    // stops retrying) instead of aborting the process.
    try {
        terrain.nodes.resize(idealSize);
    } catch (const std::bad_alloc&) {
        // Fully unbuild: mesh.buffer/indices are already cleared above and grid[]/
        // heightMapLoaded still describe the previous tree, so leaving them would let
        // updateTerrain index an empty node vector. Reset (and stop retrying — a later
        // property change like lowering Levels re-arms needUpdateTerrain).
        Log::error("Terrain node allocation failed (%zu nodes). Lower Levels or Root Grid Size.", idealSize);
        resetTerrainToUnbuilt(terrain, mesh);
        return false;
    }

    mesh.numSubmeshes = 2;
    // fullRes submesh
    createPlaneNodeSubmesh(0, terrain, mesh, 1, 1, terrain.resolution, terrain.resolution);
    // halfRes submesh (internal LOD)
    createPlaneNodeSubmesh(1, terrain, mesh, 1, 1, terrain.resolution/2, terrain.resolution/2);
    mesh.submeshes[1].generated = true;

    float rootNodeSize = terrain.terrainSize / terrain.rootGridSize;

    terrain.numNodes = 0;

    // center terrain
    float offset = (terrain.terrainSize / 2) - (rootNodeSize / 2);

    terrain.numNodes = 0;
    for (int i = 0; i < terrain.rootGridSize; i++) {
        for (int j = 0; j < terrain.rootGridSize; j++) {
            float xPos = i*rootNodeSize;
            float zPos = j*rootNodeSize;

            terrain.grid[j + i*terrain.rootGridSize] = terrain.numNodes;
            createTerrainNode(terrain, xPos-offset, zPos-offset, rootNodeSize, terrain.levels);
        }
    }

    // Use abs/min-max so a degenerate (size 0) or inverted (negative size, negative maxHeight)
    // terrain never produces an inverted AABB (min > max), which would trip AABB's assertion.
    const float halfExtent = std::abs(terrain.terrainSize) * 0.5f;
    Vector3 min = Vector3(-halfExtent, std::min(0.0f, terrain.maxHeight), -halfExtent);
    Vector3 max = Vector3(halfExtent, std::max(0.0f, terrain.maxHeight), halfExtent);

    mesh.verticesAABB = AABB(min, max);
    mesh.aabb = mesh.verticesAABB;

    static std::atomic<uint64_t> revisions{0};
    terrain.heightMapLoaded = true;
    terrain.heightRevision = ++revisions;

    return true;
}

// Placement cells stay fixed; render batches only group their instances.
static const int TERRAIN_FOLIAGE_TARGET_BATCH_RADIUS = 2;
static const float TERRAIN_FOLIAGE_CELL_SIZE = 8.0f;
static const unsigned int TERRAIN_FOLIAGE_MAX_CHUNK_INSTANCES = 8192;
// Share of the draw distance that stays full size; the rest shrinks out.
static const float TERRAIN_FOLIAGE_FADE_START = 0.75f;

bool MeshSystem::setFoliagePreviewEntity(Entity entity){
    if (foliagePreviewEntity == entity){
        return false;
    }

    foliagePreviewEntity = entity;
    return true;
}

bool MeshSystem::hasPendingFoliageUpdates() const{
    for (const auto& entry : terrainFoliage){
        for (const TerrainFoliageInstances& instances : entry.second){
            if (instances.pending){
                return true;
            }
        }
    }
    return false;
}

// A zero-density cell must attempt no placements.
static unsigned int foliageCellAttempts(const TerrainFoliageLayer& layer){
    const float estimate = layer.density * TERRAIN_FOLIAGE_CELL_SIZE * TERRAIN_FOLIAGE_CELL_SIZE;
    return static_cast<unsigned int>(std::ceil(std::clamp(estimate, 0.0f, static_cast<float>(TERRAIN_FOLIAGE_MAX_CHUNK_INSTANCES))));
}

// Wraps coordinates onto the grid: a ring sliding by one column reassigns only the column that left it.
static size_t foliageSlotIndex(int chunkX, int chunkZ, int side){
    const int slotX = ((chunkX % side) + side) % side;
    const int slotZ = ((chunkZ % side) + side) % side;
    return static_cast<size_t>(slotZ) * side + slotX;
}

static unsigned int hashFoliage(unsigned int seed, unsigned int chunkX, unsigned int chunkZ, unsigned int index){
    unsigned int hash = (seed + 0x9E3779B9u) * 0x9E3779B1u;
    hash = (hash ^ chunkX) * 0x85EBCA6Bu;
    hash = (hash ^ chunkZ) * 0xC2B2AE35u;
    hash = (hash ^ index) * 0x27D4EB2Fu;
    return hash ^ (hash >> 15);
}

// Mix each draw independently before selecting its low 24 bits.
static unsigned int mixFoliage(unsigned int hash){
    hash = (hash ^ (hash >> 16)) * 0x7FEB352Du;
    hash = (hash ^ (hash >> 15)) * 0x846CA68Bu;
    return hash ^ (hash >> 16);
}

static float randomFoliage(unsigned int hash){
    return static_cast<float>(hash & 0xFFFFFFu) / 16777216.0f;
}

// Keep generated chunks outside the authored hierarchy used by undo.
Entity MeshSystem::createFoliageEntity(unsigned int capacity){
    Entity entity = scene->createEntity();

    scene->addComponent<Transform>(entity);
    scene->addComponent<MeshComponent>(entity);
    scene->addComponent<ModelComponent>(entity);
    scene->addComponent<InstancedMeshComponent>(entity);

    // A merged root owns all the geometry, so one instanced draw covers an .obj and a glTF alike.
    scene->getComponent<ModelComponent>(entity).mergeStaticMeshes = true;
    scene->getComponent<InstancedMeshComponent>(entity).maxInstances = capacity;

    return entity;
}

void MeshSystem::destroyFoliageEntity(TerrainFoliageChunk& chunk){
    if (chunk.entity != NULL_ENTITY && scene->isEntityCreated(chunk.entity)){
        scene->destroyEntity(chunk.entity);
    }
    chunk = TerrainFoliageChunk();
}

void MeshSystem::destroyFoliageInstances(TerrainFoliageInstances& instances){
    for (TerrainFoliageChunk& chunk : instances.chunks){
        destroyFoliageEntity(chunk);
    }
    instances = TerrainFoliageInstances();
}

void MeshSystem::destroyTerrainFoliage(Entity entity){
    // Ownership leaves the map before entity destruction dispatches removal callbacks.
    auto layers = terrainFoliage.extract(entity);
    if (layers.empty()){
        return;
    }

    for (TerrainFoliageInstances& instances : layers.mapped()){
        destroyFoliageInstances(instances);
    }
}

std::vector<Entity> MeshSystem::getFoliageEntities(Entity terrainEntity) const{
    std::vector<Entity> entities;

    auto it = terrainFoliage.find(terrainEntity);
    if (it != terrainFoliage.end()){
        for (const TerrainFoliageInstances& instances : it->second){
            for (const TerrainFoliageChunk& chunk : instances.chunks){
                if (chunk.entity != NULL_ENTITY && scene->isEntityCreated(chunk.entity)){
                    entities.push_back(chunk.entity);
                }
            }
        }
    }

    return entities;
}

Entity MeshSystem::getFoliageOwner(Entity foliageEntity) const{
    if (foliageEntity == NULL_ENTITY){
        return NULL_ENTITY;
    }

    for (const auto& entry : terrainFoliage){
        for (const TerrainFoliageInstances& instances : entry.second){
            for (const TerrainFoliageChunk& chunk : instances.chunks){
                if (chunk.entity == foliageEntity){
                    return entry.first;
                }
            }
        }
    }

    return NULL_ENTITY;
}

void MeshSystem::retryFailedModelLoads(const std::string& filename){
    const std::string key = getModelFilenameKey(filename);
    for (auto it = failedModelLoads.begin(); it != failedModelLoads.end();){
        it = getModelFilenameKey(*it) == key ? failedModelLoads.erase(it) : std::next(it);
    }

    auto models = scene->getComponentArray<ModelComponent>();
    for (size_t i = 0; i < models->size(); i++){
        ModelComponent& model = models->getComponentFromIndex(i);
        const Entity entity = models->getEntity(i);
        // Foliage chunks load through their terrain layer instead
        if (model.gltfModel || model.objModel || model.filename.empty() || getModelFilenameKey(model.filename) != key ||
                getFoliageOwner(entity) != NULL_ENTITY || isAsyncModelLoadPending(entity, model.filename)){
            continue;
        }
        model.loadedFilename.clear();
        model.needUpdateModel = true;
    }
}

void MeshSystem::reloadFoliageMesh(const std::string& filename){
    const std::string key = getModelFilenameKey(filename);
    for (auto& entry : terrainFoliage){
        for (TerrainFoliageInstances& instances : entry.second){
            // A path that no longer matches the layer makes the next update reload every chunk
            if (!instances.loadedMeshPath.empty() && getModelFilenameKey(instances.loadedMeshPath) == key){
                instances.loadedMeshPath.clear();
                instances.needUpdate = true;
            }
        }
    }
}

bool MeshSystem::loadFoliageMesh(Entity entity, const std::string& path){
    // changeRootTransform is off: the terrain places the field, not the file's root transform.
    if (isObjFile(path)){
        return loadOBJ(entity, path);
    }
    // Keep all geometry on the instanced root.
    return loadGLTF(entity, path, false, true, false);
}

// Sample height and normal in terrain-local space.
void MeshSystem::sampleTerrainSurface(TerrainComponent& terrain, float localX, float localZ, float& height, Vector3& normal){
    height = 0.0f;
    normal = Vector3(0.0f, 1.0f, 0.0f);

    if (terrain.terrainSize <= std::numeric_limits<float>::epsilon()){
        return;
    }
    if (terrain.heightMap.empty() || terrain.heightMap.isFramebuffer() || !terrain.heightMap.hasData()){
        return;
    }

    TextureData& textureData = terrain.heightMap.getData();
    const unsigned char* pixels = static_cast<const unsigned char*>(textureData.getData());
    const int width = textureData.getWidth();
    const int mapHeight = textureData.getHeight();
    const int channels = textureData.getChannels();
    const int bytesPerChannel = TextureData::getBytesPerChannel(textureData.getColorFormat());

    if (!pixels || width <= 0 || mapHeight <= 0 || channels <= 0){
        return;
    }

    const float halfSize = terrain.terrainSize * 0.5f;

    auto sampleHeight = [&](float x, float z){
        // texel centres at (i + 0.5) / size, as the terrain vertex shader samples them
        const float texelX = std::clamp(std::clamp((x + halfSize) / terrain.terrainSize, 0.0f, 1.0f) * width - 0.5f, 0.0f, static_cast<float>(width - 1));
        const float texelZ = std::clamp(std::clamp((z + halfSize) / terrain.terrainSize, 0.0f, 1.0f) * mapHeight - 0.5f, 0.0f, static_cast<float>(mapHeight - 1));
        const int lowerX = std::clamp(static_cast<int>(std::floor(texelX)), 0, width - 1);
        const int lowerZ = std::clamp(static_cast<int>(std::floor(texelZ)), 0, mapHeight - 1);
        const int upperX = std::min(lowerX + 1, width - 1);
        const int upperZ = std::min(lowerZ + 1, mapHeight - 1);
        const float blendX = texelX - lowerX;
        const float blendZ = texelZ - lowerZ;

        auto texel = [&](int sampleX, int sampleZ){
            const size_t index = (static_cast<size_t>(sampleZ) * width + sampleX) * channels * bytesPerChannel;
            if (bytesPerChannel >= 2){
                const unsigned int value = static_cast<unsigned int>(pixels[index]) |
                                           (static_cast<unsigned int>(pixels[index + 1]) << 8);
                return terrain.maxHeight * value / 65535.0f;
            }
            return terrain.maxHeight * pixels[index] / 255.0f;
        };

        const float lower = texel(lowerX, lowerZ) + (texel(upperX, lowerZ) - texel(lowerX, lowerZ)) * blendX;
        const float upper = texel(lowerX, upperZ) + (texel(upperX, upperZ) - texel(lowerX, upperZ)) * blendX;
        return lower + (upper - lower) * blendZ;
    };

    const float delta = terrain.terrainSize / static_cast<float>(width);
    height = sampleHeight(localX, localZ);
    normal = Vector3(height - sampleHeight(localX + delta, localZ), delta, height - sampleHeight(localX, localZ + delta)).normalized();
}

// init() of a script runs before the update that loads the map
static void waitForTerrainMap(Texture& map){
    map.setReleaseDataAfterLoad(false);
    ResourceLoadingBudget::AtOnce atOnce(true);
    while (map.load().state == ResourceLoadState::Loading){
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
}

void MeshSystem::getTerrainSurface(Entity entity, float x, float z, float& height, Vector3& normal){
    TerrainComponent& terrain = scene->getComponent<TerrainComponent>(entity);
    const Transform& transform = scene->getComponent<Transform>(entity);
    scene->getSystem<RenderSystem>()->updateTransformChain(entity);

    if (!terrain.heightMap.hasData() && !terrain.heightMap.empty()){
        terrain.heightMap.setHeightMapMode(true);
        waitForTerrainMap(terrain.heightMap);
    }

    const Vector3 local = transform.modelMatrix.inverse() * Vector3(x, transform.worldPosition.y, z);
    sampleTerrainSurface(terrain, local.x, local.z, height, normal);

    height = (transform.modelMatrix * Vector3(local.x, height, local.z)).y;
    normal = (transform.worldRotation * (normal / transform.worldScale)).normalized();
}

float MeshSystem::sampleFoliageDensity(TerrainComponent& terrain, TerrainFoliageLayer& layer, float localX, float localZ){
    if (layer.densityMap.empty() || layer.densityMap.isFramebuffer() || !layer.densityMap.hasData()){
        return 0.0f;
    }

    TextureData& textureData = layer.densityMap.getData();
    const unsigned char* pixels = static_cast<const unsigned char*>(textureData.getData());
    const int width = textureData.getWidth();
    const int height = textureData.getHeight();
    const int channels = textureData.getChannels();

    if (!pixels || width <= 0 || height <= 0 || channels <= 0){
        return 0.0f;
    }

    const float halfSize = terrain.terrainSize * 0.5f;
    const int texelX = std::clamp(static_cast<int>((localX + halfSize) / terrain.terrainSize * width), 0, width - 1);
    const int texelZ = std::clamp(static_cast<int>((localZ + halfSize) / terrain.terrainSize * height), 0, height - 1);

    return pixels[(static_cast<size_t>(texelZ) * width + texelX) * channels] / 255.0f;
}

// Placement depends on the cell and seed, independent of the camera.
void MeshSystem::appendFoliageCell(TerrainComponent& terrain, TerrainFoliageLayer& layer, int cellX, int cellZ, std::vector<InstanceData>& instances){
    const float originX = cellX * TERRAIN_FOLIAGE_CELL_SIZE;
    const float originZ = cellZ * TERRAIN_FOLIAGE_CELL_SIZE;
    const float halfSize = terrain.terrainSize * 0.5f;

    if (originX > halfSize || originZ > halfSize ||
        (originX + TERRAIN_FOLIAGE_CELL_SIZE) < -halfSize || (originZ + TERRAIN_FOLIAGE_CELL_SIZE) < -halfSize){
        return;
    }

    const unsigned int attempts = foliageCellAttempts(layer);
    const float expectedInstances = layer.density * TERRAIN_FOLIAGE_CELL_SIZE * TERRAIN_FOLIAGE_CELL_SIZE;
    const float scaleRange = layer.maxScale - layer.minScale;

    for (unsigned int i = 0; i < attempts; i++){
        const unsigned int hashX = hashFoliage(layer.seed, static_cast<unsigned int>(cellX), static_cast<unsigned int>(cellZ), i);
        const unsigned int hashZ = mixFoliage(hashX);
        const unsigned int hashAccept = mixFoliage(hashZ);
        const unsigned int hashScale = mixFoliage(hashAccept);
        const unsigned int hashYaw = mixFoliage(hashScale);

        const float localX = originX + randomFoliage(hashX) * TERRAIN_FOLIAGE_CELL_SIZE;
        const float localZ = originZ + randomFoliage(hashZ) * TERRAIN_FOLIAGE_CELL_SIZE;
        if (localX < -halfSize || localX > halfSize || localZ < -halfSize || localZ > halfSize){
            continue;
        }

        float density = sampleFoliageDensity(terrain, layer, localX, localZ);
        // Keep the fractional attempt so sparse layers do not round down to zero.
        if (i + 1 == attempts){
            density *= std::min(1.0f, expectedInstances - i);
        }
        if (randomFoliage(hashAccept) >= density){
            continue;
        }

        float height;
        Vector3 normal;
        sampleTerrainSurface(terrain, localX, localZ, height, normal);

        const float slope = Angle::radToDefault(std::acos(std::clamp(normal.y, -1.0f, 1.0f)));
        if (slope < layer.minSlope || slope > layer.maxSlope){
            continue;
        }

        // A zero maxHeight leaves nothing to normalise against, so everything reads as the base.
        const float normalizedHeight = (terrain.maxHeight != 0.0f) ? (height / terrain.maxHeight) : 0.0f;
        if (normalizedHeight < layer.minHeight || normalizedHeight > layer.maxHeight){
            continue;
        }

        InstanceData instance;
        instance.position = Vector3(localX, height, localZ);
        instance.scale = Vector3(layer.minScale + randomFoliage(hashScale) * scaleRange);
        instance.rotation = Quaternion(randomFoliage(hashYaw) * Angle::degToDefault(360.0f) * layer.rotationJitter, Vector3(0.0f, 1.0f, 0.0f));

        if (layer.alignToNormal > 0.0f){
            const Vector3 axis = Vector3(0.0f, 1.0f, 0.0f).crossProduct(normal);
            if (axis.length() > std::numeric_limits<float>::epsilon()){
                const Quaternion tilt(slope, axis.normalized());
                instance.rotation = Quaternion::slerp(layer.alignToNormal, Quaternion(), tilt) * instance.rotation;
            }
        }

        instances.push_back(instance);
    }
}

bool MeshSystem::loadFoliageDensity(TerrainFoliageLayer& layer){
    // A density map restored from a scene holds only a path, and the resolve reads it on the CPU.
    layer.densityMap.setReleaseDataAfterLoad(false);
    return layer.densityMap.load().state != ResourceLoadState::Loading;
}

// Calls fn(cellX, cellZ, number) for the cells within reach of a place, numbered over the terrain
template<typename Function>
static void forEachFoliageCell(const TerrainComponent& terrain, const Vector3& center, float reach, Function fn){
    const int side = std::max(1, static_cast<int>(std::ceil(terrain.terrainSize * 0.5f / TERRAIN_FOLIAGE_CELL_SIZE)));
    auto cell = [side](float position){
        return static_cast<int>(std::floor(std::clamp(position / TERRAIN_FOLIAGE_CELL_SIZE, -side - 1.0f, static_cast<float>(side))));
    };

    for (int cellZ = cell(center.z - reach); cellZ <= cell(center.z + reach); cellZ++){
        for (int cellX = cell(center.x - reach); cellX <= cell(center.x + reach); cellX++){
            fn(cellX, cellZ, static_cast<uint64_t>(cellZ + side + 1) * (2 * side + 2) + cellX + side + 1);
        }
    }
}

void MeshSystem::getFoliageInstances(TerrainComponent& terrain, TerrainFoliageLayer& layer, const Vector3& center, float reach, std::vector<InstanceData>& instances){
    forEachFoliageCell(terrain, center, reach, [&](int cellX, int cellZ, uint64_t){
        appendFoliageCell(terrain, layer, cellX, cellZ, instances);
    });
}

FoliageInstance MeshSystem::findFoliage(Entity terrainEntity, const Vector3& worldPoint, float reach, int layerIndex){
    float height;
    Vector3 normal;
    getTerrainSurface(terrainEntity, worldPoint.x, worldPoint.z, height, normal); // loads the map the placement reads

    TerrainComponent& terrain = scene->getComponent<TerrainComponent>(terrainEntity);
    const Transform& transform = scene->getComponent<Transform>(terrainEntity);
    const Vector3 scale = transform.worldScale;
    const float smallest = std::min(std::fabs(scale.x), std::fabs(scale.z));
    const float largest = std::max(std::fabs(scale.x), std::fabs(scale.z));
    // as the collision has it: turned back, not scaled back
    const Vector3 point = transform.worldRotation.inverse() * (worldPoint - transform.worldPosition);

    FoliageInstance found;
    if (smallest <= 0.0f){
        return found;
    }
    float nearest = reach;
    std::vector<InstanceData> instances;
    for (int i = 0; i < static_cast<int>(terrain.foliageLayers.size()); i++){
        TerrainFoliageLayer& layer = terrain.foliageLayers[i];
        const bool wanted = (layerIndex < 0) ? layer.collisionRadius > 0.0f : i == layerIndex;
        if (!wanted || layer.meshPath.empty()){
            continue;
        }
        waitForTerrainMap(layer.densityMap);

        const float lean = (layer.alignToNormal > 0.0f) ? layer.collisionHeight : 0.0f;
        const float width = (layer.collisionRadius + lean) * std::max(layer.minScale, layer.maxScale) * largest;
        forEachFoliageCell(terrain, Vector3(point.x / scale.x, 0.0f, point.z / scale.z), (reach + width) / smallest, [&](int cellX, int cellZ, uint64_t number){
            instances.clear();
            appendFoliageCell(terrain, layer, cellX, cellZ, instances);
            for (size_t k = 0; k < instances.size(); k++){
                Vector3 foot, top;
                const float radius = getFoliageCapsule(layer, instances[k], scale, foot, top);
                const Vector3 axis = (radius > 0.0f) ? top - foot : Vector3::ZERO;
                const float along = std::clamp((point - foot).dotProduct(axis) / std::max(axis.squaredLength(), std::numeric_limits<float>::min()), 0.0f, 1.0f);
                const float distance = point.distance(foot + axis * along) - radius;
                if (distance <= nearest){
                    nearest = distance;
                    found.layer = i;
                    found.index = number * TERRAIN_FOLIAGE_MAX_CHUNK_INSTANCES + k;
                    const Matrix4 placed = transform.modelMatrix * Matrix4::translateMatrix(instances[k].position) *
                        instances[k].rotation.getRotationMatrix() * Matrix4::scaleMatrix(instances[k].scale);
                    placed.decompose(found.position, found.scale, found.rotation);
                }
            }
        });
    }

    return found;
}

void MeshSystem::updateFoliageLayer(TerrainComponent& terrain, TerrainFoliageLayer& layer, TerrainFoliageInstances& instances, const Vector3& viewLocal, bool preview){
    const unsigned int attempts = std::max(1u, foliageCellAttempts(layer));
    const int placementRadius = std::max(1, static_cast<int>(std::ceil(terrain.terrainSize * 0.5f / TERRAIN_FOLIAGE_CELL_SIZE)));
    const int maxBatchSide = static_cast<int>(std::sqrt(TERRAIN_FOLIAGE_MAX_CHUNK_INSTANCES / attempts));
    const int previewRadius = (placementRadius + maxBatchSide - 1) / maxBatchSide;
    const float distanceScale = std::max(0.0f, terrain.foliageDistanceScale);
    const float drawDistance = std::max(0.0f, layer.drawDistance * distanceScale);
    // an empty fade range turns fading off, so the camera's own chunk would draw at full size
    if (!preview && drawDistance <= 0.0f){
        destroyFoliageInstances(instances);
        return;
    }
    const int batchSide = preview ? (placementRadius + previewRadius - 1) / previewRadius :
        static_cast<int>(std::clamp(std::ceil(drawDistance / (TERRAIN_FOLIAGE_CELL_SIZE * TERRAIN_FOLIAGE_TARGET_BATCH_RADIUS)), 1.0f, static_cast<float>(maxBatchSide)));
    const float chunkSize = TERRAIN_FOLIAGE_CELL_SIZE * batchSide;
    const int terrainRadius = (placementRadius + batchSide - 1) / batchSide;
    auto firstChunk = [&](float position){
        return preview ? -terrainRadius : static_cast<int>(std::floor(std::clamp(
            (position - drawDistance) / chunkSize,
            -static_cast<float>(terrainRadius), static_cast<float>(terrainRadius))));
    };
    auto lastChunk = [&](float position){
        return preview ? terrainRadius - 1 : static_cast<int>(std::floor(std::clamp(
            (position + drawDistance) / chunkSize,
            -static_cast<float>(terrainRadius) - 1, static_cast<float>(terrainRadius) - 1)));
    };
    const int startX = firstChunk(viewLocal.x);
    const int startZ = firstChunk(viewLocal.z);
    const int columns = std::max(0, lastChunk(viewLocal.x) - startX + 1);
    const int rows = std::max(0, lastChunk(viewLocal.z) - startZ + 1);
    // Sized for the widest span, so walking never resizes the ring and remaps its slots.
    const int ringSide = preview ? 2 * terrainRadius :
        std::min(static_cast<int>(std::ceil(2.0f * drawDistance / chunkSize)) + 1, 2 * terrainRadius);
    const unsigned int capacity = attempts * batchSide * batchSide;
    const float fadeEnd = preview ? 0.0f : drawDistance;
    const float fadeStart = fadeEnd * TERRAIN_FOLIAGE_FADE_START;
    instances.pending = false;

    const size_t chunkCount = static_cast<size_t>(ringSide) * ringSide;
    if (instances.chunks.size() != chunkCount){
        while (instances.chunks.size() > chunkCount){
            destroyFoliageEntity(instances.chunks.back());
            instances.chunks.pop_back();
        }
        instances.chunks.resize(chunkCount);
        instances.needUpdate = true;
    }

    // Reuse meshes when resizing render batches.
    if (instances.chunkSize != chunkSize){
        instances.chunkSize = chunkSize;
        for (TerrainFoliageChunk& chunk : instances.chunks){
            chunk.assigned = false;
        }
    }

    // A failed load is not retried every frame, but a terrain change is a chance at a fixed path.
    const bool retryMesh = instances.loadFailed && terrain.needUpdateFoliage;
    if (instances.loadedMeshPath != layer.meshPath || retryMesh){
        instances.loadedMeshPath = layer.meshPath;
        instances.loadFailed = false;
        for (TerrainFoliageChunk& chunk : instances.chunks){
            chunk.meshLoaded = false;
            chunk.assigned = false;
        }
    }

    if (!loadFoliageDensity(layer)){
        instances.needUpdate = true;
        instances.pending = true;
        return;
    }

    // Layer-wide invalidation only: a single slot going stale clears its own assigned flag.
    const bool refillAll = instances.needUpdate || terrain.needUpdateFoliage;
    instances.needUpdate = false;

    // Each chunk entity parses the mesh for itself, so a new grid spreads its loads over frames.
    int meshLoadBudget = 2;
    const std::string layerShader = getFoliageLayerShader(layer);
    ShaderUniformValues layerUniforms = layer.shaderUniforms;
    // set even at 0, or the file's own default would sway it
    ShaderUniforms::set(layerUniforms, "windSway", Vector4(layer.windSway, 0.0f, 0.0f, 0.0f));

    for (int offsetZ = 0; offsetZ < ringSide; offsetZ++){
        for (int offsetX = 0; offsetX < ringSide; offsetX++){
            const int chunkX = startX + offsetX;
            const int chunkZ = startZ + offsetZ;

            TerrainFoliageChunk& chunk = instances.chunks[foliageSlotIndex(chunkX, chunkZ, ringSide)];

            // Out of view: empty, but keeps its mesh for the next chunk the ring slides onto it.
            if (offsetX >= columns || offsetZ >= rows){
                if (chunk.entity != NULL_ENTITY){
                    InstancedMeshComponent& instmesh = scene->getComponent<InstancedMeshComponent>(chunk.entity);
                    if (!instmesh.instances.empty()){
                        instmesh.instances.clear();
                        instmesh.needUpdateInstances = true;
                    }
                }
                chunk.assigned = false;
                continue;
            }

            if (chunk.entity == NULL_ENTITY){
                if (instances.loadFailed || meshLoadBudget == 0){
                    instances.pending = instances.pending || !instances.loadFailed;
                    continue;
                }
                chunk.entity = createFoliageEntity(capacity);
            }

            bool justLoaded = false;
            if (!chunk.meshLoaded && !instances.loadFailed && meshLoadBudget > 0){
                meshLoadBudget--;
                instances.loadFailed = !loadFoliageMesh(chunk.entity, layer.meshPath);
                chunk.meshLoaded = !instances.loadFailed;
                chunk.assigned = false;
                justLoaded = true;
            }

            // Entity creation and model loading can invalidate component references.
            MeshComponent& mesh = scene->getComponent<MeshComponent>(chunk.entity);
            InstancedMeshComponent& instmesh = scene->getComponent<InstancedMeshComponent>(chunk.entity);

            if (justLoaded){
                mesh.needReload = true;

                if (chunk.meshLoaded && mesh.numSubmeshes == 0){
                    Log::error("Foliage mesh has no geometry on its root and cannot be instanced: %s", layer.meshPath.c_str());
                    instances.loadFailed = true;
                    chunk.meshLoaded = false;
                }
            }

            // Hide stale geometry while the replacement mesh loads.
            if (!chunk.meshLoaded){
                instances.pending = instances.pending || !instances.loadFailed;
                if (!instmesh.instances.empty()){
                    instmesh.instances.clear();
                    instmesh.needUpdateInstances = true;
                }
                chunk.assigned = false;
                continue;
            }

            // Shrinks before the draw distance so a chunk does not pop in. The preview shows the
            // whole terrain, so it empties the band instead of dropping the variant.
            instmesh.distanceFade = true;
            instmesh.fadeStart = fadeStart;
            instmesh.fadeEnd = fadeEnd;
            instmesh.cullNearDistance = preview ? 0.0f : std::clamp(layer.minDrawDistance * distanceScale, 0.0f, drawDistance);
            mesh.castShadows = layer.castShadows;
            mesh.lodBias = layer.lodBias;
            ShaderUniforms::set(layerUniforms, "windSwayHeight", Vector4(mesh.verticesAABB.getMaximum().y, 0.0f, 0.0f, 0.0f));
            for (unsigned int s = 0; s < mesh.numSubmeshes; s++){
                std::string& shader = mesh.submeshes[s].material.shader;
                if (shader != layerShader){
                    shader = layerShader;
                    mesh.needReload = true;
                }
                if (mesh.submeshes[s].material.shaderUniforms != layerUniforms){
                    mesh.submeshes[s].material.shaderUniforms = layerUniforms;
                    mesh.needUpdateShaderUniforms = true;
                }
            }
            // the wind's reach in 20 m/s; a layer's own shader is unclamped
            const float reach = layer.shader.empty() ? layer.windSway * 4.0f : 0.0f;
            if (mesh.vertexOffsetMax != reach){
                mesh.vertexOffsetMax = reach;
                mesh.needUpdateAABB = true;
            }

            // Grows with headroom and never shrinks, so a draw distance drag rebuilds little.
            if (instmesh.maxInstances < capacity){
                instmesh.maxInstances = std::min(capacity + capacity / 4, TERRAIN_FOLIAGE_MAX_CHUNK_INSTANCES);
                chunk.assigned = false;
                mesh.needReload = true;
            }

            if (!mesh.loaded || mesh.needReload){
                instances.pending = true;
                chunk.assigned = false;
                continue;
            }

            if (chunk.assigned && !refillAll && chunk.chunkX == chunkX && chunk.chunkZ == chunkZ){
                continue;
            }

            chunk.chunkX = chunkX;
            chunk.chunkZ = chunkZ;
            chunk.assigned = true;

            instmesh.instances.clear();
            for (int z = 0; z < batchSide; z++){
                for (int x = 0; x < batchSide; x++){
                    appendFoliageCell(terrain, layer, chunkX * batchSide + x, chunkZ * batchSide + z, instmesh.instances);
                }
            }
            instmesh.needUpdateInstances = true;
        }
    }
}

void MeshSystem::updateTerrainFoliage(Entity entity, TerrainComponent& terrain, Transform& transform){
    // Chunk creation and destruction can invalidate the terrain transform reference.
    const Matrix4 terrainModelMatrix = transform.modelMatrix;
    const Vector3 terrainPosition = transform.worldPosition;
    const Quaternion terrainRotation = transform.worldRotation;
    const Vector3 terrainScale = transform.worldScale;
    // chunks are not children; the hierarchy resolves after this
    bool terrainVisible = transform.visible;
    uint32_t terrainLayers = transform.layers;
    for (const Transform* ancestor = &transform; ancestor->parent != NULL_ENTITY;){
        ancestor = scene->findComponent<Transform>(ancestor->parent);
        if (!ancestor)
            break;
        terrainVisible = terrainVisible && ancestor->visible;
        if (!terrainLayers)
            terrainLayers = ancestor->layers;
    }

    if (terrain.foliageLayers.empty()){
        destroyTerrainFoliage(entity);
        terrain.needUpdateFoliage = false;
        return;
    }

    // Wait for the heightmap and terrain rebuild before placing instances.
    if (!terrain.heightMapLoaded || terrain.needUpdateTerrain){
        if (!terrain.heightMapLoaded){
            destroyTerrainFoliage(entity);
        }
        terrain.needUpdateFoliage = true;
        return;
    }

    std::vector<TerrainFoliageInstances>& layers = terrainFoliage[entity];

    while (layers.size() > terrain.foliageLayers.size()){
        destroyFoliageInstances(layers.back());
        layers.pop_back();
    }
    layers.resize(terrain.foliageLayers.size());

    Transform* cameraTransform = scene->findComponent<Transform>(scene->getRenderCamera());
    if (!cameraTransform){
        return;
    }

    const Matrix4 inverseModel = terrainModelMatrix.inverse();
    if (!inverseModel.isValid()){
        return;
    }

    const Vector3 viewLocal = inverseModel * cameraTransform->worldPosition;

    for (size_t i = 0; i < terrain.foliageLayers.size(); i++){
        TerrainFoliageLayer& layer = terrain.foliageLayers[i];
        TerrainFoliageInstances& instances = layers[i];

        if (layer.meshPath.empty() || layer.densityMap.empty()){
            destroyFoliageInstances(instances);
            continue;
        }

        updateFoliageLayer(terrain, layer, instances, viewLocal, entity == foliagePreviewEntity);
    }

    // Apply the terrain transform to every chunk, including newly created ones.
    for (TerrainFoliageInstances& instances : layers){
        for (TerrainFoliageChunk& chunk : instances.chunks){
            if (chunk.entity == NULL_ENTITY){
                continue;
            }
            Transform& chunkTransform = scene->getComponent<Transform>(chunk.entity);
            chunkTransform.visible = terrainVisible;
            chunkTransform.layers = terrainLayers;
            if (chunkTransform.position != terrainPosition ||
                chunkTransform.rotation != terrainRotation ||
                chunkTransform.scale != terrainScale){
                chunkTransform.position = terrainPosition;
                chunkTransform.rotation = terrainRotation;
                chunkTransform.scale = terrainScale;
                chunkTransform.needUpdate = true;
            }
        }
    }

    terrain.needUpdateFoliage = false;
}

void MeshSystem::updateTerrainAutoRanges(TerrainComponent& terrain){
    if (!terrain.autoSetRanges || !terrain.heightMapLoaded){
        return;
    }

    if (scene->getRenderCamera() == NULL_ENTITY){
        return;
    }

    CameraComponent& camera = scene->getComponent<CameraComponent>(scene->getRenderCamera());

    // Target 64 grid segments at the handoff. The two-node minimum preserves
    // the range at resolution 32 and above. Near a patch corner, adjacent
    // levels can still morph at the same time.
    const float leafNodeSize = terrain.terrainSize / (terrain.rootGridSize * (1 << (terrain.levels - 1)));
    const float firstLevel = leafNodeSize * std::max(2.0f, 64.0f / terrain.resolution);
    // the coarsest level still has to reach as far as the camera sees, or the terrain
    // disappears once it is farther away than the ranges its own size gives
    float lastLevel = std::max(camera.farClip, firstLevel * (1 << (terrain.levels - 1)));

    // A single level only has the visibility range. Refresh intermediate
    // ranges too when switching back from manually edited distances.
    terrain.ranges.resize(terrain.levels);
    float range = firstLevel;
    for (int i = 0; i < terrain.levels - 1; ++i) {
        terrain.ranges[i] = range;
        range *= 2.0f;
    }
    terrain.ranges.back() = lastLevel;
}

// a grid of quads, so a cloth has vertices to bend at
void MeshSystem::createPlane(MeshComponent& mesh, float width, float depth, unsigned int tiles, unsigned int segments){
    mesh.submeshes[0].primitiveType = PrimitiveType::TRIANGLES;
    mesh.numSubmeshes = 1;

    mesh.buffer.clear();
    mesh.buffer.addAttribute(AttributeType::POSITION, 3);
    mesh.buffer.addAttribute(AttributeType::TEXCOORD1, 2);
    mesh.buffer.addAttribute(AttributeType::NORMAL, 3);
    mesh.buffer.addAttribute(AttributeType::COLOR, 4);

    // the vertices fit 16-bit indices
    segments = std::clamp(segments, 1u, 255u);

    float halfWidth = width / 2.0;
    float halfDepth = depth / 2.0;

    Attribute* attVertex = mesh.buffer.getAttribute(AttributeType::POSITION);
    Attribute* attTexcoord = mesh.buffer.getAttribute(AttributeType::TEXCOORD1);
    Attribute* attNormal = mesh.buffer.getAttribute(AttributeType::NORMAL);
    Attribute* attColor = mesh.buffer.getAttribute(AttributeType::COLOR);
    for (unsigned int x = 0; x <= segments; x++){
        for (unsigned int z = 0; z <= segments; z++){
            const float u = (float)x / segments;
            const float v = (float)z / segments;
            mesh.buffer.addVector3(attVertex, Vector3(-halfWidth + u * width, 0, -halfDepth + v * depth));
            mesh.buffer.addVector2(attTexcoord, Vector2(u * tiles, v * tiles));
            mesh.buffer.addVector3(attNormal, Vector3(0.0f, 1.0f, 0.0f));
            mesh.buffer.addVector4(attColor, Vector4(1.0f, 1.0f, 1.0f, 1.0f));
        }
    }

    std::vector<uint16_t> indices;
    const unsigned int row = segments + 1;
    for (unsigned int x = 0; x < segments; x++){
        for (unsigned int z = 0; z < segments; z++){
            const uint16_t corner = (uint16_t)(x * row + z);
            const uint16_t next = (uint16_t)(corner + row);
            indices.insert(indices.end(), {corner, (uint16_t)(corner + 1), (uint16_t)(next + 1), corner, (uint16_t)(next + 1), next});
        }
    }

    mesh.indices.clear();

    mesh.indices.setValues(
        0, mesh.indices.getAttribute(AttributeType::INDEX),
        (unsigned int)indices.size(), (char*)&indices[0], sizeof(uint16_t));

    calculateMeshAABB(mesh);

    if (mesh.loaded)
        mesh.needReload = true;
}

// Vertical quad in the XY plane facing +Z (width along X, height along Y).
// Unlike createPlane (horizontal, +Y normal), a wall stands upright — its +Z
// normal matches the MirrorComponent default, so a mirror needs no rotation.
void MeshSystem::createWall(MeshComponent& mesh, float width, float height, unsigned int tiles){
    mesh.submeshes[0].primitiveType = PrimitiveType::TRIANGLES;
    mesh.numSubmeshes = 1;

    mesh.buffer.clear();
    mesh.buffer.addAttribute(AttributeType::POSITION, 3);
    mesh.buffer.addAttribute(AttributeType::TEXCOORD1, 2);
    mesh.buffer.addAttribute(AttributeType::NORMAL, 3);
    mesh.buffer.addAttribute(AttributeType::COLOR, 4);

    float halfWidth = width / 2.0;
    float halfHeight = height / 2.0;

    Attribute* attVertex = mesh.buffer.getAttribute(AttributeType::POSITION);
    mesh.buffer.addVector3(attVertex, Vector3(-halfWidth, -halfHeight, 0));
    mesh.buffer.addVector3(attVertex, Vector3(halfWidth, -halfHeight, 0));
    mesh.buffer.addVector3(attVertex, Vector3(halfWidth, halfHeight, 0));
    mesh.buffer.addVector3(attVertex, Vector3(-halfWidth, halfHeight, 0));

    Attribute* attTexcoord = mesh.buffer.getAttribute(AttributeType::TEXCOORD1);
    mesh.buffer.addVector2(attTexcoord, Vector2(0.0f, 1.0f * tiles));
    mesh.buffer.addVector2(attTexcoord, Vector2(1.0f * tiles, 1.0f * tiles));
    mesh.buffer.addVector2(attTexcoord, Vector2(1.0f * tiles, 0.0f));
    mesh.buffer.addVector2(attTexcoord, Vector2(0.0f, 0.0f));

    Attribute* attNormal = mesh.buffer.getAttribute(AttributeType::NORMAL);
    mesh.buffer.addVector3(attNormal, Vector3(0.0f, 0.0f, 1.0f));
    mesh.buffer.addVector3(attNormal, Vector3(0.0f, 0.0f, 1.0f));
    mesh.buffer.addVector3(attNormal, Vector3(0.0f, 0.0f, 1.0f));
    mesh.buffer.addVector3(attNormal, Vector3(0.0f, 0.0f, 1.0f));

    Attribute* attColor = mesh.buffer.getAttribute(AttributeType::COLOR);
    mesh.buffer.addVector4(attColor, Vector4(1.0f, 1.0f, 1.0f, 1.0f));
    mesh.buffer.addVector4(attColor, Vector4(1.0f, 1.0f, 1.0f, 1.0f));
    mesh.buffer.addVector4(attColor, Vector4(1.0f, 1.0f, 1.0f, 1.0f));
    mesh.buffer.addVector4(attColor, Vector4(1.0f, 1.0f, 1.0f, 1.0f));

    static const uint16_t indices_array[] = {
        0,  1,  2,
        0,  2,  3,
    };

    mesh.indices.clear();

    mesh.indices.setValues(
        0, mesh.indices.getAttribute(AttributeType::INDEX),
        6, (char*)&indices_array[0], sizeof(uint16_t));

    calculateMeshAABB(mesh);

    if (mesh.loaded)
        mesh.needReload = true;
}

void MeshSystem::createBox(MeshComponent& mesh, float width, float height, float depth, unsigned int tiles){
    mesh.submeshes[0].primitiveType = PrimitiveType::TRIANGLES;
    mesh.numSubmeshes = 1;

    mesh.buffer.clear();
    mesh.buffer.addAttribute(AttributeType::POSITION, 3);
    mesh.buffer.addAttribute(AttributeType::TEXCOORD1, 2);
    mesh.buffer.addAttribute(AttributeType::NORMAL, 3);
    mesh.buffer.addAttribute(AttributeType::COLOR, 4);

    float halfWidth = width / 2.0;
    float halfHeight = height / 2.0;
    float halfDepth = depth / 2.0;

    Attribute* attVertex = mesh.buffer.getAttribute(AttributeType::POSITION);

    // Front face (Z+)
    mesh.buffer.addVector3(attVertex, Vector3(-halfWidth, -halfHeight,  halfDepth));
    mesh.buffer.addVector3(attVertex, Vector3(halfWidth, -halfHeight,  halfDepth));
    mesh.buffer.addVector3(attVertex, Vector3(halfWidth,  halfHeight,  halfDepth));
    mesh.buffer.addVector3(attVertex, Vector3(-halfWidth, halfHeight,  halfDepth));

    // Back face (Z-)
    mesh.buffer.addVector3(attVertex, Vector3(-halfWidth, -halfHeight, -halfDepth));
    mesh.buffer.addVector3(attVertex, Vector3(halfWidth, -halfHeight, -halfDepth));
    mesh.buffer.addVector3(attVertex, Vector3(halfWidth,  halfHeight, -halfDepth));
    mesh.buffer.addVector3(attVertex, Vector3(-halfWidth,  halfHeight, -halfDepth));

    // Left face (X-)
    mesh.buffer.addVector3(attVertex, Vector3(-halfWidth, -halfHeight,  halfDepth));
    mesh.buffer.addVector3(attVertex, Vector3(-halfWidth,  halfHeight,  halfDepth));
    mesh.buffer.addVector3(attVertex, Vector3(-halfWidth,  halfHeight, -halfDepth));
    mesh.buffer.addVector3(attVertex, Vector3(-halfWidth, -halfHeight, -halfDepth));

    // Right face (X+)
    mesh.buffer.addVector3(attVertex, Vector3(halfWidth, -halfHeight,  halfDepth));
    mesh.buffer.addVector3(attVertex, Vector3(halfWidth,  halfHeight,  halfDepth));
    mesh.buffer.addVector3(attVertex, Vector3(halfWidth,  halfHeight, -halfDepth));
    mesh.buffer.addVector3(attVertex, Vector3(halfWidth, -halfHeight, -halfDepth));

    // Top face (Y+)
    mesh.buffer.addVector3(attVertex, Vector3(-halfWidth,  halfHeight,  halfDepth));
    mesh.buffer.addVector3(attVertex, Vector3(halfWidth,  halfHeight,  halfDepth));
    mesh.buffer.addVector3(attVertex, Vector3(halfWidth,  halfHeight, -halfDepth));
    mesh.buffer.addVector3(attVertex, Vector3(-halfWidth,  halfHeight, -halfDepth));

    // Bottom face (Y-)
    mesh.buffer.addVector3(attVertex, Vector3(-halfWidth, -halfHeight,  halfDepth));
    mesh.buffer.addVector3(attVertex, Vector3(halfWidth, -halfHeight,  halfDepth));
    mesh.buffer.addVector3(attVertex, Vector3(halfWidth, -halfHeight, -halfDepth));
    mesh.buffer.addVector3(attVertex, Vector3(-halfWidth, -halfHeight, -halfDepth));

    Attribute* attTexcoord = mesh.buffer.getAttribute(AttributeType::TEXCOORD1);

    // Front face (Z+)
    mesh.buffer.addVector2(attTexcoord, Vector2(0.0f, 1.0f * tiles));
    mesh.buffer.addVector2(attTexcoord, Vector2(1.0f * tiles, 1.0f * tiles));
    mesh.buffer.addVector2(attTexcoord, Vector2(1.0f * tiles, 0.0f));
    mesh.buffer.addVector2(attTexcoord, Vector2(0.0f, 0.0f));

    // Back face (Z-)
    mesh.buffer.addVector2(attTexcoord, Vector2(0.0f, 1.0f * tiles));
    mesh.buffer.addVector2(attTexcoord, Vector2(1.0f * tiles, 1.0f * tiles));
    mesh.buffer.addVector2(attTexcoord, Vector2(1.0f * tiles, 0.0f));
    mesh.buffer.addVector2(attTexcoord, Vector2(0.0f, 0.0f));

    // Left face (X-)
    mesh.buffer.addVector2(attTexcoord, Vector2(0.0f, 1.0f * tiles));
    mesh.buffer.addVector2(attTexcoord, Vector2(0.0f, 0.0f));
    mesh.buffer.addVector2(attTexcoord, Vector2(1.0f * tiles, 0.0f));
    mesh.buffer.addVector2(attTexcoord, Vector2(1.0f * tiles, 1.0f * tiles));

    // Right face (X+)
    mesh.buffer.addVector2(attTexcoord, Vector2(0.0f, 1.0f * tiles));
    mesh.buffer.addVector2(attTexcoord, Vector2(0.0f, 0.0f));
    mesh.buffer.addVector2(attTexcoord, Vector2(1.0f * tiles, 0.0f));
    mesh.buffer.addVector2(attTexcoord, Vector2(1.0f * tiles, 1.0f * tiles));

    // Top face (Y+)
    mesh.buffer.addVector2(attTexcoord, Vector2(0.0f, 1.0f * tiles));
    mesh.buffer.addVector2(attTexcoord, Vector2(1.0f * tiles, 1.0f * tiles));
    mesh.buffer.addVector2(attTexcoord, Vector2(1.0f * tiles, 0.0f));
    mesh.buffer.addVector2(attTexcoord, Vector2(0.0f, 0.0f));

    // Bottom face (Y-)
    mesh.buffer.addVector2(attTexcoord, Vector2(0.0f, 0.0f));
    mesh.buffer.addVector2(attTexcoord, Vector2(1.0f * tiles, 0.0f));
    mesh.buffer.addVector2(attTexcoord, Vector2(1.0f * tiles, 1.0f * tiles));
    mesh.buffer.addVector2(attTexcoord, Vector2(0.0f, 1.0f * tiles));

    Attribute* attNormal = mesh.buffer.getAttribute(AttributeType::NORMAL);

    mesh.buffer.addVector3(attNormal, Vector3(0.0f, 0.0f, 1.0f));
    mesh.buffer.addVector3(attNormal, Vector3(0.0f, 0.0f, 1.0f));
    mesh.buffer.addVector3(attNormal, Vector3(0.0f, 0.0f, 1.0f));
    mesh.buffer.addVector3(attNormal, Vector3(0.0f, 0.0f, 1.0f));
    
    mesh.buffer.addVector3(attNormal, Vector3(0.0f, 0.0f, -1.0f));
    mesh.buffer.addVector3(attNormal, Vector3(0.0f, 0.0f, -1.0f));
    mesh.buffer.addVector3(attNormal, Vector3(0.0f, 0.0f, -1.0f));
    mesh.buffer.addVector3(attNormal, Vector3(0.0f, 0.0f, -1.0f));
    
    mesh.buffer.addVector3(attNormal, Vector3(-1.0f, 0.0f, 0.0f));
    mesh.buffer.addVector3(attNormal, Vector3(-1.0f, 0.0f, 0.0f));
    mesh.buffer.addVector3(attNormal, Vector3(-1.0f, 0.0f, 0.0f));
    mesh.buffer.addVector3(attNormal, Vector3(-1.0f, 0.0f, 0.0f));
    
    mesh.buffer.addVector3(attNormal, Vector3(1.0f, 0.0f, 0.0f));
    mesh.buffer.addVector3(attNormal, Vector3(1.0f, 0.0f, 0.0f));
    mesh.buffer.addVector3(attNormal, Vector3(1.0f, 0.0f, 0.0f));
    mesh.buffer.addVector3(attNormal, Vector3(1.0f, 0.0f, 0.0f));
    
    mesh.buffer.addVector3(attNormal, Vector3(0.0f, 1.0f, 0.0f));
    mesh.buffer.addVector3(attNormal, Vector3(0.0f, 1.0f, 0.0f));
    mesh.buffer.addVector3(attNormal, Vector3(0.0f, 1.0f, 0.0f));
    mesh.buffer.addVector3(attNormal, Vector3(0.0f, 1.0f, 0.0f));
    
    mesh.buffer.addVector3(attNormal, Vector3(0.0f, -1.0f, 0.0f));
    mesh.buffer.addVector3(attNormal, Vector3(0.0f, -1.0f, 0.0f));
    mesh.buffer.addVector3(attNormal, Vector3(0.0f, -1.0f, 0.0f));
    mesh.buffer.addVector3(attNormal, Vector3(0.0f, -1.0f, 0.0f));

    Attribute* attColor = mesh.buffer.getAttribute(AttributeType::COLOR);

    for (int i = 0; i < 6; i++){
        mesh.buffer.addVector4(attColor, Vector4(1.0f, 1.0f, 1.0f, 1.0f));
        mesh.buffer.addVector4(attColor, Vector4(1.0f, 1.0f, 1.0f, 1.0f));
        mesh.buffer.addVector4(attColor, Vector4(1.0f, 1.0f, 1.0f, 1.0f));
        mesh.buffer.addVector4(attColor, Vector4(1.0f, 1.0f, 1.0f, 1.0f));
    }

    static const uint16_t indices_array[] = {
            // front
            0,  1,  2,
            0,  2,  3,
            // back
            4,  6,  5,
            4,  7,  6,
            // left
            8,  9, 10,
            8, 10, 11,
            // right
            12, 14, 13,
            12, 15, 14,
            // top
            16, 17, 18,
            16, 18, 19,
            // bottom
            20, 22, 21,
            20, 23, 22,
    };

    mesh.indices.clear();

    mesh.indices.setValues(
        0, mesh.indices.getAttribute(AttributeType::INDEX),
        36, (char*)&indices_array[0], sizeof(uint16_t));

    calculateMeshAABB(mesh);

    if (mesh.loaded)
        mesh.needReload = true;
}

void MeshSystem::createSphere(MeshComponent& mesh, float radius, unsigned int slices, unsigned int stacks){
    mesh.submeshes[0].primitiveType = PrimitiveType::TRIANGLES;
    mesh.numSubmeshes = 1;

    mesh.buffer.clear();
    mesh.buffer.addAttribute(AttributeType::POSITION, 3);
    mesh.buffer.addAttribute(AttributeType::TEXCOORD1, 2);
    mesh.buffer.addAttribute(AttributeType::NORMAL, 3);
    mesh.buffer.addAttribute(AttributeType::COLOR, 4);

    Attribute* attVertex = mesh.buffer.getAttribute(AttributeType::POSITION);
    Attribute* attTexcoord = mesh.buffer.getAttribute(AttributeType::TEXCOORD1);
    Attribute* attNormal = mesh.buffer.getAttribute(AttributeType::NORMAL);
    Attribute* attColor = mesh.buffer.getAttribute(AttributeType::COLOR);

    float x, y, z, xz;                              // vertex position
    float nx, ny, nz, lengthInv = 1.0f / radius;    // vertex normal
    float s, t;                                     // vertex texCoord

    float sectorStep = 2 * M_PI / slices;
    float stackStep = M_PI / stacks;
    float sectorAngle, stackAngle;

    for(int i = 0; i <= stacks; ++i){
        stackAngle = M_PI / 2 - i * stackStep;      // starting from pi/2 to -pi/2
        xz = radius * cosf(stackAngle);             // r * cos(u)
        y = radius * sinf(stackAngle);              // r * sin(u)

        // add (sectorCount+1) vertices per stack
        // the first and last vertices have same position and normal, but different tex coords
        for(int j = 0; j <= slices; ++j){
            sectorAngle = j * sectorStep;           // starting from 0 to 2pi

            // vertex position (x, y, z)
            x = xz * sinf(sectorAngle);             // r * cos(u) * sin(v)
            z = -xz * cosf(sectorAngle);            // -r * cos(u) * cos(v)
            mesh.buffer.addVector3(attVertex, Vector3(x, y, z));

            // normalized vertex normal (nx, ny, nz)
            nx = x * lengthInv;
            ny = y * lengthInv;
            nz = z * lengthInv;
            mesh.buffer.addVector3(attNormal, Vector3(nx, ny, nz));

            // Z+ orientation means the texture faces the positive Z direction
            s = 0.5f + atan2f(x, z) / (2.0f * M_PI);

            // Remove Y flip since circle now starts at Z-
            t = (float)i / stacks;

            mesh.buffer.addVector2(attTexcoord, Vector2(s, t));

            // vertex color (white)
            mesh.buffer.addVector4(attColor, Vector4(1.0f, 1.0f, 1.0f, 1.0f));
        }
    }

    // generate CCW index list of sphere triangles
    std::vector<uint16_t> indices;
    int k1, k2;
    for(int i = 0; i < stacks; ++i){
        k1 = i * (slices + 1);     // beginning of current stack
        k2 = k1 + slices + 1;      // beginning of next stack

        for(int j = 0; j < slices; ++j, ++k1, ++k2){
            // 2 triangles per sector excluding first and last stacks
            // k1 => k2 => k1+1
            if(i != 0){
                indices.push_back(k1);
                indices.push_back(k1 + 1);
                indices.push_back(k2);
            }

            // k1+1 => k2 => k2+1
            if(i != (stacks-1)){
                indices.push_back(k1 + 1);
                indices.push_back(k2 + 1);
                indices.push_back(k2);
            }
        }
    }

    mesh.indices.clear();

    mesh.indices.setValues(
        0, mesh.indices.getAttribute(AttributeType::INDEX),
        indices.size(), (char*)&indices[0], sizeof(uint16_t));

    calculateMeshAABB(mesh);

    if (mesh.loaded)
        mesh.needReload = true;
}

void MeshSystem::createCylinder(MeshComponent& mesh, float baseRadius, float topRadius, float height, unsigned int slices, unsigned int stacks){
    mesh.submeshes[0].primitiveType = PrimitiveType::TRIANGLES;
    mesh.numSubmeshes = 1;

    mesh.buffer.clear();
    mesh.buffer.addAttribute(AttributeType::POSITION, 3);
    mesh.buffer.addAttribute(AttributeType::TEXCOORD1, 2);
    mesh.buffer.addAttribute(AttributeType::NORMAL, 3);
    mesh.buffer.addAttribute(AttributeType::COLOR, 4);

    Attribute* attVertex = mesh.buffer.getAttribute(AttributeType::POSITION);
    Attribute* attTexcoord = mesh.buffer.getAttribute(AttributeType::TEXCOORD1);
    Attribute* attNormal = mesh.buffer.getAttribute(AttributeType::NORMAL);
    Attribute* attColor = mesh.buffer.getAttribute(AttributeType::COLOR);

    float x, y, z;                                  // vertex position
    float radius;                                   // radius for each stack

    std::vector<float> sideNormals = getCylinderSideNormals(baseRadius, topRadius, height, slices);
    std::vector<float> unitCircleVertices = buildUnitCircleVertices(slices);

    // put vertices of side cylinder to array by scaling unit circle
    for(int i = 0; i <= stacks; ++i){
        y = -(height * 0.5f) + (float)i / stacks * height;      // vertex position y
        radius = baseRadius + (float)i / stacks * (topRadius - baseRadius);     // lerp
        float t = 1.0f - (float)i / stacks;   // top-to-bottom

        for(int j = 0, k = 0; j <= slices; ++j, k += 3){
            x = unitCircleVertices[k];
            z = unitCircleVertices[k+2];
            mesh.buffer.addVector3(attVertex, Vector3(x * radius, y, z * radius));
            mesh.buffer.addVector3(attNormal, Vector3(sideNormals[k], sideNormals[k+1], sideNormals[k+2]));
            mesh.buffer.addVector2(attTexcoord, Vector2(1.0f - (float)j / slices, t));
            mesh.buffer.addVector4(attColor, Vector4(1.0f, 1.0f, 1.0f, 1.0f));
        }
    }

    // remember where the base.top vertices start
    unsigned int baseVertexIndex = mesh.buffer.getCount();

    // put vertices of base of cylinder
    y = -height * 0.5f;
    mesh.buffer.addVector3(attVertex, Vector3(0, y, 0));
    mesh.buffer.addVector3(attNormal, Vector3(0, -1, 0));
    mesh.buffer.addVector2(attTexcoord, Vector2(0.5f, 0.5f));
    mesh.buffer.addVector4(attColor, Vector4(1.0f, 1.0f, 1.0f, 1.0f));
    for(int i = 0, j = 0; i < slices; ++i, j += 3){
        x = unitCircleVertices[j];
        z = unitCircleVertices[j+2];
        mesh.buffer.addVector3(attVertex, Vector3(x * baseRadius, y, z * baseRadius));
        mesh.buffer.addVector3(attNormal, Vector3(0, -1, 0));
        mesh.buffer.addVector2(attTexcoord, Vector2(x * 0.5f + 0.5f, -z * 0.5f + 0.5f));
        mesh.buffer.addVector4(attColor, Vector4(1.0f, 1.0f, 1.0f, 1.0f));
    }

    // remember where the base vertices start
    unsigned int topVertexIndex = mesh.buffer.getCount();

    // put vertices of top of cylinder
    y = height * 0.5f;
    mesh.buffer.addVector3(attVertex, Vector3(0, y, 0));
    mesh.buffer.addVector3(attNormal, Vector3(0, 1, 0));
    mesh.buffer.addVector2(attTexcoord, Vector2(0.5f, 0.5f));
    mesh.buffer.addVector4(attColor, Vector4(1.0f, 1.0f, 1.0f, 1.0f));
    for(int i = 0, j = 0; i < slices; ++i, j += 3){
        x = unitCircleVertices[j];
        z = unitCircleVertices[j+2];
        mesh.buffer.addVector3(attVertex, Vector3(x * topRadius, y, z * topRadius));
        mesh.buffer.addVector3(attNormal, Vector3(0, 1, 0));
        mesh.buffer.addVector2(attTexcoord, Vector2(-x * 0.5f + 0.5f, -z * 0.5f + 0.5f));
        mesh.buffer.addVector4(attColor, Vector4(1.0f, 1.0f, 1.0f, 1.0f));
    }

    std::vector<uint16_t> indices;

    // put indices for sides
    unsigned int k1, k2;
    for(int i = 0; i < stacks; ++i){
        k1 = i * (slices + 1);     // bebinning of current stack
        k2 = k1 + slices + 1;      // beginning of next stack

        for(int j = 0; j < slices; ++j, ++k1, ++k2){
            // 2 trianles per sector
            indices.push_back(k1);
            indices.push_back(k2);
            indices.push_back(k1 + 1);

            indices.push_back(k2);
            indices.push_back(k2 + 1);
            indices.push_back(k1 + 1);
        }
    }

    // put indices for base
    for(int i = 0, k = baseVertexIndex + 1; i < slices; ++i, ++k){
        if(i < (slices - 1)){
            indices.push_back(baseVertexIndex);
            indices.push_back(k);
            indices.push_back(k + 1);
        }else{    // last triangle
            indices.push_back(baseVertexIndex);
            indices.push_back(k);
            indices.push_back(baseVertexIndex + 1);
        }
    }

    for(int i = 0, k = topVertexIndex + 1; i < slices; ++i, ++k)
    {
        if(i < (slices - 1)){
            indices.push_back(topVertexIndex);
            indices.push_back(k + 1);
            indices.push_back(k);
        }else{
            indices.push_back(topVertexIndex);
            indices.push_back(topVertexIndex + 1);
            indices.push_back(k);
        }
    }

    mesh.indices.clear();

    mesh.indices.setValues(
        0, mesh.indices.getAttribute(AttributeType::INDEX),
        indices.size(), (char*)&indices[0], sizeof(uint16_t));

    calculateMeshAABB(mesh);

    if (mesh.loaded)
        mesh.needReload = true;
}

void MeshSystem::createCapsule(MeshComponent& mesh, float baseRadius, float topRadius, float height, unsigned int slices, unsigned int stacks){
    mesh.submeshes[0].primitiveType = PrimitiveType::TRIANGLES;
    mesh.numSubmeshes = 1;

    mesh.buffer.clear();
    mesh.buffer.addAttribute(AttributeType::POSITION, 3);
    mesh.buffer.addAttribute(AttributeType::TEXCOORD1, 2);
    mesh.buffer.addAttribute(AttributeType::NORMAL, 3);
    mesh.buffer.addAttribute(AttributeType::COLOR, 4);

    Attribute* attVertex = mesh.buffer.getAttribute(AttributeType::POSITION);
    Attribute* attTexcoord = mesh.buffer.getAttribute(AttributeType::TEXCOORD1);
    Attribute* attNormal = mesh.buffer.getAttribute(AttributeType::NORMAL);
    Attribute* attColor = mesh.buffer.getAttribute(AttributeType::COLOR);

    float stackHeight = height / stacks;
    float stackAngle = 2 * M_PI / slices;

    // Top Hemisphere
    for (int i = 0; i <= stacks / 2; ++i) {
        float theta = i * M_PI / stacks;
        float y = topRadius * cos(theta);
        float r = topRadius * sin(theta);
        for (int j = 0; j <= slices; ++j) {
            float phi = j * stackAngle;
            float x = r * sin(phi);
            float z = -r * cos(phi);
            float s = (float)j / slices;
            float t = (float)(stacks / 2 - i) / (stacks / 2);

            mesh.buffer.addVector3(attVertex, Vector3(x, y + height / 2, z));
            mesh.buffer.addVector3(attNormal, Vector3(x / topRadius, y / topRadius, z / topRadius));
            mesh.buffer.addVector2(attTexcoord, Vector2(s, t));
            mesh.buffer.addVector4(attColor, Vector4(1.0f, 1.0f, 1.0f, 1.0f));
        }
    }

    // Bottom Hemisphere
    for (int i = stacks / 2; i <= stacks; ++i) {
        float theta = i * M_PI / stacks;
        float y = baseRadius * cos(theta);
        float r = baseRadius * sin(theta);
        for (int j = 0; j <= slices; ++j) {
            float phi = j * stackAngle;
            float x = r * sin(phi);
            float z = -r * cos(phi);
            float s = (float)j / slices;
            float t = (float)(stacks - i) / (stacks / 2);

            mesh.buffer.addVector3(attVertex, Vector3(x, y - height / 2, z));
            mesh.buffer.addVector3(attNormal, Vector3(x / baseRadius, y / baseRadius, z / baseRadius));
            mesh.buffer.addVector2(attTexcoord, Vector2(s, t));
            mesh.buffer.addVector4(attColor, Vector4(1.0f, 1.0f, 1.0f, 1.0f));
        }
    }

    std::vector<uint16_t> indices;

    for (int i = 0; i < (stacks + 1); ++i) {
        for (int j = 0; j < (slices + 1); ++j) {
            int first = (i * (slices + 1)) + j;
            int second = first + slices + 1;

            indices.push_back(first);
            indices.push_back(first + 1);
            indices.push_back(second);

            indices.push_back(second);
            indices.push_back(first + 1);
            indices.push_back(second + 1);
        }
    }

    mesh.indices.clear();

    mesh.indices.setValues(
        0, mesh.indices.getAttribute(AttributeType::INDEX),
        indices.size(), (char*)&indices[0], sizeof(uint16_t));

    calculateMeshAABB(mesh);

    if (mesh.loaded)
        mesh.needReload = true;
}

void MeshSystem::createTorus(MeshComponent& mesh, float radius, float ringRadius, unsigned int sides, unsigned int rings){
    mesh.submeshes[0].primitiveType = PrimitiveType::TRIANGLES;
    mesh.numSubmeshes = 1;

    mesh.buffer.clear();
    mesh.buffer.addAttribute(AttributeType::POSITION, 3);
    mesh.buffer.addAttribute(AttributeType::TEXCOORD1, 2);
    mesh.buffer.addAttribute(AttributeType::NORMAL, 3);
    mesh.buffer.addAttribute(AttributeType::COLOR, 4);

    Attribute* attVertex = mesh.buffer.getAttribute(AttributeType::POSITION);
    Attribute* attTexcoord = mesh.buffer.getAttribute(AttributeType::TEXCOORD1);
    Attribute* attNormal = mesh.buffer.getAttribute(AttributeType::NORMAL);
    Attribute* attColor = mesh.buffer.getAttribute(AttributeType::COLOR);

    const float two_pi = 2.0f * M_PI;
    const float dv = 1.0f / sides;
    const float du = 1.0f / rings;

    // generate vertices
    for (uint32_t side = 0; side <= sides; side++) {
        const float phi = (side * two_pi) / sides;
        const float sin_phi = sinf(phi);
        const float cos_phi = cosf(phi);
        for (uint32_t ring = 0; ring <= rings; ring++) {
            const float theta = (ring * two_pi) / rings;
            const float sin_theta = sinf(theta);
            const float cos_theta = cosf(theta);

            // torus surface position
            const float spx = sin_theta * (radius - (ringRadius * cos_phi));
            const float spy = sin_phi * ringRadius;
            const float spz = -cos_theta * (radius - (ringRadius * cos_phi));

            // torus position with ring-radius zero (for normal computation)
            const float ipx = sin_theta * radius;
            const float ipy = 0.0f;
            const float ipz = -cos_theta * radius;

            mesh.buffer.addVector3(attVertex, Vector3(spx, spy, spz));
            mesh.buffer.addVector3(attNormal, Vector3(spx - ipx, spy - ipy, spz - ipz));
            mesh.buffer.addVector2(attTexcoord, Vector2(ring * du, side * dv));
            mesh.buffer.addVector4(attColor, Vector4(1.0f, 1.0f, 1.0f, 1.0f));
        }
    }

    // generate indices
    std::vector<uint16_t> indices;
    for (uint16_t side = 0; side < sides; side++) {
        const uint16_t row_a = side * (rings + 1);
        const uint16_t row_b = row_a + rings + 1;
        for (uint16_t ring = 0; ring < rings; ring++) {
            indices.push_back(row_a + ring);
            indices.push_back(row_a + ring + 1);
            indices.push_back(row_b + ring + 1);

            indices.push_back(row_a + ring);
            indices.push_back(row_b + ring + 1);
            indices.push_back(row_b + ring);
        }
    }

    mesh.indices.clear();

    mesh.indices.setValues(
        0, mesh.indices.getAttribute(AttributeType::INDEX),
        indices.size(), (char*)&indices[0], sizeof(uint16_t));

    calculateMeshAABB(mesh);

    if (mesh.loaded)
        mesh.needReload = true;
}

// Shader variants read a fixed number of morph slots, so the ones past the last target
// repeat the first, which a zero weight cancels.
static void fillMorphSlots(Submesh& submesh, AttributeType first, int slots){
    auto firstAttribute = submesh.attributes.find(first);
    if (firstAttribute == submesh.attributes.end()){
        return;
    }
    for (int s = 1; s < slots; s++){
        submesh.attributes.emplace(static_cast<AttributeType>(static_cast<int>(first) + s), firstAttribute->second);
    }
}

ResourceLoadState MeshSystem::loadModel(Entity entity, const std::string filename, bool obj, bool asyncLoad, bool skipEntities, bool changeRootTransform){
    failedModelLoads.erase(filename); // an explicit load is a new attempt

    ModelComponent& model = scene->getComponent<ModelComponent>(entity);
    if (!asyncLoad || model.loadingFilename != filename){
        releaseModelLoad(model);
    }

    std::shared_ptr<AsyncModelLoadResult> asyncResult;
    if (asyncLoad){
        const ResourceLoadState state = requestModelFile(filename, obj, asyncResult);
        model.loadingFilename = (state == ResourceLoadState::Loading) ? filename : "";
        if (state != ResourceLoadState::Finished){
            return state;
        }
    }

    ResourceLoadingBudget::Scope budget;
    const bool built = obj ? buildOBJ(entity, filename, asyncResult) : buildGLTF(entity, filename, asyncResult, skipEntities, changeRootTransform);
    return built ? ResourceLoadState::Finished : ResourceLoadState::Failed;
}

bool MeshSystem::loadGLTF(Entity entity, const std::string filename, bool asyncLoad, bool skipEntities, bool changeRootTransform){
    return loadModel(entity, filename, false, asyncLoad, skipEntities, changeRootTransform) == ResourceLoadState::Finished;
}

bool MeshSystem::loadOBJ(Entity entity, const std::string filename, bool asyncLoad){
    return loadModel(entity, filename, true, asyncLoad, false, false) == ResourceLoadState::Finished;
}

bool MeshSystem::buildGLTF(Entity entity, const std::string& filename, const std::shared_ptr<AsyncModelLoadResult>& asyncResult, bool skipEntities, bool changeRootTransform){
    const std::string poolKey = getModelFilenameKey(filename);
    const bool asyncLoad = asyncResult != nullptr;

    ModelComponent& previous = scene->getComponent<ModelComponent>(entity);

    // Taken before anything is torn down, put back once every mesh is filled.
    const SubmeshOverrides submeshOverrides = collectSubmeshOverrides(entity, previous);
    const MeshSettingsByNode meshSettings = collectMeshSettings(entity, previous, filename);

    // A merged root owns all renderable geometry. Remove any generated mesh-node entities left
    // by the previously loaded hierarchy before taking MeshComponent references: destroying a
    // child mesh can compact its component array and invalidate an already captured root reference.
    if (previous.mergeStaticMeshes && !Engine::isAsyncThread() && !previous.meshNodesMapping.empty()) {
        clearMeshNodeMapping(previous);
    }

    ModelComponent& model = scene->getComponent<ModelComponent>(entity);
    Transform& transform = scene->getComponent<Transform>(entity);

    // A model with its geometry on node children has no mesh of its own
    if (MeshComponent* rootMesh = scene->findComponent<MeshComponent>(entity)) {
        scene->getSystem<RenderSystem>()->prepareMeshForDataReload(entity, *rootMesh);

        rootMesh->numExternalBuffers = 0;
        rootMesh->normAdjustJoint = 1.0f;
        rootMesh->normAdjustWeight = 1.0f;
    }
    // added again below when the loaded mesh is skinned
    if (!Engine::isAsyncThread() && scene->findComponent<SkinComponent>(entity)) {
        scene->removeComponent<SkinComponent>(entity);
    }

    destroyModel(model);

    model.filename = filename;

    uint64_t buildId = asyncLoad ? asyncResult->buildId : 0;

    std::string err;
    std::string warn;

    std::vector<std::string> loadedBuffers;

    bool res = false;

    if (asyncLoad){
        // Async loader already produced a parsed model; reuse it (and cache it).
        auto cached = ModelPool::getGLTF(poolKey);
        if (cached){
            model.gltfModel = cached; // textures already pooled by the original load
        }else{
            model.gltfModel = asyncResult->gltfModel;
            ModelPool::addGLTF(poolKey, model.gltfModel);
            // Publish the texture pixels the worker already copied, so loadGLTFTexture below hits
            // the pool's reuse path instead of doing the big memcpy on this (main) thread.
            for (auto& prebuilt : asyncResult->prebuiltTextures){
                if (prebuilt.second){
                    TextureDataPool::put(prebuilt.first, prebuilt.second);
                }
            }
        }
        res = true;
    }else{
        // Try cache before hitting disk.
        auto cached = ModelPool::getGLTF(poolKey);
        if (cached){
            model.gltfModel = cached;
            res = true;
        }else{
            model.gltfModel = std::make_shared<tinygltf::Model>();

            tinygltf::TinyGLTF loader;
            loader.SetFsCallbacks({&fileExists, &tinygltf::ExpandFilePath, &readWholeFile, &tinygltf::WriteWholeFile, &getFileSizeInBytes});
            loader.SetImageLoader(&keepGLTFImage, nullptr); // decoded in parallel below

            res = loadGLTFFile(loader, model.gltfModel.get(), &err, &warn, filename);

            if (!warn.empty()) {
                Log::warn("Loading GLTF model (%s): %s", filename.c_str(), warn.c_str());
            }

            if (!err.empty()) {
                Log::error("Can't load GLTF model (%s): %s", filename.c_str(), err.c_str());
                return false;
            }

            if (!res) {
                Log::verbose("Failed to load glTF: %s", filename.c_str());
                return false;
            }

            const int maxImageDim = g_imageDecodeMaxDimension;
            decodeGLTFImagesParallel(*model.gltfModel, maxImageDim);

            // Only cache full-resolution parses. A downscaled preview decode must not be reused
            // as the full-resolution model in the user's scene.
            if (maxImageDim == 0) {
                ModelPool::addGLTF(poolKey, model.gltfModel);
            }
        }
    }

    // Build parent map and collect all nodes that own a mesh primitive.
    int meshNode    = -1; // first skinned mesh node — used for skeleton lookup
    std::vector<int> meshNodes;
    std::map<int, int> nodesParent;

    for (size_t i = 0; i < model.gltfModel->nodes.size(); i++) {
        nodesParent[static_cast<int>(i)] = -1;
    }

    for (size_t i = 0; i < model.gltfModel->nodes.size(); i++) {
        const tinygltf::Node& node = model.gltfModel->nodes[i];

        if (node.mesh >= 0) {
            meshNodes.push_back(static_cast<int>(i));
            if (meshNode < 0 && node.skin >= 0) {
                meshNode = static_cast<int>(i);
            }
        }

        for (int child : node.children) {
            nodesParent[child] = static_cast<int>(i);
        }
    }

    if (meshNodes.empty()) {
        Log::error("GLTF model has no mesh nodes: %s", filename.c_str());
        if (asyncLoad) {
            ResourceProgress::failBuild(buildId);
        }
        return false;
    }

    // Models that need their glTF node hierarchy keep mesh nodes on child entities so animated
    // transform-only nodes and per-node placement survive save/load.
    bool anyNodeSkinned = false;
    for (int nodeIdx : meshNodes) {
        if (model.gltfModel->nodes[nodeIdx].skin >= 0) { anyNodeSkinned = true; break; }
    }
    const bool mergeMeshNodes = model.mergeStaticMeshes && meshNodes.size() > 1;
    if (mergeMeshNodes) {
        std::string reason;
        if (!canMergeStaticModel(model, &reason)) {
            Log::error("Cannot merge static GLTF model (%s): %s", filename.c_str(), reason.c_str());
            if (asyncLoad) {
                ResourceProgress::failBuild(buildId);
            }
            return false;
        }
    }
    // Building child entities mutates the ECS, so off-thread previews keep the flat path.
    const bool canUseChildEntities = !mergeMeshNodes && !Engine::isAsyncThread();
    const bool useNodeHierarchy = canUseChildEntities &&
        (!model.nodesIdMapping.empty() || (!skipEntities &&
            (!model.gltfModel->animations.empty() || model.gltfModel->skins.size() > 1)));
    const bool useChildEntities = canUseChildEntities &&
        (meshNodes.size() > 1 || useNodeHierarchy);

    // Off-thread previews cannot safely build child/skeleton entities, so bake glTF node globals into
    // a flat static mesh instead. Skinned nodes are baked too, but a skinned mesh node's own transform
    // is ignored (the skeleton drives it): they bake with the skin root's default-pose matrix instead
    // (joint global * inverse bind, identity for a consistent export). Non-skinned nodes bake their own
    // global transform. (Async is always the flatten path, so useChildEntities is already false here.)
    bool bakingFlatten = (Engine::isAsyncThread() && (meshNodes.size() > 1 || anyNodeSkinned))
        || mergeMeshNodes;

    if (meshNode < 0) {
        meshNode = meshNodes[0];
    }

    const int transformNode = getGLTFTransformNode(model);

    Matrix4 matrix = getGLTFMeshGlobalMatrix(transformNode, model, nodesParent);

    // Transform between the scene root and a lone mesh node, which the entity transform misses
    Matrix4 meshOffset;
    if (!useChildEntities && !bakingFlatten && !anyNodeSkinned &&
            canBakeGLTFMesh(model, model.gltfModel->nodes[meshNodes[0]].mesh)) {
        int node = meshNodes[0];
        while (node >= 0 && node != transformNode) {
            meshOffset = getGLTFNodeMatrix(node, model) * meshOffset;
            node = nodesParent[node];
        }
        if (node < 0) {
            meshOffset = matrix.inverse() * meshOffset; // mesh is under another scene root
        }
    }
    const bool bakeMeshOffset = (meshOffset != Matrix4());

    // Child hierarchies carry glTF transforms themselves. The legacy multi-node skin path keeps
    // skinned children at identity, so it still needs the scene-root transform on the model.
    if (changeRootTransform && (!useChildEntities || (anyNodeSkinned && !useNodeHierarchy)) &&
            !bakingFlatten) {
        bool hasDefaultPosition = (transform.position == Vector3::ZERO);
        bool hasDefaultRotation = (transform.rotation == Quaternion::IDENTITY);
        bool hasDefaultScale    = (transform.scale    == Vector3::UNIT_SCALE);

        Vector3    newPosition;
        Vector3    newScale;
        Quaternion newRotation;
        matrix.decompose(newPosition, newScale, newRotation);

        if (hasDefaultPosition) transform.position = newPosition;
        if (hasDefaultRotation) transform.rotation = newRotation;
        if (hasDefaultScale)    transform.scale    = newScale;
        transform.needUpdate = true;
    }

    if (asyncLoad) {
        ResourceProgress::updateProgress(buildId, 0.4f); // Transform processing done
    }

    // Count total primitives to detect empty models early.
    unsigned int totalSubmeshes = 0;
    for (int nodeIdx : meshNodes) {
        int gltfMeshIndex = model.gltfModel->nodes[nodeIdx].mesh;
        if (isValidGLTFIndex(gltfMeshIndex, model.gltfModel->meshes)) {
            totalSubmeshes += static_cast<unsigned int>(model.gltfModel->meshes[gltfMeshIndex].primitives.size());
        }
    }

    if (totalSubmeshes == 0) {
        Log::error("GLTF model has no mesh primitives: %s", filename.c_str());
        if (asyncLoad) {
            ResourceProgress::failBuild(buildId);
        }
        return false;
    }

    model.morphNameMapping.clear();

    // Made by this load rather than reused
    std::vector<Entity> createdMeshes;
    if (useChildEntities) {
        // Each node becomes its own child mesh, so the model keeps no mesh of its own
        if (scene->findComponent<MeshComponent>(entity)) {
            scene->removeComponent<MeshComponent>(entity);
        }
    } else {
        if (!scene->findComponent<MeshComponent>(entity)) {
            scene->addComponent<MeshComponent>(entity);
            createdMeshes.push_back(entity);
        }
        MeshComponent& mesh = scene->getComponent<MeshComponent>(entity);

        mesh.cullingMode = CullingMode::BACK;
        mesh.windingOrder = ((matrix * meshOffset).determinant() < 0.0) ? WindingOrder::CW : WindingOrder::CCW;

        // Flatten path: every node's primitives accumulate into the single root MeshComponent, so its
        // submesh array is sized for the total up-front and the buffer dedup/reserve happens once.
        mesh.numSubmeshes = totalSubmeshes;
        if (!mesh.submeshes.validIndex(static_cast<int>(totalSubmeshes) - 1)) {
            Log::error("Model %s has more submeshes than the maximum allowed (%i)", filename.c_str(), mesh.submeshes.size());
            mesh.numSubmeshes = static_cast<unsigned int>(mesh.submeshes.size());
        }
        loadedBuffers.clear();
        if (model.gltfModel) {
            // One synthetic view per primitive for byte-index expansion, one for a VEC3 COLOR_0, up to
            // three more (position, normal, tangent) when baking node transforms, and up to eight sparse
            // morph attributes. Reserve so appends never invalidate non-owning external-buffer pointers.
            const size_t synthPerSubmesh = ((bakingFlatten || bakeMeshOffset) ? 5 : 2) + MAX_MORPHTARGETS;
            model.gltfModel->buffers.reserve(model.gltfModel->buffers.size() + mesh.numSubmeshes * synthPerSubmesh);
            model.gltfModel->bufferViews.reserve(model.gltfModel->bufferViews.size() + mesh.numSubmeshes * synthPerSubmesh);
        }
    }

    // A reload can hit a file whose nodes moved, so pair the entities by name before the
    // index-keyed lookups below send them to another node.
    if (skipEntities) {
        std::set<Entity> goneParts;
        for (const auto& node : model.meshNodesMapping) goneParts.insert(node.second);
        remapModelNodes(model, useChildEntities ? meshNodes : std::vector<int>());
        for (const auto& node : model.meshNodesMapping) goneParts.erase(node.second);
        // their geometry goes with the old file
        for (Entity part : goneParts) {
            MeshComponent* partMesh = scene->findComponent<MeshComponent>(part);
            if (partMesh && partMesh->numExternalBuffers > 0) {
                scene->getSystem<RenderSystem>()->prepareMeshForDataReload(part, *partMesh);
                partMesh->numExternalBuffers = 0;
            }
        }
    }

    if (useNodeHierarchy && !skipEntities) {
        model.nodesIdMapping.clear();
        model.bonesIdMapping.clear();
        model.bonesNameMapping.clear();
        model.meshNodesMapping.clear();
        model.emptyNodesMapping.clear();
        model.skeleton = NULL_ENTITY;
    }
    if (useNodeHierarchy && !buildGLTFNodeHierarchy(entity, model, nodesParent, createdMeshes)) {
        Log::error("Cannot create GLTF node hierarchy: %s", filename.c_str());
        if (asyncLoad)
            ResourceProgress::failBuild(buildId);
        return false;
    }

    unsigned int submeshIndex = 0; // continuous across nodes for the flatten path
    for (int nodeIdx : meshNodes) {
        int gltfMeshIndex = model.gltfModel->nodes[nodeIdx].mesh;
        if (!isValidGLTFIndex(gltfMeshIndex, model.gltfModel->meshes)) {
            continue;
        }

        tinygltf::Mesh& gltfmesh = model.gltfModel->meshes[gltfMeshIndex];

        // For the baked-flatten preview, precompute this node's world matrix (for positions) and its
        // normal matrix (inverse-transpose of the linear part) to bake into the vertices below.
        Matrix4 nodeBakeMatrix;
        Matrix3 nodeBakeNormalMatrix;
        if (bakingFlatten) {
            // Skinned nodes follow the skin root's default pose (a thumbnail approximation when
            // inverse binds are omitted); rigid nodes their own global transform.
            const int bakeSkin = model.gltfModel->nodes[nodeIdx].skin;
            if (isValidGLTFIndex(bakeSkin, model.gltfModel->skins) && !model.gltfModel->skins[bakeSkin].joints.empty()) {
                nodeBakeMatrix = getGLTFMeshGlobalMatrix(model.gltfModel->skins[bakeSkin].joints[0], model, nodesParent) *
                    getGLTFInverseBindMatrix(model, bakeSkin, 0);
            } else {
                nodeBakeMatrix = getGLTFMeshGlobalMatrix(nodeIdx, model, nodesParent);
            }
            nodeBakeNormalMatrix = nodeBakeMatrix.linear().inverse(1e-6f).transpose();
        } else if (bakeMeshOffset) {
            nodeBakeMatrix = meshOffset;
            nodeBakeNormalMatrix = nodeBakeMatrix.linear().inverse(1e-6f).transpose();
        }

        // Load into the root on the flat path, or the node's child mesh on the hierarchy path.
        Entity meshEntity = entity;
        if (useChildEntities) {
            meshEntity = NULL_ENTITY;
            auto existing = model.meshNodesMapping.find(nodeIdx);
            // A saved mapping outlives the entities it names: the ids of a scene rebuilt
            // from the factories are gone, and that is not an error to log
            if (existing != model.meshNodesMapping.end() &&
                    scene->findComponent<MeshComponent>(existing->second)) {
                meshEntity = existing->second; // reuse deserialized child (skipEntities reload)
            }
            if (meshEntity == NULL_ENTITY) {
                meshEntity = scene->createEntity();
                if (meshEntity == NULL_ENTITY) {
                    continue;
                }
                scene->addComponent<Transform>(meshEntity);
                scene->addComponent<MeshComponent>(meshEntity);
                createdMeshes.push_back(meshEntity);

                const std::string& nodeName = model.gltfModel->nodes[nodeIdx].name;
                scene->setEntityName(meshEntity, nodeName.empty() ? ("MeshNode " + std::to_string(nodeIdx)) : nodeName);

                Transform& childTransform = scene->getComponent<Transform>(meshEntity);
                if (model.gltfModel->nodes[nodeIdx].skin >= 0) {
                    // Skinned nodes ignore their own transform (glTF spec): the skeleton drives the
                    // vertices in the model's space, so the child stays at identity under the root.
                    // Its SkinComponent is filled from the shared skeleton at render time.
                    childTransform.position = Vector3::ZERO;
                    childTransform.rotation = Quaternion::IDENTITY;
                    childTransform.scale    = Vector3::UNIT_SCALE;
                } else {
                    // Flat under the root: the child carries its full gltf-space global matrix as its
                    // local transform, so root.world * childGlobal reproduces the node's placement.
                    Matrix4 nodeGlobal = getGLTFMeshGlobalMatrix(nodeIdx, model, nodesParent);
                    nodeGlobal.decompose(childTransform.position, childTransform.scale, childTransform.rotation);
                }

                scene->addEntityChild(entity, meshEntity, false);
                model.meshNodesMapping[nodeIdx] = meshEntity;
            }

            // Refresh the world matrix (also on reuse from a reopened scene) so the child doesn't
            // render at a stale transform until it is moved.
            scene->getComponent<Transform>(meshEntity).needUpdate = true;
        }

        MeshComponent& mesh = scene->getComponent<MeshComponent>(meshEntity);
        const int nodeSkinIndex = model.gltfModel->nodes[nodeIdx].skin;
        const tinygltf::Skin* nodeSkin = isValidGLTFIndex(nodeSkinIndex, model.gltfModel->skins)
            ? &model.gltfModel->skins[nodeSkinIndex] : nullptr;

        // Per-node fresh setup for the child path only. The flatten path keeps the root mesh's state
        // set once before the loop so all nodes accumulate (a continuous submeshIndex, shared buffers).
        if (useChildEntities) {
            loadedBuffers.clear(); // dedup is per child MeshComponent
            submeshIndex = 0;      // each child mesh starts at submesh 0

            mesh.numExternalBuffers = 0;
            mesh.normAdjustJoint = 1.0f;
            mesh.normAdjustWeight = 1.0f;
            if (scene->findComponent<SkinComponent>(meshEntity)) {
                scene->removeComponent<SkinComponent>(meshEntity);
            }

            mesh.numSubmeshes = static_cast<unsigned int>(gltfmesh.primitives.size());
            if (mesh.numSubmeshes > 0 && !mesh.submeshes.validIndex(static_cast<int>(mesh.numSubmeshes) - 1)) {
                Log::error("Model %s has more submeshes than the maximum allowed (%i)", filename.c_str(), mesh.submeshes.size());
                mesh.numSubmeshes = static_cast<unsigned int>(mesh.submeshes.size());
            }

            mesh.cullingMode = CullingMode::BACK;
            // Legacy skinned children stay at identity; hierarchy children use their node transform.
            double windingDet = nodeSkin && !useNodeHierarchy
                ? matrix.determinant()
                : getGLTFMeshGlobalMatrix(nodeIdx, model, nodesParent).determinant();
            mesh.windingOrder = (windingDet < 0.0) ? WindingOrder::CW : WindingOrder::CCW;

            // Reserve one synthetic byte-index view, one for a VEC3 COLOR_0, plus up to eight supported
            // sparse morph views per primitive so appends never invalidate non-owning buffer pointers.
            if (model.gltfModel) {
                const size_t synthPerSubmesh = 2 + MAX_MORPHTARGETS;
                model.gltfModel->buffers.reserve(model.gltfModel->buffers.size() + mesh.numSubmeshes * synthPerSubmesh);
                model.gltfModel->bufferViews.reserve(model.gltfModel->bufferViews.size() + mesh.numSubmeshes * synthPerSubmesh);
            }
        }

        if (!bakingFlatten && nodeSkin && !nodeSkin->joints.empty()){
            if (!scene->findComponent<SkinComponent>(meshEntity)) {
                scene->addComponent<SkinComponent>(meshEntity);
            }
            SkinComponent& skin = scene->getComponent<SkinComponent>(meshEntity);
            const int lastBone = static_cast<int>(nodeSkin->joints.size()) - 1;
            if (!skin.bonesMatrix.validIndex(lastBone)){
                Log::error("Model %s has more bones than the maximum allowed (%zu)",
                    filename.c_str(), skin.bonesMatrix.size());
                if (asyncLoad) {
                    ResourceProgress::failBuild(buildId);
                }
                return false;
            }
            skin.bonesMatrix[lastBone].identity();
            // nodes merged into one mesh share its palette
            skin.numBones = std::max(skin.numBones, static_cast<unsigned int>(lastBone + 1));
        }

        for (size_t p = 0; p < gltfmesh.primitives.size(); p++) {
            if (submeshIndex >= mesh.numSubmeshes) {
                break;
            }

            // Claim this slot now so any early-continue still advances the index correctly.
            const unsigned int i = submeshIndex++;

            if (asyncLoad) {
                float submeshProgress = 0.4f + (0.4f * (float(i) / float(mesh.numSubmeshes)));
                ResourceProgress::updateProgress(buildId, submeshProgress);
            }

            mesh.submeshes[i].attributes.clear();
            mesh.submeshes[i].normAdjustJoint = 1.0f;
            mesh.submeshes[i].normAdjustWeight = 1.0f;
            mesh.submeshes[i].hasSkinningNormalization = false;
            mesh.submeshes[i].primitiveType = PrimitiveType::TRIANGLES;
            applyDefaultGLTFMaterial(mesh.submeshes[i].material);

            mesh.submeshes[i].overrideFields = 0; // the slot may carry an edit from a past load

            const tinygltf::Primitive& primitive = gltfmesh.primitives[p];

            if (!isValidGLTFIndex(primitive.indices, model.gltfModel->accessors)) {
                Log::error("GLTF primitive %u has no valid index accessor: %s", i, filename.c_str());
                continue;
            }

            const tinygltf::Accessor& indexAccessor = model.gltfModel->accessors[primitive.indices];
            if (!isValidGLTFIndex(indexAccessor.bufferView, model.gltfModel->bufferViews)) {
                Log::error("GLTF primitive %u has no valid index buffer view: %s", i, filename.c_str());
                continue;
            }

            const tinygltf::Material* mat = nullptr;
            if (primitive.material >= 0) {
                if (isValidGLTFIndex(primitive.material, model.gltfModel->materials)) {
                    mat = &model.gltfModel->materials[primitive.material];
                } else {
                    Log::warn("GLTF primitive %u has invalid material index %i. Using default material: %s", i, primitive.material, filename.c_str());
                }
            }

            AttributeDataType indexType;
            int indexBufferView = indexAccessor.bufferView;
            size_t indexByteOffset = indexAccessor.byteOffset;
            if (indexAccessor.componentType == TINYGLTF_COMPONENT_TYPE_UNSIGNED_SHORT) {
                indexType = AttributeDataType::UNSIGNED_SHORT;
            } else if (indexAccessor.componentType == TINYGLTF_COMPONENT_TYPE_UNSIGNED_INT) {
                indexType = AttributeDataType::UNSIGNED_INT;
            } else if (indexAccessor.componentType == TINYGLTF_COMPONENT_TYPE_UNSIGNED_BYTE) {
                // No 8-bit index format in the renderer: expand to 16-bit via a synthetic buffer view.
                indexBufferView = convertGLTFByteIndicesToShort(indexAccessor, model);
                if (!isValidGLTFIndex(indexBufferView, model.gltfModel->bufferViews)) {
                    Log::error("Failed to convert 8-bit indices for primitive %u: %s", i, filename.c_str());
                    continue;
                }
                indexType = AttributeDataType::UNSIGNED_SHORT;
                indexByteOffset = 0;
            } else {
                Log::error("Unknown index type %i", indexAccessor.componentType);
                continue;
            }

            if (mat) {
                // glTF texCoord selects the UV set per texture. Only two sets are
                // supported (a_texcoord1 / a_texcoord2); any higher index falls back
                // to the second set (clamped to 1).
                auto clampTexCoord = [](int texCoord) -> int { return (texCoord >= 1) ? 1 : 0; };

                if (!loadGLTFTexture(mat->pbrMetallicRoughness.baseColorTexture.index, model,
                        mesh.submeshes[i].material.baseColorTexture, filename + "|baseColorTexture"))
                    continue;
                mesh.submeshes[i].material.baseColorTexCoord = clampTexCoord(mat->pbrMetallicRoughness.baseColorTexture.texCoord);

                if (!loadGLTFTexture(mat->pbrMetallicRoughness.metallicRoughnessTexture.index, model,
                        mesh.submeshes[i].material.metallicRoughnessTexture, filename + "|metallicRoughnessTexture"))
                    continue;
                mesh.submeshes[i].material.metallicRoughnessTexCoord = clampTexCoord(mat->pbrMetallicRoughness.metallicRoughnessTexture.texCoord);

                if (!loadGLTFTexture(mat->occlusionTexture.index, model,
                        mesh.submeshes[i].material.occlusionTexture, filename + "|occlusionTexture"))
                    continue;
                mesh.submeshes[i].material.occlusionTexCoord = clampTexCoord(mat->occlusionTexture.texCoord);

                if (!loadGLTFTexture(mat->emissiveTexture.index, model,
                        mesh.submeshes[i].material.emissiveTexture, filename + "|emissiveTexture"))
                    continue;
                mesh.submeshes[i].material.emissiveTexCoord = clampTexCoord(mat->emissiveTexture.texCoord);

                if (!loadGLTFTexture(mat->normalTexture.index, model,
                        mesh.submeshes[i].material.normalTexture, filename + "|normalTexture"))
                    continue;
                mesh.submeshes[i].material.normalTexCoord = clampTexCoord(mat->normalTexture.texCoord);

                mesh.submeshes[i].material.baseColorFactor = Vector4(
                    mat->pbrMetallicRoughness.baseColorFactor[0],
                    mat->pbrMetallicRoughness.baseColorFactor[1],
                    mat->pbrMetallicRoughness.baseColorFactor[2],
                    mat->pbrMetallicRoughness.baseColorFactor[3]);

                mesh.submeshes[i].material.metallicFactor  = mat->pbrMetallicRoughness.metallicFactor;
                mesh.submeshes[i].material.roughnessFactor = mat->pbrMetallicRoughness.roughnessFactor;

                if (mat->alphaMode == "MASK") {
                    mesh.submeshes[i].material.alphaMode = MaterialAlphaMode::MASK;
                    mesh.submeshes[i].material.alphaCutoff = static_cast<float>(mat->alphaCutoff);
                } else if (mat->alphaMode == "BLEND") {
                    mesh.submeshes[i].material.alphaMode = MaterialAlphaMode::BLEND;
                } else {
                    mesh.submeshes[i].material.alphaMode = MaterialAlphaMode::ALPHA_OPAQUE;
                }

                mesh.submeshes[i].material.emissiveFactor = Vector3(
                    mat->emissiveFactor[0],
                    mat->emissiveFactor[1],
                    mat->emissiveFactor[2]);
                // brighter than 1 through KHR_materials_emissive_strength
                auto emissiveStrength = mat->extensions.find("KHR_materials_emissive_strength");
                if (emissiveStrength != mat->extensions.end() && emissiveStrength->second.Has("emissiveStrength") &&
                        emissiveStrength->second.Get("emissiveStrength").IsNumber()) {
                    mesh.submeshes[i].material.emissiveFactor *= (float)emissiveStrength->second.Get("emissiveStrength").GetNumberAsDouble();
                }
                // leaf backlighting is authored as a glTF extra, there is no core material slot for it
                if (mat->extras.IsObject() && mat->extras.Has("doriax_foliage_transmission")) {
                    const auto& value = mat->extras.Get("doriax_foliage_transmission");
                    if (value.IsNumber() && std::isfinite(value.GetNumberAsDouble()))
                        mesh.submeshes[i].material.foliageTransmission = std::clamp((float)value.GetNumberAsDouble(), 0.0f, 1.0f);
                }
            }

            // Alpha-masked glTF materials need the base-color alpha in the depth
            // pass as well, otherwise their invisible texels cast solid shadows.
            mesh.submeshes[i].textureShadow = mat && mat->alphaMode == "MASK";

            int indexStride = (indexType == AttributeDataType::UNSIGNED_SHORT) ? sizeof(uint16_t) : sizeof(uint32_t);

            mesh.submeshes[i].faceCulling = mat ? !mat->doubleSided : true;

            loadGLTFBuffer(indexBufferView, mesh, model, indexStride, loadedBuffers);
            addSubmeshAttribute(mesh.submeshes[i], getBufferName(indexBufferView, model),
                AttributeType::INDEX, 1, indexType, indexAccessor.count, indexByteOffset, false);

            for (auto& attrib : primitive.attributes) {
                if (!isValidGLTFIndex(attrib.second, model.gltfModel->accessors)) {
                    Log::warn("Invalid GLTF accessor index %i for attribute %s", attrib.second, attrib.first.c_str());
                    continue;
                }

                const tinygltf::Accessor& accessor = model.gltfModel->accessors[attrib.second];
                if (!isValidGLTFIndex(accessor.bufferView, model.gltfModel->bufferViews)) {
                    Log::warn("Invalid GLTF buffer view index %i for attribute %s", accessor.bufferView, attrib.first.c_str());
                    continue;
                }

                // Baked flatten: redirect position, normal, and tangent attributes to synthetic
                // buffers with the node's world transform baked in, so the flat mesh is laid out.
                int attrBufferView = accessor.bufferView;
                size_t attrByteOffset = accessor.byteOffset;
                int byteStride = accessor.ByteStride(model.gltfModel->bufferViews[accessor.bufferView]);
                if (bakingFlatten && (attrib.first == "JOINTS_0" || attrib.first == "WEIGHTS_0")) {
                    continue; // baked preview is static geometry; drop the skinning attributes
                }
                if ((bakingFlatten || bakeMeshOffset) && (attrib.first == "POSITION" || attrib.first == "NORMAL")) {
                    int baked = bakeGLTFTransformedAttribute(accessor, nodeBakeMatrix, nodeBakeNormalMatrix,
                                                             attrib.first == "NORMAL", model);
                    if (baked >= 0) {
                        attrBufferView = baked;
                        attrByteOffset = 0;
                        byteStride = static_cast<int>(3 * sizeof(float));
                    }
                }
                if ((bakingFlatten || bakeMeshOffset) && attrib.first == "TANGENT") {
                    int baked = bakeGLTFTransformedTangent(accessor, nodeBakeMatrix.linear(), model);
                    if (baked >= 0) {
                        attrBufferView = baked;
                        attrByteOffset = 0;
                        byteStride = static_cast<int>(4 * sizeof(float));
                    }
                }
                // glTF also allows VEC3 colors; only the normalized integer ones need a copy
                bool colorConvertedToVec4 = false;
                if (attrib.first == "COLOR_0" && accessor.type == TINYGLTF_TYPE_VEC3) {
                    int converted = convertGLTFColorToVec4(accessor, model);
                    if (converted >= 0) {
                        attrBufferView = converted;
                        attrByteOffset = 0;
                        byteStride = 4 * tinygltf::GetComponentSizeInBytes(static_cast<uint32_t>(accessor.componentType));
                        colorConvertedToVec4 = true;
                    }
                }
                const std::string bufferName = getBufferName(attrBufferView, model);

                loadGLTFBuffer(attrBufferView, mesh, model, byteStride, loadedBuffers);

                int elements = (accessor.type != TINYGLTF_TYPE_SCALAR) ? accessor.type : 1;

                AttributeDataType dataType;
                if (!getGLTFDataType(accessor.componentType, dataType)) {
                    Log::error("Unknown data type %i of %s", accessor.componentType, attrib.first.c_str());
                    continue;
                }
                if (dataType == AttributeDataType::UNSIGNED_INT) {
                    // no vertex format binds a 32-bit integer (indices take their own path)
                    Log::warn("Not supported unsigned int of: %s", attrib.first.c_str());
                    continue;
                }

                bool attributeNormalized = accessor.normalized;
                if (colorConvertedToVec4) {
                    elements = 4;
                }

                AttributeType attType;
                bool foundAttrs = false;
                if (attrib.first == "POSITION") {
                    mesh.vertexCount = accessor.count;
                    attType = AttributeType::POSITION;
                    foundAttrs = true;
                }
                if (attrib.first == "NORMAL") {
                    attType = AttributeType::NORMAL;
                    foundAttrs = true;
                }
                if (attrib.first == "TANGENT") {
                    attType = AttributeType::TANGENT;
                    foundAttrs = true;
                }
                if (attrib.first == "TEXCOORD_0") {
                    attType = AttributeType::TEXCOORD1;
                    foundAttrs = true;
                }
                if (attrib.first == "TEXCOORD_1") {
                    attType = AttributeType::TEXCOORD2;
                    foundAttrs = true;
                }
                if (attrib.first == "COLOR_0") {
                    if (elements == 4) {
                        attType = AttributeType::COLOR;
                        foundAttrs = true;
                        mesh.submeshes[i].hasVertexColor4 = true;
                    } else if (dataType == AttributeDataType::FLOAT) {
                        attType = AttributeType::COLOR;
                        foundAttrs = true;
                        mesh.submeshes[i].hasVertexColor3 = true;
                    } else {
                        Log::warn("Could not convert vector(3) of: %s", attrib.first.c_str());
                    }
                }

                if (attrib.first == "JOINTS_0") {
                    attType = AttributeType::BONEIDS;
                    foundAttrs = true;
                    mesh.submeshes[i].hasSkinningNormalization = true;
                    // Sokol has no non-normalized USHORT4 format — USHORT4N is always used,
                    // so the shader must expand the [0,1] value back to an integer index.
                    if (dataType == AttributeDataType::UNSIGNED_SHORT) {
                        mesh.normAdjustJoint = 65535.0;
                        mesh.submeshes[i].normAdjustJoint = 65535.0f;
                    } else if (dataType == AttributeDataType::UNSIGNED_BYTE) {
                        // `a_boneIds` is declared as vec4 in the shader, so use the normalized
                        // float path for byte joints as well and expand back in the shader.
                        mesh.normAdjustJoint = 255.0;
                        mesh.submeshes[i].normAdjustJoint = 255.0f;
                        attributeNormalized = true;
                    }
                }
                if (attrib.first == "WEIGHTS_0") {
                    attType = AttributeType::BONEWEIGHTS;
                    foundAttrs = true;
                    mesh.submeshes[i].hasSkinningNormalization = true;
                    if (accessor.normalized) {
                        if (dataType == AttributeDataType::BYTE)               mesh.submeshes[i].normAdjustWeight = 127.0f;
                        else if (dataType == AttributeDataType::UNSIGNED_BYTE) mesh.submeshes[i].normAdjustWeight = 255.0f;
                        else if (dataType == AttributeDataType::SHORT)         mesh.submeshes[i].normAdjustWeight = 32767.0f;
                        mesh.normAdjustWeight = mesh.submeshes[i].normAdjustWeight;
                    }
                    // Sokol always normalizes unsigned short
                    if (dataType == AttributeDataType::UNSIGNED_SHORT) {
                        mesh.normAdjustWeight = 65535.0;
                        mesh.submeshes[i].normAdjustWeight = 65535.0f;
                    }
                }

                if (foundAttrs) {
                    for (int b = 0; b < mesh.numExternalBuffers; b++) {
                        if (mesh.eBuffers[b].getName() == bufferName)
                            mesh.eBuffers[b].setRenderAttributes(false);
                    }
                    addSubmeshAttribute(mesh.submeshes[i], bufferName, attType, elements, dataType,
                        accessor.count, attrByteOffset, attributeNormalized);
                } else if (attrib.first.rfind("TEXCOORD_", 0) != 0) {
                    // only two UV sets are supported (TEXCOORD_0/_1); silently ignore
                    // any higher TEXCOORD_n the model may carry
                    Log::warn("Model attribute unused: %s", attrib.first.c_str());
                }
            }

            bool morphTargets = false;
            bool morphNormals  = false;
            bool morphTangents = false;
            int  morphIndex    = 0;

            for (auto& morphs : primitive.targets) {
                // Capacity must follow semantics in the prefix actually loaded. A later,
                // truncated target must not reduce the shader's attribute capacity.
                const int supportedMorphTargets = (morphNormals && morphTangents) ? 2
                                                : (morphNormals || morphTangents) ? 4
                                                : MAX_MORPHTARGETS;
                if (morphIndex >= supportedMorphTargets) {
                    break;
                }
                for (auto& attribMorph : morphs) {
                    morphTargets = true;

                    if (!isValidGLTFIndex(attribMorph.second, model.gltfModel->accessors)) {
                        Log::warn("Invalid GLTF accessor index %i for morph target %s", attribMorph.second, attribMorph.first.c_str());
                        continue;
                    }

                    tinygltf::Accessor& accessor = model.gltfModel->accessors[attribMorph.second];
                    if (accessor.sparse.isSparse && materializeGLTFSparseAccessor(accessor, *model.gltfModel) < 0) {
                        continue;
                    }
                    if (!isValidGLTFIndex(accessor.bufferView, model.gltfModel->bufferViews)) {
                        Log::warn("Invalid GLTF buffer view index %i for morph target %s", accessor.bufferView, attribMorph.first.c_str());
                        continue;
                    }

                    int byteStride = accessor.ByteStride(model.gltfModel->bufferViews[accessor.bufferView]);
                    const std::string bufferName = getBufferName(accessor.bufferView, model);

                    loadGLTFBuffer(accessor.bufferView, mesh, model, byteStride, loadedBuffers);

                    int elements = (accessor.type != TINYGLTF_TYPE_SCALAR) ? accessor.type : 1;

                    AttributeDataType dataType;
                    if (!getGLTFDataType(accessor.componentType, dataType)) {
                        Log::error("Unknown data type %i of morph target %s", accessor.componentType, attribMorph.first.c_str());
                        continue;
                    }

                    AttributeType attType;
                    bool foundMorph = false;

                    if (attribMorph.first == "POSITION") {
                        if      (morphIndex == 0) { attType = AttributeType::MORPHTARGET0; foundMorph = true; }
                        else if (morphIndex == 1) { attType = AttributeType::MORPHTARGET1; foundMorph = true; }
                        else if ((!morphNormals && morphTangents) || (morphNormals && !morphTangents)) {
                            if      (morphIndex == 2) { attType = AttributeType::MORPHTARGET2; foundMorph = true; }
                            else if (morphIndex == 3) { attType = AttributeType::MORPHTARGET3; foundMorph = true; }
                        } else if (!morphNormals && !morphTangents) {
                            if      (morphIndex == 2) { attType = AttributeType::MORPHTARGET2; foundMorph = true; }
                            else if (morphIndex == 3) { attType = AttributeType::MORPHTARGET3; foundMorph = true; }
                            else if (morphIndex == 4) { attType = AttributeType::MORPHTARGET4; foundMorph = true; }
                            else if (morphIndex == 5) { attType = AttributeType::MORPHTARGET5; foundMorph = true; }
                            else if (morphIndex == 6) { attType = AttributeType::MORPHTARGET6; foundMorph = true; }
                            else if (morphIndex == 7) { attType = AttributeType::MORPHTARGET7; foundMorph = true; }
                        }
                    }
                    if (attribMorph.first == "NORMAL") {
                        morphNormals = true;
                        if      (morphIndex == 0) { attType = AttributeType::MORPHNORMAL0; foundMorph = true; }
                        else if (morphIndex == 1) { attType = AttributeType::MORPHNORMAL1; foundMorph = true; }
                        if (!morphTangents) {
                            if      (morphIndex == 2) { attType = AttributeType::MORPHNORMAL2; foundMorph = true; }
                            else if (morphIndex == 3) { attType = AttributeType::MORPHNORMAL3; foundMorph = true; }
                        }
                    }
                    if (attribMorph.first == "TANGENT") {
                        morphTangents = true;
                        if      (morphIndex == 0) { attType = AttributeType::MORPHTANGENT0; foundMorph = true; }
                        else if (morphIndex == 1) { attType = AttributeType::MORPHTANGENT1; foundMorph = true; }
                    }

                    if (foundMorph) {
                        for (int b = 0; b < mesh.numExternalBuffers; b++) {
                            if (mesh.eBuffers[b].getName() == bufferName)
                                mesh.eBuffers[b].setRenderAttributes(false);
                        }
                        addSubmeshAttribute(mesh.submeshes[i], bufferName, attType, elements, dataType,
                            accessor.count, accessor.byteOffset, accessor.normalized);
                    }
                }
                morphIndex++;
            }

            if (morphTargets) {
                const int morphSlots = (morphNormals && morphTangents) ? 2 : (morphNormals || morphTangents) ? 4 : MAX_MORPHTARGETS;
                fillMorphSlots(mesh.submeshes[i], AttributeType::MORPHTARGET0, morphSlots);
                fillMorphSlots(mesh.submeshes[i], AttributeType::MORPHNORMAL0, morphSlots);
                fillMorphSlots(mesh.submeshes[i], AttributeType::MORPHTANGENT0, 2);
                // glTF weights default to 0
                for (int w = 0; w < MAX_MORPHTARGETS; w++) {
                    mesh.morphWeights[w] = (w < static_cast<int>(gltfmesh.weights.size())) ? static_cast<float>(gltfmesh.weights[w]) : 0.0f;
                }
                if (gltfmesh.extras.Has("targetNames") && gltfmesh.extras.Get("targetNames").IsArray()) {
                    for (int t = 0; t < gltfmesh.extras.Get("targetNames").Size(); t++) {
                        model.morphNameMapping[gltfmesh.extras.Get("targetNames").Get(t).Get<std::string>()] = t;
                    }
                }
            }
        }

        // Child meshes finalize here (per-node submesh count + reverse + AABB). The flatten path uses
        // a continuous submeshIndex across nodes and finalizes the root mesh once after the loop.
        if (useChildEntities) {
            mesh.numSubmeshes = submeshIndex; // reserved-but-skipped slots (invalid data) dropped
            reverseSubmeshes(mesh);
            calculateMeshAABB(mesh, scene->findComponent<SkinComponent>(meshEntity), model.gltfModel);
            mesh.needReload = true;
        }

    }

    if (!useChildEntities) {
        // Flatten path: submeshIndex accumulated every node's primitives into the root mesh.
        scene->getComponent<MeshComponent>(entity).numSubmeshes = submeshIndex;
    }

    if (asyncLoad) {
        ResourceProgress::updateProgress(buildId, 0.8f); // Submeshes processed
    }

    int skinIndex = -1;
    if (isValidGLTFIndex(meshNode, model.gltfModel->nodes)) {
        skinIndex = model.gltfModel->nodes[meshNode].skin;
    }
    int skeletonRoot = -1;

    if (skinIndex >= 0 && !useNodeHierarchy){
        if (!isValidGLTFIndex(skinIndex, model.gltfModel->skins)) {
            Log::warn("GLTF mesh node has invalid skin index %i: %s", skinIndex, filename.c_str());
            skinIndex = -1;
        }
    }

    if (skinIndex >= 0 && !useNodeHierarchy){
        tinygltf::Skin skin = model.gltfModel->skins[skinIndex];

        if (skin.skeleton >= 0 && isValidGLTFIndex(skin.skeleton, model.gltfModel->nodes)) {
            skeletonRoot = skin.skeleton;
        }else {
            //Find skeleton root
            for (int j = 0; j < skin.joints.size(); j++) {
                int nodeIndex = skin.joints[j];

                if (!isValidGLTFIndex(nodeIndex, model.gltfModel->nodes)) {
                    continue;
                }

                if (std::find(skin.joints.begin(), skin.joints.end(), nodesParent[nodeIndex]) == skin.joints.end())
                    skeletonRoot = nodeIndex;
            }
        }

        if (skeletonRoot >= 0) {
            // Creating the skeleton's bone entities mutates the ECS, which is only safe on the main
            // thread, so the off-thread thumbnail worker skips it (building bones off-thread desyncs
            // the BoneComponent ComponentArray maps and crashes when the preview scene is torn down).
            // without entities there are no bones, unless the model has its own to keep
            if (!Engine::isAsyncThread() && (!skipEntities || !model.bonesIdMapping.empty())) {
                if (!skipEntities) {
                    model.bonesNameMapping.clear();
                    model.bonesIdMapping.clear();
                }

                const bool keptSkeleton = model.bonesIdMapping.count(skeletonRoot) > 0;
                Entity skeleton = generateSketetalStructure(entity, model, skeletonRoot, skinIndex);

                if (!keptSkeleton) {
                    model.skeleton = skeleton;
                    if (skeleton != NULL_ENTITY) {
                        scene->addEntityChild(entity, skeleton, false);
                    }
                }
            }

            if (Engine::isAsyncThread()) {
                // Off-thread skinned previews are baked into static geometry above (skinning attributes
                // dropped), so there is no skeleton to pose and no SkinComponent. Just refresh the
                // transform so the preview gets framed.
                transform.needUpdate = true;
            } else if (model.skeleton != NULL_ENTITY) {
                // Repopulate the skin palettes before the first render frame. loadGLTF reset every palette
                // to identity above, so RenderSystem must recompute the skinning matrices: flag the
                // model transform (so its inverseDerivedTransform is refreshed) and every bone transform
                // for update. This also covers reopening a saved project (skipEntities), where the
                // skeleton already exists from the deserialized scene; without it the skinning is left
                // stale and the mesh renders invisible until it is moved or the game is played and stopped.
                scene->getComponent<Transform>(entity).needUpdate = true; // the bones moved it
                for (const auto& boneEntry : model.bonesIdMapping) {
                    Transform* boneTransform = scene->findComponent<Transform>(boneEntry.second);
                    if (boneTransform) {
                        boneTransform->needUpdate = true;
                    }
                }
            }
        }
    }

    // a load without entities makes none, unless the model has some to keep
    if (!Engine::isAsyncThread() && !useNodeHierarchy && (!skipEntities || hasModelParts(model)))
        buildGLTFEmptyNodes(entity, model);

    if (!Engine::isAsyncThread())
        buildGLTFSkinBindings(entity, model);

    // Animation tracks are also model-generated entities, so the off-thread thumbnail worker skips
    // building them for the same reason as the skeleton above (a static preview never plays them).
    if (!skipEntities && !Engine::isAsyncThread()) {
        model.animations.clear();
        model.animationTracksMapping.clear();
        createModelClips(entity, model);
    }

    // pending tracks take their keys and length from the file
    if (skipEntities && !Engine::isAsyncThread()) {
        // the first frame of a track is the one the import made
        std::unordered_map<Entity, ActionFrame*> frames;
        for (Entity anim : model.animations) {
            AnimationComponent* animcomp = scene->isEntityCreated(anim) ? scene->findComponent<AnimationComponent>(anim) : nullptr;
            for (size_t f = 0; animcomp && f < animcomp->actions.size(); f++) {
                frames.emplace(animcomp->actions[f].action, &animcomp->actions[f]);
            }
        }

        size_t missing = 0;
        for (auto& [source, track] : model.animationTracksMapping) {
            KeyframeTracksComponent* keyframe = scene->isEntityCreated(track.entity) ? scene->findComponent<KeyframeTracksComponent>(track.entity) : nullptr;
            if (!keyframe || !track.pending) {
                continue;
            }
            const auto& [animation, node, path] = source;
            ModelTrackKeys keys;
            if (!getModelTrackKeys(model, animation, node, path, keys)) {
                missing++;
                continue;
            }
            auto frame = frames.find(track.entity);
            if (frame != frames.end() && keyframe->times.empty()) {
                frame->second->duration = keys.keyframe.times.back();
            }
            setModelTrackKeys(track.entity, keys);
            track.pending = false;
        }
        if (missing > 0) {
            Log::warn("%zu animation tracks are no longer in %s, choose the file again to update its clips", missing, filename.c_str());
        }
    }

    if (asyncLoad) {
        ResourceProgress::updateProgress(buildId, 0.95f); // Animations processed
    }

/*
    //BEGIN DEBUG
    for (auto &gltfmesh : gltfModel->meshes) {
        Log::verbose("mesh : %s", gltfmesh.name.c_str());
        for (auto &primitive : gltfmesh.primitives) {
            const tinygltf::Accessor &indexAccessor = gltfModel->accessors[primitive.indices];

            Log::verbose("indexaccessor: count %i, type %i", indexAccessor.count,
                    indexAccessor.componentType);

            tinygltf::Material &mat = gltfModel->materials[primitive.material];
            for (auto &mats : mat.values) {
                Log::verbose("mat : %s", mats.first.c_str());
            }

            for (auto &image : gltfModel->images) {
                Log::verbose("image name : %s", image.uri.c_str());
                Log::verbose("  size : %i", image.image.size());
                Log::verbose("  w/h : %i/%i", image.width, image.height);
            }

            Log::verbose("indices : %i", primitive.indices);
            Log::verbose("mode     : %i", primitive.mode);

            for (auto &attrib : primitive.attributes) {
                Log::verbose("attribute : %s", attrib.first.c_str());
            }
        }
    }
    //END DEBUG
*/
    // Root-mesh finalization (flat path only). In the child-entity path each child mesh was
    // already finalized in the loop and the model has no mesh of its own.
    if (!useChildEntities) {
        MeshComponent& mesh = scene->getComponent<MeshComponent>(entity);

        reverseSubmeshes(mesh);

        // baked vertices are new in each instance
        const bool baked = bakingFlatten || bakeMeshOffset;
        calculateMeshAABB(mesh, scene->findComponent<SkinComponent>(entity), baked ? nullptr : model.gltfModel);

        if (mesh.loaded)
            mesh.needReload = true;
    }

    // Only here are all submesh counts final, which is what the run ordinals are read from.
    applySubmeshOverrides(submeshOverrides, entity, model);
    auto modelSettings = meshSettings.find({-1, ""});
    if (!skipEntities) {
        applyMeshSettings(meshSettings, entity, model);
    } else if (modelSettings != meshSettings.end()) {
        // The saved parts keep their own, the meshes made for missing ones take the model's
        for (Entity created : createdMeshes) {
            setMeshSettings(modelSettings->second, scene->getComponent<MeshComponent>(created));
        }
    }

    if (asyncLoad) {
        ResourceProgress::updateProgress(buildId, 1.0f); // Complete
        ResourceProgress::completeBuild(buildId);
    }

    model.loadedFilename = getModelFilenameKey(filename);
    model.loadedMergeStaticMeshes = model.mergeStaticMeshes;

    return true;
}

template<typename T>
int MeshSystem::findUniqueGLTFName(const std::vector<T>& values, const std::string& name){
    if (name.empty()) {
        return -1;
    }
    int found = -1;
    for (size_t i = 0; i < values.size(); i++) {
        if (values[i].name == name) {
            if (found >= 0) {
                return -1;
            }
            found = (int)i;
        }
    }

    return found;
}

static std::string getGLTFClipName(const tinygltf::Model& gltfModel, size_t index){
    const std::string& name = gltfModel.animations[index].name;
    return name.empty() ? "Animation " + std::to_string(index) : name;
}

MeshSystem::ModelTrackSources MeshSystem::getModelTrackSources(const ModelComponent& model){
    ModelTrackSources sources;
    for (size_t i = 0; model.gltfModel && i < model.gltfModel->animations.size(); i++) {
        const std::string clip = getGLTFClipName(*model.gltfModel, i);
        sources.insert({clip, "", ""});
        for (const tinygltf::AnimationChannel& channel : model.gltfModel->animations[i].channels) {
            sources.insert({clip, getModelNodeName(model, channel.target_node), channel.target_path});
        }
    }

    return sources;
}

void MeshSystem::createModelClips(Entity entity, ModelComponent& model, const ModelTrackSources& known){
    if (!model.gltfModel) {
        return;
    }

    for (size_t i = 0; i < model.gltfModel->animations.size(); i++) {
        const tinygltf::Animation &animation = model.gltfModel->animations[i];
        const std::string animName = getGLTFClipName(*model.gltfModel, i);
        // a clip is found by name, so only a unique one is mapped
        const bool mapped = findUniqueGLTFName(model.gltfModel->animations, animation.name) == (int)i;
        const bool knownClip = known.count({animName, "", ""}) > 0;

        Entity anim = NULL_ENTITY;
        if (knownClip) {
            anim = mapped ? findModelClip(model, animName) : NULL_ENTITY;
        } else {
            anim = scene->createEntity();
        }
        if (anim == NULL_ENTITY) {
            continue;
        }
        if (!knownClip) {
            scene->addComponent<ActionComponent>(anim);
            scene->addComponent<AnimationComponent>(anim);
            scene->getComponent<AnimationComponent>(anim).ownedActions = model.ownsParts;
            scene->setEntityName(anim, animName);
            model.animations.push_back(anim);
        }

        for (size_t j = 0; j < animation.channels.size(); j++) {

            const tinygltf::AnimationChannel &channel = animation.channels[j];
            const std::string nodeName = getModelNodeName(model, channel.target_node);
            const bool mappedNode = mapped && findUniqueGLTFName(model.gltfModel->nodes, nodeName) == channel.target_node;

            if (knownClip && (!mappedNode || known.count({animName, nodeName, channel.target_path}))) {
                continue;
            }
            // of a channel that the file lost and has again
            auto kept = model.animationTracksMapping.find({animation.name, nodeName, channel.target_path});
            if (knownClip && kept != model.animationTracksMapping.end() && scene->isEntityCreated(kept->second.entity)) {
                continue;
            }

            ModelTrackKeys keys;
            if (!getGLTFChannelKeys(model, (int)i, (int)j, keys)) {
                continue;
            }

            float duration = keys.keyframe.times.back();

            Entity track;

            track = scene->createEntity();
            if (track == NULL_ENTITY) {
                continue;
            }

            scene->setEntityName(track, (nodeName.empty() ? animName : nodeName) + " " + channel.target_path);

            scene->addComponent<ActionComponent>(track);
            setModelTrackKeys(track, keys);

            ActionComponent& actiontrack = scene->getComponent<ActionComponent>(track);

            actiontrack.target = entity;
            for (const auto* mapping : {&model.nodesIdMapping, &model.bonesIdMapping, &model.meshNodesMapping, &model.emptyNodesMapping}) {
                auto targetNode = mapping->find(channel.target_node);
                if (targetNode != mapping->end()) {
                    actiontrack.target = targetNode->second;
                    break;
                }
            }
            scene->getComponent<AnimationComponent>(anim).actions.push_back({0, duration, track});
            if (mappedNode) {
                model.animationTracksMapping[{animation.name, nodeName, channel.target_path}] = {track, false};
            }
        }

        // need to get here because other actions were created
        ActionComponent& anim_actioncomp = scene->getComponent<ActionComponent>(anim);

        anim_actioncomp.target = entity;

    }
}

// By the tracks it still has, the user may have renamed it
Entity MeshSystem::findModelClip(const ModelComponent& model, const std::string& name) const{
    for (Entity clip : model.animations) {
        const AnimationComponent* animation = scene->findComponent<AnimationComponent>(clip);
        for (const auto& [source, track] : model.animationTracksMapping) {
            if (animation && std::get<0>(source) == name && std::any_of(animation->actions.begin(), animation->actions.end(),
                    [&track = track](const ActionFrame& frame) { return frame.action == track.entity; })) {
                return clip;
            }
        }
    }

    return NULL_ENTITY;
}

bool MeshSystem::getModelTrackKeys(const ModelComponent& model, const std::string& animation, const std::string& node, const std::string& path, ModelTrackKeys& keys){
    if (!model.gltfModel) {
        return false;
    }
    int animationIndex = findUniqueGLTFName(model.gltfModel->animations, animation);
    int nodeIndex = findUniqueGLTFName(model.gltfModel->nodes, node);
    if (animationIndex < 0 || nodeIndex < 0) {
        return false;
    }
    const std::vector<tinygltf::AnimationChannel>& channels = model.gltfModel->animations[animationIndex].channels;
    for (size_t c = 0; c < channels.size(); c++) {
        if (channels[c].target_node == nodeIndex && channels[c].target_path == path) {
            return getGLTFChannelKeys(model, animationIndex, (int)c, keys);
        }
    }

    return false;
}

bool MeshSystem::getGLTFChannelKeys(const ModelComponent& model, int animationIndex, int channelIndex, ModelTrackKeys& keys){
    keys = ModelTrackKeys();

    if (!model.gltfModel || !isValidGLTFIndex(animationIndex, model.gltfModel->animations)) {
        return false;
    }

    const tinygltf::Animation &animation = model.gltfModel->animations[animationIndex];
    if (!isValidGLTFIndex(channelIndex, animation.channels)) {
        return false;
    }

    const tinygltf::AnimationChannel &channel = animation.channels[channelIndex];
    if (!isValidGLTFIndex(channel.sampler, animation.samplers)) {
        Log::warn("Cannot load animation: %s, channel %i has invalid sampler", animation.name.c_str(), channelIndex);
        return false;
    }

    const tinygltf::AnimationSampler &sampler = animation.samplers[channel.sampler];

    if (!isValidGLTFIndex(sampler.input, model.gltfModel->accessors) ||
        !isValidGLTFIndex(sampler.output, model.gltfModel->accessors)) {
        Log::warn("Cannot load animation: %s, channel %i has invalid accessor", animation.name.c_str(), channelIndex);
        return false;
    }

    const tinygltf::Accessor& accessorIn = model.gltfModel->accessors[sampler.input];
    if (!isValidGLTFIndex(accessorIn.bufferView, model.gltfModel->bufferViews)) {
        Log::warn("Cannot load animation: %s, channel %i has invalid input buffer view", animation.name.c_str(), channelIndex);
        return false;
    }

    const tinygltf::BufferView& bufferViewIn = model.gltfModel->bufferViews[accessorIn.bufferView];

    const tinygltf::Accessor& accessorOut = model.gltfModel->accessors[sampler.output];
    if (!isValidGLTFIndex(accessorOut.bufferView, model.gltfModel->bufferViews)) {
        Log::warn("Cannot load animation: %s, channel %i has invalid output buffer view", animation.name.c_str(), channelIndex);
        return false;
    }

    const tinygltf::BufferView& bufferViewOut = model.gltfModel->bufferViews[accessorOut.bufferView];

    if (!isValidGLTFIndex(bufferViewIn.buffer, model.gltfModel->buffers) ||
        !isValidGLTFIndex(bufferViewOut.buffer, model.gltfModel->buffers) ||
        accessorIn.count == 0 || accessorOut.count == 0) {
        Log::warn("Cannot load animation: %s, channel %i has invalid buffer data", animation.name.c_str(), channelIndex);
        return false;
    }

    if (accessorOut.componentType != TINYGLTF_COMPONENT_TYPE_FLOAT) {
        Log::error("Cannot load animation: %s, channel %i: no float elements", animation.name.c_str(), channelIndex);
        return false;
    }

    // GLTF sampler interpolation (glTF 2.0): LINEAR (default), STEP or CUBICSPLINE
    bool step = (sampler.interpolation.compare("STEP") == 0);
    bool cubic = (sampler.interpolation.compare("CUBICSPLINE") == 0);
    if (!step && !cubic && !sampler.interpolation.empty() && sampler.interpolation.compare("LINEAR") != 0) {
        Log::warn("Animation: %s, channel %i has unknown interpolation \"%s\", assuming LINEAR",
                animation.name.c_str(), channelIndex, sampler.interpolation.c_str());
    }

    if (cubic && accessorIn.count < 2) {
        // spec: a CUBICSPLINE sampler must have at least 2 keyframes
        Log::warn("Cannot load animation: %s, channel %i: CUBICSPLINE needs at least 2 keyframes",
                animation.name.c_str(), channelIndex);
        return false;
    }

    // CUBICSPLINE stores an (in-tangent, value, out-tangent) triple per
    // keyframe, so its output accessor has 3x the input elements; weights
    // additionally pack one scalar per morph target into each element.
    size_t outPerKey = cubic ? 3 : 1;
    if (channel.target_path.compare("weights") == 0) {
        if (accessorOut.count % (accessorIn.count * outPerKey) != 0) {
            Log::warn("Cannot load animation: %s, channel %i has %zu output elements, not a multiple of %zu",
                    animation.name.c_str(), channelIndex, accessorOut.count, accessorIn.count * outPerKey);
            return false;
        }
    } else if (accessorOut.count != accessorIn.count * outPerKey) {
        Log::warn("Cannot load animation: %s, channel %i has %zu output elements, expected %zu",
                animation.name.c_str(), channelIndex, accessorOut.count, accessorIn.count * outPerKey);
        return false;
    }

    const std::vector<unsigned char>& inputData = model.gltfModel->buffers[bufferViewIn.buffer].data;
    const std::vector<unsigned char>& outputData = model.gltfModel->buffers[bufferViewOut.buffer].data;
    if (inputData.empty() || outputData.empty()) {
        Log::warn("Cannot load animation: %s, channel %i has empty buffer data", animation.name.c_str(), channelIndex);
        return false;
    }

    const float *timeValues = (const float *) (inputData.data() + bufferViewIn.byteOffset + accessorIn.byteOffset);
    const float *values = (const float *) (outputData.data() + bufferViewOut.byteOffset + accessorOut.byteOffset);

    keys.path = channel.target_path;
    keys.keyframe.times.assign(timeValues, timeValues + accessorIn.count);

    if (step && accessorIn.count > 1) {
        // GLTF STEP holds each key's value for its whole segment
        keys.keyframe.easings.assign(accessorIn.count - 1, EaseType::STEP);
    }

    // CUBICSPLINE element layout per keyframe: in-tangent, value, out-tangent
    if (keys.path == "translation") {
        for (int c = 0; c < accessorIn.count; c++) {
            const float* v = cubic ? &values[(9 * c) + 3] : &values[3 * c];
            keys.translate.values.push_back(Vector3(v[0], v[1], v[2]));
            if (cubic) {
                const float* a = &values[9 * c];
                const float* b = &values[(9 * c) + 6];
                keys.translate.inTangents.push_back(Vector3(a[0], a[1], a[2]));
                keys.translate.outTangents.push_back(Vector3(b[0], b[1], b[2]));
            }
        }
    } else if (keys.path == "rotation") {
        for (int c = 0; c < accessorIn.count; c++) {
            const float* v = cubic ? &values[(12 * c) + 4] : &values[4 * c];
            keys.rotate.values.push_back(Quaternion(v[3], v[0], v[1], v[2]));
            if (cubic) {
                const float* a = &values[12 * c];
                const float* b = &values[(12 * c) + 8];
                keys.rotate.inTangents.push_back(Quaternion(a[3], a[0], a[1], a[2]));
                keys.rotate.outTangents.push_back(Quaternion(b[3], b[0], b[1], b[2]));
            }
        }
    } else if (keys.path == "scale") {
        for (int c = 0; c < accessorIn.count; c++) {
            const float* v = cubic ? &values[(9 * c) + 3] : &values[3 * c];
            keys.scale.values.push_back(Vector3(v[0], v[1], v[2]));
            if (cubic) {
                const float* a = &values[9 * c];
                const float* b = &values[(9 * c) + 6];
                keys.scale.inTangents.push_back(Vector3(a[0], a[1], a[2]));
                keys.scale.outTangents.push_back(Vector3(b[0], b[1], b[2]));
            }
        }
    } else if (keys.path == "weights") {
        int morphNum = accessorOut.count / (accessorIn.count * outPerKey);
        for (int c = 0; c < accessorIn.count; c++) {
            // CUBICSPLINE weights group per keyframe: a1..an, v1..vn, b1..bn
            size_t base = (size_t)morphNum * outPerKey * c;
            size_t vOff = base + (cubic ? morphNum : 0);
            std::vector<float> weightsAc;
            for (int m = 0; m < morphNum; m++) {
                weightsAc.push_back(values[vOff + m]);
            }

            keys.morph.values.push_back(weightsAc);
            if (cubic) {
                std::vector<float> inTg;
                std::vector<float> outTg;
                for (int m = 0; m < morphNum; m++) {
                    inTg.push_back(values[base + m]);
                    outTg.push_back(values[base + (2 * morphNum) + m]);
                }
                keys.morph.inTangents.push_back(inTg);
                keys.morph.outTangents.push_back(outTg);
            }
        }
    } else {
        return false;
    }

    return true;
}

template<typename T>
static void setTrackComponent(Scene* scene, Entity track, T& tracks){
    if (T* existing = scene->findComponent<T>(track)) {
        if (existing->values.empty()) {
            *existing = std::move(tracks);
        }
    } else {
        scene->addComponent<T>(track, std::move(tracks));
    }
}

// fills what is still empty, a script may have set the rest
void MeshSystem::setModelTrackKeys(Entity track, ModelTrackKeys& keys){
    if (!scene->findComponent<KeyframeTracksComponent>(track)) {
        scene->addComponent<KeyframeTracksComponent>(track);
    }
    KeyframeTracksComponent& keyframe = scene->getComponent<KeyframeTracksComponent>(track);
    if (keyframe.times.empty()) {
        keyframe.times = std::move(keys.keyframe.times);
    }
    if (keyframe.easings.empty()) {
        keyframe.easings = std::move(keys.keyframe.easings);
    }

    if (keys.path == "translation") {
        setTrackComponent(scene, track, keys.translate);
    } else if (keys.path == "rotation") {
        setTrackComponent(scene, track, keys.rotate);
    } else if (keys.path == "scale") {
        setTrackComponent(scene, track, keys.scale);
    } else if (keys.path == "weights") {
        setTrackComponent(scene, track, keys.morph);
    }
}

void MeshSystem::clearModelTrackKeys(Entity track){
    if (KeyframeTracksComponent* keyframe = scene->findComponent<KeyframeTracksComponent>(track)) {
        keyframe->times.clear();
        keyframe->easings.clear();
    }
    if (auto* tracks = scene->findComponent<TranslateTracksComponent>(track)) tracks->values.clear();
    if (auto* tracks = scene->findComponent<RotateTracksComponent>(track)) tracks->values.clear();
    if (auto* tracks = scene->findComponent<ScaleTracksComponent>(track)) tracks->values.clear();
    if (auto* tracks = scene->findComponent<MorphTracksComponent>(track)) tracks->values.clear();
}

// An OBJ index is -1 when the face omits that attribute, and a corrupt file can point past the array
static bool objIndexInRange(int index, size_t elements, size_t arraySize){
    return index >= 0 && (elements * static_cast<size_t>(index) + elements) <= arraySize;
}

static Vector3 objFaceNormal(const tinyobj::attrib_t& attrib, const std::vector<tinyobj::index_t>& indices, size_t offset, size_t numVertices){
    if (numVertices < 3){
        return Vector3::ZERO;
    }

    Vector3 corner[3];
    for (size_t i = 0; i < 3; i++){
        const int vertexIndex = indices[offset + i].vertex_index;
        corner[i] = Vector3(attrib.vertices[3 * vertexIndex + 0], attrib.vertices[3 * vertexIndex + 1], attrib.vertices[3 * vertexIndex + 2]);
    }

    return (corner[1] - corner[0]).crossProduct(corner[2] - corner[0]).normalized();
}

bool MeshSystem::buildOBJ(Entity entity, const std::string& filename, const std::shared_ptr<AsyncModelLoadResult>& asyncResult){
    const std::string poolKey = getModelFilenameKey(filename);
    const bool asyncLoad = asyncResult != nullptr;

    // An OBJ always loads into the model's own mesh
    if (!scene->findComponent<MeshComponent>(entity)) {
        scene->addComponent<MeshComponent>(entity);
    }

    MeshComponent& mesh = scene->getComponent<MeshComponent>(entity);
    ModelComponent& model = scene->getComponent<ModelComponent>(entity);
    Transform& transform = scene->getComponent<Transform>(entity);

    // Taken before the submeshes are rewritten, put back once they are filled.
    const SubmeshOverrides submeshOverrides = collectSubmeshOverrides(entity, model);
    const MeshSettings meshSettings = getMeshSettings(mesh);

    scene->getSystem<RenderSystem>()->prepareMeshForDataReload(entity, mesh);

    destroyModel(model);

    model.filename = filename;

    uint64_t buildId = asyncLoad ? asyncResult->buildId : 0;

    mesh.submeshes[0].primitiveType = PrimitiveType::TRIANGLES;
    mesh.numSubmeshes = 1;

    std::string warn;
    std::string err;

    std::string baseDir = FileData::getBaseDir(filename);

    bool ret = false;

    if (asyncLoad){
        auto cached = ModelPool::getObj(poolKey);
        if (cached){
            model.objModel = cached;
        }else{
            model.objModel = asyncResult->objModel;
            ModelPool::addObj(poolKey, model.objModel);
        }
        ret = true;
    }else{
        auto cached = ModelPool::getObj(poolKey);
        if (cached){
            model.objModel = cached;
            ret = true;
        }else{
            model.objModel = std::make_shared<ObjModelData>();
            ret = loadOBJFile(filename, *model.objModel, warn, err);

            if (!warn.empty()) {
                Log::warn("Loading OBJ model (%s): %s", filename.c_str(), warn.c_str());
            }

            if (!err.empty()) {
                Log::error("Can't load OBJ model (%s): %s", filename.c_str(), err.c_str());
                return false;
            }

            if (!ret) {
                return false;
            }

            ModelPool::addObj(poolKey, model.objModel);
        }
    }

    tinyobj::attrib_t& attrib = model.objModel->attrib;
    std::vector<tinyobj::shape_t>& shapes = model.objModel->shapes;
    std::vector<tinyobj::material_t>& materials = model.objModel->materials;

    mesh.buffer.clear();
    mesh.buffer.addAttribute(AttributeType::POSITION, 3);
    mesh.buffer.addAttribute(AttributeType::TEXCOORD1, 2);
    mesh.buffer.addAttribute(AttributeType::NORMAL, 3);
    mesh.buffer.addAttribute(AttributeType::COLOR, 4);

    if (materials.size() > 0){
        mesh.numSubmeshes = materials.size();

    }

    if (mesh.numSubmeshes > 0 && !mesh.submeshes.validIndex(static_cast<int>(mesh.numSubmeshes) - 1)){
        Log::error("Model %s has more submeshes than the maximum allowed (%i)", filename.c_str(), mesh.submeshes.size());
        mesh.numSubmeshes = static_cast<unsigned int>(mesh.submeshes.size());
    }

    if (asyncLoad) {
        ResourceProgress::updateProgress(buildId, 0.4f); // Materials setup
    }

    const bool hasMaterials = !materials.empty();

    for (size_t i = 0; i < mesh.numSubmeshes; i++) {
        // Update progress for material processing
        if (asyncLoad) {
            float materialProgress = 0.4f + (0.2f * (float(i) / float(mesh.numSubmeshes)));
            ResourceProgress::updateProgress(buildId, materialProgress);
        }

        mesh.submeshes[i].overrideFields = 0;
        applyDefaultObjMaterial(mesh.submeshes[i]);

        if (!hasMaterials) {
            continue;
        }

        // Convert the blinn-phong model to the pbr metallic-roughness model
        // Based on https://github.com/CesiumGS/obj2gltf
        const tinyobj::material_t& objMaterial = materials[i];
        const float specularIntensity = objMaterial.specular[0] * 0.2125 + objMaterial.specular[1] * 0.7154 + objMaterial.specular[2] * 0.0721; //luminance

        float roughnessFactor = objMaterial.shininess;
        roughnessFactor = roughnessFactor / 1000.0;
        roughnessFactor = 1.0 - roughnessFactor;
        roughnessFactor = std::min(std::max(roughnessFactor, 0.0f), 1.0f); //clamp

        if (specularIntensity < 0.1) {
            roughnessFactor *= (1.0 - specularIntensity);
        }

        const float metallicFactor = 0.0;

        // ------ End convertion

        const float dissolve = std::min(std::max(objMaterial.dissolve, 0.0f), 1.0f);
        // d 0 plus a diffuse map is a common OBJ export of "alpha is in the
        // texture", not an invisible mesh. Keep factor alpha at 1 in that case.
        const float factorAlpha = (dissolve <= 0.0f && !objMaterial.diffuse_texname.empty())
            ? 1.0f : dissolve;

        mesh.submeshes[i].material.baseColorFactor = Vector4(objMaterial.diffuse[0], objMaterial.diffuse[1], objMaterial.diffuse[2], factorAlpha);
        mesh.submeshes[i].material.emissiveFactor = Vector3(objMaterial.emission[0], objMaterial.emission[1], objMaterial.emission[2]);
        mesh.submeshes[i].material.metallicFactor = metallicFactor;
        mesh.submeshes[i].material.roughnessFactor = roughnessFactor;

        if (!objMaterial.diffuse_texname.empty())
            mesh.submeshes[i].material.baseColorTexture.setPath(baseDir+objMaterial.diffuse_texname);
        if (!objMaterial.normal_texname.empty())
            mesh.submeshes[i].material.normalTexture.setPath(baseDir+objMaterial.normal_texname);
        if (!objMaterial.emissive_texname.empty())
            mesh.submeshes[i].material.emissiveTexture.setPath(baseDir+objMaterial.emissive_texname);
        if (!objMaterial.ambient_texname.empty())
            mesh.submeshes[i].material.occlusionTexture.setPath(baseDir+objMaterial.ambient_texname);

        //TODO: occlusionFactor (Ka)
        //TODO: metallicroughnessTexture (map_Ks + map_Ns)

        // OBJ has no glTF alphaMode: dissolve < 1 is translucency; a diffuse
        // map is a cutout (window holes, foliage), not blended transparency.
        if (dissolve < 1){
            mesh.submeshes[i].material.alphaMode = MaterialAlphaMode::BLEND;
            mesh.transparent = true;
        } else if (!objMaterial.diffuse_texname.empty()){
            mesh.submeshes[i].material.alphaMode = MaterialAlphaMode::MASK;
        } else {
            mesh.submeshes[i].material.alphaMode = MaterialAlphaMode::ALPHA_OPAQUE;
        }
        mesh.submeshes[i].textureShadow =
            mesh.submeshes[i].material.alphaMode == MaterialAlphaMode::MASK;
    }

    if (asyncLoad) {
        ResourceProgress::updateProgress(buildId, 0.6f); // Materials processed, starting geometry
    }

    Attribute* attVertex = mesh.buffer.getAttribute(AttributeType::POSITION);
    Attribute* attTexcoord = mesh.buffer.getAttribute(AttributeType::TEXCOORD1);
    Attribute* attNormal = mesh.buffer.getAttribute(AttributeType::NORMAL);
    Attribute* attColor = mesh.buffer.getAttribute(AttributeType::COLOR);

    size_t invalidFaces = 0;

    std::vector<std::vector<uint32_t>> indexMap;
    if (materials.size() > 0) {
        indexMap.resize(materials.size());
    }else{
        indexMap.resize(1);
    }

    for (size_t i = 0; i < shapes.size(); i++) {
        // Update progress for shape processing
        if (asyncLoad) {
            float shapeProgress = 0.6f + (0.3f * (float(i) / float(shapes.size())));
            ResourceProgress::updateProgress(buildId, shapeProgress);
        }

        size_t index_offset = 0;
        for (size_t f = 0; f < shapes[i].mesh.num_face_vertices.size(); f++) {
            size_t fnum = shapes[i].mesh.num_face_vertices[f];

            int material_id = shapes[i].mesh.material_ids[f];
            if (material_id < 0 || material_id >= static_cast<int>(indexMap.size()))
                material_id = 0;

            bool validFace = true;
            bool missingNormals = false;
            for (size_t v = 0; v < fnum; v++) {
                const tinyobj::index_t& faceIdx = shapes[i].mesh.indices[index_offset + v];
                if (!objIndexInRange(faceIdx.vertex_index, 3, attrib.vertices.size())) validFace = false;
                if (!objIndexInRange(faceIdx.normal_index, 3, attrib.normals.size())) missingNormals = true;
            }

            // A face out of range would be a vertex at the origin, stretching the AABB and colliders
            if (!validFace) {
                invalidFaces++;
                index_offset += fnum;
                continue;
            }

            // Faces without their own normals are lit by the geometric one
            const Vector3 faceNormal = missingNormals ? objFaceNormal(attrib, shapes[i].mesh.indices, index_offset, fnum) : Vector3::ZERO;

            // For each vertex in the face
            for (size_t v = 0; v < fnum; v++) {
                tinyobj::index_t idx = shapes[i].mesh.indices[index_offset + v];

                indexMap[material_id].push_back(mesh.buffer.getCount());

                // Each attribute keeps its own count, so a missing value is written, never skipped
                const bool hasTexcoord = objIndexInRange(idx.texcoord_index, 2, attrib.texcoords.size());
                const bool hasNormal = objIndexInRange(idx.normal_index, 3, attrib.normals.size());
                const bool hasColor = objIndexInRange(idx.vertex_index, 3, attrib.colors.size());

                mesh.buffer.addVector3(attVertex,
                                    Vector3(attrib.vertices[3 * idx.vertex_index + 0],
                                            attrib.vertices[3 * idx.vertex_index + 1],
                                            attrib.vertices[3 * idx.vertex_index + 2]));

                mesh.buffer.addVector2(attTexcoord, hasTexcoord ?
                                    Vector2(attrib.texcoords[2 * idx.texcoord_index + 0],
                                            1.0f - attrib.texcoords[2 * idx.texcoord_index + 1]) : Vector2::ZERO);

                mesh.buffer.addVector3(attNormal, hasNormal ?
                                    Vector3(attrib.normals[3 * idx.normal_index + 0],
                                            attrib.normals[3 * idx.normal_index + 1],
                                            attrib.normals[3 * idx.normal_index + 2]) : faceNormal);

                mesh.buffer.addVector4(attColor, hasColor ?
                                    Vector4(attrib.colors[3 * idx.vertex_index + 0],
                                            attrib.colors[3 * idx.vertex_index + 1],
                                            attrib.colors[3 * idx.vertex_index + 2],
                                            1.0) : Vector4(1.0, 1.0, 1.0, 1.0));
            }

            index_offset += fnum;
        }
    }

    if (invalidFaces > 0) {
        Log::warn("Model %s has %zu faces with out-of-range vertex indices, skipping them", filename.c_str(), invalidFaces);
    }

    if (asyncLoad) {
        ResourceProgress::updateProgress(buildId, 0.9f); // Geometry processed
    }

    const bool useUint32Indices = mesh.buffer.getCount() > (static_cast<unsigned int>(std::numeric_limits<uint16_t>::max()) + 1u);

    mesh.indices.clear();
    mesh.indices.setStride(useUint32Indices ? sizeof(uint32_t) : sizeof(uint16_t));

    const AttributeDataType indexDataType = useUint32Indices ? AttributeDataType::UNSIGNED_INT : AttributeDataType::UNSIGNED_SHORT;
    const size_t indexTypeSize = useUint32Indices ? sizeof(uint32_t) : sizeof(uint16_t);

    for (size_t i = 0; i < mesh.numSubmeshes; i++) {
        addSubmeshAttribute(mesh.submeshes[i], "indices", AttributeType::INDEX, 1, indexDataType, indexMap[i].size(), mesh.indices.getCount() * indexTypeSize, false);

        if (indexMap[i].size() > 0){
            if (useUint32Indices) {
                mesh.indices.setValues(mesh.indices.getCount(), mesh.indices.getAttribute(AttributeType::INDEX), indexMap[i].size(), (char*)&indexMap[i].front(), sizeof(uint32_t));
            } else {
                std::vector<uint16_t> u16indices(indexMap[i].size());
                for (size_t j = 0; j < indexMap[i].size(); j++)
                    u16indices[j] = static_cast<uint16_t>(indexMap[i][j]);
                mesh.indices.setValues(mesh.indices.getCount(), mesh.indices.getAttribute(AttributeType::INDEX), u16indices.size(), (char*)&u16indices.front(), sizeof(uint16_t));
            }
            mesh.indices.setRenderAttributes(false);
        }
    }

    reverseSubmeshes(mesh);

    applySubmeshOverrides(submeshOverrides, entity, model);
    // keeps the shader set before loading
    setMeshSettings(meshSettings, mesh);

    calculateMeshAABB(mesh);

    if (mesh.loaded)
        mesh.needReload = true;

    if (asyncLoad) {
        ResourceProgress::updateProgress(buildId, 1.0f); // Complete
        ResourceProgress::completeBuild(buildId);
    }

    model.loadedFilename = getModelFilenameKey(filename);
    model.loadedMergeStaticMeshes = model.mergeStaticMeshes;

    return true;
}

void MeshSystem::createInstancedMesh(Entity entity){
    Signature signature = scene->getSignature(entity);

    if (!signature.test(scene->getComponentId<InstancedMeshComponent>())){
        scene->addComponent<InstancedMeshComponent>(entity);
    }
}

void MeshSystem::removeInstancedMesh(Entity entity){
    Signature signature = scene->getSignature(entity);

    if (signature.test(scene->getComponentId<InstancedMeshComponent>())){
        //destroyInstancedMesh(scene->getComponent<Body3DComponent>(entity));
        scene->removeComponent<InstancedMeshComponent>(entity);

        if (signature.test(scene->getComponentId<MeshComponent>())){
            MeshComponent& mesh = scene->getComponent<MeshComponent>(entity);
            mesh.aabb = mesh.verticesAABB;
            if (mesh.loaded)
                mesh.needReload = true;
        }
    }
}

bool MeshSystem::hasInstancedMesh(Entity entity) const{
    Signature signature = scene->getSignature(entity);

    return signature.test(scene->getComponentId<InstancedMeshComponent>());
}

// Taken before any is destroyed: that can run user code, as the onStop of a clip,
// which may add models and move the component
static void takeModelNodes(ModelComponent& model, std::vector<Entity>& nodes){
    for (auto* mapping : {&model.meshNodesMapping, &model.nodesIdMapping, &model.emptyNodesMapping}) {
        for (const auto& node : *mapping) {
            nodes.push_back(node.second);
        }
        mapping->clear();
    }
    model.skinBindings.clear();
}

void MeshSystem::clearMeshNodeMapping(ModelComponent& model){
    if (!model.nodesIdMapping.empty()) {
        model.bonesIdMapping.clear();
        model.bonesNameMapping.clear();
        model.skeleton = NULL_ENTITY;
    }
    std::vector<Entity> nodes;
    takeModelNodes(model, nodes);
    scene->destroyEntities(std::move(nodes));
}

bool MeshSystem::destroyModelParts(Entity entity){
    ModelComponent* model = scene->findComponent<ModelComponent>(entity);
    if (!model) {
        return false;
    }

    std::vector<Entity> parts = model->animations;
    for (const auto& bone : model->bonesIdMapping) {
        parts.push_back(bone.second);
    }
    takeModelNodes(*model, parts);
    model->animations.clear();
    model->animationTracksMapping.clear();
    model->bonesIdMapping.clear();
    model->bonesNameMapping.clear();
    model->skeleton = NULL_ENTITY;
    scene->destroyEntities(std::move(parts));

    return scene->findComponent<ModelComponent>(entity) != nullptr;
}

void MeshSystem::destroyModel(ModelComponent& model){
    releaseModelLoad(model);

    if (model.gltfModel){
        model.gltfModel.reset();
    }

    if (model.objModel){
        model.objModel.reset();
    }

    if (!model.loadedFilename.empty()){
        ModelPool::removeGLTF(model.loadedFilename);
        ModelPool::removeObj(model.loadedFilename);
    }

    model.morphNameMapping.clear();
    model.skinBindings.clear();

    model.filename = "";
    model.loadedFilename.clear();
    model.loadedMergeStaticMeshes = false;
}

void MeshSystem::resetModelToBindPose(Entity entity, ModelComponent& model){
    if (model.gltfModel && !model.nodesIdMapping.empty()) {
        for (const auto& [node, pose] : getModelNodePoses(entity, model)) {
            Transform& transform = scene->getComponent<Transform>(node);
            pose.decompose(transform.position, transform.scale, transform.rotation);
            transform.needUpdate = true;
        }
        return;
    }

    for (auto const& bone : model.bonesIdMapping){
        Entity boneEntity = bone.second;
        BoneComponent* boneComp = scene->findComponent<BoneComponent>(boneEntity);
        Transform* transform = scene->findComponent<Transform>(boneEntity);
        if (!boneComp || !transform){
            continue;
        }

        transform->position = boneComp->bindPosition;
        transform->rotation = boneComp->bindRotation;
        transform->scale = boneComp->bindScale;
        transform->needUpdate = true;
    }
}

bool MeshSystem::createOrUpdateSprite(SpriteComponent& sprite, MeshComponent& mesh){
    if (sprite.needUpdateSprite){
        CameraComponent& camera =  scene->getComponent<CameraComponent>(scene->getCamera());
        if (sprite.automaticFlipY){
            changeFlipY(sprite.flipY, camera, mesh);
        }

        if (createSprite(sprite, mesh, camera)){
            sprite.needUpdateSprite = false;
            sprite.needUpdateBatch = true;
        }else{
            return false;
        }
    }

    if (sprite.needUpdateFrameRect){
        setSpriteFrameRect(mesh, sprite, sprite.pixelFrameRect);
    }

    return true;
}

bool MeshSystem::createOrUpdateTerrain(TerrainComponent& terrain, MeshComponent& mesh, Transform& transform){
    if (terrain.needUpdateTerrain){

        if (scene->getCamera() == NULL_ENTITY){
            Log::error("Cannot create terrain without defined camera in scene");
            terrain.needUpdateTerrain = false;
            return false;
        }

        // Only the odd vertices of a grid morph, so the halfRes grid (resolution/2) needs
        // an even number of segments as well to keep its border vertices in place.
        float gridResolution = std::max(4.0f, std::round(terrain.resolution / 4) * 4);
        if (terrain.resolution != gridResolution){
            Log::warn("Terrain resolution %d is not a multiple of 4, using %d", (int)terrain.resolution, (int)gridResolution);
            terrain.resolution = gridResolution;
        }

        if (MAX_TERRAINGRID < (terrain.rootGridSize*terrain.rootGridSize)){
            // Tear down rather than only skip: rootGridSize has already moved past the
            // grid[] cap, so a previously built tree left live would make updateTerrain
            // loop rootGridSize^2 times over the fixed MAX_TERRAINGRID-slot grid[] and
            // read out of bounds.
            Log::error("Cannot create full terrain, increase MAX_TERRAINGRID to %u", (terrain.rootGridSize*terrain.rootGridSize));
            resetTerrainToUnbuilt(terrain, mesh);
            return false;
        }

        // Reject an exponential node explosion instead of crashing: a large "levels"
        // makes the quadtree node vector request trillions of elements (bad_alloc).
        // The levels check runs first so getTerrainGridArraySize's 4^i math can't
        // overflow before the node-count check sees it.
        if (terrain.rootGridSize < 1 || terrain.levels < 1 || terrain.levels > MAX_TERRAIN_LEVELS ||
            getTerrainGridArraySize(terrain.rootGridSize, terrain.levels) > MAX_TERRAIN_NODES){
            // Tear the terrain down rather than only skipping the rebuild: levels/ranges
            // have already moved to the new (over-budget) depth, so keeping the old tree
            // live would make updateTerrain walk past its leaves and index ranges[] and
            // childs[] out of bounds. resetTerrainToUnbuilt gates updateTerrain off.
            Log::error("Terrain LOD too high (rootGridSize=%d, levels=%d): would exceed the %u-node budget. Lower Levels (or Root Grid Size).",
                       terrain.rootGridSize, terrain.levels, MAX_TERRAIN_NODES);
            resetTerrainToUnbuilt(terrain, mesh);
            return false;
        }

        if (terrain.heightMap.empty()){
            resetTerrainToUnbuilt(terrain, mesh);
            return false;
        }

        if (createTerrain(terrain, mesh)){
            terrain.needUpdateTerrain = false;

            transform.needUpdate = true;
        }else{
            return false;
        }
    }

    // The initial build must mark the heightmap loaded before computing ranges.
    updateTerrainAutoRanges(terrain);
    return true;
}

bool MeshSystem::createOrUpdateMeshPolygon(MeshPolygonComponent& polygon, MeshComponent& mesh, const Skin2DComponent* skin, SkinComponent* palette){
    if (polygon.needUpdatePolygon){
        if (polygon.automaticFlipY){
            CameraComponent& camera =  scene->getComponent<CameraComponent>(scene->getCamera());
            changeFlipY(polygon.flipY, camera, mesh);
        }

        if (createMeshPolygon(polygon, mesh, skin, palette)){
            polygon.needUpdatePolygon = false;
        }else{
            return false;
        }
    }

    return true;
}

bool MeshSystem::createOrUpdateTilemap(TilemapComponent& tilemap, MeshComponent& mesh){
    // Mesh::setTexture does not count the submesh it sets
    if (mesh.numSubmeshes == 0 && !mesh.submeshes[0].material.baseColorTexture.empty()){
        mesh.numSubmeshes = 1;
    }

    if (tilemap.texturesKey != getTexturesKey(mesh) || scene->getSystem<RenderSystem>()->getAnimationTime() * 1000 >= tilemap.nextFrameTime){
        tilemap.needUpdateTilemap = true;
    }

    if (tilemap.needUpdateTilemap){
        if (tilemap.automaticFlipY){
            CameraComponent& camera =  scene->getComponent<CameraComponent>(scene->getCamera());
            changeFlipY(tilemap.flipY, camera, mesh);
        }

        if (createTilemap(tilemap, mesh)){
            tilemap.needUpdateTilemap = false;
        }else{
            return false;
        }
    }

    return true;
}

bool MeshSystem::createOrUpdateModel(Entity entity, ModelComponent& model){
    if (model.needUpdateModel){
        if (model.loadingFilename != model.filename){
            releaseModelLoad(model);
        }

        if (!model.filename.empty()){
            if (getModelFilenameKey(model.filename) == model.loadedFilename &&
                    model.mergeStaticMeshes == model.loadedMergeStaticMeshes){
                model.needUpdateModel = false;
                return true;
            }

            // Retrying a file that cannot be read re-parses it every frame, forever.
            if (failedModelLoads.count(model.filename)){
                model.needUpdateModel = false;
                return false;
            }

            bool skipEntities = hasModelParts(model);
            bool asyncLoading = Engine::isAsyncLoading();

            // a few per frame, the parse too without workers
            const std::string poolKey = getModelFilenameKey(model.filename);
            if (!ResourceLoadingBudget::canProcess() && (!asyncLoading || ModelPool::getGLTF(poolKey) || ModelPool::getObj(poolKey))){
                return false;
            }

            const ResourceLoadState state = loadModel(entity, model.filename, isObjFile(model.filename), asyncLoading, skipEntities, false);
            if (state == ResourceLoadState::Loading){
                return false;
            }

            model.needUpdateModel = false;
            if (state == ResourceLoadState::Failed){
                Log::error("Model load failed, not retrying: %s", model.filename.c_str());
                failedModelLoads.insert(model.filename);
                return false;
            }
        }else{
            model.loadedFilename.clear();
            model.loadedMergeStaticMeshes = false;
            model.needUpdateModel = false;
        }
    }

    return true;
}

bool MeshSystem::hasGeometry(const MeshComponent& mesh){
    if (mesh.buffer.getSize() > 0)
        return true;
    for (unsigned int i = 0; i < mesh.numExternalBuffers; i++){
        if (mesh.eBuffers[i].getSize() > 0)
            return true;
    }
    return false;
}

// the quads createTilemap() lays out, without its textures
static AABB getTilemapBox(const TilemapComponent& tilemap){
    AABB box;
    unsigned int numTiles = 0;
    unsigned int reserveTiles = tilemap.reserveTiles;
    for (int i = 0; i < (int)tilemap.numTiles; i++){
        const TileData& tile = tilemap.tiles[i];
        if (tile.width == 0 && tile.height == 0 && reserveTiles == 0)
            continue;
        if (tile.rectId < 0 || (unsigned int)tile.rectId >= tilemap.numTilesRect)
            continue;
        if (numTiles >= MAX_TILEMAP_RENDERED_TILES)
            break;
        if (reserveTiles > 0)
            reserveTiles--;
        numTiles++;

        const float x = std::max(tile.position.x, 0.0f);
        const float y = std::max(tile.position.y, 0.0f);
        box.merge(Vector3(x, y, 0));
        box.merge(Vector3(x + tile.width, y + tile.height, 0));
    }
    return box;
}

void MeshSystem::prepareMeshBounds(Entity entity, MeshComponent& mesh, bool uiCamera){
    // the update boxes the instances
    const bool instanced = scene->findComponent<InstancedMeshComponent>(entity);

    if (hasGeometry(mesh)){
        // a generated scene has the geometry, not its box
        if (mesh.aabb == AABB::ZERO){
            calculateMeshAABB(mesh, scene->findComponent<SkinComponent>(entity));
            if (instanced)
                mesh.aabb.setNull();
        }
        return;
    }

    // the box only, the update builds with the camera init() leaves
    AABB box;
    if (const SpriteComponent* sprite = scene->findComponent<SpriteComponent>(entity)){
        if (!sprite->needUpdateSprite)
            return;
        float width = sprite->width;
        float height = sprite->height;
        if (width == 0 && height == 0){
            const Texture& texture = mesh.submeshes[0].material.baseColorTexture;
            width = texture.getWidth();
            height = texture.getHeight();
            if (width == 0 || height == 0)
                return; // the size comes with the texture
        }
        Vector2 quadMin, quadMax;
        getSpriteQuad(*sprite, width, height, uiCamera, quadMin, quadMax);
        box = AABB(Vector3(quadMin.x, quadMin.y, 0), Vector3(quadMax.x, quadMax.y, 0));
    }else if (const TilemapComponent* tilemap = scene->findComponent<TilemapComponent>(entity)){
        if (tilemap->needUpdateTilemap)
            box = getTilemapBox(*tilemap);
    }else if (const MeshPolygonComponent* polygon = scene->findComponent<MeshPolygonComponent>(entity)){
        if (polygon->needUpdatePolygon){
            for (const PolygonPoint& point : polygon->points)
                box.merge(point.position);
        }
    }
    if (box.isNull())
        return;

    mesh.verticesAABB = box;
    if (!instanced){
        mesh.aabb = box;
    }else if (mesh.aabb == AABB::ZERO){
        mesh.aabb.setNull();
    }
    mesh.needUpdateAABB = true;
}

// no camera yet: Scene::load() adds a UI one
static bool hasUICamera(Scene* scene){
    Entity cameraEntity = scene->getCamera();
    CameraComponent* camera = (cameraEntity != NULL_ENTITY) ? scene->findComponent<CameraComponent>(cameraEntity) : nullptr;
    return !camera || camera->type == CameraType::CAMERA_UI;
}

void MeshSystem::prepareBounds(){
    const bool uiCamera = hasUICamera(scene);

    auto meshes = scene->getComponentArray<MeshComponent>();
    for (int i = 0; i < meshes->size(); i++){
        prepareMeshBounds(meshes->getEntity(i), meshes->getComponentFromIndex(i), uiCamera);
    }
}

void MeshSystem::prepareBounds(const std::vector<Entity>& entities){
    const bool uiCamera = hasUICamera(scene);

    for (Entity entity : entities){
        if (MeshComponent* mesh = scene->findComponent<MeshComponent>(entity))
            prepareMeshBounds(entity, *mesh, uiCamera);
    }
}

void MeshSystem::load(){
    update(0);
}

void MeshSystem::destroy(){
    foliagePreviewEntity = NULL_ENTITY;
    while (!terrainFoliage.empty()){
        destroyTerrainFoliage(terrainFoliage.begin()->first);
    }
}

void MeshSystem::update(double dt){
    if (paused) {
        return;
    }

    RenderSystem* render = scene->getSystem<RenderSystem>().get();
    // what was built for a camera with the other Y direction is built again
    const bool flipY = !hasUICamera(scene);
    auto sprites = scene->getComponentArray<SpriteComponent>();
    for (int i = 0; i < sprites->size(); i++){
        SpriteComponent& sprite = sprites->getComponentFromIndex(i);
        if (sprite.automaticFlipY && sprite.flipY != flipY)
            sprite.needUpdateSprite = true;
        if (!sprite.needUpdateSprite && !sprite.needUpdateFrameRect && !sprite.needUpdateBatch)
            continue;

        Entity entity = sprites->getEntity(i);
        MeshComponent* mesh = scene->findComponent<MeshComponent>(entity);
        if (mesh){
            createOrUpdateSprite(sprite, *mesh);
        }

        if (sprite.needUpdateBatch){
            render->updateSpriteBatch(entity);
            sprite.needUpdateBatch = false;
        }
    }

    // The resolve creates and destroys entities, which can compact the terrain array.
    std::vector<Entity> terrainEntities;
    auto foliageTerrains = scene->getComponentArray<TerrainComponent>();
    for (int i = 0; i < foliageTerrains->size(); i++){
        terrainEntities.push_back(foliageTerrains->getEntity(i));
    }

    for (Entity terrainEntity : terrainEntities){
        TerrainComponent* terrain = scene->findComponent<TerrainComponent>(terrainEntity);
        Transform* transform = scene->findComponent<Transform>(terrainEntity);
        if (terrain && transform){
            updateTerrainFoliage(terrainEntity, *terrain, *transform);
        }
    }

    auto tilemaps = scene->getComponentArray<TilemapComponent>();
    for (int i = 0; i < tilemaps->size(); i++){
        TilemapComponent& tilemap = tilemaps->getComponentFromIndex(i);
        if (tilemap.automaticFlipY && tilemap.flipY != flipY)
            tilemap.needUpdateTilemap = true;

        Entity entity = tilemaps->getEntity(i);
        Signature signature = scene->getSignature(entity);

        if (signature.test(scene->getComponentId<MeshComponent>())){
            MeshComponent& mesh = scene->getComponent<MeshComponent>(entity);

            createOrUpdateTilemap(tilemap, mesh);
        }
    }

    auto polygons = scene->getComponentArray<MeshPolygonComponent>();
    for (int i = 0; i < polygons->size(); i++){
        MeshPolygonComponent& polygon = polygons->getComponentFromIndex(i);
        if (polygon.automaticFlipY && polygon.flipY != flipY)
            polygon.needUpdatePolygon = true;

        Entity entity = polygons->getEntity(i);
        Signature signature = scene->getSignature(entity);

        if (signature.test(scene->getComponentId<MeshComponent>())){
            MeshComponent& mesh = scene->getComponent<MeshComponent>(entity);

            // bone weights go in the vertices, and the bones in a palette of its own
            Skin2DComponent* skin2d = scene->findComponent<Skin2DComponent>(entity);
            if (skin2d){
                if (!scene->findComponent<SkinComponent>(entity)){
                    scene->addComponent<SkinComponent>(entity);
                }
                SkinComponent& skin = scene->getComponent<SkinComponent>(entity);
                // whole from the start, the buffer it is sent in is made once
                if (skin.bonesMatrix.size() < MAX_BONES){
                    skin.bonesMatrix[MAX_BONES - 1].identity();
                }
                const unsigned int numBones = (unsigned int)std::min(skin2d->bones.size(), (size_t)(MAX_BONES - 1)) + 1;
                if (skin2d->needUpdateSkin || !polygon.skinned || skin.numBones != numBones){
                    skin.numBones = numBones;
                    polygon.needUpdatePolygon = true;
                }
            }else if (polygon.skinned){
                if (scene->findComponent<SkinComponent>(entity)){
                    scene->removeComponent<SkinComponent>(entity);
                }
                polygon.needUpdatePolygon = true;
            }

            createOrUpdateMeshPolygon(polygon, mesh, skin2d, skin2d ? scene->findComponent<SkinComponent>(entity) : NULL);
        }
    }

    auto terrains = scene->getComponentArray<TerrainComponent>();
    for (int i = 0; i < terrains->size(); i++){
        TerrainComponent& terrain = terrains->getComponentFromIndex(i);

        Entity entity = terrains->getEntity(i);
        Signature signature = scene->getSignature(entity);

        if (signature.test(scene->getComponentId<MeshComponent>()) && signature.test(scene->getComponentId<Transform>())){
            MeshComponent& mesh = scene->getComponent<MeshComponent>(entity);
            Transform& transform = scene->getComponent<Transform>(entity);

            createOrUpdateTerrain(terrain, mesh, transform);
        }
    }

    // the parts of all models are sorted once
    scene->deferSort(true);
    auto models = scene->getComponentArray<ModelComponent>();
    for (int i = 0; i < models->size(); i++){
        ModelComponent& model = models->getComponentFromIndex(i);

        Entity entity = models->getEntity(i);
        Signature signature = scene->getSignature(entity);

        if (signature.test(scene->getComponentId<Transform>())){
            createOrUpdateModel(entity, model);
        }
    }
    scene->deferSort(false);

    auto meshes = scene->getComponentArray<MeshComponent>();
    for (int i = 0; i < meshes->size(); i++){
        // nothing changed a settled sprite since it passed these checks
        if (render->isSpriteSettled(meshes->getEntity(i)))
            continue;

        MeshComponent& mesh = meshes->getComponentFromIndex(i);

        if (mesh.aabb == AABB::ZERO){
            calculateMeshAABB(mesh, scene->findComponent<SkinComponent>(meshes->getEntity(i)));
        }

        for (unsigned int s = 0; s < mesh.numSubmeshes; s++){
            if (!mesh.submeshes[s].hasTextureRect && mesh.submeshes[s].textureRect != Rect(0.0f, 0.0f, 1.0f, 1.0f)){
                mesh.submeshes[s].hasTextureRect = true;
                mesh.needReload = true;
            }
        }
    }

}

void MeshSystem::draw(){

}

void MeshSystem::onComponentAdded(Entity entity, ComponentId componentId) {
    if (componentId == scene->getComponentId<InstancedMeshComponent>()) {
        InstancedMeshComponent& instmesh = scene->getComponent<InstancedMeshComponent>(entity);
        if (instmesh.buffer.getAttributes().empty()) {
            instmesh.buffer.clear();
            instmesh.buffer.addAttribute(AttributeType::INSTANCEMATRIXCOL1, 4, 0, true);
            instmesh.buffer.addAttribute(AttributeType::INSTANCEMATRIXCOL2, 4, 4 * sizeof(float), true);
            instmesh.buffer.addAttribute(AttributeType::INSTANCEMATRIXCOL3, 4, 8 * sizeof(float), true);
            instmesh.buffer.addAttribute(AttributeType::INSTANCEMATRIXCOL4, 4, 12 * sizeof(float), true);
            instmesh.buffer.addAttribute(AttributeType::INSTANCECOLOR, 4, 16 * sizeof(float), true);
            instmesh.buffer.addAttribute(AttributeType::INSTANCETEXTURERECT, 4, 20 * sizeof(float), true);
            instmesh.buffer.setStride(24 * sizeof(float));
            instmesh.buffer.setRenderAttributes(true);
            instmesh.buffer.setInstanceBuffer(true);
            instmesh.buffer.setUsage(BufferUsage::STREAM);
        }
        if (MeshComponent* mesh = scene->findComponent<MeshComponent>(entity)) {
            if (mesh->loaded)
                mesh->needReload = true;
        }
    }
}

void MeshSystem::onComponentRemoved(Entity entity, ComponentId componentId) {
    if (componentId == scene->getComponentId<ModelComponent>()) {
        if (scene->getComponent<ModelComponent>(entity).ownsParts) {
            destroyModelParts(entity);
        }
        if (ModelComponent* model = scene->findComponent<ModelComponent>(entity)) {
            destroyModel(*model);
        }
    }
    if (componentId == scene->getComponentId<TerrainComponent>()) {
        if (foliagePreviewEntity == entity){
            foliagePreviewEntity = NULL_ENTITY;
        }
        destroyTerrainFoliage(entity);
    }
    if (componentId == scene->getComponentId<InstancedMeshComponent>()) {
        if (MeshComponent* mesh = scene->findComponent<MeshComponent>(entity)) {
            mesh->aabb = mesh->verticesAABB;
            mesh->needUpdateAABB = true;
            if (mesh->loaded) mesh->needReload = true;
        }
    }
}
