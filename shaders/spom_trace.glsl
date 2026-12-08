#ifndef NANE_SPOM_TRACE_GLSL
#define NANE_SPOM_TRACE_GLSL
layout(set = 1, binding = 3) uniform sampler2D heightMap;
layout(location = 16) in vec4 inLayer;

struct SpomHit {
    vec2 uv;
    vec3 world;
    vec2 pixelOffset;
    float depth;
    bool visible;
};

float surfaceDepth(vec2 uv, float mip, float side)
{
    float height = textureLod(heightMap, uv, mip).r;
    if (pushConstants.filtering.z > 0.0) {
        vec2 size = max(pushConstants.uvBounds.zw - pushConstants.uvBounds.xy, vec2(1e-6));
        vec2 border = min(uv - pushConstants.uvBounds.xy, pushConstants.uvBounds.zw - uv) / size;
        height = mix(pushConstants.relief.y, height, smoothstep(0.0, pushConstants.filtering.z, min(border.x, border.y)));
    }
    return side > 0.0 ? 1.0 - height : height;
}

SpomHit traceSpom(vec3 shell, vec3 normal, vec2 uv, vec3 toEye, vec2 dx, vec2 dy)
{
    SpomHit hit = SpomHit(uv, shell, vec2(0), 0.0, true);
    vec3 px = dFdx(shell), py = dFdy(shell);
    vec3 nx = dFdx(normal), ny = dFdy(normal);
    vec3 area = cross(px, py);
    float area2 = dot(area, area);
    if (area2 < 1e-24 || dot(inLayer.xyz, inLayer.xyz) < 1e-16) return hit;
    // Solve the view ray in the actual surface parameterization. The Jacobian
    // preserves mirrored/tiled UVs and nonuniform instance scaling.
    vec3 face = area * inversesqrt(area2);
    if (dot(face, inLayer.xyz) < 0.0) face = -face;
    vec3 view = normalize(toEye);
    float thickness = dot(face, inLayer.xyz);
    float cosine = dot(face, view);
    if (cosine <= 0.0 || thickness < 1e-8) { hit.visible = false; return hit; }
    vec3 ray = -view * (thickness / max(cosine, 1e-5));
    vec3 travel = ray + inLayer.xyz;
    vec2 pixels = vec2(dot(cross(travel, py), area), dot(cross(px, travel), area)) / area2;
    vec2 uvTravel = dx * pixels.x + dy * pixels.y;
    vec2 span = pushConstants.uvBounds.zw - pushConstants.uvBounds.xy;
    // Stop at the edge of the entire UV domain. Texture repeats inside it are continuous.
    vec2 extent = max(max(pushConstants.uvBounds.zw - uv, uv - pushConstants.uvBounds.xy), vec2(1e-5));
    vec2 edge = mix(uv - pushConstants.uvBounds.xy, pushConstants.uvBounds.zw - uv, greaterThan(uvTravel, vec2(0)));
    vec2 exitDepth = (max(edge, vec2(0)) + extent * 1e-6) / max(abs(uvTravel), vec2(1e-12));
    exitDepth = mix(exitDepth, vec2(1e10), lessThanEqual(span, vec2(1e-7)));
    // Convex interpolated normals bend the local shell away from a grazing ray.
    // A ray that clears this horizon sees the background.
    float curvature = max(0.0, 0.5 * inLayer.w * dot(nx * pixels.x + ny * pixels.y, travel) / thickness);
    float bottomOrHorizon = curvature > 0.25 ? 0.5 / curvature
        : 2.0 / (1.0 + sqrt(max(0.0, 1.0 - 4.0 * curvature)));
    float end = min(bottomOrHorizon, min(exitDepth.x, exitDepth.y));
    vec2 texels = vec2(textureSize(heightMap, 0));
    float footprint = max(1.0, max(length(dx * texels), length(dy * texels)));
    float mip = log2(footprint);
    int steps = int(clamp(ceil(length(uvTravel * texels) * end / footprint), 1.0, pushConstants.relief.z));
    float previous = 0.0, previousGap = -surfaceDepth(uv, mip, inLayer.w);
    if (previousGap >= 0.0) return hit;
    for (int i = 1; i <= steps; ++i) {
        float depth = end * (float(i) / float(steps));
        float gap = depth * (1.0 - curvature * depth) - surfaceDepth(uv + uvTravel * depth, mip, inLayer.w);
        if (gap >= 0.0) {
            // Refine the first crossing, never a later brick behind it.
            float lo = previous, hi = depth;
            for (int j = 0; j < 3 && steps > 1; ++j) {
                float mid = (lo + hi) * 0.5;
                float g = mid * (1.0 - curvature * mid) - surfaceDepth(uv + uvTravel * mid, mip, inLayer.w);
                if (g >= 0.0) { hi = mid; gap = g; } else { lo = mid; previousGap = g; }
            }
            hit.depth = mix(lo, hi, clamp(-previousGap / max(gap - previousGap, 1e-8), 0.0, 1.0));
            hit.uv += uvTravel * hit.depth;
            hit.world += ray * hit.depth;
            hit.pixelOffset = pixels * hit.depth;
            return hit;
        }
        previous = depth;
        previousGap = gap;
    }
    hit.visible = false;
    return hit;
}

float spomDeviceDepth(mat4 projection, vec3 world)
{
    precise vec4 clip = projection * vec4(world, 1);
    return clamp(clip.z / clip.w, 0.0, 1.0);
}
#endif
