#ifndef NANE_SPOT_DEPTH_GLSL
#define NANE_SPOT_DEPTH_GLSL

// One reverse-Z representation for raster depth, ray queries and PCF.
// Distance is measured down the lamp axis. Zero denotes an empty texel.
const float spotNear = 0.04;
// Right, up, axial depth. Matches SpotShadowSet::Light::orient.
vec3 spotCoordinates(vec3 d, vec3 axis) {
    vec3 reference = abs(axis.z)<.95 ? vec3(0,0,1) : vec3(0,1,0);
    vec3 right = normalize(cross(reference,axis));
    return vec3(dot(d,right),dot(d,cross(axis,right)),dot(d,axis));
}
float spotDistance(float z) { return spotNear / max(z, 1e-10); }

#endif
