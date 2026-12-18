uniform u_fs_fog {
    vec4 color_type;
    vec4 density_start_end;
    vec4 eye;              // of the pass; w = 1 for a perspective one
    vec4 forward_skyBlend; // where the pass looks, and how much the fog takes the sky's color
    vec4 skyEnvironment;   // the sky's tint, and its rotation in w (radians)
    vec4 height;          // base Y, falloff, enabled, orthographic near distance
    vec4 reflectionPlane; // world-space plane, zero outside planar reflections
} fog;

#ifdef USE_FROXELS
    uniform texture3D u_fogVolume;
    uniform sampler u_fogVolume_smp;
    uniform u_fs_volume {
        mat4 viewProjection;
        vec4 rangeInfo;
    } volumeFog;
#endif

#ifdef FOG_SKY
    // the sky behind the fragment, sharper the thicker the fog, so far things fade into what is behind them
    vec3 getFogSky(float thickness){
        // an orthographic pass looks one way everywhere
        vec3 d = fog.eye.w > 0.5 ? normalize(v_position - fog.eye.xyz) : fog.forward_skyBlend.xyz;
        // below the horizon the map holds the ground: the view mirrored above it, blurrier the steeper it looks down
        float down = max(-d.y, 0.0);
        d = normalize(vec3(d.x, abs(d.y) + 0.05, d.z));
        float c = cos(fog.skyEnvironment.w);
        float s = sin(fog.skyEnvironment.w);
        d = vec3(c * d.x - s * d.z, d.y, s * d.x + c * d.z);
        // 7 is the map's blurriest mip
        float lod = mix((1.0 - thickness) * 3.0, 7.0, min(2.0 * down, 1.0));
        return sRGBToLinear(FOG_SKY(d, lod)) * fog.skyEnvironment.rgb;
    }
#endif

// Mean relative density along the ray. Density is constant below the base
// and decays exponentially above it. Integrate from the lower endpoint so
// even long downward rays only need exponentials of non-positive values.
float fogHeightWeight(float startY, float endY){
    float low = min(startY, endY) - fog.height.x;
    float high = max(startY, endY) - fog.height.x;
    if (high <= 0.0)
        return 1.0;

    float above = max(low, 0.0);
    float x = fog.height.y * (high - above);
    // Limit of (1 - exp(-x)) / x for horizontal and nearly horizontal rays.
    float mean = x < 0.01 ? 1.0 - 0.5 * x + x * x / 6.0 : (1.0 - exp(-x)) / x;
    if (low >= 0.0)
        return exp(-fog.height.y * above) * mean;
    return mix(1.0, mean, high / (high - low));
}

float heightFogDistance(){
    vec3 ray = v_position - fog.eye.xyz;
    if (fog.eye.w < 0.5){
        // Parallel rays start on the near plane, even when it is behind the eye.
        vec3 forward = fog.forward_skyBlend.xyz;
        ray = forward * max(0.0, dot(ray, forward) - fog.height.w);
    }

    // The reflecting surface already fogs the leg from the viewer to the
    // surface. Keep only the part of this ray between the surface and hit.
    float span = dot(fog.reflectionPlane.xyz, ray);
    if (span > 0.0){
        float side = dot(fog.reflectionPlane, vec4(v_position, 1.0));
        ray *= clamp(side / span, 0.0, 1.0);
    }

    float distanceToHit = length(ray);
    if (fog.height.y > 0.0)
        distanceToHit *= fogHeightWeight(v_position.y - ray.y, v_position.y);
    return distanceToHit;
}

vec3 getFogColor(vec3 color, vec3 coverage){
    int fogType = int(fog.color_type.w);
    vec3 fogColor = fog.color_type.xyz;
    float fogDensity = fog.density_start_end.x;
    float fogLinearStart = fog.density_start_end.z;
    float fogLinearEnd = fog.density_start_end.w;

    float fogFactor = 0.0;
    const float LOG2 = 1.442695;
    float fogDist = fog.height.z > 0.5 ? heightFogDistance() : gl_FragCoord.z / gl_FragCoord.w;
    #ifdef USE_FROXELS
        if (volumeFog.rangeInfo.y > 0.0 && fog.height.z < 0.5){
            vec3 ray = v_position - fog.eye.xyz;
            fogDist = fog.eye.w > 0.5 ? length(ray) : max(dot(ray, fog.forward_skyBlend.xyz) - fog.height.w, 0.0);
        }
    #endif
    if (fogType == 0){
        fogFactor = (fogLinearEnd - fogDist)/(fogLinearEnd - fogLinearStart);
    }else if (fogType == 1){
        fogFactor = exp2( -fogDensity * fogDist * LOG2);
    }else if (fogType == 2){
        fogFactor = exp2( -fogDensity * fogDensity * fogDist * fogDist * LOG2);
    }
    fogFactor = clamp(fogFactor, 0.0, 1.0);

    #ifdef FOG_SKY
        if (fog.forward_skyBlend.w > 0.0)
            fogColor = mix(fogColor, getFogSky(1.0 - fogFactor), fog.forward_skyBlend.w);
    #endif

    vec3 result = mix(fogColor * coverage, color, fogFactor);
    #ifdef USE_FROXELS
        if (volumeFog.rangeInfo.x > 0.0){
            vec4 clip = volumeFog.viewProjection * vec4(v_position, 1.0);
            vec2 uv = clip.xy / clip.w * 0.5 + 0.5;
            float depth = dot(v_position - fog.eye.xyz, fog.forward_skyBlend.xyz);
            if (fog.eye.w < 0.5) depth -= fog.height.w;
            float z = sqrt(clamp(depth * volumeFog.rangeInfo.x, 0.0, 1.0));
            float slices = float(textureSize(sampler3D(u_fogVolume, u_fogVolume_smp), 0).z);
            vec3 coord = vec3(uv, (z * (slices - 1.0) + 0.5) / slices);
            vec4 light = textureLod(sampler3D(u_fogVolume, u_fogVolume_smp), coord, 0.0);
            // Extinction is already applied by the analytic fog. Limit leakage at
            // the first visible slice and hold the final scattering beyond the grid.
            result += coverage * light.rgb * min(1.0, (1.0 - fogFactor) / max(1.0 - light.a, 0.0001));
        }
    #endif
    return result;
}
