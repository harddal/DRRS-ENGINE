#pragma once

// HeightFromNormal — parallax height field from a tangent-space normal map.
//
// Frankot-Chellappa integration: the slopes the normal map encodes are turned
// into the least-squares surface whose gradient best matches them, solved in
// the Fourier domain.  The FFT treats the image as periodic, which is exactly
// right for tiling textures.  C++ port of Tools/normal_to_height.py (kept as
// the offline / reference version; the two should agree to within a level).
//
// Green convention: with the WRONG Y convention the slopes are not the
// gradient of any surface and the fit error is much larger, so both are tried
// and the better fit wins (Result::directX).
//
// Pure computation — no Irrlicht, no file IO, safe to run on a worker thread.

#include <cstdint>
#include <vector>

namespace HeightFromNormal
{
    enum Convention { CONV_AUTO = 0, CONV_GL = 1, CONV_DX = 2 };

    struct Options
    {
        // Gaussian blur of the height, sigma in pixels at 2048 wide (scaled
        // with the image).  Bevels razor-sharp edges (mortar joints) that
        // parallax occlusion mapping otherwise renders as stacked slices.
        float softenPx = 3.0f;

        // High-pass: undulations wider than (detailFraction * width) pixels
        // are dropped so the relief goes into local detail rather than one
        // slow bulge.  0 = off.
        float detailFraction = 0.25f;

        int   convention = CONV_AUTO;
        float gamma      = 1.0f;   // < 1 lifts mid-tones
    };

    struct Result
    {
        bool  ok      = false;
        bool  directX = false;   // convention used (detected or forced)
        bool  sure    = true;    // auto-detect: the losing fit was >15% worse
        float errGL   = 0.0f;    // relative fit errors (lower = better)
        float errDX   = 0.0f;
    };

    inline bool isPowerOfTwo(int v) { return v > 0 && (v & (v - 1)) == 0; }

    // rgb: width*height*3 bytes, row-major, top row first.  Both dimensions
    // must be powers of two (callers resample other sizes).  heightOut gets
    // width*height bytes, 255 = high.
    Result compute(const uint8_t* rgb, int width, int height, const Options& opt,
                   std::vector<uint8_t>& heightOut);
}
