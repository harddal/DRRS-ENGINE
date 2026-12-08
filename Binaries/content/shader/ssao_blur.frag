#version 330 compatibility
// Depth-aware 4x4 blur for the half-res SSAO buffer. Depth weighting prevents
// AO bleeding across silhouette edges.
//
// 4x4, not 3x3, on purpose: ssao_gen rotates its kernel by a 4x4 interleaved
// pattern, and a box of exactly that size contains each of the 16 rotations once,
// so the pattern cancels out completely. An even-sized box cannot be centred; the
// -2..+1 window shifts the result by half an AO texel (one screen pixel), which
// is invisible.

uniform sampler2D tAO;        // unit 0: raw AO (half res)
uniform sampler2D tPrepass;   // unit 1: full-res prepass (depth in .a)
uniform vec2      uRcpFrame;  // 1 / AO buffer size

varying vec2 vTexCoord;

void main()
{
    float centerDepth = texture2D(tPrepass, vTexCoord).a;
    if (centerDepth <= 0.001)
    {
        gl_FragColor = vec4(1.0);
        return;
    }

    float sum  = 0.0;
    float wsum = 0.0;
    for (int y = -2; y <= 1; ++y)
        for (int x = -2; x <= 1; ++x)
        {
            vec2  uv = vTexCoord + vec2(x, y) * uRcpFrame;
            float d  = texture2D(tPrepass, uv).a;
            // Weight falls off with view-depth difference — relative threshold
            // so far geometry doesn't over-reject.
            float w  = exp(-abs(d - centerDepth) / max(centerDepth * 0.05, 0.1));
            sum  += texture2D(tAO, uv).r * w;
            wsum += w;
        }

    gl_FragColor = vec4(vec3(sum / max(wsum, 0.001)), 1.0);
}
