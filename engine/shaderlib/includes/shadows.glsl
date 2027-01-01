// The PCF bounds come from a uniform, so every backend clamps them to the range
// the engine can set: a loop the GPU cannot bound is a device hang, not a glitch.
#ifdef IS_HLSL
// HLSL unrolls any loop holding a texture lookup, so the PCF bound has to be a
// constant and its taps multiply with the light loop around it.
// Capping keeps that compilable: MEDIUM and HIGH quality render as LOW here.
const int MAX_PCF_RADIUS = 1;   // 3x3 kernel
const int MAX_PCF_RINGS = 1;    // center + 1 ring
#else
const int MAX_PCF_RADIUS = 3;   // 7x7 kernel, ShadowQuality::HIGH
const int MAX_PCF_RINGS = 3;    // center + 3 rings, ShadowQuality::HIGH
#endif

struct Shadow{
    float maxBias;
    float minBias;
    vec2 mapSize;
    vec2 nearFar;
    vec4 atlasRect;

    vec4 lightProjPos;
};

// affine in position and normal, so projecting the interpolated values is exact
vec4 getLightProjPos(int index){
    vec3 position = v_position;
    #ifdef SHADOW_OFFSET_NORMAL
        position += SHADOW_OFFSET_NORMAL * uShadows.shadowParams[index].x;
    #endif
    return uShadows.lightVPMatrix[index] * vec4(position, 1.0);
}

Shadow getShadow2DConf(int index){
    return Shadow(
        uShadows.bias_texSize_nearFar[index].x,
        uShadows.bias_texSize_nearFar[index].x / 10.0,
        uShadows.bias_texSize_nearFar[index].yy,
        uShadows.bias_texSize_nearFar[index].zw,
        uShadows.atlasRect[index],
        getLightProjPos(index)
    );
}

#ifndef DIRECTIONAL_LIGHTS_ONLY
Shadow getShadowCubeConf(int baseIndex){
    return Shadow(
        uShadows.pointBias_texSize_nearFar[baseIndex].x,
        uShadows.pointBias_texSize_nearFar[baseIndex].x / 10.0,
        uShadows.pointBias_texSize_nearFar[baseIndex].yy,
        uShadows.pointBias_texSize_nearFar[baseIndex].zw,
        uShadows.pointAtlasRect[baseIndex],
        vec4(0.0)
    );
}
#endif

#include "includes/shadow_atlas.glsl"

float shadowCompare(int shadowMapIndex, float currentDepth, float bias, vec2 texCoords){
    vec4 rect = uShadows.atlasRect[shadowMapIndex];
    vec3 atlasPos = vec3(getShadowAtlasUV(rect, texCoords), currentDepth - bias);
    // no gradient, for which Direct3D unrolls the loops around it
    float visibility = textureLod(sampler2DShadow(u_shadowAtlas, u_shadowAtlas_smp), atlasPos, 0.0);
    return 1.0 - visibility;
}

float shadowCalculationAux(int shadowMapIndex, Shadow shadowConf, float NdotL){
    float shadow = 0.0;

    vec3 proj_coords = shadowConf.lightProjPos.xyz / shadowConf.lightProjPos.w;

    // proj_coords is in [-1,1] range, transform to [0,1] range
    proj_coords = proj_coords * 0.5 + 0.5;
    float currentDepth = proj_coords.z;

    float bias = max(shadowConf.maxBias * (1.0 - NdotL), shadowConf.minBias);

    // proj_coords.xy is slot-local [0,1]; shadowCompare() applies the atlasRect scale.
    // Clamp every lookup to the slot interior (half-texel inset) so PCF taps near a
    // slot edge can never bleed into a neighbouring atlas tile (another light/cascade).
    vec2 texel_size = 1.0 / shadowConf.mapSize;
    vec2 slotMin = 0.5 * texel_size;
    vec2 slotMax = 1.0 - 0.5 * texel_size;

    // PCF kernel radius from the scene's shadow quality (cameraDir.w), uniform-driven
    // so quality changes need no shader rebuild: 0 = 1 tap, 1 = 3x3, 2 = 5x5, 3 = 7x7
    int pcfRadius = clamp(int(lighting.cameraDir.w), 0, MAX_PCF_RADIUS);

    // the (2r+1)^2 box of bilinear taps weighs texels [1-f, 1, .., 1, f] per axis;
    // one bilinear fetch per texel pair, placed by the weights, gives the same result
    vec2 texelPos = proj_coords.xy * shadowConf.mapSize - 0.5;
    vec2 base = floor(texelPos);
    vec2 f = texelPos - base;

    if (pcfRadius == 1){

        // the default, without the loops below: they cost more than its four taps
        vec2 w0 = 2.0 - f;
        vec2 w1 = 1.0 + f;
        vec2 uv0 = clamp((base - 0.5 + 1.0 / w0) * texel_size, slotMin, slotMax);
        vec2 uv1 = clamp((base + 1.5 + f / w1) * texel_size, slotMin, slotMax);
        shadow += w0.x * w0.y * shadowCompare(shadowMapIndex, currentDepth, bias, uv0);
        shadow += w1.x * w0.y * shadowCompare(shadowMapIndex, currentDepth, bias, vec2(uv1.x, uv0.y));
        shadow += w0.x * w1.y * shadowCompare(shadowMapIndex, currentDepth, bias, vec2(uv0.x, uv1.y));
        shadow += w1.x * w1.y * shadowCompare(shadowMapIndex, currentDepth, bias, uv1);
        shadow /= 9.0;

    #ifndef IS_HLSL
    } else if (pcfRadius > 1){

        for (int kx = 0; kx <= MAX_PCF_RADIUS; ++kx) {
            if (kx > pcfRadius) break;
            float wx0 = (kx == 0) ? 1.0 - f.x : 1.0;
            float wx1 = (kx == pcfRadius) ? f.x : 1.0;
            float wx = wx0 + wx1;
            float ox = float(-pcfRadius + 2 * kx) + wx1 / wx + 0.5;
            for (int ky = 0; ky <= MAX_PCF_RADIUS; ++ky) {
                if (ky > pcfRadius) break;
                float wy0 = (ky == 0) ? 1.0 - f.y : 1.0;
                float wy1 = (ky == pcfRadius) ? f.y : 1.0;
                float wy = wy0 + wy1;
                float oy = float(-pcfRadius + 2 * ky) + wy1 / wy + 0.5;
                vec2 sampleCoord = clamp((base + vec2(ox, oy)) * texel_size, slotMin, slotMax);
                shadow += wx * wy * shadowCompare(shadowMapIndex, currentDepth, bias, sampleCoord);
            }
        }
        float pcfTaps = float(2 * pcfRadius + 1);
        shadow /= pcfTaps * pcfTaps;
    #endif

    } else {

        shadow = shadowCompare(shadowMapIndex, currentDepth, bias, clamp(proj_coords.xy, slotMin, slotMax));

    }

    // keep the shadow at 0.0 when outside the far_plane region of the light's frustum.
    if(proj_coords.z > 1.0)
        shadow = 0.0;

    return shadow;
}

