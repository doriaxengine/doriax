// One wave of the water at the world point p, adding up the surface derivatives.
// sumWaterWaves in RenderSystem.cpp repeats it for height queries: change both.
// wave: xy = direction on world XZ times the wave number, z = amplitude, w = phase (radians)
vec3 getWaterWave(vec4 wave, vec2 p, float steepness, inout vec3 tangent, inout vec3 binormal){
    float k = length(wave.xy);
    vec2 d = wave.xy / k;
    float a = wave.z;
    float f = dot(wave.xy, p) - wave.w;
    float s = sin(f);
    float c = cos(f);
    float qa = steepness * a;

    tangent += vec3(-qa * k * d.x * d.x * s, a * k * d.x * c, -qa * k * d.x * d.y * s);
    binormal += vec3(-qa * k * d.x * d.y * s, a * k * d.y * c, -qa * k * d.y * d.y * s);

    return vec3(qa * d.x * c, a * s, qa * d.y * c);
}
