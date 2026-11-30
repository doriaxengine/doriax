// Rounds a clip position to whole pixels of the pass
#ifndef PIXEL_SNAP
#define PIXEL_SNAP

// snap: xy = pass size, z = 1 when on; offset: to the corner
vec4 snapToPixel(vec4 position, vec4 snap, vec2 offset){
    if (snap.z > 0.5 && position.w > 0.0){
        vec2 pixel = floor((position.xy / position.w * 0.5 + 0.5) * snap.xy - offset + 0.5) + offset;
        position.xy = (pixel / snap.xy * 2.0 - 1.0) * position.w;
    }
    return position;
}

vec4 snapToPixel(vec4 position, vec4 snap){
    return snapToPixel(position, snap, vec2(0.0));
}

#endif
