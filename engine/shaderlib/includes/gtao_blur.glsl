uniform texture2D u_gtaoTexture;
uniform sampler u_gtao_smp;
uniform texture2D u_depthTexture;
uniform sampler u_depth_smp;

uniform u_fs_gtaoBlurParams {
    vec4 texelSize;   // xy = 1.0 / textureSize, z = intensity
    vec4 depthParams; // view z = (x * ndc + y) / (z * ndc + w)
    vec4 screen;      // xy = 1 / depth size, zw = depth texels per AO texel
} blurParams;

#include "includes/depth_util.glsl"

#define AO_TERM_SCALE 1.5 // as gtao.frag stores it

// signed: an ortho view sees both sides of its eye
float viewDepth(ivec2 pixel, ivec2 last){
    // the depth texel gtao.frag read here, clamped as the AO taps
    pixel = clamp(pixel, ivec2(0), last);
    vec2 uv = (vec2(ivec2((vec2(pixel) + 0.5) * blurParams.screen.zw)) + 0.5) * blurParams.screen.xy;
    // the cleared background decodes a little past 1.0
    float ndc = min(decodeDepth(textureLod(sampler2D(u_depthTexture, u_depth_smp), uv, 0.0)) * 2.0 - 1.0, 1.0);
    vec4 p = blurParams.depthParams;
    return -(p.x * ndc + p.y) / (p.z * ndc + p.w);
}
