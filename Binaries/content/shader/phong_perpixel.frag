#version 330 compatibility

// Per-frame constants — std140 block filled once per frame by RenderManager
// (updatePerFrameUBO) and bound to binding point 0 by the fork patch in
// COpenGLSLMaterialRenderer (see Include/irrlicht/PATCHES.md). Member names
// match the old per-draw uniforms; layout must mirror struct PerFrameData in
// RenderManager.cpp. fTime is engine time in MILLISECONDS; uTime is seconds.
layout(std140) uniform PerFrame
{
    vec3  uAmbientColor;  float uHasShadow;
    vec3  uFogColor;      float uFogDensity;
    vec3  uCamRight;      float uFogStart;
    vec3  uCamUp;         float uHasEnvMap;
    vec3  uCamForward;    float uShadowBias;
    vec4  uClusterParams; // (tileW_px, tileH_px, sliceScale, sliceBias)
    float fTime;          float uTime;  float uUseClusters;  float uPrepassValid;
    mat4  uInvView;       // main camera view inverse — world-pos reconstruction
    mat4  uShadowMat[4];  // lightProj*lightView per shadow atlas slot
    vec4  uShadowRect[4]; // xy = atlas offset, z = scale, w = 1 if slot active
    vec4  uFogVolParams;  // x = active fog-volume count, y = feather distance, z = 1 in the 3D skybox pass
    vec4  uFogVolMin[8];  // xyz = AABB min, w = density
    vec4  uFogVolMax[8];  // xyz = AABB max, w = start distance
    vec4  uFogVolColor[8];// rgb = color, w = reserved
};

// ---------------------------------------------------------------------------
// Localized fog: integrate fog along the camera->fragment ray.  The scene
// default fog (uFogColor/uFogDensity/uFogStart) applies over the ray portion
// outside every fog volume; each CONTENT_FOG AABB overrides density+color for
// the segment inside it, softened by a feather at the faces.  Colour is an
// optical-depth-weighted average (ordering-free) — an approximation of true
// front-to-back compositing that reads correctly for the target cases.
// ---------------------------------------------------------------------------
vec3 applyLocalFog(vec3 color, vec3 viewPos)
{
    vec3  camWS    = uInvView[3].xyz;
    vec3  fragWS   = (uInvView * vec4(viewPos, 1.0)).xyz;
    vec3  ray      = fragWS - camWS;
    float fragDist = length(ray);
    if (fragDist < 1e-4)
        return color;
    vec3 dir = ray / fragDist;

    float feather = max(uFogVolParams.y, 1e-3);
    int   count   = int(uFogVolParams.x + 0.5);

    float tau      = 0.0;        // total optical depth along the ray
    vec3  colNum   = vec3(0.0);  // sum of (segment colour * segment optical depth)
    float inLenSum = 0.0;        // total path length inside any volume

    for (int i = 0; i < 8; ++i)
    {
        if (i >= count)
            break;

        vec3 bmin = uFogVolMin[i].xyz;
        vec3 bmax = uFogVolMax[i].xyz;

        // Ray-AABB slab test in world space, clamped to [0, fragDist].
        // Nudge exact-zero ray axes off zero first: 1.0/0.0 = inf, and inf on a
        // face-aligned axis gives 0*inf = NaN, which whites out the fragment.
        vec3 dsafe  = dir + vec3(equal(dir, vec3(0.0))) * 1e-6;
        vec3 invD   = 1.0 / dsafe;
        vec3 t0     = (bmin - camWS) * invD;
        vec3 t1     = (bmax - camWS) * invD;
        vec3 tsmall = min(t0, t1);
        vec3 tbig   = max(t0, t1);
        float tNear = max(max(tsmall.x, tsmall.y), tsmall.z);
        float tFar  = min(min(tbig.x, tbig.y), tbig.z);
        tNear = max(tNear, 0.0);
        tNear = max(tNear, uFogVolMax[i].w);   // per-volume start distance from camera
        tFar  = min(tFar, fragDist);

        float inLen = max(tFar - tNear, 0.0);
        if (inLen <= 0.0)
            continue;

        // Feather: ramp the segment's contribution up over the first `feather`
        // world units so grazing/edge rays fade in instead of popping.
        float r    = clamp(inLen / feather, 0.0, 1.0);
        float soft = r * r * (3.0 - 2.0 * r);          // smoothstep
        float tauI = uFogVolMin[i].w * inLen * soft;

        tau      += tauI;
        colNum   += tauI * uFogVolColor[i].rgb;
        inLenSum += inLen;
    }

    // Scene-default fog over the ray portion not covered by any volume. In the 3D
    // skybox pass (uFogVolParams.z = 1) it covers the whole ray instead, volumes
    // included: there a fog brush is haze ON TOP of the scene fog, not a room
    // that replaces it, and it usually encloses the entire miniature.
    float outDist = max(fragDist - inLenSum * (1.0 - uFogVolParams.z) - uFogStart, 0.0);
    float tauDef  = uFogDensity * outDist;
    tau    += tauDef;
    colNum += tauDef * uFogColor;

    if (!(tau > 1e-5))   // also catches NaN (any comparison with NaN is false)
        return color;

    float fogFactor = clamp(1.0 - exp(-tau), 0.0, 1.0);
    return mix(color, colNum / tau, fogFactor);
}

