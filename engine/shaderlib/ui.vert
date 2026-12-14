#version 450

uniform u_vs_uiParams {
    mat4 mvpMatrix;
    vec4 pixelSnap;
} uiParams;

in vec3 a_position;

#ifdef HAS_VERTEX_COLOR_VEC3
    in vec3 a_color;
    out vec3 v_color;
#endif

#ifdef HAS_VERTEX_COLOR_VEC4
    in vec4 a_color;
    out vec4 v_color;
#endif

#ifdef HAS_RICH_TEXT
    in vec4 a_color;
    in vec4 a_glyph; // see applyTextEffects, 1 in w for an icon
    out vec4 v_color;
    out float v_icon;
#endif

// every UI buffer has UVs, the hooks read them without a texture too
#if defined(HAS_TEXTURE) || defined(HAS_FONTATLAS_TEXTURE) || defined(HOOK_UV1)
    in vec2 a_texcoord1;
#endif
#if defined(HAS_TEXTURE) || defined(HAS_FONTATLAS_TEXTURE) || defined(HOOK_FRAGMENT_UV1)
    out vec2 v_uv1;
#endif
#ifdef HOOK_FRAGMENT_POSITION
    out vec3 v_hookPosition;
#endif
#ifdef HOOK_FRAGMENT_CHARACTER
    out float v_character;
#endif
#ifdef HOOK_FRAGMENT_FX
    out vec4 v_fx;
#endif



#include "includes/parameters_vs.glsl"
#include "includes/pixel_snap.glsl"
#ifdef HAS_RICH_TEXT
    #include "includes/text_effects.glsl"
#endif
#ifdef USE_VERTEX_HOOKS
    #include "includes/hooks_vs.glsl"
#endif

void main() {
    loadShaderParameters();

    #if defined(HAS_VERTEX_COLOR_VEC3) || defined(HAS_VERTEX_COLOR_VEC4)
        v_color = a_color;
    #endif

    #if defined(HAS_TEXTURE) || defined(HAS_FONTATLAS_TEXTURE) || defined(HOOK_FRAGMENT_UV1)
        v_uv1 = a_texcoord1;
    #endif

    vec3 position = a_position;

    #ifdef HAS_RICH_TEXT
        v_color = getTextColor(a_color);
        v_icon = a_glyph.w;
        TextGlyph glyph = applyTextEffects(a_glyph, position.xy, v_color);
        #ifdef HOOK_FRAGMENT_CHARACTER
            v_character = glyph.character;
        #endif
        #ifdef HOOK_FRAGMENT_FX
            v_fx = glyph.fx;
        #endif
    #endif

    #ifdef USE_VERTEX_OFFSET
        VertexContext context = getVertexContext(position, (paramsVS.effect_modelToWorld * vec4(position, 1.0)).xyz, mat4(1.0));
        #ifdef HAS_RICH_TEXT
            context.character = glyph.character;
            context.fx = glyph.fx;
        #endif
        position += getModelOffset(context);
    #endif
    #ifdef HOOK_FRAGMENT_POSITION
        v_hookPosition = (paramsVS.effect_modelToWorld * vec4(position, 1.0)).xyz;
    #endif

    gl_Position = uiParams.mvpMatrix * vec4(position, 1.0);
    gl_Position = snapToPixel(gl_Position, uiParams.pixelSnap);
    #ifdef IS_VULKAN
        // GL [-1,1] to Vulkan [0,1] depth range (spirv-cross fixup_clipspace equivalent)
        gl_Position.z = (gl_Position.z + gl_Position.w) * 0.5;
    #endif
}