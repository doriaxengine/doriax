// Premultiplied-alpha Gaussian blur of the SSR result, used to fake glossy (rough)
// reflections, run across the screen and then down it. The SSR pass renders with
// alpha blending into a zero-cleared target, so its output is already premultiplied
// (rgb = reflColor * mask); this blur must therefore accumulate rgb directly (NOT
// rgb*a, which would multiply the mask in a second time and darken partial-coverage
// reflections). Unhit (mask=0) neighbours contribute nothing, so no black bleed.
//
// The tap offsets are SCALED by the radius (the taps spread over +/- radius
// pixels), so the blur ramps smoothly and continuously with the radius instead
// of changing only when the radius crosses integer pixel boundaries.

#define SSR_BLUR_TAPS 12   // most taps per side

uniform texture2D u_ssrTexture;
uniform sampler u_ssr_smp;
uniform texture2D u_gbufferTexture;
uniform sampler u_gbuffer_smp;

uniform u_fs_ssrBlurParams {
    vec4 params; // xy = one pixel along the pass, z = glossy-blur amount, w = flip G-buffer Y
} blur;

#include "includes/reflection_spread.glsl"

float reflectionRadius(vec2 uv){

    // Per-pixel roughness drives the blur amount: a mirror (roughness 0) stays sharp,
    // a rough surface blurs out. The G-buffer is in depth space, so sample it with the
    // flip this composite-space pass was given.
    vec2 g = uv;
    if (blur.params.w > 0.5) g.y = 1.0 - g.y;
    float roughness = textureLod(sampler2D(u_gbufferTexture, u_gbuffer_smp), g, 0.0).b;
    return reflectionSpread(roughness, blur.params.z);
}

vec4 blurReflection(vec2 uv, float radius){
    // Both output paths multiply by alpha, so sharp reflections also need straight RGB.
    if (radius < 0.25){
        vec4 s = textureLod(sampler2D(u_ssrTexture, u_ssr_smp), uv, 0.0);
        return vec4(s.rgb / max(s.a, 1e-4), s.a);
    }

    vec3 sumColor = vec3(0.0); // premultiplied reflection color
    float sumMask = 0.0;
    float sumWeight = 0.0;

    // a small radius needs fewer, about two pixels apart
    int taps = clamp(int(ceil(radius * 0.5)), 2, SSR_BLUR_TAPS);
    for (int i = -taps; i <= taps; ++i){
        float unit = float(i) / float(taps); // normalized [-1,1]
        float w = exp(-unit * unit * 2.0);
        vec2 offset = unit * radius * blur.params.xy; // spread scales with radius
        // Explicit LOD prevents D3D11 from unrolling the blur loop.
        vec4 s = textureLod(sampler2D(u_ssrTexture, u_ssr_smp), uv + offset, 0.0);

        sumColor += s.rgb * w; // s.rgb is already premultiplied (mask baked in)
        sumMask  += s.a * w;
        sumWeight += w;
    }

    // Output straight color (= premultiplied / alpha); the pass's alpha blend then
    // re-premultiplies it, matching the SSR pass and keeping the composite consistent.
    vec3 outColor = (sumMask > 0.0001) ? (sumColor / sumMask) : vec3(0.0);
    float outMask = (sumWeight > 0.0001) ? (sumMask / sumWeight) : 0.0;

    return vec4(outColor, outMask);
}
