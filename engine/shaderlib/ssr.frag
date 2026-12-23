#version 450

// Screen-space reflections (linear ray-march + binary refinement).
// Reconstructs the view-space position from the G-buffer packed depth
// (u_depthTexture) and reads the view-space surface normal from the G-buffer
// (u_gbufferTexture), reflects the view vector about the normal, marches the
// reflected ray across the screen, the same number of pixels a step, and samples
// the offscreen scene color where the ray hits screen geometry.
// Output: rgb = reflected color, a = reflection coverage/mask in [0,1]. The
// physical reflectance (Fresnel / GGX BRDF) is applied later by the composite.
//
// Orientation: the G-buffer keeps the target's own orientation while the scene
// color was rendered flipped into the offscreen, so on GL the two differ by a Y
// flip (misc.z). This fragment writes the SSR buffer in scene-color (composite)
// space: the G-buffer coordinate for this fragment is the flipped texcoord, and a
// hit's scene color is sampled back in scene-color space.

#ifndef SSR_MAX_STEPS
#define SSR_MAX_STEPS 128
#endif

#define SSR_BINARY_STEPS 6

in vec2 v_texcoord;
out vec4 frag_color;

uniform texture2D u_depthTexture;
uniform sampler u_depth_smp;
uniform texture2D u_gbufferTexture;
uniform sampler u_gbuffer_smp;
uniform texture2D u_sceneColorTexture;
uniform sampler u_sceneColor_smp;

uniform u_fs_ssrParams {
    mat4 projection;
    mat4 invProjection;
    vec4 params;     // x = maxDistance, y = thickness, z = intensity, w = maxSteps
    vec4 misc;       // xy = 1/depthTextureSize, z = flip depth<->color Y, w = glossy-blur amount
} ssr;

#include "includes/depth_util.glsl"
#include "includes/octahedral.glsl"
#include "includes/valid_color.glsl"
#include "includes/reflection_spread.glsl"

float sampleDepth(vec2 uv){
    // Explicit LOD keeps the D3D11 ray-march loop dynamic.
    return decodeDepth(textureLod(sampler2D(u_depthTexture, u_depth_smp), uv, 0.0));
}

// No per-backend depth range here: the G-buffer packs 0.5*z/w + 0.5 taken before
// the API clip-space fixup, so [-1,1] always matches invProjection. Y does need
// the per-backend mapping, see depth_util.glsl.
vec3 reconstructViewPos(vec2 uv, float depth01){
    vec3 ndc = vec3(uv.x * 2.0 - 1.0, depthUVToNDCY(uv.y), depth01 * 2.0 - 1.0);
    vec4 view = ssr.invProjection * vec4(ndc, 1.0);
    return view.xyz / view.w;
}

// normal at a view-space position, oriented toward the camera
vec3 readNormal(vec4 gbuffer, vec3 viewPos){
    vec3 n = octDecode(gbuffer.rg);
    return (dot(n, viewPos) > 0.0) ? -n : n;
}

