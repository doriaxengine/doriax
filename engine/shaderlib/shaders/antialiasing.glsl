// Smooths jagged edges
#pragma shader postprocess

#pragma stage fragment
#pragma param float threshold = 0.125 [0.03, 0.5] "Least contrast that counts as an edge; lower smooths more of them"
#pragma param float softness = 0.75 [0, 1] "How much thin lines and single pixels soften; higher is smoother and less sharp"
#include "effects/antialiasing.glsl"

vec4 getColor(FragmentContext context, vec4 color){
    return antialias(context.uv, color, params.threshold, params.softness);
}
