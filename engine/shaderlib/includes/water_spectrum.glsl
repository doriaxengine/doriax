#define WATER_TILES 3 // as in WaterSpectrum.h

// Where the world point p is in the maps of a tile of an ocean.
// tile: xy = axis over its size, z = texel size, w = half a texel (0-1)
vec2 getWaterTileUV(vec4 tile, vec2 p){
    return vec2(dot(p, tile.xy), dot(p, vec2(-tile.y, tile.x))) + tile.w;
}
