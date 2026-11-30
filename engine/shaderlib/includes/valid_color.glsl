#ifndef VALID_COLOR_FUNCTIONS
#define VALID_COLOR_FUNCTIONS

// black for NaN or infinity, found by exponent bits fast math keeps
vec3 validColor(vec3 color){
    bool broken = any(equal(floatBitsToUint(color) & 0x7f800000u, uvec3(0x7f800000u)));
    return broken ? vec3(0.0) : max(color, vec3(0.0));
}

// opaque for NaN or infinity, the rest in 0..1
float validAlpha(float alpha){
    bool broken = (floatBitsToUint(alpha) & 0x7f800000u) == 0x7f800000u;
    return broken ? 1.0 : clamp(alpha, 0.0, 1.0);
}

#endif
