// The surf: waves that come in on a beach, break, run up the sand and slide back.
// getWaterSurf in RenderSystem.cpp repeats it for height queries: change both.
// surf: x = height, y = period, z = seconds into the last wave, w = its number
// times: x = distance they start from, y = seconds to come in, z = to run up, w = to slide back
// shore: r = distance inland, g = ground height, b = share of the surf, a = slope of the beach
// SHORE_AREAS: xy = world corner of a map, z = 1 / its size

#define SHORE_MAPS 3 // as in WaterShore.h
#define SHORE_FADE 0.06
#define SURF_WAVES 4 // on their way at once
#define SURF_TURN 0.0061359232 // of a wave number, which repeats after 1024

struct SurfWave {
    float number;
    float age;    // seconds since it started
    float size;   // height it breaks with
    float top;    // distance inland it runs to
    float edge;   // distance inland of its front
    float comes;  // 0 to 1 until the shore
    float runs;   // then until its top
    float leaves; // then until it has slid back
};

vec4 getShore(vec2 p){
    vec4 shore = vec4(0.0);
    float left = 1.0;
    for (int i = 0; i < SHORE_MAPS; i++){
        vec4 area = SHORE_AREAS[i];
        vec2 uv = (p - area.xy) * area.z;
        float inside = min(min(uv.x, uv.y), 1.0 - max(uv.x, uv.y));
        if (left <= 0.0 || inside <= 0.0)
            continue;
        float share = left * ((i < SHORE_MAPS - 1) ? smoothstep(0.0, SHORE_FADE, inside) : 1.0);
        shore += share * textureLod(SHORE_SAMPLER, vec3(uv, float(i)), 0.0);
        left -= share;
    }
    return (left < 1.0) ? shore / (1.0 - left) : vec4(-4096.0, -4096.0, 0.0, 0.0);
}

// toward the land, shorter where two shores are as near
vec2 getInland(vec2 p, float inland){
    return vec2(getShore(p + vec2(1.0, 0.0)).r, getShore(p + vec2(0.0, 1.0)).r) - inland;
}

// what the depth leaves of the other waves
float getCalm(float ground, float height){
    return smoothstep(0.0, 1.0, -ground / max(2.5 * height, 0.001));
}

// a slow change over the plane, from -1 to 1
float getSway(vec2 p, vec2 a, vec2 b, float shiftA, float shiftB){
    return 0.5 * (sin(dot(p, a) + shiftA) + sin(dot(p, b) + shiftB));
}

// seconds into the last wave, which comes first where the sea comes from
float getSurfTime(vec2 p, vec4 surf, vec4 times, vec2 way){
    return surf.z - 0.03 * dot(p, way) - 0.27 * surf.y * getSway(p / times.x, vec2(1.05, 0.38), vec2(-0.31, 0.66), 0.7, 2.9);
}

// the edge is ahead here and behind there
float getSurfBulge(vec2 p, vec4 times){
    return 0.04 * times.x * getSway(p / times.x, vec2(3.3, 1.2), vec2(-2.4, 5.6), 1.3, 4.1);
}

// the farthest a wave runs up the sand
float getSurfReach(vec4 shore, vec4 surf){
    float size = 1.2 * surf.x * shore.b;
    return min(5.0 * size, 1.2 * size / max(shore.a, 0.02));
}

SurfWave getSurfWave(int before, vec2 p, vec4 shore, float now, vec4 surf, vec4 times){
    SurfWave wave;
    float last = floor(now / surf.y) - float(before);
    wave.number = surf.w + last;
    wave.age = now - last * surf.y;

    // no two are alike
    float turn = wave.number * SURF_TURN;
    float sway = getSway(p / times.x, vec2(1.46, 0.53), vec2(-0.87, 2.11), 391.0 * turn, 633.0 * turn);
    wave.size = surf.x * shore.b * (0.8 + 0.25 * sway + 0.15 * sin(171.0 * turn));
    wave.top = min(5.0 * wave.size, 1.2 * wave.size / max(shore.a, 0.02));

    wave.comes = clamp(wave.age / times.y, 0.0, 1.0);
    wave.runs = clamp((wave.age - times.y) / times.z, 0.0, 1.0);
    wave.leaves = clamp((wave.age - times.y - times.z) / times.w, 0.0, 1.0);
    wave.edge = -times.x * pow(1.0 - wave.comes, 1.12) + wave.top * wave.runs * (2.0 - wave.runs)
              - (wave.top + 0.13 * times.x) * pow(wave.leaves, 1.55);
    return wave;
}

// from the edge of a wave to its crest
float getSurfFace(SurfWave wave){
    return max(wave.size * mix(3.5, 1.3, smoothstep(0.3, 0.8, wave.comes)), 0.01);
}

// x = height behind the edge of a wave, y = its slope toward the land
vec2 getSurfShape(SurfWave wave, float behind){
    if (behind <= 0.0)
        return vec2(0.0);
    float height = wave.size * smoothstep(0.0, 0.5, wave.comes) * (1.0 - 0.55 * smoothstep(0.75, 1.0, wave.comes))
                 * (1.0 - 0.7 * wave.runs) * (1.0 - wave.leaves);
    float face = getSurfFace(wave);
    float s = behind / face;
    if (s < 1.0)
        return height * vec2(s * s * (3.0 - 2.0 * s), -6.0 * s * (1.0 - s) / face);
    float back = max(wave.size * 4.5, 0.01);
    s = (behind - face) / back;
    float kept = exp(-s * s);
    return height * vec2(kept, 2.0 * s * kept / back);
}

vec2 getSurf(vec2 p, vec4 shore, vec4 surf, vec4 times, vec2 way){
    vec2 sum = vec2(0.0);
    if (shore.b <= 0.0 || shore.r < -1.1 * times.x || shore.r > getSurfReach(shore, surf) + 0.1 * times.x)
        return sum;
    float now = getSurfTime(p, surf, times, way);
    float inland = shore.r - getSurfBulge(p, times);
    for (int i = 0; i < SURF_WAVES; i++){
        SurfWave wave = getSurfWave(i, p, shore, now, surf, times);
        sum += getSurfShape(wave, wave.edge - inland);
    }
    return sum;
}
