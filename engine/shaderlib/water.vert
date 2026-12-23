#version 450

uniform u_vs_waterParams {
    mat4 modelMatrix;
    mat4 viewProjectionMatrix; // Y-flipped for offscreen passes on GL
    vec4 waves[4];             // as in water_waves.glsl, lower where the grid is too coarse for them
    vec4 params;               // x = crest steepness
    vec4 pixelSnap;
} waterParams;

in vec3 a_position;

// in the same order as water.frag, which matches them by location
out vec3 v_position;
out vec3 v_normal;
out vec2 v_gridPosition; // before the waves move it

#include "includes/parameters_vs.glsl"
#include "includes/pixel_snap.glsl"
#include "includes/water_waves.glsl"

void main(){
    loadShaderParameters();

    vec4 worldPos = waterParams.modelMatrix * vec4(a_position, 1.0);
    worldPos.y = waterParams.modelMatrix[3].y; // level even when the entity is tilted
    v_gridPosition = worldPos.xz;

    vec3 tangent = vec3(1.0, 0.0, 0.0);
    vec3 binormal = vec3(0.0, 0.0, 1.0);
    for (int i = 0; i < 4; i++){
        worldPos.xyz += getWaterWave(waterParams.waves[i], v_gridPosition, waterParams.params.x, tangent, binormal);
    }

    v_position = worldPos.xyz;
    v_normal = normalize(cross(binormal, tangent));

    gl_Position = waterParams.viewProjectionMatrix * worldPos;
    gl_Position = snapToPixel(gl_Position, waterParams.pixelSnap);
    #ifdef IS_VULKAN
        // GL [-1,1] to Vulkan [0,1] depth range (spirv-cross fixup_clipspace equivalent)
        gl_Position.z = (gl_Position.z + gl_Position.w) * 0.5;
    #endif
}
