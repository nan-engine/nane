#ifndef NANE_SKY_MOON
#define NANE_SKY_MOON
#include "sky_stars.glsl"

// Keep the maria and highlands fixed in disc space as the terminator moves.
float moonHash(vec2 value) {
    vec3 hash=fract(vec3(value.xyx)*vec3(0.1031,0.1030,0.0973));
    hash+=dot(hash,hash.yzx+33.33);
    return fract((hash.x+hash.y)*hash.z);
}
float moonNoise(vec2 p) {
    vec2 i = floor(p), f = fract(p);
    f = f*f*(3.0-2.0*f);
    return mix(mix(moonHash(i),moonHash(i+vec2(1,0)),f.x),
               mix(moonHash(i+vec2(0,1)),moonHash(i+vec2(1)),f.x),f.y);
}
float moonBasin(vec2 p, vec2 center, vec2 radius) {
    return 1.0-smoothstep(0.72,1.12,length((p-center)/radius));
}
float moonAlbedo(vec2 p, float pixel) {
    float coarse = moonNoise(p*7.0);
    float medium = moonNoise(p*18.0);
    float fine = mix(moonNoise(p*55.0),0.5,smoothstep(0.01,0.035,pixel));
    vec2 q = p+0.13*(vec2(coarse,medium)-0.5)+0.055*(fine-0.5);
    float west = max(moonBasin(q,vec2(-0.61,0.12),vec2(0.27,0.47)),
                     moonBasin(q,vec2(-0.26,0.46),vec2(0.35,0.30)));
    west = max(west,moonBasin(q,vec2(-0.31,-0.24),vec2(0.19,0.16)));
    float east = max(moonBasin(q,vec2(0.27,0.42),vec2(0.20,0.20)),
                     moonBasin(q,vec2(0.49,0.16),vec2(0.23,0.19)));
    east = max(east,moonBasin(q,vec2(0.78,0.31),vec2(0.11,0.14)));
    east = max(east,moonBasin(q,vec2(0.71,-0.08),vec2(0.12,0.16)));
    float dust = 0.72+0.24*medium+0.29*fine;
    float plains = mix(1.0,0.48,max(west,east));
    // A bright impact site and narrow streaks across the southern highlands.
    vec2 impact = p-vec2(-0.18,-0.67);
    float d = length(impact);
    float rays = pow(moonNoise(impact/max(d,0.001)*13.0),4.0);
    float ejecta = 0.48*exp(-d*28.0)+0.40*rays*exp(-d*3.5)*(1.0-smoothstep(0.01,0.07,pixel));
    return dust*plains+ejecta;
}

vec3 addMoon(vec3 sky, vec3 starredSky, vec3 ray) {
    float radius = lighting.moonDirectionRadius.w;
    if (radius <= 0.0) return starredSky;
    vec3 axis = lighting.moonDirectionRadius.xyz;
    // Evaluate derivatives before the divergent disc test. Chord length keeps
    // sub-degree silhouettes stable where 1-dot(ray,axis) would lose precision.
    float pixel = max(length(dFdx(ray)),length(dFdy(ray)))/radius;
    float distanceToAxis = length(ray-axis)/radius;
    if (distanceToAxis > 5.0+pixel || ray.y <= 0.0) return starredSky;
    vec2 sunlight = vec2(lighting.moonDiscRight.w,lighting.moonDiscUp.w);
    float litFraction = 0.5+0.5*sunlight.y;
    float daylight = smoothstep(-0.10,0.22,lighting.moonRadianceSunHeight.w);
    vec3 radiance = lighting.moonRadianceSunHeight.rgb*smoothstep(0.0,0.055,ray.y);
    float halo = exp(-2.1*max(0.0,distanceToAxis-1.0))*(1.0-smoothstep(4.0,5.0,distanceToAxis));
    vec3 glow = radiance*(0.032*litFraction*halo*(1.0-daylight));
    if (distanceToAxis > 1.03+pixel) return starredSky+glow;

    // The orbital frame rotates with the sky. Its horizontal axis lies
    // along the projected sunlight, including when the sun is below us.
    vec2 p = vec2(dot(ray,lighting.moonDiscRight.xyz),dot(ray,lighting.moonDiscUp.xyz))/radius;
    float r = length(p);
    float aa = max(0.55*pixel,0.0001);
    float disc = 1.0-smoothstep(1.0-aa,1.0+aa,r);
    float z = sqrt(max(0.0,1.0-dot(p,p)));
    float incidence = dot(vec2(p.x,z),sunlight);
    // Project the terminator onto each horizontal chord. This also fades
    // subpixel crescents to zero instead of leaving a ring at new moon.
    float chord = sqrt(max(0.0,1.0-p.y*p.y));
    float towardLight = sunlight.x >= 0.0 ? p.x : -p.x;
    float sunlit = smoothstep(-aa,aa,towardLight+chord*sunlight.y)
                  *min(1.0,chord*litFraction/aa);
    float shading = sunlit*(0.52+0.48*sqrt(max(0.0,incidence)));
    // Atmosphere remains in front of both halves. The dark side occludes stars.
    return mix(starredSky,sky,disc)+glow+
           radiance*(mix(1.4,0.62,daylight)*disc*shading*moonAlbedo(p,pixel));
}

vec3 celestialSky(vec3 ray) {
    // At night the shadowed light points at the moon. Stars still use the sun.
    float solarHeight = lighting.moonRadianceSunHeight.w;
    vec3 sky = solarHeight < -0.015 ? dynamicSkyBackground(ray) : dynamicSky(ray);
    return addMoon(sky,addNightStars(sky,ray),ray);
}
#endif