// Hybrid PBR Fragment Shader
// Diffuse: Lambert accumulation (identical brightness to old Blinn-Phong)
// Specular: GGX NDF + Smith geometry + Schlick Fresnel (physically-correct highlights)
// Metallic: tints F0 with albedo, suppresses diffuse proportionally
// Lighting computed in VIEW SPACE. Camera is at origin in view space.

#define MAX_LIGHTS 8
#define PI 3.14159265358979323846

varying vec3 vViewPos;
varying vec3 vViewNormal;
varying vec2 vTexCoord;
varying vec2 vLightmapUV;

uniform sampler2D tDiffuse;
uniform sampler2D tLightmap;
uniform float     uHasLightmap; // 1.0 if a baked lightmap texture is bound, else 0.0
uniform float     uBakedDirection; // 0..1 strength of the baked light direction (r_baked_direction)

// Baked reflection probes (ReflectionProbes.h). One atlas for all of them, so
// the probe is chosen per pixel and a floor may run through several rooms.
uniform sampler2D tProbeMap;    // unit 16: 4x4 tiles of 258x264, linear RGB
uniform sampler2D tProbeData;   // unit 17: 3 texels per probe - position, box min, box max
uniform float     uProbeCount;  // 0 = none

uniform sampler2D tShadowMap;   // unit 11 — 4096 shadow ATLAS, four 2048 quadrants (R = linear light-space depth, world units)
uniform float     uShadowSoftness; // PCF half-width in atlas texels (console r_shadow_softness)

varying vec4 vShadowClip[4];    // light clip-space coords per atlas slot (pre-divide)

// Lights in VIEW SPACE
uniform vec3  uLightPos[MAX_LIGHTS];
uniform vec4  uLightColor[MAX_LIGHTS];
uniform float uLightRadius[MAX_LIGHTS];
uniform float uLightCount;

// Spotlight cone data (only meaningful when uLightIsSpot[i] > 0.5)
uniform vec3  uLightDir[MAX_LIGHTS];      // view-space direction the spot is pointing
uniform float uLightIsSpot[MAX_LIGHTS];   // 1.0 = spotlight, 0.0 = point light
uniform float uLightCosOuter[MAX_LIGHTS]; // cos(outerCone half-angle) — hard cutoff
uniform float uLightCosInner[MAX_LIGHTS]; // cos(innerCone half-angle) — full brightness

// Clustered lighting (ClusteredLightManager). When uUseClusters > 0.5, per-light
// data comes from texelFetch textures on units 8-10 and the arrays above are
// unused. Grid layout constants must match ClusteredLightManager (16x8x24 grid,
// 4 texels per light, 256-wide index texture).
uniform sampler2D tLightData;     // unit 8: t0=pos+radius, t1=color+cosInner, t2=dir+cosOuter(-2=point)
uniform sampler2D tClusterGrid;   // unit 9: (offset, count) per froxel
uniform sampler2D tLightIndices;  // unit 10: flat light index list

// PBR material params (mapped from SMaterial in C++)
//   uRoughness = 1 - sqrt(Shininess/128)   -- 0=mirror, 1=matte
//   uMetallic  = SpecularColor.alpha/255    -- 0=plastic, 1=metal
uniform float uRoughness;
uniform float uMetallic;


uniform float uFresnelStrength; // 0.0 = disabled (default); >0 adds view-angle rim glow
uniform float uFresnelPower;    // Schlick exponent (default 4.0)
uniform float uAlpha;           // per-material opacity multiplier (1.0 = fully opaque)

// UV animation — driven by MaterialTypeParams[4..7].  All zero = static (no cost).
uniform vec2  uTexScroll;     // UV offset per second; (0,0) = static
uniform float uTexWarpAmp;    // sine warp amplitude in UV units; 0 = no warp
uniform float uTexWarpSpeed;  // warp oscillation speed (radians/second)

// UV tiling — MaterialTypeParams[0..1].  ZERO MEANS 1.0 (no tiling): the params
// default to 0 on every material, so 0 must be treated as "untiled" or all
// existing meshes would collapse their UVs to a single texel.  Negative values
// are honored and mirror the axis.
uniform vec2  uTexTiling;

// Environment map (equirectangular) for ambient specular reflections
uniform sampler2D tEnvMap;
// Camera world-space basis vectors — used to convert the view-space reflection
// vector to world space without any matrix convention ambiguity.
// In OpenGL view space: X+=right, Y+=up, Z+=out-of-screen (-forward).

// PBR texture maps — slots 4-7 (each optional; uHas* gates the sample)
uniform sampler2D tNormalMap;
uniform float     uHasNormalMap;
uniform sampler2D tRoughnessMap;
uniform float     uHasRoughnessMap;
uniform sampler2D tMetallicMap;
uniform float     uHasMetallicMap;
uniform float     uHasORM;       // 1.0 when slots 5/6 share one packed ORM texture (R=AO, G=rough, B=metal)
uniform sampler2D tEmissionMap;
uniform float     uHasEmissionMap;

// Normal-map strength + parallax occlusion (MaterialLibrary materials).  Both
// ride the normal slot's texture matrix; identity decodes to strength 1 and
// parallax off.  The height field is the normal map's ALPHA (white = high),
// packed by MaterialLibrary, and uParallaxScale is non-zero only when it did.
uniform float     uNormalStrength;  // tangent XY multiplier; 1 = as authored
uniform float     uParallaxScale;   // relief depth in texture repeats; 0 = off
uniform float     uParallaxSteps;   // max march steps (r_parallax_steps); 0 = off

