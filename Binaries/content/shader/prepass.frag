#version 330 compatibility
// Writes (view-space normal, linear view depth) into the RGBA16F prepass RTT.
// The RTT is cleared to (0,0,0,0); depth == 0 marks "no geometry" (sky).
//
// ALPHA CUT-OUTS: this pass must discard exactly what the main pass discards,
// or a cut-out surface stamps its WHOLE QUAD into the depth channel. Everything
// that reads this buffer then believes there is solid geometry in the holes:
// SSAO and soft particles carve a phantom rectangle, and water — which measures
// its fog depth and its refraction offset against this buffer — reads "geometry
// in front of the surface", collapses its depth to zero and renders completely
// clear, so the water disappears behind every leaf card that overlaps it.
//
// uAlphaRef is 0 for opaque geometry (no texture fetch at all) and the source
// material's cut-off for foliage/grass/masked materials — see drawPrePass().
//
// DECAL RECEIVER ID: the normal is written with LENGTH 1 + uReceiverId, so
// decal.frag can tell which surface a pixel belongs to (DecalManager.h,
// SURFACE OWNERSHIP). Every reader of rgb must normalize() it — SSAO and the
// decal shader do; everything else reads only the depth in alpha. Lossless in
// RGBA16F: ids stop at 255, so the length stays below 257, where a half float
// is accurate to 0.125 per component — well inside the 0.5 rounding margin.

uniform sampler2D tDiffuse;
uniform float     uAlphaRef;     // 0 = opaque, no cut-out test
uniform float     uReceiverId;   // 0 static world, 1..254 decal owner, 255 other

varying vec3  vViewNormal;
varying float vViewZ;
varying vec2  vTexCoord;

void main()
{
    if (uAlphaRef > 0.0 && texture2D(tDiffuse, vTexCoord).a < uAlphaRef)
        discard;

    gl_FragColor = vec4(normalize(vViewNormal) * (1.0 + uReceiverId), vViewZ);
}
