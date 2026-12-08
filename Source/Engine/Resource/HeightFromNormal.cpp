#include "Engine/Resource/HeightFromNormal.h"

#include <algorithm>
#include <cmath>
#include <complex>
#include <thread>

namespace HeightFromNormal
{
namespace
{
    using cf = std::complex<float>;
    const double kTwoPi = 6.283185307179586;

    // ---- threading ----------------------------------------------------------

    template <typename Fn>
    void parallelFor(int count, Fn&& fn)
    {
        const int hw = static_cast<int>(std::thread::hardware_concurrency());
        const int threads = std::max(1, std::min({ hw, 16, count }));
        if (threads == 1)
        {
            fn(0, count);
            return;
        }
        std::vector<std::thread> pool;
        const int chunk = (count + threads - 1) / threads;
        for (int t = 0; t < threads; t++)
        {
            const int b = t * chunk;
            const int e = std::min(count, b + chunk);
            if (b < e)
                pool.emplace_back([&fn, b, e] { fn(b, e); });
        }
        for (auto& th : pool)
            th.join();
    }

    // ---- radix-2 FFT --------------------------------------------------------

    struct Plan
    {
        int n = 0;
        std::vector<int> rev;
        std::vector<cf>  tw;   // exp(-2 pi i k / n), k < n/2

        explicit Plan(int size) : n(size), rev(size), tw(size / 2)
        {
            int bits = 0;
            while ((1 << bits) < n) bits++;
            for (int i = 0; i < n; i++)
            {
                int r = 0;
                for (int b = 0; b < bits; b++)
                    if (i & (1 << b)) r |= 1 << (bits - 1 - b);
                rev[i] = r;
            }
            for (int k = 0; k < n / 2; k++)
            {
                const double a = -kTwoPi * k / n;   // twiddles in double, stored float
                tw[k] = cf(static_cast<float>(std::cos(a)), static_cast<float>(std::sin(a)));
            }
        }
    };

    void fft1d(cf* a, const Plan& p, bool inverse)
    {
        const int n = p.n;
        for (int i = 0; i < n; i++)
            if (i < p.rev[i])
                std::swap(a[i], a[p.rev[i]]);
        for (int len = 2; len <= n; len <<= 1)
        {
            const int half = len >> 1;
            const int step = n / len;
            for (int i = 0; i < n; i += len)
            {
                for (int j = 0; j < half; j++)
                {
                    const cf w = inverse ? std::conj(p.tw[j * step]) : p.tw[j * step];
                    const cf u = a[i + j];
                    const cf v = a[i + j + half] * w;
                    a[i + j]        = u + v;
                    a[i + j + half] = u - v;
                }
            }
        }
    }

    // In-place 2D FFT of a row-major w x h array.  The inverse is unscaled.
    void fft2d(std::vector<cf>& data, int w, int h, bool inverse)
    {
        const Plan rowPlan(w);
        parallelFor(h, [&](int b, int e)
        {
            for (int r = b; r < e; r++)
                fft1d(&data[static_cast<size_t>(r) * w], rowPlan, inverse);
        });

        const Plan colPlan(h);
        parallelFor(w, [&](int b, int e)
        {
            std::vector<cf> col(h);
            for (int c = b; c < e; c++)
            {
                for (int r = 0; r < h; r++) col[r] = data[static_cast<size_t>(r) * w + c];
                fft1d(col.data(), colPlan, inverse);
                for (int r = 0; r < h; r++) data[static_cast<size_t>(r) * w + c] = col[r];
            }
        });
    }

    // numpy.fft.fftfreq * 2 pi: angular frequency of bin k of n
    inline double angFreq(int k, int n)
    {
        return kTwoPi * ((k < n / 2) ? k : k - n) / static_cast<double>(n);
    }

