uniform texture2D u_blendMap;
uniform texture2D u_blendMap1;
uniform texture2D u_blendMap2;
uniform texture2DArray u_terrainDetail;
// the blend maps share a sampler
uniform sampler u_blendMap_smp;
uniform sampler u_terrainDetail_smp;

in vec2 v_terrainTextureCoords;
in vec2 v_terrainTextureDetailTiled;
in float v_terrainDetailHeight;
in float v_terrainEyeTiles;
#ifdef HAS_NORMALS
    in vec3 v_terrainNormal;
#endif

// A coarser second tiling rate fades in over this many detail tiles of distance
const float TERRAIN_TILE_BREAK_NEAR = 6.0;
const float TERRAIN_TILE_BREAK_FAR = 40.0;
const float TERRAIN_TILE_BREAK_RATE = 0.371;
const float TERRAIN_TILE_BREAK_MIX = 0.5;

// Slope, as 1.0 - abs(normal.y), over which the side projections take over from the flat one
const float TERRAIN_TRIPLANAR_START = 0.15;
const float TERRAIN_TRIPLANAR_END = 0.6;

// How hard layer height biases the blend. 0.0 leaves the plain blend map weights
const float TERRAIN_HEIGHT_CONTRAST = 6.0;

// Each blend map weights three layers of the detail array in its RGB
const int TERRAIN_BLENDMAPS = 3;

#ifdef HAS_TERRAIN_PBR
    // Per-tile material ids of index mode: one texel per tile, three 8-bit ids in RGB.
    // Sampled nearest through its own sampler so ids never get interpolated.
    uniform texture2D u_terrainMaterialMap;
    uniform sampler u_terrainMaterialMap_smp;

    // One entry per layer. Every map a layer owns is a slice of the same detail array,
    // so a layer with no map of a kind stores -1 there and falls back to its factors.
    uniform u_fs_terrainLayers {
        vec4 colorFactor[MAX_TERRAIN_LAYERS]; //rgb tint (linear), a = 1.0 on a PBR layer
        vec4 uvTransform[MAX_TERRAIN_LAYERS]; //xy scale of the detail tiling, zw offset
        vec4 surface[MAX_TERRAIN_LAYERS];     //roughness, metallic, normal strength, occlusion strength
        vec4 slices[MAX_TERRAIN_LAYERS];      //color, normal and surface slice
        // x = 1 while the material map is loaded and index mode is active,
        // y = material map width in texels, z = material library size, w reserved
        vec4 params;
    } terrainLayers;

    // Index mode reads the parameters of whichever material a tile names, so the library
    // travels keyed by id in its own block. A member array of a uniform block may be indexed
    // with a value read from a texture (only sampler arrays and arrays of blocks may not).
    uniform u_fs_terrainMaterials {
        vec4 colorFactor[MAX_TERRAIN_MATERIALS]; //rgb tint (linear), a = 1.0 on a PBR material
        vec4 uvTransform[MAX_TERRAIN_MATERIALS]; //xy scale of the detail tiling, zw offset
        vec4 surface[MAX_TERRAIN_MATERIALS];     //roughness, metallic, normal strength, occlusion strength
        vec4 slices[MAX_TERRAIN_MATERIALS];      //color, normal and surface slice (-1 = none)
    } terrainMaterials;

    #ifdef HAS_NORMALS
        in vec3 v_terrainAxisX;
        in vec3 v_terrainAxisZ;
    #endif

    struct TerrainSurface{
        vec4 color;
        vec3 normal;    //in the space the pass shades in
        float roughness;
        float metallic;
        float occlusion;
    };
#endif

vec2 terrainFarUV;
float terrainFarAmount;
// Only the painted layers are fetched, and a branch around a fetch has no derivatives of
// its own, so the gradients are taken here where every layer still shares them
vec2 terrainFlatDX;
vec2 terrainFlatDY;
#ifdef HAS_NORMALS
    vec2 terrainSideXUV;
    vec2 terrainSideZUV;
    vec2 terrainSideXDX;
    vec2 terrainSideXDY;
    vec2 terrainSideZDX;
    vec2 terrainSideZDY;
    vec2 terrainSideWeight;
    float terrainSideAmount;
    // Which way each side plane faces, so a normal map can be mirrored back with its UV
    float terrainFaceX;
    float terrainFaceZ;
#endif

