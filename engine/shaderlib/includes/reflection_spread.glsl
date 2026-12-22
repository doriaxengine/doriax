// rougher surfaces are left to the IBL
#define SSR_MAX_ROUGHNESS 0.6
#define SSR_BLUR_RADIUS 24.0

// pixels a reflection spreads over: a rough surface has no sharp ones, the setting adds to it
float reflectionSpread(float roughness, float setting){
    if (roughness >= SSR_MAX_ROUGHNESS)
        return 0.0;
    return SSR_BLUR_RADIUS * max(setting * roughness, min(4.0 * roughness * roughness, 1.0));
}