void main(){
    bool flip = ssr.misc.z > 0.5;

    // depth-space coordinate for this (scene-color space) fragment
    vec2 d = v_texcoord;
    if (flip) d.y = 1.0 - d.y;

    float depth01 = sampleDepth(d);
    if (depth01 >= 1.0){ // background
        frag_color = vec4(0.0);
        return;
    }

    vec3 P = reconstructViewPos(d, depth01);

    // View-space surface normal from the G-buffer (octahedral .rg). This is the real
    // geometric/shading normal of the surface rather than one reconstructed from the
    // depth gradient, so reflections follow curvature and detail correctly.
    vec4 g = texture(sampler2D(u_gbufferTexture, u_gbuffer_smp), d);
    vec3 n = readNormal(g, P);

    float roughness = g.b;
    if (roughness >= SSR_MAX_ROUGHNESS){ // too rough
        frag_color = vec4(0.0);
        return;
    }

    // view-space reflection ray (camera at origin looking down -Z)
    vec3 V = normalize(P);
    vec3 R = normalize(reflect(V, n));

    float maxDistance = ssr.params.x;
    float thickness = ssr.params.y;

    // a ray toward the camera stops before it
    float reach = (R.z > 0.0) ? min(maxDistance, max(-0.95 * P.z / R.z, 0.0)) : maxDistance;
    vec3 rayEnd = P + R * reach;
    vec4 startClip = ssr.projection * vec4(P, 1.0);
    vec4 endClip = ssr.projection * vec4(rayEnd, 1.0);

    // values over w change evenly along the screen
    float startK = 1.0 / startClip.w;
    float endK = 1.0 / endClip.w;
    vec3 startQ = P * startK;
    vec3 endQ = rayEnd * endK;
    vec2 endUV = vec2(endClip.x * endK * 0.5 + 0.5, ndcYToDepthUV(endClip.y * endK));

    // up to the screen edge, the steps spread over the pixels it crosses
    vec2 path = endUV - d;
    vec2 toEdge = (step(vec2(0.0), path) - d) / (path + vec2(equal(path, vec2(0.0))) * 1.0e-6);
    float span = clamp(min(toEdge.x, toEdge.y), 0.0, 1.0);
    float pixels = length(path * span / ssr.misc.xy);
    int steps = int(min(ceil(pixels), min(ssr.params.w, float(SSR_MAX_STEPS))));

    // Glossy reflections start within the first step, which breaks up the banding of
    // the march and the blur smooths out; sharp ones keep every pixel of it.
    float ign = fract(52.9829189 * fract(dot(gl_FragCoord.xy, vec2(0.06711056, 0.00583715))));
    float jitter = ign * clamp(0.25 * reflectionSpread(roughness, ssr.misc.w), 0.0, 1.0);

    bool hit = false;
    vec2 hitUV = vec2(0.0);
    float hitTravel = 0.0;
    float hitDepth = 0.0; // how far behind the surface

    float previous = 0.0;
    float previousZ = P.z;
    for (int i = 0; i < SSR_MAX_STEPS; ++i){
        if (i >= steps) break;
        float current = span * (float(i + 1) - jitter) / float(steps);
        float rayZ = mix(startQ.z, endQ.z, current) / mix(startK, endK, current);

        vec2 uv = mix(d, endUV, current);
        float sd = sampleDepth(uv);
        float surfaceZ = reconstructViewPos(uv, sd).z;

        // some of this step lies behind the surface, no farther than the thickness
        if (sd < 1.0 && rayZ < surfaceZ && max(rayZ, previousZ) > surfaceZ - thickness){
            // binary search between the last step (in front) and this one (behind) to
            // refine the intersection
            float a = previous;
            float b = current;
            for (int j = 0; j < SSR_BINARY_STEPS; ++j){
                float middle = 0.5 * (a + b);
                vec2 muv = mix(d, endUV, middle);
                float mz = mix(startQ.z, endQ.z, middle) / mix(startK, endK, middle);
                if (reconstructViewPos(muv, sampleDepth(muv)).z > mz) b = middle; else a = middle;
            }
            hitUV = mix(d, endUV, b);
            vec3 rayPos = mix(startQ, endQ, b) / mix(startK, endK, b);
            vec3 surfacePos = reconstructViewPos(hitUV, sampleDepth(hitUV));

            // from behind it is not what the camera sees, as when a bump sends the ray into its own surface
            vec3 hitNormal = readNormal(textureLod(sampler2D(u_gbufferTexture, u_gbuffer_smp), hitUV, 0.0), surfacePos);
            if (dot(hitNormal, R) < 0.0){
                hitDepth = surfacePos.z - rayPos.z;
                hitTravel = length(rayPos - P);
                hit = true;
                break;
            }
        }
        previous = current;
        previousZ = rayZ;
    }

    if (!hit){
        frag_color = vec4(0.0);
        return;
    }

    // sample the scene color in composite (scene-color) space
    vec2 cuv = hitUV;
    if (flip) cuv.y = 1.0 - cuv.y;
    // a broken pixel reflects black instead of spreading through the blur
    vec3 reflColor = validColor(texture(sampler2D(u_sceneColorTexture, u_sceneColor_smp), cuv).rgb);

    // --- confidence / coverage mask ---
    // The mask is COVERAGE only (no Fresnel): the composite applies the physically
    // correct reflectance (the GGX environment BRDF, which includes metal F0) when it
    // blends this reflection over the IBL specular. Baking Fresnel here too would
    // double-count it and under-weight metals.
    //
    // screen-edge fade so reflections vanish smoothly at the borders
    vec2 fadeMin = smoothstep(vec2(0.0), vec2(0.15), hitUV);
    vec2 fadeMax = vec2(1.0) - smoothstep(vec2(0.85), vec2(1.0), hitUV);
    float edgeFade = fadeMin.x * fadeMin.y * fadeMax.x * fadeMax.y;

    // ray-length fade: confidence drops as the ray travels further
    float distFade = 1.0 - smoothstep(0.0, maxDistance, hitTravel);

    // a ray that passes behind a surface may miss it, less certain the deeper it goes
    float depthFade = 1.0 - smoothstep(0.25 * thickness, thickness, hitDepth);

    // roughness fade: hands rough surfaces over to the IBL
    float roughnessFade = 1.0 - smoothstep(0.5 * SSR_MAX_ROUGHNESS, SSR_MAX_ROUGHNESS, roughness);

    float mask = edgeFade * distFade * depthFade * roughnessFade;

    frag_color = vec4(reflColor, mask);
}
