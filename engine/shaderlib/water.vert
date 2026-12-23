#version 450

uniform u_vs_waterParams {
    mat4 modelMatrix;
    mat4 viewProjectionMatrix; // Y-flipped for offscreen passes on GL
    vec4 waves[4];             // as in water_waves.glsl, lower where the grid is too coarse for them
    vec4 params;               // x = crest steepness, y = cell size of the plain grid
    vec4 pixelSnap;
    vec4 rings;                // xy = eye (cells), z = cell size, w = change to the next size
    vec4 ringSize;             // xy = half size of the water, z = cells across, 0 = plain grid
#ifdef USE_SURF
    vec4 surf;                 // as in water_surf.glsl
    vec4 surfTimes;
    vec4 surfWay;              // xy = wave direction, z = wave height
    vec4 shoreAreas[3];
#endif
} waterParams;

in vec3 a_position;

// in the same order as water.frag, which matches them by location
out vec3 v_position;
out vec3 v_normal;
out vec2 v_gridPosition; // before the waves move it
#ifdef USE_SURF
    out vec2 v_cover; // x = lift over the water to cover the sand, y = gap over the sand
#endif

#include "includes/parameters_vs.glsl"
#include "includes/pixel_snap.glsl"
#ifdef USE_OCEAN_WAVES
    uniform texture2DArray u_waterOffsetMaps;
    uniform sampler u_waterOffsetMaps_smp;

    #include "includes/water_spectrum.glsl"
#else
    #include "includes/water_waves.glsl"
#endif
#ifdef USE_SURF
    uniform texture2DArray u_waterBeachMaps;
    uniform sampler u_waterBeachMaps_smp;
    #define SHORE_SAMPLER sampler2DArray(u_waterBeachMaps, u_waterBeachMaps_smp)
    #define SHORE_AREAS waterParams.shoreAreas

    #include "includes/water_surf.glsl"
#endif

// Adaptive grid: xz = cells from the middle of a ring, y = the ring times four,
// plus 1 or 2 for the strips around the ring inside
vec2 getRingPoint(out float cellSize){
    int ring = int(a_position.y) / 4;
    int part = int(a_position.y) - ring * 4;
    float scale = float(1 << ring);
    float halfCells = waterParams.ringSize.z * 0.5;
    float quarter = waterParams.ringSize.z * 0.25;

    // on even cells, so a ring only moves two at a time
    vec2 eyeCell = floor(waterParams.rings.xy / scale);
    vec2 middle = 2.0 * floor(eyeCell * 0.5);
    vec2 side = eyeCell - middle;
    vec2 p = a_position.xz;
    if (part == 1){
        p.x += quarter - 2.0 * quarter * side.x;
    }else if (part == 2){
        p += vec2(side.x, quarter - 2.0 * quarter * side.y);
    }

    // the outer cells turn into the ones of the next ring
    vec2 away = abs(middle + p - waterParams.rings.xy / scale);
    float turn = quarter - 5.0;
    float change = clamp((max(away.x, away.y) - (halfCells - 2.0 - turn)) / turn + 0.001, 0.0, 1.0);
    if (ring == 0){
        change = max(change, waterParams.rings.w);
    }
    p -= mod(p, 2.0) * change;
    cellSize = waterParams.rings.z * scale * (1.0 + change);

    // whole cells times one size, so rings share their points
    vec2 cells = (middle + p) * scale;
    return clamp(cells * waterParams.rings.z, -waterParams.ringSize.xy, waterParams.ringSize.xy);
}

void main(){
    loadShaderParameters();

    #ifdef USE_OCEAN_WAVES
        float cellSize = waterParams.params.y;
    #else
        float cellSize = 0.0;
    #endif
    vec3 position = a_position;
    if (waterParams.ringSize.z > 0.0){
        vec2 ringPoint = getRingPoint(cellSize);
        position = vec3(ringPoint.x, 0.0, ringPoint.y);
    }

    vec4 worldPos = waterParams.modelMatrix * vec4(position, 1.0);
    worldPos.y = waterParams.modelMatrix[3].y; // level even when the entity is tilted
    v_gridPosition = worldPos.xz;

#ifdef USE_SURF
    vec4 shore = getShore(v_gridPosition);
    float calm = getCalm(shore.g, waterParams.surfWay.z);
#else
    const float calm = 1.0;
#endif
#ifdef USE_OCEAN_WAVES
    // as WaterSpectrum::getOffset
    vec2 slope = vec2(0.0);
    for (int i = 0; i < WATER_TILES; i++){
        vec4 tile = waterParams.waves[i];
        vec2 uv = getWaterTileUV(tile, v_gridPosition);
        float level = max(log2(cellSize / tile.z), 0.0);
        worldPos.xyz += calm * textureLod(sampler2DArray(u_waterOffsetMaps, u_waterOffsetMaps_smp), vec3(uv, float(i)), level).xyz;
        slope += calm * textureLod(sampler2DArray(u_waterOffsetMaps, u_waterOffsetMaps_smp), vec3(uv, float(i + WATER_TILES)), level).xy;
    }
    v_normal = normalize(vec3(-slope.x, 1.0, -slope.y));
#else
    vec3 tangent = vec3(1.0, 0.0, 0.0);
    vec3 binormal = vec3(0.0, 0.0, 1.0);
    for (int i = 0; i < 4; i++){
        vec4 wave = waterParams.waves[i];
        // as getWaterWaves in RenderSystem.cpp
        float cells = 6.2831853 / max(length(wave.xy) * cellSize, 0.0001);
        wave.z *= calm * clamp((cells - 2.0) / 1.5, 0.0, 1.0);
        worldPos.xyz += getWaterWave(wave, v_gridPosition, waterParams.params.x, tangent, binormal);
    }
    v_normal = normalize(cross(binormal, tangent));
#endif

#ifdef USE_SURF
    float gridCell = (waterParams.ringSize.z > 0.0) ? cellSize : waterParams.params.y;
    v_cover = vec2(0.0, 0.12 + 0.12 * gridCell);
    if (shore.b > 0.0 && shore.r > -1.1 * waterParams.surfTimes.x){
        vec2 surf = getSurf(v_gridPosition, shore, waterParams.surf, waterParams.surfTimes, waterParams.surfWay.xy);
        surf *= clamp(2.0 * waterParams.surf.x / gridCell - 0.5, 0.0, 1.0);
        worldPos.y += surf.x;
        vec2 rise = surf.y * getInland(v_gridPosition, shore.r);
        v_normal = normalize(vec3(v_normal.x / v_normal.y - rise.x, 1.0, v_normal.z / v_normal.y - rise.y));

        // cover the sand, the pixels find the water behind
        if (shore.r < getSurfReach(shore, waterParams.surf) + 6.0){
            float ground = waterParams.modelMatrix[3].y + shore.g;
            v_cover.x = max(ground + v_cover.y - worldPos.y, 0.0);
            worldPos.y += v_cover.x;
        }
    }
#endif

    v_position = worldPos.xyz;

    gl_Position = waterParams.viewProjectionMatrix * worldPos;
    gl_Position = snapToPixel(gl_Position, waterParams.pixelSnap);
    #ifdef IS_VULKAN
        // GL [-1,1] to Vulkan [0,1] depth range (spirv-cross fixup_clipspace equivalent)
        gl_Position.z = (gl_Position.z + gl_Position.w) * 0.5;
    #endif
}
