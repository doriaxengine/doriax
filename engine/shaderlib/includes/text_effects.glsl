// Colors and animated tags of a rich text
#include "includes/srgb.glsl"

#define MAX_TEXT_EFFECTS 8

uniform u_vs_textParams {
    vec4 color;     // of glyphs without their own
    vec4 time;      // in x, in seconds
    vec4 effects[MAX_TEXT_EFFECTS * 2]; // type from 1 and up to 7 values each
} textParams;

#define TEXT_EFFECT_WAVE 1
#define TEXT_EFFECT_SHAKE 2
#define TEXT_EFFECT_TORNADO 3
#define TEXT_EFFECT_RAINBOW 4
#define TEXT_EFFECT_PULSE 5
#define TEXT_EFFECT_CUSTOM 6

// moves glyphs apart in the waves, by their place in the line
#define TEXT_EFFECT_SPREAD 0.02

struct TextGlyph {
    float character;  // place in the text
    vec4 fx;          // values of [fx], 0 without it
};

vec4 getTextColor(vec4 color){
    return color.r < 0.0 ? vec4(textParams.color.rgb, textParams.color.a * color.a) : color;
}

vec2 getShakeDirection(uint character, uint turn){
    uint hash = character * 1664525u + turn * 22695477u;
    hash = (hash ^ (hash >> 16)) * 73244475u;
    hash = (hash ^ (hash >> 16)) * 73244475u;
    float angle = float((hash ^ (hash >> 16)) & 65535u) * 6.2831853 / 65535.0;
    return vec2(sin(angle), cos(angle));
}

vec3 getRainbowColor(float hue, float saturation, float value){
    vec3 channels = abs(fract(vec3(hue) + vec3(1.0, 2.0 / 3.0, 1.0 / 3.0)) * 6.0 - 3.0);
    return sRGBToLinear(value * mix(vec3(1.0), clamp(channels - 1.0, 0.0, 1.0), saturation));
}

// a negative curve eases in and out
float easeText(float x, float curve){
    if (curve > 0.0)
        return curve < 1.0 ? 1.0 - pow(1.0 - x, 1.0 / curve) : pow(x, curve);
    if (curve < 0.0)
        return x < 0.5 ? pow(x * 2.0, -curve) * 0.5 : 1.0 - pow(2.0 - x * 2.0, -curve) * 0.5;
    return 0.0;
}

// glyph: place in the line, character and bits of its effects
TextGlyph applyTextEffects(vec4 glyph, inout vec2 position, inout vec4 color){
    TextGlyph textGlyph = TextGlyph(glyph.y, vec4(0.0));
    float time = textParams.time.x;
    int bits = int(glyph.z + 0.5);

    for (int i = 0; i < MAX_TEXT_EFFECTS; i++){
        if (((bits >> i) & 1) == 0)
            continue;

        int type = int(textParams.effects[i * 2].x + 0.5);
        vec3 values = textParams.effects[i * 2].yzw;
        vec4 moreValues = textParams.effects[i * 2 + 1];

        if (type == TEXT_EFFECT_WAVE){
            position.y += sin(values.y * time + glyph.x * TEXT_EFFECT_SPREAD) * values.x * 0.1;
        }else if (type == TEXT_EFFECT_SHAKE){
            float turns = time * values.x;
            uint turn = uint(turns);
            uint character = uint(glyph.y + 0.5);
            position += mix(getShakeDirection(character, turn), getShakeDirection(character, turn + 1u), min(fract(turns) * 2.0, 1.0)) * values.y * 0.1;
        }else if (type == TEXT_EFFECT_TORNADO){
            float angle = values.y * time + glyph.x * TEXT_EFFECT_SPREAD;
            position += vec2(sin(angle), cos(angle)) * values.x;
        }else if (type == TEXT_EFFECT_RAINBOW){
            color.rgb = getRainbowColor(values.x * abs(time * moreValues.x + glyph.x * TEXT_EFFECT_SPREAD), values.y, values.z);
        }else if (type == TEXT_EFFECT_PULSE){
            float turn = abs(fract(time * values.x * 0.5) * 2.0 - 1.0);
            color = mix(color, color * vec4(values.z, moreValues.xyz), easeText(1.0 - turn, values.y));
        }else if (type == TEXT_EFFECT_CUSTOM){
            textGlyph.fx = vec4(values, moreValues.x);
        }
    }

    return textGlyph;
}