float shadowCalculationPCF(int shadowMapIndex, float NdotL) {
    Shadow shadowConf = getShadow2DConf(shadowMapIndex);

    return shadowCalculationAux(shadowMapIndex, shadowConf, NdotL);
}

// Past a split the finer cascade still covers a band (its shadowParams.y) where the next one fades in.
float shadowCascadedCalculationPCF(int shadowMapIndex, int numShadowCascades, vec3 splits, float viewDepth, float NdotL) {
    int c = int(viewDepth > splits.x) + int(viewDepth > splits.y) + int(viewDepth > splits.z);
    #if MAX_SHADOWCASCADES > 4
        for (int i = 3; i < MAX_SHADOWCASCADES - 1; i++)
            if (i < numShadowCascades && viewDepth > uShadows.bias_texSize_nearFar[shadowMapIndex + i].w) c++;
    #endif
    c = min(c, numShadowCascades - 1);
    int index = shadowMapIndex + c;
    vec2 nearFar = uShadows.bias_texSize_nearFar[index].zw;
    if (viewDepth < nearFar.x || viewDepth > nearFar.y)
        return 0.0;

    float shadow = shadowCalculationAux(index, getShadow2DConf(index), NdotL);

    if (c > 0){
        float band = uShadows.shadowParams[index - 1].y;
        float t = (band > 0.0) ? (viewDepth - nearFar.x) / band : 1.0;
        if (t < 1.0){
            float finer = shadowCalculationAux(index - 1, getShadow2DConf(index - 1), NdotL);
            shadow = mix(finer, shadow, smoothstep(0.0, 1.0, t));
        }
    }

    // no line where the shadows end
    float endFade = uShadows.shadowParams[index].z;
    if (endFade > 0.0)
        shadow *= 1.0 - smoothstep(nearFar.y - endFade, nearFar.y, viewDepth);

    return shadow;
}

#ifndef DIRECTIONAL_LIGHTS_ONLY
float shadowCubeCalculationPCF(int shadowMapIndex, vec3 fragToLight, float NdotL) {
    Shadow shadowConf = getShadowCubeConf(shadowMapIndex);

    float currentDepth = distanceToDepthValue(fragToLight, shadowConf.nearFar);

    float shadow = 0.0;

    float bias = max(shadowConf.maxBias * (1.0 - NdotL), shadowConf.minBias);

    // PCF ring count from the scene's shadow quality (cameraDir.w), uniform-driven:
    // 0 = 1 tap, 1 = 9 taps (center + 1 ring), 2 = 17 taps, 3 = 25 taps
    int pcfRings = clamp(int(lighting.cameraDir.w), 0, MAX_PCF_RINGS);

    if (pcfRings > 0){

        const vec3 ringOffsets[8] = vec3[](
            vec3( 1.0, 1.0, 1.0), vec3( 1.0,-1.0, 1.0), vec3(-1.0,-1.0, 1.0), vec3(-1.0, 1.0, 1.0),
            vec3( 1.0, 1.0,-1.0), vec3( 1.0,-1.0,-1.0), vec3(-1.0,-1.0,-1.0), vec3(-1.0, 1.0,-1.0)
        );

        float diskRadius = length( fragToLight ) * 0.0005;

        shadow += shadowCubeCompare(shadowMapIndex, currentDepth, bias, fragToLight);
        // Constant bound for HLSL, same reasoning as the 2D kernel above
        #ifdef IS_HLSL
        for (int r = 1; r <= MAX_PCF_RINGS; ++r){
        #else
        for (int r = 1; r <= pcfRings; ++r){
        #endif
            float ringRadius = diskRadius * float(r) / float(pcfRings);
            for (int i = 0; i < 8; ++i){
                shadow += shadowCubeCompare(shadowMapIndex, currentDepth, bias, fragToLight + ringOffsets[i] * ringRadius);
            }
        }
        shadow /= float(1 + 8 * pcfRings);

    } else {

        shadow = shadowCubeCompare(shadowMapIndex, currentDepth, bias, fragToLight);

    }

    return shadow;
}
#endif
