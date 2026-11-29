#ifndef FINITE_FUNCTIONS
#define FINITE_FUNCTIONS

// NaN and infinity set every exponent bit, which fast math cannot assume away
vec3 finiteOrZero(vec3 color){
    return any(equal(floatBitsToUint(color) & 0x7f800000u, uvec3(0x7f800000u))) ? vec3(0.0) : color;
}

#endif