// A layer costs four fetches, so the projections are resolved once for all of them
void setupTerrainDetail(){
    terrainFarUV = v_terrainTextureDetailTiled * TERRAIN_TILE_BREAK_RATE;
    terrainFarAmount = smoothstep(TERRAIN_TILE_BREAK_NEAR, TERRAIN_TILE_BREAK_FAR, v_terrainEyeTiles) * TERRAIN_TILE_BREAK_MIX;
    terrainFlatDX = dFdx(v_terrainTextureDetailTiled);
    terrainFlatDY = dFdy(v_terrainTextureDetailTiled);

    #ifdef HAS_NORMALS
        vec3 normal = normalize(v_terrainNormal);
        terrainSideAmount = smoothstep(TERRAIN_TRIPLANAR_START, TERRAIN_TRIPLANAR_END, 1.0 - abs(normal.y));
        terrainSideWeight = vec2(abs(normal.x), abs(normal.z));
        terrainSideWeight = terrainSideWeight / max(terrainSideWeight.x + terrainSideWeight.y, 0.0001);

        // The side U axis follows the face direction, or opposite faces come out mirrored
        terrainFaceX = (normal.x < 0.0) ? -1.0 : 1.0;
        terrainFaceZ = (normal.z < 0.0) ? 1.0 : -1.0;
        terrainSideXUV = vec2(v_terrainTextureDetailTiled.y * terrainFaceX, v_terrainDetailHeight);
        terrainSideZUV = vec2(v_terrainTextureDetailTiled.x * terrainFaceZ, v_terrainDetailHeight);

        float heightDX = dFdx(v_terrainDetailHeight);
        float heightDY = dFdy(v_terrainDetailHeight);
        terrainSideXDX = vec2(terrainFlatDX.y * terrainFaceX, heightDX);
        terrainSideXDY = vec2(terrainFlatDY.y * terrainFaceX, heightDY);
        terrainSideZDX = vec2(terrainFlatDX.x * terrainFaceZ, heightDX);
        terrainSideZDY = vec2(terrainFlatDY.x * terrainFaceZ, heightDY);
    #endif
}

vec4 sampleTerrainSlice(float slice, vec2 uv, vec2 dx, vec2 dy){
    return textureGrad(sampler2DArray(u_terrainDetail, u_terrainDetail_smp), vec3(uv, slice), dx, dy);
}

// A flat projection stretches over a cliff, so steep ground moves to the side planes.
// The layer transform rides on every projection, so all of its maps stay in step.
// The far tiling and the side planes are only fetched where they show.
vec4 getTerrainSlice(float slice, vec2 scale, vec2 offset){
    vec2 dx = terrainFlatDX * scale;
    vec2 dy = terrainFlatDY * scale;

    vec4 color = sampleTerrainSlice(slice, v_terrainTextureDetailTiled * scale + offset, dx, dy);
    if (terrainFarAmount > 0.0){
        color = mix(color,
            sampleTerrainSlice(slice, terrainFarUV * scale + offset, dx * TERRAIN_TILE_BREAK_RATE, dy * TERRAIN_TILE_BREAK_RATE),
            terrainFarAmount);
    }

    #ifdef HAS_NORMALS
        if (terrainSideAmount > 0.0){
            vec4 side = sampleTerrainSlice(slice, terrainSideXUV * scale + offset, terrainSideXDX * scale, terrainSideXDY * scale) * terrainSideWeight.x +
                        sampleTerrainSlice(slice, terrainSideZUV * scale + offset, terrainSideZDX * scale, terrainSideZDY * scale) * terrainSideWeight.y;
            color = mix(color, side, terrainSideAmount);
        }
    #endif

    return color;
}

vec4 getTerrainLayer(float layer){
    return getTerrainSlice(layer, vec2(1.0), vec2(0.0));
}

// Detail alpha carries layer height and biases the blend toward the taller layer, so it takes
// the contact zone. An opaque detail has no height and blends on its map weight alone.
vec4 getTerrainColor(vec4 color){
    setupTerrainDetail();

    vec3 blend[TERRAIN_BLENDMAPS];
    blend[0] = texture(sampler2D(u_blendMap, u_blendMap_smp), v_terrainTextureCoords).rgb;
    blend[1] = texture(sampler2D(u_blendMap1, u_blendMap_smp), v_terrainTextureCoords).rgb;
    blend[2] = texture(sampler2D(u_blendMap2, u_blendMap_smp), v_terrainTextureCoords).rgb;

    // The base holds whatever weight the layers leave unclaimed, and stands as solid as an
    // opaque detail
    float weightBase = 1.0;
    vec4 sum = vec4(0.0);
    float total = 0.0;

    for (int m = 0; m < TERRAIN_BLENDMAPS; m++){
        for (int c = 0; c < 3; c++){
            float mapWeight = blend[m][c];
            weightBase -= mapWeight;
            if (mapWeight > 0.0){
                vec4 layer = getTerrainLayer(float(m * 3 + c));
                float weight = mapWeight * pow(layer.a, TERRAIN_HEIGHT_CONTRAST);
                sum += layer * weight;
                total += weight;
            }
        }
    }

    weightBase = max(weightBase, 0.0);
    sum += color * weightBase;
    total += weightBase;

    vec4 result = sum / max(total, 0.0001);

    // Height belongs to the blend, not the surface: the material keeps its own alpha
    result.a = color.a;

    return result;
}

