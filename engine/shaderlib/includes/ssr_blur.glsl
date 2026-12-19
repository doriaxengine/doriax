// Premultiplied-alpha Gaussian blur of the SSR result, used to fake glossy (rough)
// reflections. The SSR pass renders with alpha blending into a zero-cleared target,
// so its output is already premultiplied (rgb = reflColor * mask); this blur must
// therefore accumulate rgb directly (NOT rgb*a, which would multiply the mask in a
// second time and darken partial-coverage reflections). Unhit (mask=0) neighbours
// contribute nothing, so no black bleed.
//
// The tap offsets are SCALED by the radius (a fixed circular tap grid spread over
// +/- radius pixels), so the blur ramps smoothly and continuously with the radius
// instead of changing only when the radius crosses integer pixel boundaries.

#ifndef SSR_BLUR_TAPS
#define SSR_BLUR_TAPS 6   // taps per side; kernel is (2*TAPS+1)^2 over a disc
#endif

uniform texture2D u_ssrTexture;
uniform sampler u_ssr_smp;
uniform texture2D u_gbufferTexture;
uniform sampler u_gbuffer_smp;

uniform u_fs_ssrBlurParams {
    vec4 params; // xy = 1/textureSize, z = max radius (pixels), w = flip G-buffer Y
} blur;

float reflectionRadius(vec2 uv){

    // Per-pixel roughness drives the blur amount: a mirror (roughness 0) stays sharp,
    // a rough surface blurs out to the full radius. The G-buffer is in depth space,
    // so sample it with the flip this composite-space pass was given.
    vec2 g = uv;
    if (blur.params.w > 0.5) g.y = 1.0 - g.y;
    float roughness = textureLod(sampler2D(u_gbufferTexture, u_gbuffer_smp), g, 0.0).b;
    return blur.params.z * roughness;
}

vec4 blurReflection(vec2 uv, float radius){
    vec2 texel = blur.params.xy;

    // Both output paths multiply by alpha, so sharp reflections also need straight RGB.
    if (radius < 0.25){
        vec4 s = textureLod(sampler2D(u_ssrTexture, u_ssr_smp), uv, 0.0);
        return vec4(s.rgb / max(s.a, 1e-4), s.a);
    }

    vec3 sumColor = vec3(0.0); // premultiplied reflection color
    float sumMask = 0.0;
    float sumWeight = 0.0;

    float invTaps = 1.0 / float(SSR_BLUR_TAPS);
    for (int j = -SSR_BLUR_TAPS; j <= SSR_BLUR_TAPS; ++j){
        for (int i = -SSR_BLUR_TAPS; i <= SSR_BLUR_TAPS; ++i){
            vec2 unit = vec2(float(i), float(j)) * invTaps; // normalized [-1,1]
            float r2 = dot(unit, unit);
            if (r2 > 1.0) continue; // circular kernel

            float w = exp(-r2 * 2.0); // gaussian over the normalized disc
            vec2 offset = unit * radius * texel; // spread scales with radius
            // Explicit LOD prevents D3D11 from unrolling the blur loops.
            vec4 s = textureLod(sampler2D(u_ssrTexture, u_ssr_smp), uv + offset, 0.0);

            sumColor += s.rgb * w; // s.rgb is already premultiplied (mask baked in)
            sumMask  += s.a * w;
            sumWeight += w;
        }
    }

    // Output straight color (= premultiplied / alpha); the pass's alpha blend then
    // re-premultiplies it, matching the SSR pass and keeping the composite consistent.
    vec3 outColor = (sumMask > 0.0001) ? (sumColor / sumMask) : vec3(0.0);
    float outMask = (sumWeight > 0.0001) ? (sumMask / sumWeight) : 0.0;

    return vec4(outColor, outMask);
}
