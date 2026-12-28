#version 450

uniform u_fs_uiParams {
    vec4 color;
} uiParams;

out vec4 g_finalColor;

#ifdef HAS_VERTEX_COLOR_VEC3
    in vec3 v_color;
#endif
#if defined(HAS_VERTEX_COLOR_VEC4) || defined(HAS_RICH_TEXT)
    in vec4 v_color;
#endif
#ifdef HAS_RICH_TEXT
    in float v_icon;
    uniform texture2D u_iconTexture;
    uniform sampler u_icon_smp;
#endif

#if defined(HAS_TEXTURE) || defined(HAS_FONTATLAS_TEXTURE)
    uniform texture2D u_uiTexture;
    uniform sampler u_ui_smp;
#endif
#if defined(HAS_TEXTURE) || defined(HAS_FONTATLAS_TEXTURE) || defined(HOOK_FRAGMENT_UV1)
    in vec2 v_uv1;
#endif
#ifdef HOOK_FRAGMENT_POSITION
    in vec3 v_hookPosition;
#endif
#ifdef HOOK_FRAGMENT_CHARACTER
    in float v_character;
#endif
#ifdef HOOK_FRAGMENT_FX
    in vec4 v_fx;
#endif

#include "includes/srgb.glsl"

#include "includes/parameters_fs.glsl"
#ifdef USE_FRAGMENT_HOOKS
    #include "includes/hooks_color_fs.glsl"
#endif

vec4 getVertexColor(){
   vec4 color = vec4(1.0, 1.0, 1.0, 1.0);

    #ifdef HAS_VERTEX_COLOR_VEC3
        color.rgb = v_color.rgb;
    #endif
    #if defined(HAS_VERTEX_COLOR_VEC4) || defined(HAS_RICH_TEXT)
        color = v_color;
    #endif

   return color;
}

vec4 getTextureColor(){
    vec4 color = vec4(1.0);

    #ifdef HAS_TEXTURE
        color = sRGBToLinear(texture(sampler2D(u_uiTexture, u_ui_smp), v_uv1));
    #endif
    #ifdef HAS_FONTATLAS_TEXTURE
        color.a = texture(sampler2D(u_uiTexture, u_ui_smp), v_uv1).r;
    #endif
    #ifdef HAS_RICH_TEXT
        vec4 icon = texture(sampler2D(u_iconTexture, u_icon_smp), v_uv1);
        if (v_icon > 0.5)
            color = vec4(sRGBToLinear(icon.rgb), icon.a);
    #endif

    return color;
}

vec4 getBaseColor(){
    return uiParams.color * getTextureColor() * getVertexColor();
}

#ifdef USE_FRAGMENT_HOOKS
    // the parts of the built-in color, sampled once
    FragmentContext getUIContext(){
        FragmentContext context;
        context.worldPosition = vec3(0.0);
        context.uv1 = vec2(0.0);
        context.character = 0.0;
        context.fx = vec4(0.0);
        #ifdef HOOK_FRAGMENT_POSITION
            context.worldPosition = v_hookPosition;
        #endif
        #ifdef HOOK_FRAGMENT_CHARACTER
            context.character = v_character;
        #endif
        #ifdef HOOK_FRAGMENT_FX
            context.fx = v_fx;
        #endif
        #if defined(HAS_TEXTURE) || defined(HAS_FONTATLAS_TEXTURE) || defined(HOOK_FRAGMENT_UV1)
            context.uv1 = v_uv1;
        #endif
        context.color = getVertexColor();
        context.textureColor = getTextureColor();
        context.tint = uiParams.color;
        context.pixel = gl_FragCoord.xy;
        return context;
    }
#endif

void main() {  
    loadShaderParameters();

    #ifdef USE_FRAGMENT_HOOKS
        FragmentContext context = getUIContext();
        vec4 color = context.tint * context.textureColor * context.color;
        color.a *= keepHookInputs(context);
        color = getColor(context, color);
    #else
        vec4 color = getBaseColor();
    #endif

    // the empty pixels write no depth, glass behind shows
    if (color.a < 0.001)
        discard;

    g_finalColor = (vec4(linearTosRGB(color.rgb), color.a));
}