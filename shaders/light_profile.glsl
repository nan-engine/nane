#ifndef NANE_LIGHT_PROFILE_GLSL
#define NANE_LIGHT_PROFILE_GLSL
// Matches GpuPunctualLight::type_tag. The legacy intervals stay unchanged.
// Nonzero project profiles occupy disjoint intervals with 19 exact bits.
uint naneLightCode(float tag) {
    float first = tag < 0. ? 1.3125 : tag <= .5 ? .3125 : tag <= 1. ? .5625 : 1.5625;
    float value = abs(tag)-first;
    return value >= 0. && value < .125 ? uint(value*4194304.) : 0u;
}
uint naneLightProfile(float tag) { return naneLightCode(tag) & 4095u; }
float naneLightScattering(float tag) {
    uint code = naneLightCode(tag);
    if (code != 0u) return float(code >> 12u)*.01;
    if (tag <= .5) return clamp(1.-4.*(tag < 0. ? -1.-tag : tag),0.,1.);
    return clamp(4.*(tag-(tag > 1. ? 1.75 : .75)),0.,1.);
}
#endif
