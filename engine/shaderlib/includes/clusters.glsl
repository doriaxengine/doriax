// 16 x 9 tiles in clip space, 16 depth slices. Both stages use world
// positions so framebuffer flips and viewport offsets need no correction.
uniform u_fs_clusters {
    vec4 clipX;
    vec4 clipY;
    vec4 clipW;
    vec4 depth;
    vec4 params; // near, slice scale, perspective, light count
#ifdef CLUSTER_BUILD
    vec4 positionRange[32];
#endif
} clusters;

int clusterSlice(float d) {
    float offset = clusters.params.z > 0.5
        ? log2(max(1.0, d / clusters.params.x))
        : d - clusters.params.x;
    return int(clamp(floor(offset * clusters.params.y), 0.0, 15.0));
}

#ifndef CLUSTER_BUILD
#pragma image_sample_type u_clusterData unfilterable_float
uniform texture2D u_clusterData;
#pragma sampler_type u_clusterData_smp nonfiltering
uniform sampler u_clusterData_smp;
uniform texture2D u_clusterMask;
uniform sampler u_cluster_smp;

uint clusterBits(vec3 position) {
    if (clusters.params.w < 0.5) return 0u;
    vec4 p = vec4(position, 1.0);
    float w = dot(clusters.clipW, p);
    if (w <= 0.0) return 0u;
    vec2 uv = vec2(dot(clusters.clipX, p), dot(clusters.clipY, p)) / w * 0.5 + 0.5;
    ivec2 tile = ivec2(clamp(floor(uv * vec2(16, 9)), vec2(0), vec2(15, 8)));
    tile.y += clusterSlice(dot(clusters.depth, p)) * 9;
    uvec4 bytes = uvec4(texelFetch(sampler2D(u_clusterMask, u_cluster_smp), tile, 0) * 255.0 + 0.5);
    return bytes.x | (bytes.y << 8u) | (bytes.z << 16u) | (bytes.w << 24u);
}
#endif
