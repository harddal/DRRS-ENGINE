#version 330 compatibility
// The lockpicking minigame's lock (LockpickView.cpp).
//
// Metal has no colour of its own to speak of, only what it reflects, and the
// lock is drawn alone in an empty scene. So the reflection is written out here:
// a small photographer's studio that every part stands in. Nothing comes from
// the level, on purpose. A lock in a dark cellar must be as readable as one in
// the sun.
//
// Drawn into its own cleared target and laid over the finished frame, so this
// does its own tonemapping and sRGB, and alpha is coverage.

uniform sampler2D tDetail;    // R tool marks, G smudges, B scratches

uniform vec3  uBase;          // the metal's colour, linear
uniform vec3  uGlow;          // added light, linear
uniform float uRough;
uniform float uMetal;         // 0 for the pick's lacquered handle
uniform float uBody;          // 1 on the shell and plug: cavities, shear line
uniform vec3  uShear;         // colour of the shear line

uniform vec3  uCamRight;      // the camera's axes in the lock's space
uniform vec3  uCamUp;
uniform vec3  uCamForward;
uniform float uDistance;      // from the camera to the middle of the lock
uniform vec3  uPick;          // the pick's tip, and in z its lean in radians
uniform vec2  uTargetSize;    // pixels

varying vec3 vLocal;
varying vec3 vView;
varying vec3 vNormal;

// A rectangular lamp: how much of it a surface this rough sees around 'd'.
float lamp(vec3 d, vec3 to, vec3 side, vec2 size, float blur)
{
    vec3  up   = cross(to, side);
    float z    = dot(d, to);
    if (z <= 0.0) return 0.0;
    vec2  at   = abs(vec2(dot(d, side), dot(d, up))) / z;
    vec2  edge = vec2(blur) + 0.02;
    vec2  in2  = 1.0 - smoothstep(size - edge, size + edge, at);
    // A bigger blur spreads the same light over more room.
    vec2  dim  = size / (size + 0.5 * edge);
    return in2.x * in2.y * dim.x * dim.y;
}

// The studio. +Y is up and -Z is towards the player.
vec3 studio(vec3 d, float rough)
{
    float blur = 0.05 + rough * 1.1;

    // Dark floor, dim ceiling, and a broad lamp behind the player, which is
    // what the flat cut faces look straight into.
    vec3 c = mix(vec3(0.035, 0.032, 0.030), vec3(0.17, 0.19, 0.22), smoothstep(-0.6, 0.9, d.y));
    c += vec3(0.17) * smoothstep(0.25, 1.0, -d.z);
    c += vec3(1.25, 1.22, 1.16) * lamp(d, normalize(vec3(-0.06, 0.12, -1.0)), vec3(1.0, 0.0, 0.0), vec2(0.46, 0.24), 0.12 + rough * 0.75);

    // Key above left, a tall strip on the right, a cold rim from behind.
    c += vec3(3.60, 3.35, 3.00) * lamp(d, normalize(vec3(-0.55,  0.62, -0.56)), normalize(vec3(0.71, 0.0, -0.70)), vec2(0.42, 0.30), blur);
    c += vec3(1.50, 1.65, 1.90) * lamp(d, normalize(vec3( 0.86,  0.16, -0.48)), normalize(vec3(0.49, 0.0,  0.87)), vec2(0.13, 1.10), blur);
    c += vec3(1.10, 1.30, 1.60) * lamp(d, normalize(vec3(-0.80, -0.05, -0.20)), normalize(vec3(0.24, 0.0, -0.97)), vec2(0.10, 0.90), blur);
    return c;
}

