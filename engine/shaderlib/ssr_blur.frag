#version 450

#include "includes/ssr_blur.glsl"

in vec2 v_texcoord;
out vec4 frag_color;

void main(){
    frag_color = blurReflection(v_texcoord, reflectionRadius(v_texcoord));
}
