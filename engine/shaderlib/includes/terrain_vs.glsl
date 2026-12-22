uniform texture2D u_heightMap;
uniform sampler u_heightMap_smp;

uniform u_vs_terrainParams {
    vec3 eyePos;
    float size;
    float maxHeight;
    float resolution;
    float textureBaseTiles; //int
    float textureDetailTiles; //int
} terrain;

// instancing part
in vec2 i_terrainnode_pos;
in float i_terrainnode_size;
in float i_terrainnode_range;
in float i_terrainnode_resolution; //int

// The color pass always carries the surface varyings; of the two DEPTH_SHADER passes only
// the G-buffer wants them, and only when painted layers supply the surface it writes.
#if !defined(DEPTH_SHADER) || defined(HAS_TERRAIN_PBR)
    #define TERRAIN_SURFACE_VARYINGS
#endif

#ifdef TERRAIN_SURFACE_VARYINGS
    out vec2 v_terrainTextureCoords;
    out vec2 v_terrainTextureDetailTiled;
    // surface height in the same units as the tiled coords, for the triplanar side planes
    out float v_terrainDetailHeight;
    // eye distance counted in detail tiles, so the tiling break follows the tile size
    out float v_terrainEyeTiles;
    #ifdef HAS_NORMALS
        out vec3 v_terrainNormal;
    #endif
#endif

#if defined(HAS_TERRAIN_PBR) && defined(HAS_NORMALS)
    // Layer normals are built on the terrain's own axes; these carry them into whichever
    // space the pass shades in, so a rotated terrain still lights correctly
    out vec3 v_terrainAxisX;
    out vec3 v_terrainAxisZ;

    void setTerrainShadingAxes(mat4 normalMatrix){
        v_terrainAxisX = normalize((normalMatrix * vec4(1.0, 0.0, 0.0, 0.0)).xyz);
        v_terrainAxisZ = normalize((normalMatrix * vec4(0.0, 0.0, 1.0, 0.0)).xyz);
    }
#endif

float getHeight(vec2 xz) {
    return texture(sampler2D(u_heightMap, u_heightMap_smp), xz / terrain.size + 0.5).r * terrain.maxHeight;
}

// Shared with getTerrainNormal so lighting follows the same two surfaces.
float morphFactor;
vec3 finePosition;
vec3 coarseA;
vec3 coarseB;

vec3 getTerrainPosition(vec3 pos, mat4 modelMatrix){
    pos.xz = i_terrainnode_size * pos.xz + i_terrainnode_pos;
    pos.y = getHeight(pos.xz);
    finePosition = pos;
    float dist = distance(terrain.eyePos, vec3(modelMatrix * vec4(pos, 1.0)));

    #ifdef TERRAIN_SURFACE_VARYINGS
        v_terrainEyeTiles = dist * terrain.textureDetailTiles / terrain.size;
    #endif

    // A half-resolution patch inherits its parent's range and transition.
    // Zero marks the coarsest grid, which stays fixed up to the far clip.
    float range = i_terrainnode_range;
    morphFactor = range > 0.0 ? smoothstep(0.8 * range, range, dist) : 0.0;
    if (morphFactor > 0.0) {
        vec2 index = floor((a_position.xz + 0.5) * i_terrainnode_resolution + 0.5);
        vec2 odd = mod(index, 2.0);
        coarseA = pos;
        coarseB = pos;
        if (any(greaterThan(odd, vec2(0.0)))) {
            // Odd indices lie halfway along a coarse edge. Odd/odd lies on
            // the +X,+Z diagonal used by createPlaneNodeSubmesh (b to d).
            vec2 offset = odd * (i_terrainnode_size / i_terrainnode_resolution);
            coarseA.xz -= offset;
            coarseA.y = getHeight(coarseA.xz);
            // At patch borders a midpoint on the line still leaves a T-junction
            // after rasterization. Collapse it onto the shared endpoint in 3D.
            bool border = any(equal(index, vec2(0.0))) ||
                          any(equal(index, vec2(i_terrainnode_resolution)));
            if (border) {
                coarseB = coarseA;
                pos = mix(pos, coarseA, morphFactor);
            } else {
                coarseB.xz += offset;
                coarseB.y = getHeight(coarseB.xz);
                pos.y = mix(pos.y, 0.5 * (coarseA.y + coarseB.y), morphFactor);
            }
        }
    }
    return pos;
}

#if defined(HAS_NORMALS) || defined(HOOK_NORMAL)
    vec3 terrainGridNormal(vec3 p, float spacing, vec3 up){
        float left = getHeight(p.xz - vec2(spacing, 0.0));
        float forward = getHeight(p.xz + vec2(0.0, spacing));
        return normalize(up * spacing + vec3(left - p.y, 0.0, p.y - forward));
    }

    // of the surface the last getTerrainPosition() gave
    vec3 getTerrainSurfaceNormal(vec3 up){
        float spacing = i_terrainnode_size / i_terrainnode_resolution;
        vec3 normal = terrainGridNormal(finePosition, spacing, up);
        if (morphFactor > 0.0) {
            vec3 coarseNormal = terrainGridNormal(coarseA, 2.0 * spacing, up);
            if (any(notEqual(coarseA.xz, coarseB.xz))) {
                coarseNormal = 0.5 * (coarseNormal + terrainGridNormal(coarseB, 2.0 * spacing, up));
            }
            normal = normalize(mix(normal, coarseNormal, morphFactor));
        }
        return normal;
    }
#endif

vec3 getTerrainNormal(vec3 normal, vec3 position){
    #ifdef HAS_NORMALS
        normal = getTerrainSurfaceNormal(normal);
        #ifdef TERRAIN_SURFACE_VARYINGS
            v_terrainNormal = normal;
        #endif
    #endif
    return normal;
}

#ifdef TERRAIN_SURFACE_VARYINGS
    vec2 getTerrainTiledTexture(vec3 position){
        v_terrainTextureCoords = (position.xz + (terrain.size/2.0)) / terrain.size;
        v_terrainTextureDetailTiled = v_terrainTextureCoords * float(terrain.textureDetailTiles);
        v_terrainDetailHeight = position.y / terrain.size * float(terrain.textureDetailTiles);
        return v_terrainTextureCoords * float(terrain.textureBaseTiles);
    }
#endif