#ifdef HAS_TERRAIN_PBR

#ifdef HAS_NORMALS
    // Terrain object space into whichever space the pass shades in
    vec3 terrainShadingNormal(vec3 objectNormal){
        vec3 axisY = cross(v_terrainAxisZ, v_terrainAxisX);
        return objectNormal.x * v_terrainAxisX + objectNormal.y * axisY + objectNormal.z * v_terrainAxisZ;
    }

    vec3 sampleTerrainTangentNormal(float slice, vec2 uv, vec2 dx, vec2 dy, float strength){
        vec3 tangentNormal = sampleTerrainSlice(slice, uv, dx, dy).xyz * 2.0 - 1.0;
        tangentNormal.xy *= strength;
        return tangentNormal;
    }

    // Whiteout blending: a tangent normal is added to the geometric normal on its own
    // projection plane, never mixed as raw RGB across planes that face different ways.
    vec3 getTerrainLayerNormal(float slice, vec2 scale, vec2 offset, float strength){
        vec3 geom = normalize(v_terrainNormal);
        vec2 dx = terrainFlatDX * scale;
        vec2 dy = terrainFlatDY * scale;

        vec3 flatNormal = sampleTerrainTangentNormal(slice, v_terrainTextureDetailTiled * scale + offset, dx, dy, strength);
        if (terrainFarAmount > 0.0){
            flatNormal = mix(flatNormal,
                sampleTerrainTangentNormal(slice, terrainFarUV * scale + offset, dx * TERRAIN_TILE_BREAK_RATE, dy * TERRAIN_TILE_BREAK_RATE, strength),
                terrainFarAmount);
        }
        vec3 normal = vec3(flatNormal.xy + geom.xz, abs(flatNormal.z) * geom.y).xzy;
        if (terrainSideAmount <= 0.0){
            return normalize(normal);
        }

        vec3 sideX = sampleTerrainTangentNormal(slice, terrainSideXUV * scale + offset, terrainSideXDX * scale, terrainSideXDY * scale, strength);
        vec3 sideZ = sampleTerrainTangentNormal(slice, terrainSideZUV * scale + offset, terrainSideZDX * scale, terrainSideZDY * scale, strength);
        // Undo the mirrored U of each side plane, or opposite slopes tilt the wrong way
        sideX.x *= terrainFaceX;
        sideZ.x *= terrainFaceZ;
        vec3 sideNormal = vec3(sideX.xy + geom.zy, abs(sideX.z) * geom.x).zyx * terrainSideWeight.x +
                          vec3(sideZ.xy + geom.xy, abs(sideZ.z) * geom.z).xyz * terrainSideWeight.y;

        return normalize(mix(normal, sideNormal, terrainSideAmount));
    }
#endif

// Everything the painted layers cover, evaluated once and shared by the color pass and
// the G-buffer. Whatever weight the layers leave unclaimed keeps the values handed in.

// A weight channel to a library id: 8-bit ids travel in the map's normalized channels
int terrainMaterialId(vec3 ids, int slot){
    return int(ids[slot] * 255.0 + 0.5);
}

// One evaluated layer or material. The surface rules are shared by a classic fixed
// layer and an indexed material; only the blending height differs when neither is PBR.
struct TerrainLayerSample{
    vec4 color;
    vec3 normal;
    float roughness;
    float metallic;
    float occlusion;
    float height;
};

