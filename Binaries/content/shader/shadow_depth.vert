// Shadow map depth pass vertex shader.
// Relies on Irrlicht setting gl_ModelViewProjectionMatrix from the light's
// view/projection transforms — identical to the main camera path.
// The texture coordinate only matters for alpha cut-outs (see the .frag).
varying vec2 vTexCoord;

void main()
{
    gl_Position = gl_ModelViewProjectionMatrix * gl_Vertex;
    vTexCoord   = gl_MultiTexCoord0.xy;
}
