#version 330 compatibility
// The lockpicking minigame's lock (LockpickView.cpp).
//
// U is not a texture coordinate. It says how far a vertex follows the end of
// the part that moves, 0 to 1: see STRETCH in Tools/make_lockpick_meshes.py.

uniform float uStretch;

varying vec3 vLocal;     // on the part itself, so its marks move with it
varying vec3 vView;
varying vec3 vNormal;

void main()
{
    vec4 p = gl_Vertex;
    p.y += gl_MultiTexCoord0.x * uStretch;

    vLocal      = p.xyz;
    vView       = (gl_ModelViewMatrix * p).xyz;
    vNormal     = gl_NormalMatrix * gl_Normal;
    gl_Position = gl_ModelViewProjectionMatrix * p;
}
