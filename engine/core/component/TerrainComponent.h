// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#ifndef TERRAIN_COMPONENT_H
#define TERRAIN_COMPONENT_H

#define MAX_TERRAINGRID 16
// CDLOD node selection is per-view: index 0 is the main camera, 1 what the shadow
// maps see around it, 2..N-1 are render-to-texture cameras (mirror reflections,
// scene captures), each selecting + morphing its own node cut. Extra RTT cameras
// beyond this cap fall back to the main camera's selection (view 0).
#define TERRAIN_SHADOW_VIEW 1
#define MAX_TERRAIN_VIEWS 5

// The quadtree materializes rootGridSize^2 * (4^levels - 1)/3 nodes, so "levels"
// grows the node count exponentially. These bounds keep the node vector from
// requesting an impossible allocation (a large "levels" would abort with bad_alloc).
// MAX_TERRAIN_LEVELS also keeps getTerrainGridArraySize's 4^i math within size_t.
#define MAX_TERRAIN_LEVELS 20
#define MAX_TERRAIN_NODES 2000000u

// A blend map weights three layers in its RGB. Alpha is not a fourth weight: saved
// maps are opaque, so it would read as full strength.
#define MAX_TERRAIN_BLENDMAPS 3
#define MAX_TERRAIN_LAYERS (MAX_TERRAIN_BLENDMAPS * 3)
#define MAX_TERRAIN_MATERIALS 64
#define TERRAIN_WEIGHT_SUPERSAMPLE 4

// One array texture holds every layer map, so a bigger source is downscaled into it
// instead of resizing every other slice up with it.
#define MAX_TERRAIN_DETAIL_SIZE 2048

#include "buffer/InterleavedBuffer.h"
#include "buffer/IndexBuffer.h"
#include "texture/Material.h"
#include "component/InstancedMeshComponent.h"
#include "ecs/Entity.h"
#include "Engine.h"

#include <algorithm>
#include <cmath>
#include <string>
#include <vector>

namespace doriax{

    struct TerrainNode{
        //-----u_vs_terrainNodeParams
        Vector2 position = Vector2(0, 0);
        float size = 0;
        float currentRange = 0;
        float resolution = 0; //int
        uint8_t _pad_20[12];
        //-----

        size_t childs[4];
        bool hasChilds = false;

        float maxHeight = 0;
        float minHeight = 0;
    };

    // Per-view CDLOD state. Index 0 is the main camera; TERRAIN_SHADOW_VIEW the shadow
    // maps; the ones after it are render-to-texture cameras (mirror reflections, scene
    // captures), each selecting and morphing its own node cut. Grouping the per-view
    // buffers in a struct (instead of a 2-D array of InterleavedBuffer) keeps MSVC's
    // code generation from crashing when the ECS pool instantiates TerrainComponent.
    struct TerrainView{
        // 0 = fullRes, 1 = halfRes; selected and uploaded independently once per frame
        InterleavedBuffer nodesbuffer[2];
        // per-view morph origin, paired with this view's node selection
        Vector3 nodesEyePos;
        bool needUpdateNodesBuffer = false;
    };

    // One painted surface. The maps are separate inputs so an existing material can fill
    // them without repacking images; the renderer packs them into its own array slices.
    struct TerrainSurfaceLayer{
        // Off is the historical layer: it blends its color and leaves every other property
        // to the terrain material, with the texture alpha carrying the blending height.
        bool pbr = false;

        Texture colorTexture;
        Texture normalTexture;
        Texture roughnessTexture; //green channel, or the only channel of a grayscale map
        Texture metallicTexture; //blue channel, same fallback
        Texture occlusionTexture; //red channel
        Texture heightTexture; //blending height only, never geometry

        Vector4 colorFactor = Vector4(1, 1, 1, 1); //linear tint; PBR layers ignore alpha
        float normalStrength = 1;
        float roughnessFactor = 1;
        float metallicFactor = 0;
        float occlusionStrength = 1;

