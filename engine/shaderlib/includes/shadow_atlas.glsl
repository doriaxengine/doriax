// lookups in the shadow atlases; needs depth_util.glsl, uShadows and u_shadowPointAtlas

int directionToCubeFace(vec3 dir) {
    vec3 absDir = abs(dir);
    if (absDir.x > absDir.y && absDir.x > absDir.z){
        return dir.x > 0.0 ? 0 : 1;
    }
    if (absDir.y > absDir.z){
        return dir.y > 0.0 ? 2 : 3;
    }
    return dir.z > 0.0 ? 4 : 5;
}

vec2 cubeFaceUV(vec3 dir, int face) {
    vec3 n = normalize(dir);
    vec2 uv;
    if (face == 0){
        uv = vec2(-n.z, -n.y) / abs(n.x);
    }else if (face == 1){
        uv = vec2( n.z, -n.y) / abs(n.x);
    }else if (face == 2){
        uv = vec2( n.x,  n.z) / abs(n.y);
    }else if (face == 3){
        uv = vec2( n.x, -n.z) / abs(n.y);
    }else if (face == 4){
        uv = vec2( n.x, -n.y) / abs(n.z);
    }else{
        uv = vec2(-n.x, -n.y) / abs(n.z);
    }
    return uv * 0.5 + 0.5;
}

vec2 getShadowAtlasUV(vec4 rect, vec2 uv) {
    vec2 atlasUV = rect.xy + uv * rect.zw;
    #ifndef IS_GLSL
        // Slots are placed with sokol's bottom-left viewport convention, but only
        // GL stores and samples render targets bottom-up. The flip is applied to
        // the whole-atlas coordinate, so it relocates the slot as well.
        atlasUV.y = 1.0 - atlasUV.y;
    #endif
    return atlasUV;
}

#ifndef DIRECTIONAL_LIGHTS_ONLY
vec4 getShadowCubeMap(int baseIndex, vec3 coords) {
    vec3 dir = normalize(coords);
    int face = directionToCubeFace(dir);
    vec2 uv = cubeFaceUV(dir, face);
    int slot = baseIndex + face;
    vec4 rect = uShadows.pointAtlasRect[slot];
    // half-texel inset keeps the lookup inside this cube-face tile (no cross-face bleed)
    vec2 inset = 0.5 / vec2(uShadows.pointBias_texSize_nearFar[slot].y);
    uv = clamp(uv, inset, 1.0 - inset);
    vec2 atlasUV = getShadowAtlasUV(rect, uv);
    // the atlas has no mips; implicit derivatives in this loop hang the GPU on some GL drivers
    return textureLod(sampler2D(u_shadowPointAtlas, u_shadowPointAtlas_smp), atlasUV, 0.0);
}

// use a calculated near-far, not a real camera near-far
float distanceToDepthValue(vec3 distance, vec2 calcNearFar){
    //https://stackoverflow.com/questions/48654578/omnidirectional-lighting-in-opengl-glsl-4-1
    //https://stackoverflow.com/questions/10786951/omnidirectional-shadow-mapping-with-depth-cubemap    

    vec3 absv = abs(distance);
    float z   = max(absv.x, max(absv.y, absv.z));
    return calcNearFar.x + calcNearFar.y / z;
}

float shadowCubeCompare(int shadowMapIndex, float currentDepth, float bias, vec3 texCoords){
    float closestDepth = decodeDepth(getShadowCubeMap(shadowMapIndex, texCoords));

    if(currentDepth - bias > closestDepth)
        return 1;

    return 0;
}
#endif