// A PBR layer is converted from sRGB and tinted, and its optional surface and normal
// maps adjust the factors handed in. An indexed color-only material is converted and
// tinted as well, with no height bias; a classic color-only layer keeps its raw color
// and its texture alpha as blending height, so old terrain keeps its look.
TerrainLayerSample sampleTerrainLayer(float colorSlice, vec2 scale, vec2 offset,
        float normalSlice, float surfaceSlice, vec4 colorFactor, vec4 surfaceFactors,
        bool indexed, vec4 baseColor, vec3 baseNormal, float baseRoughness, float baseMetallic){
    vec4 color = getTerrainSlice(colorSlice, scale, offset);
    TerrainLayerSample layer;
    layer.color = vec4(color.rgb, baseColor.a);
    layer.normal = baseNormal;
    layer.roughness = baseRoughness;
    layer.metallic = baseMetallic;
    layer.occlusion = 1.0;
    layer.height = indexed ? 1.0 : color.a;

    if (colorFactor.a > 0.5){
        layer.color = vec4(sRGBToLinear(color.rgb) * colorFactor.rgb, baseColor.a);
        layer.height = 1.0;
        layer.roughness = surfaceFactors.x;
        layer.metallic = surfaceFactors.y;

        if (surfaceSlice >= 0.0){
            vec4 orm = getTerrainSlice(surfaceSlice, scale, offset);
            layer.occlusion = mix(1.0, orm.r, surfaceFactors.w);
            layer.roughness *= orm.g;
            layer.metallic *= orm.b;
            layer.height = orm.a;
        }

        #ifdef HAS_NORMALS
            if (normalSlice >= 0.0){
                layer.normal = terrainShadingNormal(getTerrainLayerNormal(normalSlice, scale, offset, surfaceFactors.z));
            }
        #endif
    }else if (indexed){
        // Color-only material: an sRGB albedo tinted through its material. Its texture
        // alpha is coverage, not a height, so the slot weight is the whole blend.
        layer.color = vec4(sRGBToLinear(color.rgb) * colorFactor.rgb, baseColor.a);
    }

    return layer;
}

void addTerrainSample(TerrainLayerSample layer, float weight,
        inout vec4 sumColor, inout vec3 sumNormal, inout float sumRoughness,
        inout float sumMetallic, inout float sumOcclusion, inout float total){
    // Most layers and materials carry no separate height map, so skip the power for them
    float biased = (layer.height >= 1.0) ? weight : weight * pow(layer.height, TERRAIN_HEIGHT_CONTRAST);
    sumColor += layer.color * biased;
    sumNormal += layer.normal * biased;
    sumRoughness += layer.roughness * biased;
    sumMetallic += layer.metallic * biased;
    sumOcclusion += layer.occlusion * biased;
    total += biased;
}

