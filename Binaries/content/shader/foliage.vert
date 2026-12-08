#version 330 compatibility
// Foliage Vertex Shader — phong_perpixel.vert plus the canopy AO varying.
// FoliagePrep bakes canopy normals into gl_Normal and canopy AO into vertex
// colour ALPHA on leaf buffers; everything else is identical to
// phong_perpixel.vert, which this must be kept in step with.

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
varying vec4  vShadowClip[4];   // light clip-space coords, NOT divided by w
varying float vFoliageAO;       // canopy AO (vertex colour alpha; 1 on non-leaf buffers)

void main()
{
    gl_Position = gl_ModelViewProjectionMatrix * gl_Vertex;

    vec4 viewPos = gl_ModelViewMatrix * gl_Vertex;
    vViewPos    = viewPos.xyz;
    vViewNormal = normalize(gl_NormalMatrix * gl_Normal);

    vTexCoord   = gl_MultiTexCoord0.xy;
    vLightmapUV = gl_MultiTexCoord1.xy;
    vFoliageAO  = gl_Color.a;

    // See phong_perpixel.vert: clip coords stay undivided so the fragment
    // shader's perspective divide happens after interpolation.
    vec4 worldPos = uInvView * viewPos;
    for (int s = 0; s < 4; ++s)
        vShadowClip[s] = uShadowMat[s] * worldPos;
}