// ---------------------------------------------------------------------------
// GGX / Cook-Torrance helpers
// ---------------------------------------------------------------------------
float D_GGX(float NdotH, float roughness)
{
    float a  = roughness * roughness;
    float a2 = a * a;
    float d  = (NdotH * NdotH) * (a2 - 1.0) + 1.0;
    return a2 / (PI * d * d);
}

float G_SmithSchlick(float NdotV, float NdotL, float roughness)
{
    float k  = (roughness + 1.0) * (roughness + 1.0) / 8.0;
    float GV = NdotV / (NdotV * (1.0 - k) + k);
    float GL = NdotL / (NdotL * (1.0 - k) + k);
    return GV * GL;
}

vec3 F_Schlick(float VdotH, vec3 F0)
{
    return F0 + (1.0 - F0) * pow(clamp(1.0 - VdotH, 0.0, 1.0), 5.0);
}

// Fresnel for ambient/IBL, damped by roughness. Plain F_Schlick drives every
// surface to fully reflective at grazing angles, so a rough dielectric (skin,
// cloth) picks up the same bright env rim as polished metal — the "everything
// is coated in oil" look. Rough surfaces scatter that grazing energy instead.
vec3 F_SchlickRoughness(float NdotV, vec3 F0, float roughness)
{
    return F0 + (max(vec3(1.0 - roughness), F0) - F0)
                * pow(clamp(1.0 - NdotV, 0.0, 1.0), 5.0);
}

// Soft PCF against one shadow atlas quadrant. clip = light clip-space coords
// (pre-divide — dividing in the vertex shader would double-divide during
// varying interpolation); rect = (atlas offset.xy, scale, active). Returns
// light visibility: 1.0 = lit, 0.3 = fully shadowed (0.7 max darkness so
// ambient/baked light still reads inside shadows).
float shadowFactorPCF(vec4 clip, vec4 rect)
{
    // The atlas stores LINEAR light-space depth (world units, see
    // shadow_depth.frag); for the light's perspective projection that is
    // exactly clip.w, so the compare and the bias are both in world units.
    // (Comparing NDC depth made a constant bias worth ~1 m at 5 m from the
    // light: shadows detached from their casters.)
    float depth = clip.w;
    if (depth <= 0.0)
        return 1.0;   // behind the light
    vec2 sc = clip.xy / depth * 0.5 + 0.5;
    if (sc.x < 0.0 || sc.x > 1.0 || sc.y < 0.0 || sc.y > 1.0)
        return 1.0;

    // Bias in world units. The caster pass renders BACK faces (front-face
    // culling), so a lit surface is never compared against itself; the bias
    // only has to absorb float noise plus texel quantisation, and a texel
    // covers more ground the further it is from the light (~d/1024 for a 90°
    // cone in a 2048 quadrant) — hence the depth-proportional term.
    // No screen-space slope term: dFdx/dFdy of the light depth explodes on a
    // floor seen at a grazing angle, and every centimetre of bias is a
    // centimetre of floor behind a caster that cannot be shadowed — that is
    // what left a lit rim around the base of every object.
    float bias = uShadowBias + depth * 0.001;

    // Area-weighted box filter over raw texels. The filter window is
    // [p - r, p + r] in texel units around the sample point; every texel it
    // touches contributes its in/out-of-shadow test weighted by how much of the
    // texel lies inside the window. The weights vary continuously with p, so
    // a shadow edge becomes a smooth ramp 2r texels wide instead of the
    // stair-steps a fixed set of nearest taps gives. Each texel is fetched
    // once: (ceil(2r)+1)^2 fetches, 16 at the default r = 1.5.
    // texelFetch + NEAREST semantics on purpose: the atlas is cleared to 1e6,
    // and a hardware-filtered tap across a silhouette would read as "far".
    float atlasSize = float(textureSize(tShadowMap, 0).x);
    vec2  p   = (rect.xy + sc * rect.z) * atlasSize;          // texel units
    ivec2 lo  = ivec2(rect.xy * atlasSize);                   // quadrant bounds,
    ivec2 hi  = ivec2((rect.xy + rect.z) * atlasSize) - 1;    // so taps never
                                                              // read a neighbour
    float r   = clamp(uShadowSoftness, 0.5, 4.0);
    vec2  a   = p - r;
    vec2  b   = p + r;
    ivec2 t0  = ivec2(floor(a));
    ivec2 t1  = ivec2(floor(b));
    float ref = depth - bias;

    float shadow = 0.0;
    float total  = 0.0;
    for (int y = t0.y; y <= t1.y; ++y)
    {
        float wy = min(float(y + 1), b.y) - max(float(y), a.y);
        for (int x = t0.x; x <= t1.x; ++x)
        {
            float wx = min(float(x + 1), b.x) - max(float(x), a.x);
            float w  = wx * wy;
            float stored = texelFetch(tShadowMap, clamp(ivec2(x, y), lo, hi), 0).r;
            shadow += (ref > stored) ? w : 0.0;
            total  += w;
        }
    }
    return 1.0 - (shadow / max(total, 1e-6)) * 0.7;
}

// ---------------------------------------------------------------------------
// Baked light
// ---------------------------------------------------------------------------