    // numpy.percentile, linear interpolation
    float percentile(std::vector<float> v, double q)
    {
        if (v.empty()) return 0.0f;
        const double idx = q / 100.0 * static_cast<double>(v.size() - 1);
        const size_t lo  = static_cast<size_t>(std::floor(idx));
        const size_t hi  = std::min(lo + 1, v.size() - 1);
        std::nth_element(v.begin(), v.begin() + lo, v.end());
        const float a = v[lo];
        const float b = (hi == lo) ? a : *std::min_element(v.begin() + lo + 1, v.end());
        return static_cast<float>(a + (b - a) * (idx - lo));
    }
}

Result compute(const uint8_t* rgb, int w, int h, const Options& opt, std::vector<uint8_t>& out)
{
    Result res;
    if (!rgb || !isPowerOfTwo(w) || !isPowerOfTwo(h))
        return res;

    const size_t N = static_cast<size_t>(w) * h;

    // Slopes packed as one complex signal, p + i q, so both real fields
    // transform in a single FFT.  p = dz/dcol, q = dz/drow under the OpenGL
    // convention (green = up = -row); DirectX is q negated.
    std::vector<cf> F(N);
    parallelFor(h, [&](int b, int e)
    {
        for (int r = b; r < e; r++)
            for (int c = 0; c < w; c++)
            {
                const size_t i = static_cast<size_t>(r) * w + c;
                const float nx = rgb[i * 3 + 0] / 255.0f * 2.0f - 1.0f;
                const float ny = rgb[i * 3 + 1] / 255.0f * 2.0f - 1.0f;
                const float nz = std::max(rgb[i * 3 + 2] / 255.0f * 2.0f - 1.0f, 0.1f);  // keep steep texels sane
                F[i] = cf(-nx / nz, ny / nz);
            }
    });
    fft2d(F, w, h, false);

    // Unpack P, Q (Hermitian split) and measure each convention's fit error
    // in the frequency domain — Parseval makes it the same ratio the Python
    // tool measures after two extra inverse FFTs.
    auto unpack = [&](int r, int c, cf& P, cf& Q)
    {
        const size_t k  = static_cast<size_t>(r) * w + c;
        const size_t km = static_cast<size_t>((h - r) % h) * w + (w - c) % w;
        const cf Fk = F[k];
        const cf Fm = std::conj(F[km]);
        P = (Fk + Fm) * 0.5f;
        Q = (Fk - Fm) * cf(0.0f, -0.5f);   // / (2i)
    };

    double energy = 0.0, eGL = 0.0, eDX = 0.0;
    for (int r = 0; r < h; r++)
    {
        const double wy = angFreq(r, h);
        for (int c = 0; c < w; c++)
        {
            cf P, Q;
            unpack(r, c, P, Q);
            const double pq = std::norm(P) + std::norm(Q);
            energy += pq;
            if (r == 0 && c == 0)
            {
                eGL += pq;   // the mean slope has no surface; it is all residual
                eDX += pq;
                continue;
            }
            const double wx = angFreq(c, w);
            const double d  = wx * wx + wy * wy;
            const std::complex<double> Pd(P), Qd(Q), iwx(0.0, wx), iwy(0.0, wy);
            for (int s = 0; s < 2; s++)
            {
                const std::complex<double> Qs = (s == 0) ? Qd : -Qd;
                const std::complex<double> Z  = (-iwx * Pd - iwy * Qs) / d;
                const double e = std::norm(iwx * Z - Pd) + std::norm(iwy * Z - Qs);
                (s == 0 ? eGL : eDX) += e;
            }
        }
    }
    res.errGL = static_cast<float>(std::sqrt(eGL / std::max(energy, 1e-30)));
    res.errDX = static_cast<float>(std::sqrt(eDX / std::max(energy, 1e-30)));

    if (opt.convention == CONV_GL)      res.directX = false;
    else if (opt.convention == CONV_DX) res.directX = true;
    else
    {
        res.directX = res.errDX < res.errGL;
        const float best = std::min(res.errGL, res.errDX);
        const float other = std::max(res.errGL, res.errDX);
        res.sure = other > best * 1.15f;
    }

    // Height spectrum for the chosen convention, high-passed and softened.
    const double sign      = res.directX ? -1.0 : 1.0;
    const double detailPx  = opt.detailFraction * w;
    const double hpSigma   = detailPx / kTwoPi;
    const double softSigma = opt.softenPx * w / 2048.0;
    std::vector<cf> Z(N);
    parallelFor(h, [&](int b, int e)
    {
        for (int r = b; r < e; r++)
        {
            const double wy = angFreq(r, h);
            for (int c = 0; c < w; c++)
            {
                const size_t k = static_cast<size_t>(r) * w + c;
                if (k == 0) { Z[k] = cf(0.0f, 0.0f); continue; }
                cf P, Q;
                unpack(r, c, P, Q);
                const double wx = angFreq(c, w);
                const double d  = wx * wx + wy * wy;
                std::complex<double> z = (std::complex<double>(0.0, -wx) * std::complex<double>(P) +
                                          std::complex<double>(0.0, -wy) * (sign * std::complex<double>(Q))) / d;
                if (detailPx > 0.0)
                    z *= 1.0 - std::exp(-0.5 * d * hpSigma * hpSigma);
                if (softSigma > 0.0)
                    z *= std::exp(-0.5 * d * softSigma * softSigma);
                Z[k] = cf(z);
            }
        }
    });
    F.clear();
    F.shrink_to_fit();

    fft2d(Z, w, h, true);

    std::vector<float> height(N);
    const float invN = 1.0f / static_cast<float>(N);
    for (size_t i = 0; i < N; i++)
        height[i] = Z[i].real() * invN;
    Z.clear();
    Z.shrink_to_fit();

    // Robust 0..1 range: clip the extreme 0.5% at each end
    const float lo = percentile(height, 0.5);
    const float hi = percentile(height, 99.5);
    const float scale = 1.0f / std::max(hi - lo, 1e-9f);

    out.resize(N);
    for (size_t i = 0; i < N; i++)
    {
        float v = std::min(std::max((height[i] - lo) * scale, 0.0f), 1.0f);
        if (opt.gamma != 1.0f)
            v = std::pow(v, opt.gamma);
        out[i] = static_cast<uint8_t>(v * 255.0f + 0.5f);
    }

    res.ok = true;
    return res;
}

} // namespace HeightFromNormal
