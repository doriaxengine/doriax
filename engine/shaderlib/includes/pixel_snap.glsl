// Rounds a clip position to whole pixels of the pass
#ifndef PIXEL_SNAP
#define PIXEL_SNAP

// snap: xy = pass size, z = 1 when on, w = 1 when Y-flipped
// offset: from the position to the corner that snaps
vec4 snapToPixel(vec4 position, vec4 snap, vec2 offset){
    if (snap.z > 0.5 && position.w > 0.0){
        vec2 pixel = (position.xy / position.w * 0.5 + 0.5) * snap.xy;
        // unflipped, so ties round the same in every pass
        if (snap.w > 0.5)
            pixel.y = snap.y - pixel.y;
        // a near half rounds up, as float error leaves it either side
        pixel = floor(pixel - offset + 0.5 + 1.0 / 64.0) + offset;
        if (snap.w > 0.5)
            pixel.y = snap.y - pixel.y;
        position.xy = (pixel / snap.xy * 2.0 - 1.0) * position.w;
    }
    return position;
}

vec4 snapToPixel(vec4 position, vec4 snap){
    return snapToPixel(position, snap, vec2(0.0));
}

#endif
