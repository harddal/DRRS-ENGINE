uniform sampler2D tScene;
uniform float uThreshold;
uniform vec2  uRcpFrame;   // 1 / render size

varying vec2 vTexCoord;

float luma(vec3 c) { return dot(c, vec3(0.2126, 0.7152, 0.0722)); }

// Firefly-suppressing prefilter. A single sub-pixel specular hit on a curved,
// shiny surface can be orders of magnitude brighter than its neighbours in HDR;
// thresholded as-is it becomes an isolated hot pixel that the blur spreads into
// a visible speckled blob, and it flickers as the highlight crawls between
// pixels.
//
// Four bilinear taps at the diagonal half-texel offsets each average a 2x2
// block, so together they are a 3x3 tent around this pixel. Each tap is then
// weighted by 1 / (1 + luma) -- the "Karis average" -- so one extreme value
// cannot dominate: a lone spike is pulled down toward its surroundings, while a
// large uniformly bright area (where all four taps agree) is barely changed.
void main()
{
    vec2 h = uRcpFrame * 0.5;
    vec3 a = texture2D(tScene, vTexCoord + vec2(-h.x, -h.y)).rgb;
    vec3 b = texture2D(tScene, vTexCoord + vec2( h.x, -h.y)).rgb;
    vec3 c = texture2D(tScene, vTexCoord + vec2(-h.x,  h.y)).rgb;
    vec3 d = texture2D(tScene, vTexCoord + vec2( h.x,  h.y)).rgb;

    float wa = 1.0 / (1.0 + luma(a));
    float wb = 1.0 / (1.0 + luma(b));
    float wc = 1.0 / (1.0 + luma(c));
    float wd = 1.0 / (1.0 + luma(d));
    vec3 color = (a * wa + b * wb + c * wc + d * wd) / (wa + wb + wc + wd);

    // Soft-knee threshold: smooth ramp so bright edges don't flicker
    float brightness = luma(color);
    float knee       = uThreshold * 0.5;
    float ramp       = clamp((brightness - uThreshold + knee) / (2.0 * knee), 0.0, 1.0);
    gl_FragColor     = vec4(color * ramp, 1.0);
}