        Vector2 uvScale = Vector2(1, 1); //multiplies the shared detail tiling
        Vector2 uvOffset;

        bool operator == (const TerrainSurfaceLayer& other) const{
            return pbr == other.pbr &&
                   colorTexture == other.colorTexture &&
                   normalTexture == other.normalTexture &&
                   roughnessTexture == other.roughnessTexture &&
                   metallicTexture == other.metallicTexture &&
                   occlusionTexture == other.occlusionTexture &&
                   heightTexture == other.heightTexture &&
                   colorFactor == other.colorFactor &&
                   normalStrength == other.normalStrength &&
                   roughnessFactor == other.roughnessFactor &&
                   metallicFactor == other.metallicFactor &&
                   occlusionStrength == other.occlusionStrength &&
                   uvScale == other.uvScale &&
                   uvOffset == other.uvOffset;
        }

        bool operator != (const TerrainSurfaceLayer& other) const{
            return !(*this == other);
        }
    };

    // A scattered mesh layer painted over the terrain. The editor authors its density map;
    // instances are resolved from that map instead of being stored.
    struct TerrainFoliageLayer{
        std::string meshPath;
        Texture densityMap;

        float density = 1; //instances per square world unit where the map is fully painted
        float minScale = 0.8f;
        float maxScale = 1.2f;
        float rotationJitter = 1; //share of a full turn of random yaw
        float alignToNormal = 0; //0 stands instances upright, 1 lays them along the surface
        float minSlope = 0; //degrees
        float maxSlope = 35;
        float minHeight = 0; //normalized against the terrain maxHeight
        float maxHeight = 1;
        float drawDistance = 50;
        float minDrawDistance = 0; // nearer ones are skipped, so a layer copy can be its far detail level
        unsigned int seed = 0;
        bool castShadows = true; // off spares grass-scale scatter the shadow cascades
        float windSway = 0; // tips bend this far at 10 m/s of scene wind
        float lodBias = 1; // above 1 keeps the detail of the mesh for longer
        std::string shader; // mesh shader file of the instances
        ShaderUniformValues shaderUniforms;
        // solid capsule from the foot up, part of the terrain's body. In model size, 0 radius is none
        float collisionRadius = 0;
        float collisionHeight = 2;
    };

    struct DORIAX_API TerrainComponent{
        // per-view CDLOD node selection (see TerrainView). Extra RTT cameras beyond
        // MAX_TERRAIN_VIEWS fall back to the main camera's selection (view 0).
        TerrainView views[MAX_TERRAIN_VIEWS];

        Texture heightMap;
        // blendMaps[m] channel c weights surfaceLayers[m * 3 + c]
        std::vector<Texture> blendMaps;
        std::vector<TerrainSurfaceLayer> surfaceLayers;

        Texture materialMap;
        bool materialIndexMode = false;
        float baseBlendHeight = 1; //what the base counts as against the height maps of the layers, 0 to 1

        std::vector<TerrainFoliageLayer> foliageLayers;
        // Runtime quality setting: scales every foliage layer's draw distances (1 = as authored)
        float foliageDistanceScale = 1.0f;

        bool autoSetRanges = true;
        bool heightMapLoaded = false;
        uint64_t heightRevision = 0;

        Vector2 offset;
        std::vector<float> ranges;

        //using std::vector to avoid chkstk.asm stack overflow error in Windows
        std::vector<TerrainNode> nodes;
        unsigned int numNodes = 0;

        size_t grid[MAX_TERRAINGRID]; //root nodes

        //-----u_vs_terrainParams
        // eyePos is the morph origin for the view currently being drawn; it is set
        // from views[view].nodesEyePos right before the uniform upload (keep this
        // block's memory layout intact — it is uploaded as a contiguous struct).
        Vector3 eyePos;
        float terrainSize = 200;
        float maxHeight = 5;
        float resolution = 32; //int
        float textureBaseTiles = 1; //int
        float textureDetailTiles = 20; //int
        //-----

        int rootGridSize = 2;
        int levels = 6;