void main()
{
    // Marks run around a turned part and along a milled one, which on every
    // part here is the same thing: across, not up.
    // Short and fine on the big faces: long streaks in brass look like planks.
    vec2 uv     = vec2((vLocal.x + vLocal.z) * 0.16, vLocal.y * 0.42) * (uBody > 0.5 ? vec2(3.0, 1.9) : vec2(1.0));
    vec3 detail = texture2D(tDetail, uv).rgb;
    float scratch = texture2D(tDetail, uv * vec2(3.1, 1.3) + 0.37).b;

    vec3 n = normalize(vNormal);
    n = normalize(uCamRight * n.x + uCamUp * n.y + uCamForward * n.z);
    vec3 v = normalize(vView);
    v = -(uCamRight * v.x + uCamUp * v.y + uCamForward * v.z);   // towards the eye

    n = normalize(n + vec3(0.0, (detail.r - 0.5) * (uBody > 0.5 ? 0.05 : 0.16) * uMetal, 0.0));

    float rough = clamp(uRough + (detail.g - 0.5) * 0.22 + scratch * 0.12, 0.06, 1.0);
    float nv    = clamp(dot(n, v), 0.0, 1.0);
    vec3  f0    = mix(vec3(0.045), uBase, uMetal);
    vec3  f     = f0 + (max(vec3(1.0 - rough), f0) - f0) * pow(1.0 - nv, 5.0);

    // The studio is a room, not a sky: its lamps are nearer to one end of the
    // lock than to the other. Without this a flat face is one flat colour.
    vec3 at  = uCamRight * vView.x + uCamUp * vView.y + uCamForward * (vView.z - uDistance);
    vec3 col = studio(normalize(reflect(-v, n) + at * 0.10), rough) * f;

    // What a rough surface scatters every way. Lacquer is nearly all this.
    vec3 wide = studio(n, 1.0);
    col += wide * uBase * mix(0.85, 0.30, uMetal);
    col *= 1.0 + (scratch - 0.1) * 0.40 * uMetal;

    // Where light cannot get to.
    float open = 1.0;
    if (uBody > 0.5)
    {
        // The chambers and the keyway run back from the cut face. The end faces
        // run back as well but stand in the open.
        float inside = smoothstep(-1.02, -0.90, vLocal.x) * (1.0 - step(1.63, vLocal.y));
        open = mix(1.0, 0.20, smoothstep(0.0, 0.27, vLocal.z) * inside);

        // The pick's shadow on the wall of the keyway behind it: distance to its
        // hook and to its shank, which hangs 0.92 below the tip.
        vec2  q = vLocal.xy - uPick.xy - vec2(0.07, -0.09);
        q = vec2(q.x + q.y * uPick.z, q.y - q.x * uPick.z);
        float hook  = length(vec2(q.x, q.y - clamp(q.y, -0.92, 0.0)));
        float shank = length(vec2(max(q.x, 0.0), q.y + 0.92));
        open *= 1.0 - 0.60 * (1.0 - smoothstep(0.03, 0.20, min(hook, shank))) * smoothstep(0.04, 0.12, vLocal.z);
    }
    else
        open = mix(0.42, 1.0, smoothstep(-0.15, 0.75, dot(n, v)));   // sides face the walls
    col *= open;

    if (uBody > 0.5)
        col += uShear * exp(-abs(vLocal.y - 0.015) * 42.0) * (1.0 - smoothstep(0.0, 0.05, vLocal.z));

    col += uGlow * (0.35 + 0.65 * nv);

    // ACES, fitted (Narkowicz), then sRGB.
    col = clamp((col * (2.51 * col + 0.03)) / (col * (2.43 * col + 0.59) + 0.14), 0.0, 1.0);
    col = pow(col, vec3(1.0 / 2.2));

    // The tools run out of the picture to the left and below: let them go
    // softly instead of being cut off by its edge. The width of the fade goes by
    // the picture's height, so a wider one for a longer lock does not eat into it.
    vec2 frame = gl_FragCoord.xy / uTargetSize;
    float a = smoothstep(0.0, 0.328, gl_FragCoord.x / uTargetSize.y) * smoothstep(0.0, 0.10, frame.y);

    gl_FragColor = vec4(col, a);
}
