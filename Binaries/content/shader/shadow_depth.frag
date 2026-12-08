// Shadow map depth pass fragment shader.
// Writes LINEAR light-space depth — distance along the light's axis in world
// units — to the R channel of the R32F atlas. gl_FragCoord.w is 1/clip.w, and
// for the light's perspective projection clip.w is that view-space depth;
// receivers compare against their own clip.w, so the bias is in world units.
// It used to write gl_FragCoord.z, which for a perspective light with a 0.1
// near plane packs a whole room into the last ~1% of [0,1]: a constant bias of
// 0.002 there was about a METRE at 5 m, so shadows started well behind their
// casters (detached from the base, sliding as the light moved).
//
// ALPHA CUT-OUTS: leaf cards and grass must discard exactly what the shaded
// pass discards, or each card casts its whole quad as a solid rectangle.
// uAlphaRef is 0 for opaque geometry (no texture fetch at all) and the source
// material's cut-off otherwise — see RenderManager::drawSceneDepth().
uniform sampler2D tDiffuse;
uniform float     uAlphaRef;

varying vec2 vTexCoord;

void main()
{
    if (uAlphaRef > 0.0 && texture2D(tDiffuse, vTexCoord).a < uAlphaRef)
        discard;

    gl_FragColor = vec4(1.0 / gl_FragCoord.w, 0.0, 0.0, 1.0);
}
