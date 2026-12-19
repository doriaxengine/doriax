#version 450

// Bloom: one half-size level down, 13 taps; the first level keeps what passes the threshold

in vec2 v_texcoord;
out vec4 frag_color;

#include "includes/bloom_down.glsl"

void main(){
    vec2 texel = bloom.params.xy;
    vec2 uv = v_texcoord;

    vec3 a = readSource(uv + texel * vec2(-2.0, -2.0));
    vec3 b = readSource(uv + texel * vec2( 0.0, -2.0));
    vec3 c = readSource(uv + texel * vec2( 2.0, -2.0));
    vec3 d = readSource(uv + texel * vec2(-2.0,  0.0));
    vec3 e = readSource(uv);
    vec3 f = readSource(uv + texel * vec2( 2.0,  0.0));
    vec3 g = readSource(uv + texel * vec2(-2.0,  2.0));
    vec3 h = readSource(uv + texel * vec2( 0.0,  2.0));
    vec3 i = readSource(uv + texel * vec2( 2.0,  2.0));
    vec3 j = readSource(uv + texel * vec2(-1.0, -1.0));
    vec3 k = readSource(uv + texel * vec2( 1.0, -1.0));
    vec3 l = readSource(uv + texel * vec2(-1.0,  1.0));
    vec3 m = readSource(uv + texel * vec2( 1.0,  1.0));

    frag_color = filterBloom(a, b, c, d, e, f, g, h, i, j, k, l, m);
}
