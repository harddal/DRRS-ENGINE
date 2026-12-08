#version 330 compatibility
// Grass Vertex Shader — foliage.vert plus wind sway. Pairs with foliage.frag.
//
// Sway is driven by uTime (SECONDS). It used to read fTime, which is in
// milliseconds, so the wave ran ~1000x too fast and read as jitter. The offset
// is applied along a fixed WORLD direction and converted into view space; it
// used to be added to view-space X/Z, so the wind turned with the camera.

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
    vec4  uFogVolParams;  // x = active fog-volume count, y = feather distance
    vec4  uFogVolMin[8];  // xyz = AABB min, w = density
    vec4  uFogVolMax[8];  // xyz = AABB max, w = start distance
    vec4  uFogVolColor[8];// rgb = color, w = reserved
};

varying vec3  vViewPos;
varying vec3  vViewNormal;
varying vec2  vTexCoord;
varying vec2  vLightmapUV;
varying vec4  vShadowClip[4];
varying float vFoliageAO;

// Wind parameters — tune to taste.
#define WIND_SPEED      1.2
#define WIND_STRENGTH   0.08
#define WIND_FREQUENCY  2.5
#define WIND_DIR        vec3(1.0, 0.0, 0.5)

void main()
{
    vec4 viewPos  = gl_ModelViewMatrix * gl_Vertex;
    vec3 worldPos = (uInvView * viewPos).xyz;

    // Sway factor: 0 at the base, 1 at the tip, from OBJECT-space height.
    // Caveat: batched vegetation (PropManager::rebuildVegetationBatches) bakes
    // vertices into world space, where this reads world height instead.
    float swayFactor = clamp(gl_Vertex.y, 0.0, 1.0);

    // World-position phase so neighbouring clumps do not move in sync, and so
    // the phase is the same batched or not.
    float phase = worldPos.x * 0.5 + worldPos.z * 0.7;
    float wave  = sin(uTime * WIND_SPEED * WIND_FREQUENCY + phase) * WIND_STRENGTH;

    // World offset -> view offset: uInvView's upper 3x3 is the camera's
    // rotation, so its transpose takes world directions into view space.
    viewPos.xyz += transpose(mat3(uInvView)) * (WIND_DIR * (wave * swayFactor));

    gl_Position = gl_ProjectionMatrix * viewPos;
    vViewPos    = viewPos.xyz;
    vViewNormal = normalize(gl_NormalMatrix * gl_Normal);
    vTexCoord   = gl_MultiTexCoord0.xy;
    vLightmapUV = gl_MultiTexCoord1.xy;
    vFoliageAO  = gl_Color.a;

    // Shadows from the displaced position, so the shadow lookup follows the sway.
    vec4 swayedWorld = uInvView * viewPos;
    for (int s = 0; s < 4; ++s)
        vShadowClip[s] = uShadowMat[s] * swayedWorld;
}