        bool needUpdateTerrain = true;
        bool needUpdateTexture = false;
        bool needUpdateFoliage = true;
    };

    // The one place a material becomes a layer, shared by the engine setter and the editor
    inline TerrainSurfaceLayer terrainLayerFromMaterial(const Material& material, const TerrainSurfaceLayer& previous){
        TerrainSurfaceLayer layer;
        layer.pbr = true;
        layer.colorTexture = material.baseColorTexture;
        layer.colorFactor = material.baseColorFactor;
        layer.normalTexture = material.normalTexture;
        layer.roughnessTexture = material.metallicRoughnessTexture;
        layer.metallicTexture = material.metallicRoughnessTexture;
        layer.occlusionTexture = material.occlusionTexture;
        layer.roughnessFactor = material.roughnessFactor;
        layer.metallicFactor = material.metallicFactor;
        // Tiling is the layer's own, and no material carries it
        layer.uvScale = previous.uvScale;
        layer.uvOffset = previous.uvOffset;
        return layer;
    }

    // Every map a layer can hold, so callers walking terrain assets cannot miss one
    template<typename F>
    inline void forEachTerrainLayerTexture(TerrainSurfaceLayer& layer, F&& fn){
        fn(layer.colorTexture);
        fn(layer.normalTexture);
        fn(layer.roughnessTexture);
        fn(layer.metallicTexture);
        fn(layer.occlusionTexture);
        fn(layer.heightTexture);
    }

    // A layer's own shader file, else the engine's wind while it sways
    inline std::string getFoliageLayerShader(const TerrainFoliageLayer& layer){
        return (layer.shader.empty() && layer.windSway > 0.0f) ? std::string("shaders/wind.glsl") : layer.shader;
    }

    // One of the instances scattered by a foliage layer, in world space
    struct DORIAX_API FoliageInstance{
        int layer = -1; // -1 when there is none
        uint64_t index = 0; // its number in the layer, the same in every run
        Vector3 position;
        Quaternion rotation;
        Vector3 scale;
    };

    // Centers of the ends of a solid instance's capsule, on a terrain of that scale. Returns its radius
    inline float getFoliageCapsule(const TerrainFoliageLayer& layer, const InstanceData& instance, const Vector3& scale, Vector3& foot, Vector3& top){
        const float height = std::max(layer.collisionHeight - layer.collisionRadius, 0.0f) * instance.scale.y;
        foot = instance.position * scale;
        top = (instance.position + instance.rotation * Vector3(0.0f, height, 0.0f)) * scale;
        return layer.collisionRadius * instance.scale.x * std::max(std::fabs(scale.x), std::fabs(scale.z));
    }

    // Terrain maps tile, as water ripples do, so one left at Linear is drawn mipmapped and anisotropic
    inline TextureFilter getTerrainMinFilter(TextureFilter filter){
        return (filter == TextureFilter::LINEAR) ? TextureFilter::LINEAR_MIPMAP_ANISOTROPIC : filter;
    }

    // A layer with its own surface or tiling, or over a base with its own height, needs the
    // wider terrain shader
    inline bool hasTerrainSurfaceLayers(const TerrainComponent& terrain){
        if (terrain.materialIndexMode){
            return true;
        }
        for (const TerrainSurfaceLayer& layer : terrain.surfaceLayers){
            if (layer.pbr || layer.uvScale != Vector2(1, 1) || layer.uvOffset != Vector2(0, 0) || terrain.baseBlendHeight < 1){
                return true;
            }
        }
        return false;
    }

    inline int getTerrainLayerLimit(const TerrainComponent& terrain){
        return terrain.materialIndexMode ? MAX_TERRAIN_MATERIALS : MAX_TERRAIN_LAYERS;
    }

    // Decides the shader variant, so it can't wait for a file-backed map to load
    inline bool hasTerrainMaterialIndex(const TerrainComponent& terrain){
        return terrain.materialIndexMode && !terrain.materialMap.empty();
    }

}

#endif //TERRAIN_COMPONENT_H
