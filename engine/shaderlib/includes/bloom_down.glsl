uniform texture2D u_sceneColorTexture;
uniform sampler u_sceneColor_smp;

uniform u_fs_bloomDownParams {
    vec4 params;    // xy = source texel size, z = 1 on the first level
    vec4 threshold; // x = threshold, y = knee width
} bloom;

#include "includes/srgb.glsl"
#include "includes/valid_color.glsl"

// a broken pixel adds nothing instead of spreading through the chain
vec3 readSource(vec2 uv){
    return sRGBToLinear(validColor(textureLod(sampler2D(u_sceneColorTexture, u_sceneColor_smp), uv, 0.0).rgb));
}

// weights a bright box down, so single bright pixels do not flicker
float fireflyWeight(vec3 color){
    return 1.0 / (1.0 + dot(color, vec3(0.2126, 0.7152, 0.0722)));
}

vec4 filterBloom(vec3 a, vec3 b, vec3 c, vec3 d, vec3 e, vec3 f, vec3 g, vec3 h, vec3 i, vec3 j, vec3 k, vec3 l, vec3 m){
    vec3 color;
    if (bloom.params.z > 0.5){
        // five boxes of four (Karis average)
        vec3 inner = (j + k + l + m) * 0.25;
        vec3 topLeft = (a + b + d + e) * 0.25;
        vec3 topRight = (b + c + e + f) * 0.25;
        vec3 bottomLeft = (d + e + g + h) * 0.25;
        vec3 bottomRight = (e + f + h + i) * 0.25;
        float wInner = fireflyWeight(inner) * 0.5;
        float wTopLeft = fireflyWeight(topLeft) * 0.125;
        float wTopRight = fireflyWeight(topRight) * 0.125;
        float wBottomLeft = fireflyWeight(bottomLeft) * 0.125;
        float wBottomRight = fireflyWeight(bottomRight) * 0.125;
        color = (inner * wInner + topLeft * wTopLeft + topRight * wTopRight + bottomLeft * wBottomLeft + bottomRight * wBottomRight) /
                (wInner + wTopLeft + wTopRight + wBottomLeft + wBottomRight);

        // soft threshold on the brightest channel, so colors keep their hue
        float brightness = max(color.r, max(color.g, color.b));
        float knee = bloom.threshold.y;
        float soft = clamp(brightness - bloom.threshold.x + knee, 0.0, 2.0 * knee);
        soft = soft * soft / (4.0 * knee + 0.0001);
        color *= max(brightness - bloom.threshold.x, soft) / max(brightness, 0.0001);
    }else{
        color = e * 0.125 + (a + c + g + i) * 0.03125 + (b + d + f + h) * 0.0625 + (j + k + l + m) * 0.125;
    }

    return vec4(linearTosRGB(color), 1.0);
}
