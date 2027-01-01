// Vertex hooks of a shader file, the same in every pass
#include "includes/parameters_vs.glsl"
#include "includes/instance_normal.glsl"
#include "includes/srgb.glsl"

struct VertexContext {
    vec3 localPosition;   // after morph, skin and terrain
    vec3 worldPosition;   // before the offset
    vec3 normal;          // world space; (0, 1, 0) without normals
    vec2 uv1;             // as the mesh stores it, 0 without the set
    vec2 uv2;
    vec4 color;           // vertex color times instance color, 1 without either
    vec4 instance;        // the instance's custom value, 0 without instancing
    vec3 objectPosition;  // the object's world origin, an instance's own if instanced
    vec3 objectScale;
    mat3 objectToWorld;   // turns the object's directions into world space, scale left out
    float character;      // place of a letter in a rich text, 0 elsewhere
    vec4 fx;              // values of the [fx] tag around it
};

#ifdef HOOK_NORMAL
    // morphed, skinned and instanced, the same in every pass
    vec3 getHookNormal(mat4 boneTransform){
        vec3 normal = getSkinNormal(getMorphNormal(a_normal), boneTransform);
        #ifdef HAS_TERRAIN
            normal = getTerrainSurfaceNormal(normal);
        #endif
        #ifdef HAS_INSTANCING
            normal = instanceNormal(mat3(i_matrix_col1.xyz, i_matrix_col2.xyz, i_matrix_col3.xyz), normal);
        #endif
        return normalize(mat3(HOOK_NORMAL_MATRIX) * normal);
    }
#endif

#ifdef HOOK_TANGENT
    // skinned and instanced like the hook normal; w is the bitangent's sign
    vec4 getHookTangent(mat4 boneTransform){
        vec3 tangent = getSkinTangent(getMorphTangent(a_tangent.xyz), boneTransform);
        #ifdef HAS_INSTANCING
            tangent = mat3(i_matrix_col1.xyz, i_matrix_col2.xyz, i_matrix_col3.xyz) * tangent;
        #endif
        return vec4(normalize(mat3(HOOK_MODEL_MATRIX) * tangent), a_tangent.w);
    }
#endif

#ifdef HOOK_OBJECT
    mat4 getHookObjectMatrix(){
        #ifdef HAS_INSTANCING
            return HOOK_MODEL_MATRIX * getInstanceMatrix();
        #else
            return HOOK_MODEL_MATRIX;
        #endif
    }
#endif

#ifdef HOOK_COLOR
    vec4 getHookColor(){
        vec4 color = vec4(1.0);
        #if defined(HAS_VERTEX_COLOR_VEC3)
            color.rgb = a_color;
        #elif defined(HAS_VERTEX_COLOR_VEC4)
            color = a_color;
        #elif defined(HAS_RICH_TEXT)
            color = getTextColor(a_color);
        #endif
        #ifdef HAS_INSTANCING
            color *= i_color;
        #endif
        return color;
    }
#endif

#ifdef USE_VERTEX_HOOKS
    // the vertex stage of the shader file, mapped in by the shader builder
    #include "shader_hooks_vs.glsl"

    VertexContext getVertexContext(vec3 localPosition, vec3 worldPosition, mat4 boneTransform){
        VertexContext context;
        context.localPosition = localPosition;
        context.worldPosition = worldPosition;
        context.normal = vec3(0.0, 1.0, 0.0);
        context.uv1 = vec2(0.0);
        context.uv2 = vec2(0.0);
        context.color = vec4(1.0);
        context.instance = vec4(0.0);
        context.objectPosition = vec3(0.0);
        context.objectScale = vec3(1.0);
        context.objectToWorld = mat3(1.0);
        context.character = 0.0;
        context.fx = vec4(0.0);
        #ifdef HOOK_OBJECT
            mat4 objectMatrix = getHookObjectMatrix();
            context.objectPosition = objectMatrix[3].xyz;
            context.objectScale = vec3(length(objectMatrix[0].xyz), length(objectMatrix[1].xyz), length(objectMatrix[2].xyz));
            vec3 unscale = 1.0 / max(context.objectScale, vec3(1e-6));
            context.objectToWorld = mat3(objectMatrix[0].xyz * unscale.x, objectMatrix[1].xyz * unscale.y, objectMatrix[2].xyz * unscale.z);
        #endif
        #ifdef HOOK_NORMAL
            context.normal = getHookNormal(boneTransform);
        #endif
        #ifdef HOOK_UV1
            context.uv1 = a_texcoord1;
        #endif
        #ifdef HOOK_UV2
            context.uv2 = a_texcoord2;
        #endif
        #ifdef HOOK_COLOR
            context.color = getHookColor();
        #endif
        #ifdef HOOK_INSTANCE
            context.instance = getInstanceCustom();
        #endif
        return context;
    }
#endif

#ifdef USE_CLIP_POSITION
    // GL offscreen targets render with y flipped, the hook always sees y up
    vec4 getHookClipPosition(VertexContext context, vec4 clipPosition){
        vec4 flip = vec4(1.0, paramsVS.effect_flipY, 1.0, 1.0);
        return getClipPosition(context, clipPosition * flip) * flip;
    }
#endif

#ifdef USE_VERTEX_OFFSET
    vec3 getModelOffset(VertexContext context){
        vec3 offset = getVertexOffset(context);
        float limit = paramsVS.effect_offsetMax;
        if (limit > 0.0 && length(offset) > limit){
            offset = normalize(offset) * limit;
        }

        return mat3(paramsVS.effect_worldToModel) * offset;
    }
#endif