// Reads the lightmap. Returns the irradiance on the UNBUMPED surface.
//   dir   view-space direction most of that light comes from
//   focus 0 = arrives from all round, 1 = all from one direction
//   ao    how open the surface is to the room; multiply onto uAmbientColor
//
// Light and direction are two parts of ONE texture (layout and the marker in V:
// LightmapBaker::encode). RGB is sRGB-encoded and divided by a per-lightmap
// scale; ALPHA carries 1/scale so a bake may exceed 1.0. The scale is constant
// across the texture, so bilinear taps interpolate it exactly.
vec3 sampleLightmap(out vec3 dir, out float focus, out float ao)
{
    dir   = vec3(0.0, 0.0, -1.0);
    focus = 0.0;
    ao    = 1.0;
    if (uHasLightmap < 0.5)
        return vec3(0.0);

    // Mips below 4 texels per pixel would mix neighbouring charts and the two
    // parts, so the footprint stops there. Baked light is too smooth to alias.
    vec2  gx   = dFdx(vLightmapUV);
    vec2  gy   = dFdy(vLightmapUV);
    vec2  size = vec2(textureSize(tLightmap, 0));
    float k    = 4.0 / max(max(length(gx * size), length(gy * size)), 4.0);

    vec4 lm = textureGrad(tLightmap, vLightmapUV, gx * k, gy * k);   // wraps, so the marker drops out
    if (vLightmapUV.y > 1.5)
    {
        float f   = fract(vLightmapUV.y);
        float div = exp2(floor(vLightmapUV.y) - 2.0);
        vec4  d   = textureGrad(tLightmap, vec2(vLightmapUV.x, div * div / (div + 1.0) + f) / div,
                              gx * k / div, gy * k / div);
        ao = d.a;
        vec3  objDir = d.rgb * 2.0 - 1.0;
        float len    = length(objDir);
        if (len > 0.02)     // below that it is only the rounding of 0.5 to a byte
        {
            dir   = normalize(mat3(gl_ModelViewMatrix) * objDir);
            focus = min(len, 1.0);
        }
    }
    return pow(lm.rgb, vec3(2.2)) / max(lm.a, 1.0 / 255.0);
}

// Moves baked irradiance from the surface normal Ng to the bumped normal N.
// A flat bump gives exactly 1, so the bake's own brightness is untouched, and
// light from all round (focus 0) ignores the bump. The 0.1 keeps a grazing lamp
// from turning every bump into a spark.
float bakedNormalRatio(vec3 N, vec3 Ng, vec3 dir, float focus)
{
    float ratio = (max(dot(N, dir), 0.0) + 0.1) / (max(dot(Ng, dir), 0.0) + 0.1);
    return mix(1.0, min(ratio, 4.0), focus * focus * uBakedDirection);
}

// Highlight of the baked light. light = irradiance after bakedNormalRatio, so
// it stands in for lightColor * NdotL * atten of a dynamic light. The less
// focused the light, the wider and weaker the highlight.
vec3 bakedSpecular(vec3 light, vec3 dir, float focus, vec3 N, vec3 V, float NdotV, vec3 F0, float roughness)
{
    float NdotL = dot(N, dir);
    float f2    = focus * focus;
    if (roughness >= 0.99 || NdotL <= 0.0 || f2 < 0.01)
        return vec3(0.0);
    vec3  H = normalize(dir + V);
    float r = min(max(roughness, 0.25) + (1.0 - focus) * 0.5, 1.0);
    vec3  spec = D_GGX(max(dot(N, H), 0.0), r) * G_SmithSchlick(NdotV, NdotL, r)
               * F_Schlick(max(dot(V, H), 0.0), F0) / max(4.0 * NdotV * NdotL, 0.001);
    return spec * light * (f2 * f2 * uBakedDirection * smoothstep(0.0, 0.1, NdotL));
}

// ---------------------------------------------------------------------------
// Reflection probes
// ---------------------------------------------------------------------------

// Split-sum environment BRDF, analytic fit (Karis, "Physically Based Shading on
// Mobile"): how much of a reflection of this roughness comes back to the eye.
vec3 envBRDF(vec3 F0, float roughness, float NdotV)
{
    const vec4 c0 = vec4(-1.0, -0.0275, -0.572, 0.022);
    const vec4 c1 = vec4( 1.0,  0.0425,  1.04, -0.04);
    vec4  r    = roughness * c0 + c1;
    float a004 = min(r.x * r.x, exp2(-9.28 * NdotV)) * r.x + r.y;
    vec2  ab   = vec2(-1.04, 1.04) * a004 + r.zw;
    return F0 * ab.x + ab.y;
}

// One roughness level of one probe. Mirrors ReflectionProbes.h.
vec3 probeLevel(int probe, int level, vec2 uv)
{
    ivec2 size   = ivec2(256 >> level, 128 >> level);
    ivec2 origin = ivec2((probe % 4) * 258,
                         (probe / 4) * 264 + 256 - (256 >> level) + 2 * level) + 1;
    return textureLod(tProbeMap, (vec2(origin) + uv * vec2(size)) / vec2(1032.0, 1056.0), 0.0).rgb;
}

