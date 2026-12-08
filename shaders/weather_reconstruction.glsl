// Keep the whole gather footprint inside the active rectangle. At the outer
// pixels the weights clamp to the edge texel, including for odd or FSR extents.
vec2 weatherGatherUv(vec2 uv, ivec2 allocation, float scale, out vec2 weight) {
    vec2 size = ceil(lighting.clusterViewport.xy * scale);
    vec2 texel = uv * size - 0.5;
    vec2 base = clamp(floor(texel), vec2(0.0), size - 2.0);
    weight = clamp(texel - base, vec2(0.0), vec2(1.0));
    return (base + 1.0) / vec2(allocation);
}

float weatherBilinear(vec4 taps, vec2 weight) {
    return mix(mix(taps.w, taps.z, weight.x), mix(taps.x, taps.y, weight.x), weight.y);
}
