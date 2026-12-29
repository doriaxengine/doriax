#version 450

out vec4 g_finalColor;

#ifdef HAS_TEXTURE
    in float v_pointrotation;
#endif

in float v_pointflip;

#ifdef HAS_VERTEX_COLOR_VEC3
    in vec3 v_color;
#endif
#ifdef HAS_VERTEX_COLOR_VEC4
    in vec4 v_color;
#endif

#ifdef HAS_TEXTURERECT
    in vec4 v_texturerect;
#endif

#ifdef HAS_TEXTURE
    uniform texture2D u_pointsTexture;
    uniform sampler u_points_smp;
#endif
#ifdef HOOK_FRAGMENT_POSITION
    in vec3 v_hookPosition;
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
    #ifdef HAS_VERTEX_COLOR_VEC4
        color = v_color;
    #endif

   return color;
}

// the corners of a turned point, where an atlas has the next pictures
bool outsideTexture = false;

// from the top left corner, also in a Y-flipped pass
vec2 getPointCoord(){
    vec2 coord = gl_PointCoord;
    if (v_pointflip > 0.5)
        coord.y = 1.0 - coord.y;
    #ifdef HAS_TEXTURE
        if (v_pointrotation != 0.0){
            coord = vec2(cos(v_pointrotation) * (coord.x - 0.5) + sin(v_pointrotation) * (coord.y - 0.5) + 0.5,
                         cos(v_pointrotation) * (coord.y - 0.5) - sin(v_pointrotation) * (coord.x - 0.5) + 0.5);
            outsideTexture = any(greaterThan(abs(coord - 0.5), vec2(0.5)));
        }
        #ifdef HAS_TEXTURERECT
            // half a texel inside, or the filter takes in the next picture
            vec2 size = vec2(textureSize(sampler2D(u_pointsTexture, u_points_smp), 0)) * abs(v_texturerect.zw);
            vec2 inset = min(0.5 / size, 0.5);
            coord = clamp(coord, inset, 1.0 - inset) * v_texturerect.zw + v_texturerect.xy;
        #endif
    #endif
    return coord;
}

vec4 getBaseColor(){
    vec4 baseColor = vec4(1.0, 1.0, 1.0, 1.0);
    #ifdef HAS_TEXTURE
        baseColor *= sRGBToLinear(texture(sampler2D(u_pointsTexture, u_points_smp), getPointCoord()));
    #endif
    return baseColor * getVertexColor();
}

#ifdef USE_FRAGMENT_HOOKS
    // the parts of the built-in color, sampled once
    FragmentContext getPointsContext(){
        FragmentContext context;
        context.worldPosition = vec3(0.0);
        #ifdef HOOK_FRAGMENT_POSITION
            context.worldPosition = v_hookPosition;
        #endif
        context.uv1 = getPointCoord();
        context.color = getVertexColor();
        context.textureColor = vec4(1.0);
        #ifdef HAS_TEXTURE
            context.textureColor = sRGBToLinear(texture(sampler2D(u_pointsTexture, u_points_smp), context.uv1));
        #endif
        context.tint = vec4(1.0);
        context.pixel = gl_FragCoord.xy;
        context.character = 0.0;
        context.fx = vec4(0.0);
        return context;
    }
#endif

void main() {  
    loadShaderParameters();

    #ifdef USE_FRAGMENT_HOOKS
        FragmentContext context = getPointsContext();
        vec4 color = context.textureColor * context.color;
        color.a *= keepHookInputs(context);
        color = getColor(context, color);
    #else
        vec4 color = getBaseColor();
    #endif

    // after the texture, whose derivatives a discarded neighbor would spoil
    if (outsideTexture)
        discard;

    g_finalColor = (vec4(linearTosRGB(color.rgb), color.a));
}