// Blurred reflection of the room the pixel is in. rgb = light, premultiplied by
// a = how much of the pixel the probes cover; the rest is the sky's to fill.
vec4 sampleProbes(vec3 viewPos, vec3 viewR, float roughness)
{
    int count = int(uProbeCount + 0.5);
    if (count == 0)
        return vec4(0.0);

    vec3 P = (uInvView * vec4(viewPos, 1.0)).xyz;
    vec3 R = mat3(uCamRight, uCamUp, uCamForward) * viewR;
    R += vec3(equal(R, vec3(0.0))) * 1e-6;

    float level = clamp(roughness, 0.0, 1.0) * 5.0;
    int   lo    = int(level);
    int   hi    = min(lo + 1, 5);

    vec3  sum  = vec3(0.0);
    float left = 1.0;
    for (int i = 0; i < count && left > 0.01; ++i)   // smallest room first
    {
        vec3 bmin = texelFetch(tProbeData, ivec2(i * 3 + 1, 0), 0).xyz;
        vec3 bmax = texelFetch(tProbeData, ivec2(i * 3 + 2, 0), 0).xyz;
        // Full strength up to the walls, gone 1 m past them.
        float w = left * clamp(1.0 - length(max(max(bmin - P, P - bmax), vec3(0.0))), 0.0, 1.0);
        if (w <= 0.0)
            continue;

        // Where the ray meets the room's wall, as the probe sees that point.
        vec3 inside = clamp(P, bmin, bmax);
        vec3 far    = max((bmin - inside) / R, (bmax - inside) / R);
        vec3 toWall = inside + R * min(min(far.x, far.y), far.z)
                    - texelFetch(tProbeData, ivec2(i * 3, 0), 0).xyz;
        // A rough surface sees a wide patch, so the exact wall matters less.
        vec3 dir = normalize(mix(normalize(toWall + R * 1e-4), normalize(R), roughness * roughness));

        vec2 uv = vec2(atan(dir.x, dir.z) / (2.0 * PI), asin(clamp(-dir.y, -1.0, 1.0)) / PI + 0.5);
        uv.x = fract(uv.x);
        sum  += w * mix(probeLevel(i, lo, uv), probeLevel(i, hi, uv), level - float(lo));
        left -= w;
    }
    return vec4(sum, 1.0 - left);
}

// How much of a reflection an occluded surface still sees (Lagarde): rough
// surfaces lose it with the ambient light, smooth ones keep it until grazing.
float specularOcclusion(float NdotV, float ao, float roughness)
{
    return clamp(pow(NdotV + ao, exp2(-16.0 * roughness - 1.0)) - 1.0 + ao, 0.0, 1.0);
}

