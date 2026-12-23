// Smooths jagged edges, as FXAA does: follows an edge to where it steps, and blends each pixel
// beside it by the share a straight line would cover

// in display values, where the eye judges contrast
float edgeLuma(vec2 uv){
    return dot(textureLod(sampler2D(u_sceneColorTexture, u_sceneColor_smp), uv, 0.0).rgb, vec3(0.299, 0.587, 0.114));
}

vec4 antialias(vec2 uv, vec4 color, float threshold, float softness){
    vec2 texel = Engine.resolution.zw;
    float center = edgeLuma(uv);
    float north = edgeLuma(uv - vec2(0.0, texel.y));
    float south = edgeLuma(uv + vec2(0.0, texel.y));
    float west = edgeLuma(uv - vec2(texel.x, 0.0));
    float east = edgeLuma(uv + vec2(texel.x, 0.0));

    float high = max(center, max(max(north, south), max(west, east)));
    float range = high - min(center, min(min(north, south), min(west, east)));
    if (range < max(0.03, high * threshold))
        return color;

    float northWest = edgeLuma(uv - texel);
    float southEast = edgeLuma(uv + texel);
    float northEast = edgeLuma(uv + vec2(texel.x, -texel.y));
    float southWest = edgeLuma(uv + vec2(-texel.x, texel.y));

    // an edge running along x changes across y
    float changeY = abs(northWest + southWest - 2.0 * west) + 2.0 * abs(north + south - 2.0 * center) + abs(northEast + southEast - 2.0 * east);
    float changeX = abs(northWest + northEast - 2.0 * north) + 2.0 * abs(west + east - 2.0 * center) + abs(southWest + southEast - 2.0 * south);
    bool alongX = changeY >= changeX;
    vec2 along = alongX ? vec2(texel.x, 0.0) : vec2(0.0, texel.y);
    vec2 across = alongX ? vec2(0.0, texel.y) : vec2(texel.x, 0.0);

    float before = alongX ? north : west;
    float after = alongX ? south : east;
    float neighbor = after;
    if (abs(before - center) >= abs(after - center)){
        across = -across;
        neighbor = before;
    }

    // walked between the two rows, so each sample is their average
    float middle = 0.5 * (center + neighbor);
    float limit = 0.25 * abs(neighbor - center);
    vec2 start = uv + 0.5 * across;
    float backward = 0.0;
    float forward = 0.0;
    float backwardEnd = 0.0;
    float forwardEnd = 0.0;
    bool backwardDone = false;
    bool forwardDone = false;
    for (int i = 0; i < 12 && !(backwardDone && forwardDone); i++){
        float stride = (i < 5) ? 1.0 : (i < 10) ? 2.0 : 4.0;
        if (!backwardDone){
            backward += stride;
            backwardEnd = edgeLuma(start - along * backward) - middle;
            backwardDone = abs(backwardEnd) >= limit;
        }
        if (!forwardDone){
            forward += stride;
            forwardEnd = edgeLuma(start + along * forward) - middle;
            forwardDone = abs(forwardEnd) >= limit;
        }
    }

    // only on the side of the edge the line crosses over to
    float nearestEnd = (backward < forward) ? backwardEnd : forwardEnd;
    float shift = 0.0;
    if ((nearestEnd < 0.0) != (center < middle))
        shift = 0.5 - min(backward, forward) / (backward + forward);

    // thin lines and single pixels have no edge to follow
    float average = (2.0 * (north + south + west + east) + northWest + northEast + southWest + southEast) / 12.0;
    float single = smoothstep(0.0, 1.0, clamp(abs(average - center) / range, 0.0, 1.0));
    shift = max(shift, single * single * softness);

    return vec4(sRGBToLinear(textureLod(sampler2D(u_sceneColorTexture, u_sceneColor_smp), uv + across * shift, 0.0).rgb), color.a);
}