TerrainSurface getTerrainSurface(vec4 baseColor, vec3 baseNormal, float baseRoughness, float baseMetallic){
    setupTerrainDetail();

    bool indexed = terrainLayers.params.x > 0.5;

    float weightBase = 1.0;
    vec4 sumColor = vec4(0.0);
    vec3 sumNormal = vec3(0.0);
    float sumRoughness = 0.0;
    float sumMetallic = 0.0;
    float sumOcclusion = 0.0;
    float total = 0.0;

    if (indexed){
        int count = int(terrainLayers.params.z);
        // The material map holds one id texel per tile, while the weight map may hold
        // several samples inside a tile. Their resolutions are independent: ids are always
        // fetched whole and clamped to the map, and the weights are read with a bilinear
        // filter over the base level.
        int sizei = max(int(terrainLayers.params.y), 1);
        // A tile's ids only describe that tile, so reading a blended weight with this
        // tile's ids would let a neighbour's weight pull toward a material this tile never
        // names. Instead the four tiles around the fragment each contribute their own three
        // slots, scaled by the bilinear kernel; neighbouring materials cross-fade over one
        // tile, and each tile samples only its own block of the weight map.
        vec2 weightSize = vec2(textureSize(sampler2D(u_blendMap, u_blendMap_smp), 0));
        vec2 superSample = max(weightSize / float(sizei), vec2(1.0));
        vec2 weightTexel = v_terrainTextureCoords * weightSize - 0.5;
        vec2 tilePoint = v_terrainTextureCoords * float(sizei) - 0.5;
        ivec2 baseTile = ivec2(floor(tilePoint));
        vec2 frac = tilePoint - vec2(baseTile);

        for (int t = 0; t < 4; t++){
            int tx = t & 1;
            int ty = t >> 1;
            float kernel = ((tx == 0) ? (1.0 - frac.x) : frac.x) * ((ty == 0) ? (1.0 - frac.y) : frac.y);
            if (kernel <= 0.0){
                continue;
            }
            ivec2 tile = clamp(baseTile + ivec2(tx, ty), ivec2(0), ivec2(sizei - 1));
            vec3 tileIds = texelFetch(sampler2D(u_terrainMaterialMap, u_terrainMaterialMap_smp), tile, 0).rgb;

            // Clamp the tap inside this tile's own weight block so bilinear reads never
            // cross into a neighbour's samples.
            vec2 blockMin = vec2(tile) * superSample;
            vec2 blockMax = blockMin + superSample - 1.0;
            vec2 weightUV = (clamp(weightTexel, blockMin, blockMax) + 0.5) / weightSize;
            vec3 tileWeights = textureLod(sampler2D(u_blendMap, u_blendMap_smp), weightUV, 0.0).rgb;

            for (int c = 0; c < 3; c++){
                float mapWeight = tileWeights[c] * kernel;
                if (mapWeight <= 0.0){
                    continue;
                }
                int id = terrainMaterialId(tileIds, c);
                // A slot naming a material the library no longer has keeps its weight on the
                // base: subtracting first would leave it sampling nothing
                if (id >= count){
                    continue;
                }
                weightBase -= mapWeight;

                vec2 scale = terrainMaterials.uvTransform[id].xy;
                vec2 offset = terrainMaterials.uvTransform[id].zw;
                TerrainLayerSample layer = sampleTerrainLayer(
                    terrainMaterials.slices[id].x, scale, offset,
                    terrainMaterials.slices[id].y, terrainMaterials.slices[id].z,
                    terrainMaterials.colorFactor[id], terrainMaterials.surface[id],
                    true, baseColor, baseNormal, baseRoughness, baseMetallic);
                addTerrainSample(layer, mapWeight, sumColor, sumNormal, sumRoughness, sumMetallic, sumOcclusion, total);
            }
        }
    }else{
        vec3 blend[TERRAIN_BLENDMAPS];
        blend[0] = texture(sampler2D(u_blendMap, u_blendMap_smp), v_terrainTextureCoords).rgb;
        blend[1] = texture(sampler2D(u_blendMap1, u_blendMap_smp), v_terrainTextureCoords).rgb;
        blend[2] = texture(sampler2D(u_blendMap2, u_blendMap_smp), v_terrainTextureCoords).rgb;

        for (int m = 0; m < TERRAIN_BLENDMAPS; m++){
            for (int c = 0; c < 3; c++){
                int index = m * 3 + c;
                float mapWeight = blend[m][c];
                weightBase -= mapWeight;
                if (mapWeight <= 0.0){
                    continue;
                }

                vec2 scale = terrainLayers.uvTransform[index].xy;
                vec2 offset = terrainLayers.uvTransform[index].zw;
                TerrainLayerSample layer = sampleTerrainLayer(
                    terrainLayers.slices[index].x, scale, offset,
                    terrainLayers.slices[index].y, terrainLayers.slices[index].z,
                    terrainLayers.colorFactor[index], terrainLayers.surface[index],
                    false, baseColor, baseNormal, baseRoughness, baseMetallic);
                addTerrainSample(layer, mapWeight, sumColor, sumNormal, sumRoughness, sumMetallic, sumOcclusion, total);
            }
        }
    }

    weightBase = max(weightBase, 0.0);
    sumColor += baseColor * weightBase;
    sumNormal += baseNormal * weightBase;
    sumRoughness += baseRoughness * weightBase;
    sumMetallic += baseMetallic * weightBase;
    sumOcclusion += weightBase;
    total += weightBase;

    TerrainSurface surface;
    // Painted over by layers with no height where they meet: the base stands, not black
    if (total <= 0.0){
        surface.color = baseColor;
        surface.normal = baseNormal;
        surface.roughness = baseRoughness;
        surface.metallic = baseMetallic;
        surface.occlusion = 1.0;
        return surface;
    }

    surface.color = sumColor / total;
    // Height belongs to the blend, not the surface: the material keeps its own alpha
    surface.color.a = baseColor.a;
    surface.roughness = clamp(sumRoughness / total, 0.0, 1.0);
    surface.metallic = clamp(sumMetallic / total, 0.0, 1.0);
    surface.occlusion = clamp(sumOcclusion / total, 0.0, 1.0);

    float normalLength = length(sumNormal);
    surface.normal = (normalLength > 0.0001) ? sumNormal / normalLength : baseNormal;

    return surface;
}

#ifdef TERRAIN_MATERIAL_INFO
    // The painted surface replaces what the material contributed, reflectance included
    MaterialInfo applyTerrainSurface(MaterialInfo info, TerrainSurface surface, float f0_ior){
        info.perceptualRoughness = surface.roughness;
        info.metallic = surface.metallic;

        vec3 f0 = vec3(f0_ior);
        info.albedoColor = mix(info.baseColor.rgb * (vec3(1.0) - f0), vec3(0.0), info.metallic);
        info.f0 = mix(f0, info.baseColor.rgb, info.metallic);

        return info;
    }
#endif

#endif
