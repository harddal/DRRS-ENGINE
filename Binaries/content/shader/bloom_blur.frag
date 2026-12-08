uniform sampler2D tBloom;
uniform vec2      uRcpFrame;
uniform vec2      uDirection; // (1,0) horizontal  (0,1) vertical

varying vec2 vTexCoord;

// Separable Gaussian, sigma = 4 px, radius 12 px, using LINEAR SAMPLING: every
// off-centre tap sits between two texels at the weighted centre of the pair, so
// the hardware bilinear filter (on for the whole post chain, see
// clampPostProcessSampling) reads both texels in one fetch.
//
// The previous version stepped 2 px per tap at exact texel centres, so it read
// only every OTHER texel. A one-pixel specular spike then came out of the
// horizontal + vertical passes as a lattice of dots 2 px apart -- a dither-like
// speckle around small hot highlights. Here every texel in the radius is covered,
// with no gaps.
//
// Offsets/weights: texel pairs (1,2), (3,4) ... (11,12) of a normalised discrete
// Gaussian; offset = weighted mean position of the pair, weight = their sum.

void main()
{
    vec2 d = uDirection * uRcpFrame;

    vec3 result = texture2D(tBloom, vTexCoord).rgb * 0.0999083581;
    result += (texture2D(tBloom, vTexCoord + d *  1.476580).rgb +
               texture2D(tBloom, vTexCoord - d *  1.476580).rgb) * 0.1850033176;
    result += (texture2D(tBloom, vTexCoord + d *  3.445530).rgb +
               texture2D(tBloom, vTexCoord - d *  3.445530).rgb) * 0.1360122676;
    result += (texture2D(tBloom, vTexCoord + d *  5.414899).rgb +
               texture2D(tBloom, vTexCoord - d *  5.414899).rgb) * 0.0781768744;
    result += (texture2D(tBloom, vTexCoord + d *  7.384912).rgb +
               texture2D(tBloom, vTexCoord - d *  7.384912).rgb) * 0.0351278237;
    result += (texture2D(tBloom, vTexCoord + d *  9.355775).rgb +
               texture2D(tBloom, vTexCoord - d *  9.355775).rgb) * 0.0123383268;
    result += (texture2D(tBloom, vTexCoord + d * 11.327668).rgb +
               texture2D(tBloom, vTexCoord - d * 11.327668).rgb) * 0.0033872108;

    gl_FragColor = vec4(result, 1.0);
}