// ---------------------------------------------------------------------------
void main()
{
    // UV tiling, then scroll + sine warp.  Tiling of 0 means "untiled" (see the
    // uTexTiling declaration) so untouched materials behave exactly as before.
    // Scroll is applied in tiled space, so its units are texture repeats/second.
    // The warp still uses the unmodified vTexCoord as the sin input to avoid
    // feedback discontinuities (same pattern as the water shader).
    vec2 tiling = vec2(
        uTexTiling.x != 0.0 ? uTexTiling.x : 1.0,
        uTexTiling.y != 0.0 ? uTexTiling.y : 1.0
    );
    vec2 animUV = vTexCoord * tiling + uTexScroll * uTime;
    animUV += vec2(
        sin(vTexCoord.y * 6.2831 + uTime * uTexWarpSpeed)       * uTexWarpAmp,
        sin(vTexCoord.x * 6.2831 + uTime * uTexWarpSpeed * 0.7) * uTexWarpAmp
    );

    // UV derivatives of the UNDISPLACED surface.  Every material map below is
    // sampled with these explicitly: after parallax the UV jumps at relief
    // edges, and implicit derivatives there would pick a tiny mip (sparkling
    // seams along every brick edge).  Without parallax this is identical to
    // texture2D(tex, animUV).
    vec2 duv1 = dFdx(animUV);
    vec2 duv2 = dFdy(animUV);

    vec3 N = normalize(vViewNormal);
    vec3 V = normalize(-vViewPos);

    // Normal map — derivative-based TBN so no tangent vertex attribute is needed.
    // Works with EVT_STANDARD and EVT_2TCOORDS (lightmapped meshes).
    mat3 tbn     = mat3(1.0);
    bool haveTBN = false;
    if (uHasNormalMap > 0.5)
    {
        vec3  dp1 = dFdx(vViewPos);
        vec3  dp2 = dFdy(vViewPos);

        // Cotangent frame (Schueler) — no division by the UV determinant.
        // The previous form divided by det and skipped the whole branch when
        // abs(det) <= 1e-6.  det is a UV-space AREA, so it shrinks with the
        // SQUARE of the texel-to-pixel ratio: walking towards a 1k-2k texture
        // drops it under that threshold, the branch is skipped, and the
        // surface silently reverts to its flat interpolated normal.  That is
        // what read as normal-map detail DISAPPEARING as the camera closed in
        // (reverse LOD).  This form is scale-invariant instead — invmax
        // renormalises whatever magnitude the derivatives happen to have — so
        // the frame is identical at one metre and at one hundred.
        vec3 dp2perp = cross(dp2, N);
        vec3 dp1perp = cross(N, dp1);
        vec3 T = dp2perp * duv1.x + dp1perp * duv2.x;
        vec3 B = dp2perp * duv1.y + dp1perp * duv2.y;
        float maxSq = max(dot(T, T), dot(B, B));
        if (maxSq > 0.0)
        {
            float invmax = inversesqrt(maxSq);
            tbn     = mat3(T * invmax, B * invmax, N);
            haveTBN = true;

            // ---- Parallax occlusion mapping ----
            // T and B are the u / v gradients times det = N.(dp1 x dp2).  det is
            // NEGATIVE for front faces here (Irrlicht's view space is left-
            // handed, +Z into the screen), and flips again under mirrored
            // renders, so its sign is taken back out; (V.T, V.B) / |T| is then
            // the view direction in UV units per unit of tangential travel.
            // Getting this sign wrong marches TOWARD the viewer and the relief
            // reads inside-out (mortar raised, bricks sunk).  Depth is measured
            // in texture repeats along u (uParallaxScale 0.04 on a 2 m tile is
            // 8 cm of relief).  The march fades out once the map is minified
            // past ~mip 4, where the relief is sub-pixel and only costs time.
            if (uParallaxScale > 0.0 && uParallaxSteps >= 1.0)
            {
                vec2  texSize = vec2(textureSize(tNormalMap, 0));
                float lod  = 0.5 * log2(max(dot(duv1 * texSize, duv1 * texSize),
                                            dot(duv2 * texSize, duv2 * texSize)));
                float fade = 1.0 - smoothstep(3.0, 5.0, lod);
                if (fade > 0.0)
                {
                    float NdotVgeo = max(dot(N, V), 0.15);   // caps the grazing-angle smear
                    float detSign  = (dot(dp1, dp2perp) < 0.0) ? -1.0 : 1.0;
                    vec2  viewUV   = vec2(dot(V, T), dot(V, B)) * (detSign * inversesqrt(max(dot(T, T), 1e-30)));
                    vec2  maxShift = -viewUV / NdotVgeo * (uParallaxScale * fade);

                    // Fewer layers head-on, where the shift is small anyway.
                    float steps      = max(1.0, floor(mix(uParallaxSteps, max(uParallaxSteps * 0.25, 4.0), NdotVgeo)));
                    float layerDepth = 1.0 / steps;
                    vec2  stepUV     = maxShift * layerDepth;

                    vec2  uv       = animUV;
                    float layer    = 0.0;
                    float depthMap = 1.0 - textureGrad(tNormalMap, uv, duv1, duv2).a;
                    for (int i = 0; i < 64; i++)
                    {
                        if (layer >= depthMap || float(i) >= steps)
                            break;
                        uv      += stepUV;
                        layer   += layerDepth;
                        depthMap = 1.0 - textureGrad(tNormalMap, uv, duv1, duv2).a;
                    }

                    // Refine between the last two layers.  A straight-line blend
                    // is fine on gentle slopes but not on near-vertical relief
                    // (brick sides, mortar joints): every pixel there lands on its
                    // own layer and the cliff shows as a stack of slices.  A short
                    // binary search pins the crossing to 1/64 of a layer, then one
                    // secant step between the final brackets smooths what is left.
                    vec2  loUV = uv - stepUV;   float loLayer = layer - layerDepth;   // above the surface
                    vec2  hiUV = uv;            float hiLayer = layer;                // at / below it
                    float loDepth = 1.0 - textureGrad(tNormalMap, loUV, duv1, duv2).a;
                    float hiDepth = depthMap;
                    for (int j = 0; j < 6; j++)
                    {
                        vec2  midUV    = 0.5 * (loUV + hiUV);
                        float midLayer = 0.5 * (loLayer + hiLayer);
                        float midDepth = 1.0 - textureGrad(tNormalMap, midUV, duv1, duv2).a;
                        if (midLayer >= midDepth) { hiUV = midUV; hiLayer = midLayer; hiDepth = midDepth; }
                        else                      { loUV = midUV; loLayer = midLayer; loDepth = midDepth; }
                    }
                    float after  = hiDepth - hiLayer;   // <= 0
                    float before = loDepth - loLayer;   // >  0
                    float denom  = after - before;
                    float w      = (abs(denom) > 1e-5) ? clamp(after / denom, 0.0, 1.0) : 0.0;
                    animUV = mix(hiUV, loUV, w);
                }
            }

            vec3 nTex = textureGrad(tNormalMap, animUV, duv1, duv2).rgb * 2.0 - 1.0;
            // 0 = "never pushed" (a callback that skips the base one) -> as authored.
            nTex.xy  *= (uNormalStrength != 0.0) ? uNormalStrength : 1.0;
            N = normalize(tbn * nTex);
        }
    }

    vec4 texColor = textureGrad(tDiffuse, animUV, duv1, duv2);
    vec3 albedo   = pow(texColor.rgb, vec3(2.2)); // sRGB -> linear

    float NdotV = max(dot(N, V), 0.0001);

    // Per-pixel roughness/metallic — fall back to material uniforms when no map is bound.
    // Channels follow the glTF ORM convention: R = occlusion, G = roughness,
    // B = metallic. GltfImport bakes one such texture per material (scalar
    // factors already multiplied in) and binds it to BOTH slots. Hand-authored
    // grayscale maps are unaffected since r == g == b for those.
    float roughness = (uHasRoughnessMap > 0.5) ? textureGrad(tRoughnessMap, animUV, duv1, duv2).g : uRoughness;
    float metallic  = (uHasMetallicMap  > 0.5) ? textureGrad(tMetallicMap,  animUV, duv1, duv2).b : uMetallic;

    // Ambient occlusion rides the R channel of that same packed ORM texture.
    // uHasORM is set only when slots 5 and 6 hold the SAME texture (glTF ORM);
    // for a hand-authored standalone grayscale roughness map R == G, and using
    // it as occlusion would wrongly darken every rough surface.
    float occlusion = (uHasORM > 0.5) ? textureGrad(tRoughnessMap, animUV, duv1, duv2).r : 1.0;

    // F0: base reflectance — dielectrics use 0.04, metals tint with albedo
    vec3 F0 = mix(vec3(0.04), albedo, metallic);

    // Shadows are applied PER LIGHT inside the loop (each shadow-casting
    // spotlight samples its own atlas quadrant), so plain accumulators suffice
    // — a shadowed light only ever attenuates its own contribution.
    vec3 diffuseAccum  = vec3(0.0);
    vec3 specularAccum = vec3(0.0);

    // Light list source: clustered path fetches this fragment's froxel list;
    // fallback path iterates the per-object uniform arrays (8 closest lights).
    int lightOffset = 0;
    int lightNum    = int(uLightCount);
    if (uUseClusters > 0.5)
    {
        ivec2 tile  = clamp(ivec2(gl_FragCoord.xy / uClusterParams.xy), ivec2(0), ivec2(15, 7));
        int   slice = clamp(int(floor(log2(max(vViewPos.z, 0.01)) * uClusterParams.z + uClusterParams.w)), 0, 23);
        vec2  oc    = texelFetch(tClusterGrid, ivec2(tile.x + tile.y * 16, slice), 0).xy;
        lightOffset = int(oc.x);
        lightNum    = int(oc.y);
    }

    for (int n = 0; n < lightNum; n++)
    {
        vec3  lightPos;
        vec3  lightColor;
        float lightRadius;
        vec3  spotDir;
        bool  isSpot;
        float cosOuter, cosInner;
        int   shadowSlot;

        if (uUseClusters > 0.5)
        {
            int  fi = lightOffset + n;
            int  li = int(texelFetch(tLightIndices, ivec2(fi & 255, fi >> 8), 0).x);
            vec4 t0 = texelFetch(tLightData, ivec2(li * 4 + 0, 0), 0);
            vec4 t1 = texelFetch(tLightData, ivec2(li * 4 + 1, 0), 0);
            vec4 t2 = texelFetch(tLightData, ivec2(li * 4 + 2, 0), 0);
            vec4 t3 = texelFetch(tLightData, ivec2(li * 4 + 3, 0), 0);
            lightPos    = t0.xyz;  lightRadius = t0.w;
            lightColor  = t1.xyz;  cosInner    = t1.w;
            spotDir     = t2.xyz;  cosOuter    = t2.w;
            isSpot      = (cosOuter > -1.5);   // -2 marks a point light
            shadowSlot  = int(t3.x);           // -1 = casts no shadow
        }
        else
        {
            lightPos    = uLightPos[n];
            lightColor  = uLightColor[n].rgb;
            lightRadius = uLightRadius[n];
            spotDir     = uLightDir[n];
            isSpot      = uLightIsSpot[n] > 0.5;
            cosOuter    = uLightCosOuter[n];
            cosInner    = uLightCosInner[n];
            shadowSlot  = -1;   // fallback path carries no shadow data
        }

        vec3  toLight = lightPos - vViewPos;
        float dist    = length(toLight);
        vec3  L       = toLight / dist;

        // Same quadratic attenuation as before
        float atten = clamp(1.0 - (dist * dist) / (lightRadius * lightRadius), 0.0, 1.0);
        if (atten <= 0.0) continue;  // fragment outside this light's radius — skip diffuse + GGX

        // Spotlight cone attenuation — zero outside the outer cone, smooth falloff
        // between outer and inner cone, full brightness inside the inner cone.
        // dot(-L, spotDir): -L points from light toward fragment; spotDir is the cone axis.
        if (isSpot)
        {
            float cosAngle = dot(-L, spotDir);
            atten *= smoothstep(cosOuter, cosInner, cosAngle);
            if (atten <= 0.0) continue;
        }

        float NdotL = max(dot(N, L), 0.0);

        vec3 thisDiffuse  = lightColor * NdotL * atten;
        vec3 thisSpecular = vec3(0.0);

        // --- Specular (GGX Cook-Torrance) ---
        if (roughness < 0.99 && NdotL > 0.0)
        {
            vec3  H     = normalize(L + V);
            float NdotH = max(dot(N, H), 0.0);
            float VdotH = max(dot(V, H), 0.0);

            float r   = max(roughness, 0.025); // prevent singularity at r=0
            float D   = D_GGX(NdotH, r);
            float G   = G_SmithSchlick(NdotV, max(NdotL, 0.0001), r);
            vec3  F   = F_Schlick(VdotH, F0);

            vec3 spec = (D * G * F) / max(4.0 * NdotV * NdotL, 0.001);
            thisSpecular = spec * lightColor * NdotL * atten;
        }

        // Per-light shadow — sample this light's atlas quadrant. Only applied
        // to this light's direct contribution; ambient/baked light and other
        // lights are unaffected.
        if (shadowSlot >= 0 && uShadowRect[shadowSlot].w > 0.5)
        {
            float sf = shadowFactorPCF(vShadowClip[shadowSlot], uShadowRect[shadowSlot]);
            thisDiffuse  *= sf;
            thisSpecular *= sf;
        }

        diffuseAccum  += thisDiffuse;
        specularAccum += thisSpecular;
    }

    // Metallic surfaces have no diffuse — suppress it proportionally
    float diffuseFactor = 1.0 - metallic;

    // Baked lightmap ADDS to the dynamic lighting; scene ambient stays the floor.
    //
    // It used to be max(bakedLight, diffuseAccum), which made a baked room and a
    // dynamic light COMPETE: a flashlight or an explosion only showed where it
    // out-ran the bake. LM_STATIC lights never reach the clustered buffer or the
    // fallback arrays (RenderSystem only calls addLightSceneNode for LM_DYNAMIC /
    // LM_DYNAMIC_SHADOW, and ClusteredLightManager gathers ESNT_LIGHT nodes), so
    // summing the two cannot double-count a light.
    //
    // Ambient keeps the max() treatment, so every scene WITHOUT a lightmap is
    // pixel-identical to before: there, lightmapLight is zero.
    //
    // Occlusion attenuates ambient/baked light only — direct lighting already
    // has shadows, and multiplying it again double-darkens creases.
    vec3  bakedDir;
    float bakedFocus, bakedAO;
    vec3  lightmapLight = sampleLightmap(bakedDir, bakedFocus, bakedAO);
    lightmapLight *= bakedNormalRatio(N, normalize(vViewNormal), bakedDir, bakedFocus);

    // Gate source for the env map below: the total baked irradiance BEFORE
    // occlusion. envSample is already multiplied by occlusion, so folding it in
    // here too would darken creases twice.
    vec3  bakedLightRaw = lightmapLight + uAmbientColor;
    float bakedLum      = dot(bakedLightRaw, vec3(0.2126, 0.7152, 0.0722));

    // bakedAO only shades the flat ambient: the baked light already contains it.
    vec3 ambientLight = uAmbientColor * (occlusion * bakedAO);
    vec3 bakedDiffuse = lightmapLight * occlusion;

    specularAccum += bakedSpecular(bakedDiffuse, bakedDir, bakedFocus, N, V, NdotV, F0, roughness);

    // --- Local reflections ---
    // What the probes do not cover is left to the global env map below.
    vec4 probe = sampleProbes(vViewPos, reflect(-V, N), roughness);
    specularAccum += probe.rgb * envBRDF(F0, roughness, NdotV)
                   * specularOcclusion(NdotV, occlusion * bakedAO, roughness);

    // --- Environment map reflection (ambient specular) ---
    // Samples the equirectangular env map using the world-space reflection vector.
    // Only runs when an env map is bound and the surface has any glossiness.
    if (uHasEnvMap > 0.5 && roughness < 0.99 && probe.a < 0.99)
    {
        // Reflect in view space — N and V are already view-space and correct for
        // any object transform (gl_NormalMatrix handles rotation + scale properly).
        vec3 R_view = reflect(-V, N);

        // Convert view-space reflection to world-space using explicit camera basis
        // vectors. View-space axes map to world as:
        //   X+ = uCamRight,    Y+ = uCamUp,    Z+ = -uCamForward (out of screen)
        // Building mat3 with these as columns gives the view→world rotation.
        // Irrlicht world space is left-handed (Z+ into screen), so view Z+ = world forward.
        // No negation on forward — the column for view Z+ is +uCamForward.
        vec3 R_world = mat3(uCamRight, uCamUp, uCamForward) * R_view;

        // Equirectangular UV from spherical coords
        vec2 envUV = vec2(
            atan(R_world.x, R_world.z) / (2.0 * PI),
            asin(clamp(-R_world.y, -1.0, 1.0)) / PI + 0.5
        );
        // Poor man's prefiltered IBL: rougher surfaces read a blurrier mip.
        // Sampling mip 0 regardless of roughness put a sharp mirror image on
        // every glossy surface, which is most of what read as "oily".
        float envLod = roughness * 7.0;
        // The env map is an ordinary sRGB image; albedo and the lightmap are
        // both linearised before use, so this has to be too or it lands in the
        // accumulator ~2x too bright.
        vec3 envSample = pow(textureLod(tEnvMap, envUV, envLod).rgb, vec3(2.2));

        // Roughness-damped Fresnel — handles metallic tinting via F0 (metals
        // have F0=albedo, dielectrics 0.04) without blowing out rough surfaces
        // at grazing angles.
        vec3  envF        = F_SchlickRoughness(NdotV, F0, roughness);
        float roughFade   = (1.0 - roughness) * (1.0 - roughness);
        // Gate env map by scene ambient — fully off at true black, fully on above ~#0D0D0D.
        // Linear scale was too aggressive (12% at #1E1E1E); smoothstep gives a clean on/off.
        // Gate on the BAKED light, not on uAmbientColor. A properly lightmapped
        // room sets ambient near-black and lets the bake carry the light, which
        // used to switch the env map — the only specular a baked surface had —
        // fully off exactly where it was needed.
        specularAccum += envSample * envF * roughFade * occlusion
                       * smoothstep(0.0, 0.05, bakedLum) * (1.0 - probe.a);
    }

    vec3 color = albedo * (max(ambientLight, diffuseAccum) + bakedDiffuse) * diffuseFactor
               + specularAccum;

    // Fresnel rim — view-angle glow for glassy/crystal surfaces.
    // When uFresnelStrength == 0 (default) this adds vec3(0) and costs nothing.
    float fresnel = pow(clamp(1.0 - NdotV, 0.0, 1.0), max(uFresnelPower, 0.001));
    color += vec3(fresnel * uFresnelStrength);

    // Emission — adds self-illumination after all lighting, before fog.
    if (uHasEmissionMap > 0.5)
        color += pow(textureGrad(tEmissionMap, animUV, duv1, duv2).rgb, vec3(2.2));

    gl_FragColor = vec4(applyLocalFog(color, vViewPos), texColor.a * uAlpha);
}
