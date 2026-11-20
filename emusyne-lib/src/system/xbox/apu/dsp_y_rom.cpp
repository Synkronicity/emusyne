#include "component/cpu/dsp56300/dsp56300.h"
#include <algorithm>
#include <cmath>
#include <complex>
#include <numbers>
#include <span>
#include <vector>

// The EP's on-chip Y data ROM, Y:800-FFF. DirectSound's Dolby Digital (AC-3) encoder overlays
// read their constant tables from it. Every table is from the ATSC A/52 standard, tables cited
// by their A/52:2018 numbers, or from a closed form. Words are 24 bits; fractional values are
// Q23: two's complement, value * 2^23 rounded to nearest, ties up, saturated at 7FFFFFh. The
// console's word at Y:91D, the KBD window, is one LSB below the correctly rounded value.

namespace XBOX::APU::DSP {
namespace {
using cplx = std::complex<f64>;
constexpr f64 kPi = std::numbers::pi;

u32 q23(f64 x) {
    f64 v = std::floor(x * 8388608.0 + 0.5);
    v = std::clamp(v, -8388608.0, 8388607.0);
    return static_cast<u32>(static_cast<i32>(v)) & 0xFFFFFFu;
}

constexpr u32 i24(i32 v) { return static_cast<u32>(v) & 0xFFFFFFu; }

f64 ellip_k(f64 m) {
    f64 a = 1.0, b = std::sqrt(1.0 - m);
    for (i32 i = 0; i < 64; ++i) {
        f64 an = 0.5 * (a + b);
        f64 bn = std::sqrt(a * b);
        a = an;
        b = bn;
        if (std::fabs(a - b) < 1e-17 * a) break;
    }
    return kPi / (2.0 * a);
}

struct Jacobi {
    f64 sn, cn, dn;
};

Jacobi ellip_j(f64 u, f64 m) {
    if (m < 1e-12) return {std::sin(u), std::cos(u), 1.0};
    f64 a[72], c[72];
    f64 b = std::sqrt(1.0 - m);
    a[0] = 1.0;
    c[0] = std::sqrt(m);
    i32 n = 0;
    while (std::fabs(c[n]) > 1e-17 && n < 70) {
        f64 an = 0.5 * (a[n] + b);
        f64 cn = 0.5 * (a[n] - b);
        b = std::sqrt(a[n] * b);
        ++n;
        a[n] = an;
        c[n] = cn;
    }
    f64 phi = std::ldexp(a[n] * u, n);
    for (i32 i = n; i > 0; --i) phi = 0.5 * (std::asin(c[i] * std::sin(phi) / a[i]) + phi);
    f64 s = std::sin(phi);
    return {s, std::cos(phi), std::sqrt(1.0 - m * s * s)};
}

// The classic elliptic prototype recipe solves its two transcendental equations with exactly
// this search, tolerance 1e-4, and the ROM's elliptic filters carry its result.
template<class F>
f64 nelder_mead_1d(F &&f, f64 x0, f64 tol = 1e-4, i32 max_iter = 250) {
    f64 x[2] = {x0, x0 != 0.0 ? 1.05 * x0 : 0.00025};
    f64 fx[2] = {f(x[0]), f(x[1])};
    i32 calls = 2;
    auto order = [&] {
        if (fx[1] < fx[0]) {
            std::swap(x[0], x[1]);
            std::swap(fx[0], fx[1]);
        }
    };
    order();
    for (i32 it = 1; it < max_iter && calls < max_iter; ++it) {
        if (std::fabs(x[1] - x[0]) <= tol && std::fabs(fx[0] - fx[1]) <= tol) break;
        const f64 xbar = x[0];
        const f64 xr = 2.0 * xbar - x[1];
        const f64 fr = f(xr);
        ++calls;
        if (fr < fx[0]) {
            const f64 xe = 3.0 * xbar - 2.0 * x[1];
            const f64 fe = f(xe);
            ++calls;
            if (fe < fr) {
                x[1] = xe;
                fx[1] = fe;
            } else {
                x[1] = xr;
                fx[1] = fr;
            }
        } else if (fr < fx[1]) {
            const f64 xc = 1.5 * xbar - 0.5 * x[1];
            const f64 fc = f(xc);
            ++calls;
            if (fc <= fr) {
                x[1] = xc;
                fx[1] = fc;
            } else {
                x[1] = x[0] + 0.5 * (x[1] - x[0]);
                fx[1] = f(x[1]);
                ++calls;
            }
        } else {
            const f64 xcc = 0.5 * xbar + 0.5 * x[1];
            const f64 fcc = f(xcc);
            ++calls;
            if (fcc < fx[1]) {
                x[1] = xcc;
                fx[1] = fcc;
            } else {
                x[1] = x[0] + 0.5 * (x[1] - x[0]);
                fx[1] = f(x[1]);
                ++calls;
            }
        }
        order();
    }
    return x[0];
}

struct Zpk {
    std::vector<cplx> z;
    std::vector<cplx> p;
    f64 k;
};

Zpk elliptic_prototype(i32 n, f64 rp, f64 rs) {
    const f64 eps = std::sqrt(std::pow(10.0, 0.1 * rp) - 1.0);
    const f64 k1 = eps / std::sqrt(std::pow(10.0, 0.1 * rs) - 1.0);
    const f64 k1p = std::sqrt(1.0 - k1 * k1);
    const f64 K1 = ellip_k(k1 * k1);
    const f64 K1p = ellip_k(k1p * k1p);
    const f64 krat = n * K1 / K1p;
    constexpr f64 kEps = 2.220446049250313e-16;
    auto kratio = [&](f64 m) {
        m = std::clamp(m, 0.0, 1.0);
        if (m > kEps && m + kEps < 1.0) return std::fabs(ellip_k(m) / ellip_k(1.0 - m) - krat);
        if (m > kEps) return krat;
        return 1e20;
    };
    const f64 m = nelder_mead_1d(kratio, 0.5);
    const f64 capk = ellip_k(m);
    auto vratio = [&](f64 u) {
        Jacobi j = ellip_j(u, k1p * k1p);
        return std::fabs(1.0 / eps - j.sn / j.cn);
    };
    const f64 r = nelder_mead_1d(vratio, ellip_k(1.0 - m));
    const f64 v0 = capk * r / (n * K1);
    const Jacobi jv = ellip_j(v0, 1.0 - m);
    Zpk out;
    cplx prod_p = 1.0, prod_z = 1.0;
    for (i32 j = 1; j < n; j += 2) {
        const Jacobi js = ellip_j(j * capk / n, m);
        const f64 zim = 1.0 / (std::sqrt(m) * js.sn);
        out.z.push_back(cplx(0.0, zim));
        const cplx p = -cplx(js.cn * js.dn * jv.sn * jv.cn, js.sn * jv.dn) /
                       (1.0 - (js.dn * jv.sn) * (js.dn * jv.sn));
        out.p.push_back(std::conj(p));
        prod_p *= std::norm(p);
        prod_z *= zim * zim;
    }
    out.k = (prod_p / prod_z).real() / std::sqrt(1.0 + eps * eps);
    return out;
}

Zpk cheby2_prototype(i32 n, f64 rs) {
    const f64 delta = 1.0 / std::sqrt(std::pow(10.0, 0.1 * rs) - 1.0);
    const f64 mu = std::asinh(1.0 / delta) / n;
    Zpk out;
    f64 prod_p = 1.0, prod_z = 1.0;
    for (i32 k = 1; k <= n / 2; ++k) {
        const f64 th = (2 * k - 1) * kPi / (2 * n);
        const cplx z(0.0, 1.0 / std::cos(th));
        const cplx p = 1.0 / cplx(-std::sinh(mu) * std::sin(th), std::cosh(mu) * std::cos(th));
        out.z.push_back(z);
        out.p.push_back(p);
        prod_p *= std::norm(p);
        prod_z *= std::norm(z);
    }
    out.k = prod_p / prod_z;
    return out;
}

struct Biquad {
    f64 b0, b1, b2, a1, a2;
};

cplx bilinear(cplx s) { return (1.0 + s) / (1.0 - s); }

f64 section_mag(const Biquad &q, f64 w) {
    const cplx z1 = std::polar(1.0, -w);
    const cplx z2 = z1 * z1;
    return std::abs((q.b0 + q.b1 * z1 + q.b2 * z2) / (1.0 + q.a1 * z1 + q.a2 * z2));
}

f64 cascade_peak(std::span<const Biquad> qs) {
    auto mag = [&](f64 w) {
        f64 h = 1.0;
        for (const Biquad &q : qs) h *= section_mag(q, w);
        return h;
    };
    constexpr i32 kGrid = 20000;
    i32 best = 0;
    f64 bestv = -1.0;
    for (i32 i = 0; i <= kGrid; ++i) {
        const f64 v = mag(kPi * i / kGrid);
        if (v > bestv) {
            bestv = v;
            best = i;
        }
    }
    f64 a = kPi * std::max(best - 1, 0) / kGrid, b = kPi * std::min(best + 1, kGrid) / kGrid;
    const f64 g = (std::sqrt(5.0) - 1.0) / 2.0;
    f64 c = b - g * (b - a), d = a + g * (b - a);
    for (i32 i = 0; i < 200; ++i) {
        if (mag(c) > mag(d))
            b = d;
        else
            a = c;
        c = b - g * (b - a);
        d = a + g * (b - a);
    }
    return std::max(bestv, mag(0.5 * (a + b)));
}

void emit(std::span<u32> out, std::size_t &at, const Biquad &q) {
    // Stored order a1/2, a2, b0, b1/2, b2 (the DSP's 2x MAC restores a1, b1).
    out[at++] = q23(0.5 * q.a1);
    out[at++] = q23(q.a2);
    out[at++] = q23(q.b0);
    out[at++] = q23(0.5 * q.b1);
    out[at++] = q23(q.b2);
}

Biquad raw_section(cplx zd, cplx pd) {
    return {1.0, -2.0 * zd.real(), std::norm(zd), -2.0 * pd.real(), std::norm(pd)};
}

constexpr f64 kFs = 48000.0;

// Y:814-89A: nine 6th-order elliptic lowpasses (0.1 dB ripple, 30 dB
// stopband), passband edges (147 + 12 i) * fs/512 = 13781.25 + 1125 i Hz at
// 48 kHz (the bandwidth filters ahead of the MDCT; -3 dB at 14.0 .. 22.8 kHz).
// Bilinear transform prewarped at the edge. Sections ordered by pole radius
// (farthest from the unit circle first); each section's numerator is scaled
// so the cascade up to it peaks at exactly 1 (infinity-norm scaling); the last
// section takes the remaining gain (the elliptic's own 0 dB passband peak).
// bw_zero_of[f][s] names the stopband-zero pair (in ascending frequency) that
// section s of filter f uses; the ROM's pole/zero pairing is not the nearest-
// neighbour one, so it is recorded here.
constexpr i32 bw_zero_of[9][3] = {
    {2, 0, 1}, {1, 2, 0}, {1, 2, 0}, {0, 2, 1}, {0, 2, 1},
    {1, 2, 0}, {0, 2, 1}, {1, 2, 0}, {1, 2, 0},
};

void bandwidth_filters(std::span<u32> rom, std::size_t &at) {
    const Zpk proto = elliptic_prototype(6, 0.1, 30.0);
    for (i32 f = 0; f < 9; ++f) {
        const f64 om = std::tan(kPi * (147 + 12 * f) / 512.0);
        std::vector<cplx> pd, zd;
        f64 kd = proto.k;
        for (cplx p : proto.p) {
            const cplx s = p * om;
            pd.push_back(bilinear(s));
            kd /= std::norm(1.0 - s);
        }
        for (cplx z : proto.z) {
            const cplx s = z * om;
            zd.push_back(bilinear(s));
            kd *= std::norm(1.0 - s);
        }
        std::sort(pd.begin(), pd.end(), [](cplx a, cplx b) { return std::abs(a) < std::abs(b); });
        std::sort(zd.begin(), zd.end(), [](cplx a, cplx b) { return std::arg(a) < std::arg(b); });
        std::vector<Biquad> secs;
        f64 remaining = kd;
        for (i32 s = 0; s < 3; ++s) {
            Biquad q = raw_section(zd[bw_zero_of[f][s]], pd[s]);
            if (s < 2) {
                secs.push_back(q);
                const f64 scale = 1.0 / cascade_peak(secs);
                secs.back().b0 *= scale;
                secs.back().b1 *= scale;
                secs.back().b2 *= scale;
                remaining /= scale;
            } else {
                q.b0 *= remaining;
                q.b1 *= remaining;
                q.b2 *= remaining;
                secs.push_back(q);
            }
        }
        for (const Biquad &q : secs) emit(rom, at, q);
    }
}

// Y:800-813: the LFE lowpass, A/52 8.2.1.3: "a typical encoder would filter the lfe channel
// with an 8th order elliptic filter with a cutoff frequency of 120 Hz". Passband edge 120 Hz,
// stopband edge 200 Hz, both prewarped, passband ripple 0.10372 dB; the stopband, about
// 96.19 dB, follows from the degree equation. Unlike the bandwidth filters this one is an exact
// elliptic. Its coefficients a1, a2, b0, b1, b2 were tabulated to 6 decimals before conversion
// to Q23.
constexpr i32 lfe_pole_of[4] = {0, 2, 1, 3}; // poles by ascending radius
constexpr i32 lfe_zero_of[4] = {0, 1, 3, 2}; // zero pairs by ascending frequency

f64 round6(f64 x) { return std::floor(x * 1e6 + 0.5) / 1e6; }

f64 carlson_rf(f64 x, f64 y, f64 z) {
    for (i32 i = 0; i < 200; ++i) {
        const f64 lam = std::sqrt(x * y) + std::sqrt(y * z) + std::sqrt(z * x);
        x = 0.25 * (x + lam);
        y = 0.25 * (y + lam);
        z = 0.25 * (z + lam);
        const f64 mu = (x + y + z) / 3.0;
        if (std::max({std::fabs(x - mu), std::fabs(y - mu), std::fabs(z - mu)}) < 1e-12 * mu) break;
    }
    const f64 mu = (x + y + z) / 3.0;
    const f64 X = 1.0 - x / mu, Y = 1.0 - y / mu, Z = -(X + Y);
    const f64 e2 = X * Y - Z * Z, e3 = X * Y * Z;
    return (1.0 - e2 / 10.0 + e3 / 14.0 + e2 * e2 / 24.0 - 3.0 * e2 * e3 / 44.0) / std::sqrt(mu);
}

f64 ellip_f(f64 phi, f64 m) {
    const f64 s = std::sin(phi), c = std::cos(phi);
    return s * carlson_rf(c * c, 1.0 - m * s * s, 1.0);
}

Zpk elliptic_prototype_exact(i32 n, f64 m, f64 rp) {
    const f64 eps = std::sqrt(std::pow(10.0, 0.1 * rp) - 1.0);
    const f64 q = std::exp(-kPi * ellip_k(1.0 - m) / ellip_k(m));
    const f64 q1 = std::pow(q, n);
    f64 t2 = 0.0, t3 = 0.5;
    for (i32 k = 0; k < 40; ++k) t2 += std::pow(q1, k * (k + 1));
    for (i32 k = 1; k < 40; ++k) t3 += std::pow(q1, k * k);
    const f64 m1 = std::pow(std::sqrt(std::sqrt(q1)) * t2 / t3, 4);
    const f64 capk = ellip_k(m);
    const f64 r = ellip_f(std::atan(1.0 / eps), 1.0 - m1);
    const f64 v0 = capk * r / (n * ellip_k(m1));
    const Jacobi jv = ellip_j(v0, 1.0 - m);
    Zpk out;
    for (i32 j = 1; j < n; j += 2) {
        const Jacobi js = ellip_j(j * capk / n, m);
        out.z.push_back(cplx(0.0, 1.0 / (std::sqrt(m) * js.sn)));
        const cplx p = -cplx(js.cn * js.dn * jv.sn * jv.cn, js.sn * jv.dn) /
                       (1.0 - (js.dn * jv.sn) * (js.dn * jv.sn));
        out.p.push_back(std::conj(p));
    }
    out.k = 1.0 / std::sqrt(1.0 + eps * eps);
    return out;
}

void lfe_filter(std::span<u32> rom, std::size_t &at) {
    const f64 op = std::tan(kPi * 120.0 / kFs);
    const f64 os = std::tan(kPi * 200.0 / kFs);
    const Zpk proto = elliptic_prototype_exact(8, (op / os) * (op / os), 0.10372);
    std::vector<cplx> pd, zd;
    for (cplx p : proto.p) pd.push_back(bilinear(p * op));
    for (cplx z : proto.z) zd.push_back(bilinear(z * op));
    std::sort(pd.begin(), pd.end(), [](cplx a, cplx b) { return std::abs(a) < std::abs(b); });
    std::sort(zd.begin(), zd.end(), [](cplx a, cplx b) { return std::arg(a) < std::arg(b); });
    for (i32 s = 0; s < 4; ++s) {
        Biquad q = raw_section(zd[lfe_zero_of[s]], pd[lfe_pole_of[s]]);
        const f64 g = (1.0 + q.a1 + q.a2) / (q.b0 + q.b1 + q.b2);
        q = {round6(g * q.b0), round6(g * q.b1), round6(g * q.b2), round6(q.a1), round6(q.a2)};
        emit(rom, at, q);
    }
}

// Y:8A2-8AB: the transient detector's highpass, A/52 8.2.2 step 1, "cascaded biquad ... IIR
// filter with a cutoff of 8 kHz": 4th-order Chebyshev type II, monotonic passband, -0.67 dB at
// 8 kHz, -3 dB at 6.65 kHz, stopband edge 2 kHz prewarped, stopband 61.16 dB. Section 1 holds
// the lower-Q pole pair with the 769 Hz zero pair, section 2 the other; each section has gain
// 1/sqrt(2) at Nyquist, so the filter's passband gain is 1/2.
void transient_highpass(std::span<u32> rom, std::size_t &at) {
    const Zpk proto = cheby2_prototype(4, 61.16);
    const f64 om = std::tan(kPi * 2000.0 / kFs);
    for (i32 s = 0; s < 2; ++s) {
        const i32 k = 1 - s;
        const cplx p = bilinear(om / proto.p[k]);
        const cplx z = bilinear(std::conj(om / proto.z[k]));
        Biquad q = raw_section(z, p.imag() < 0 ? std::conj(p) : p);
        const f64 g = std::sqrt(0.5) * (1.0 - q.a1 + q.a2) / (q.b0 - q.b1 + q.b2);
        q.b0 *= g;
        q.b1 *= g;
        q.b2 *= g;
        emit(rom, at, q);
    }
}

// Kaiser-Bessel-derived window, A/52 Table 7.33 (alpha 5, N 512) at full
// precision: w[n] = sqrt(sum_{j<=n} W[j] / sum_{j<=N/2} W[j]), n < N/2, where
// W[j] = I0(pi alpha sqrt(1 - (4j/N - 1)^2)) is a Kaiser window of N/2 + 1.
f64 bessel_i0(f64 x) {
    f64 sum = 0.0, term = 1.0;
    const f64 h = 0.25 * x * x;
    for (i32 k = 1; k < 500; ++k) {
        sum += term;
        term *= h / (static_cast<f64>(k) * k);
        if (term < 1e-17 * sum) break;
    }
    return sum;
}

void kbd_window(std::span<u32> rom, std::size_t &at) {
    constexpr i32 N = 512;
    constexpr f64 alpha = 5.0;
    f64 w[N / 2 + 1];
    f64 total = 0.0;
    for (i32 j = 0; j <= N / 2; ++j) {
        const f64 t = 4.0 * j / N - 1.0;
        w[j] = bessel_i0(kPi * alpha * std::sqrt(1.0 - t * t));
        total += w[j];
    }
    f64 acc = 0.0;
    for (i32 n = 0; n < N / 2; ++n) {
        acc += w[n];
        rom[at++] = q23(std::sqrt(acc / total));
    }
}

// MDCT pre/post twiddles: 128 (-cos) then 128 (-sin) of 2 pi (8n+1)/(8N),
// N = 512 (long block); 64 + 64 for N = 256 (short block). (A/52 7.9.4.1
// step 1: xcos1/xsin1 = -cos/-sin(2 pi (8k+1)/(8N)).)
void mdct_twiddles(std::span<u32> rom, std::size_t &at, i32 N) {
    const i32 n4 = N / 4;
    for (i32 k = 0; k < n4; ++k) rom[at++] = q23(-std::cos(2.0 * kPi * (8 * k + 1) / (8.0 * N)));
    for (i32 k = 0; k < n4; ++k) rom[at++] = q23(-std::sin(2.0 * kPi * (8 * k + 1) / (8.0 * N)));
}

// Log-addition table, A/52 Table 7.14: latab[i] =
// trunc(10 log10(1 + 10^(-i * 0.09375 / 10)) * 128/6) (PSD units of 6 dB/128,
// address = |difference| / 2). 210 entries (the rest are 0).
void latab(std::span<u32> rom, std::size_t &at) {
    for (i32 i = 0; i < 210; ++i) {
        const f64 db = 10.0 * std::log10(1.0 + std::pow(10.0, -0.09375 * i / 10.0));
        rom[at++] = i24(static_cast<i32>(db * 128.0 / 6.0));
    }
}

void put(std::span<u32> rom, std::size_t &at, std::initializer_list<i32> v) {
    for (i32 x : v) rom[at++] = i24(x);
}

// CRC-16, generator x^16 + x^15 + x^2 + 1 (A/52 7.10.1), MSB-first byte table.
constexpr u32 crc_poly = 0x8005;

u32 crc_byte(u32 n) {
    u32 c = n << 8;
    for (i32 i = 0; i < 8; ++i) c = (c & 0x8000) ? ((c << 1) ^ crc_poly) : (c << 1);
    return c & 0xFFFF;
}

u32 gf_mulmod(u32 a, u32 b) {
    u32 r = 0;
    for (i32 i = 15; i >= 0; --i) {
        r = (r & 0x8000) ? (((r << 1) ^ crc_poly) & 0xFFFF) : ((r << 1) & 0xFFFF);
        if ((b >> i) & 1) r ^= a;
    }
    return r;
}

std::array<u32, 0x800> make_y_rom() {
    std::array<u32, 0x800> rom{};
    std::span<u32> r(rom);
    std::size_t at = 0;

    // Y:800-813  LFE lowpass, 4 biquads.
    lfe_filter(r, at);
    // Y:814-89A  nine bandwidth lowpasses, 3 biquads each.
    bandwidth_filters(r, at);
    // Y:89B-8A1  seven constants 0.1456 + 0.08303 m (m = 6,4,2,0,5,3,1),
    // each rounded to 4 decimals before Q23.
    for (i32 m : {6, 4, 2, 0, 5, 3, 1}) {
        const i32 e5 = 14560 + 8303 * m;
        r[at++] = q23(((e5 + 5) / 10) / 1e4);
    }
    // Y:8A2-8AB  transient detector highpass, 2 biquads.
    transient_highpass(r, at);
    // Y:8AC-8AE  transient thresholds T[1..3] = 0.1, 0.075, 0.05 (A/52 8.2.2
    // step 4).
    for (f64 t : {0.1, 0.075, 0.05}) r[at++] = q23(t);
    // Y:8AF-8B1  0.4, 0.25, 0.15 (a second threshold set).
    for (f64 t : {0.4, 0.25, 0.15}) r[at++] = q23(t);
    // Y:8B2-9B1  KBD window, first half.
    kbd_window(r, at);
    // Y:9B2-AB1  N = 512 MDCT twiddles; Y:AB2-B31  N = 256.
    mdct_twiddles(r, at, 512);
    mdct_twiddles(r, at, 256);
    // Y:B32-C03  latab[0..209].
    latab(r, at);
    // Y:C04-C1B  A/52 Tables 7.7 fastdec, 7.6 slowdec, 7.11 fastgain,
    // 7.8 slowgain, 7.9 dbpbtab.
    put(r, at, {0x3f, 0x53, 0x67, 0x7b});
    put(r, at, {0x0f, 0x11, 0x13, 0x15});
    for (i32 i = 1; i <= 8; ++i) r[at++] = i24(0x80 * i);
    put(r, at, {0x540, 0x4d8, 0x478, 0x410});
    put(r, at, {0x000, 0x700, 0x900, 0xb00});
    // Y:C1C-CB1  hearing threshold hth[fscod][band], A/52 Table 7.15
    // (fscod 0 = 48 kHz, 1 = 44.1 kHz, 2 = 32 kHz).
    put(r, at, {0x04d0, 0x04d0, 0x0440, 0x0400, 0x03e0, 0x03c0, 0x03b0, 0x03b0, 0x03a0, 0x03a0,
                0x03a0, 0x03a0, 0x03a0, 0x0390, 0x0390, 0x0390, 0x0380, 0x0380, 0x0370, 0x0370,
                0x0360, 0x0360, 0x0350, 0x0350, 0x0340, 0x0340, 0x0330, 0x0320, 0x0310, 0x0300,
                0x02f0, 0x02f0, 0x02f0, 0x02f0, 0x0300, 0x0310, 0x0340, 0x0390, 0x03e0, 0x0420,
                0x0460, 0x0490, 0x04a0, 0x0460, 0x0440, 0x0440, 0x0520, 0x0800, 0x0840, 0x0840});
    put(r, at, {0x04f0, 0x04f0, 0x0460, 0x0410, 0x03e0, 0x03d0, 0x03c0, 0x03b0, 0x03b0, 0x03a0,
                0x03a0, 0x03a0, 0x03a0, 0x03a0, 0x0390, 0x0390, 0x0390, 0x0380, 0x0380, 0x0380,
                0x0370, 0x0370, 0x0360, 0x0360, 0x0350, 0x0350, 0x0340, 0x0340, 0x0320, 0x0310,
                0x0300, 0x02f0, 0x02f0, 0x02f0, 0x02f0, 0x0300, 0x0320, 0x0350, 0x0390, 0x03e0,
                0x0420, 0x0450, 0x04a0, 0x0490, 0x0460, 0x0440, 0x0480, 0x0630, 0x0840, 0x0840});
    put(r, at, {0x0580, 0x0580, 0x04b0, 0x0450, 0x0420, 0x03f0, 0x03e0, 0x03d0, 0x03c0, 0x03b0,
                0x03b0, 0x03b0, 0x03a0, 0x03a0, 0x03a0, 0x03a0, 0x03a0, 0x03a0, 0x03a0, 0x03a0,
                0x0390, 0x0390, 0x0390, 0x0390, 0x0380, 0x0380, 0x0380, 0x0370, 0x0360, 0x0350,
                0x0340, 0x0330, 0x0320, 0x0310, 0x0300, 0x02f0, 0x02f0, 0x02f0, 0x0300, 0x0310,
                0x0330, 0x0350, 0x03c0, 0x0410, 0x0470, 0x04a0, 0x0460, 0x0440, 0x0450, 0x04e0});
    // Y:CB2-CB9  floortab, A/52 Table 7.10 (0xf800 is -2048, sign-extended).
    put(r, at, {0x2f0, 0x2b0, 0x270, 0x230, 0x1f0, 0x170, 0x0f0, -0x800});
    // Y:CBA-CF9  baptab, A/52 Table 7.16.
    put(r, at, {0, 1, 1, 1, 1, 1, 2, 2, 3, 3, 3, 4, 4, 5, 5, 6,
                6, 6, 6, 7, 7, 7, 7, 8, 8, 8, 8, 9, 9, 9, 9, 10,
                10, 10, 10, 11, 11, 11, 11, 12, 12, 12, 12, 13, 13, 13, 13, 14,
                14, 14, 14, 14, 14, 14, 14, 15, 15, 15, 15, 15, 15, 15, 15, 15});
    // Y:CFA-D09  bits per mantissa (per group for bap 1, 2, 4) by bap,
    // A/52 Table 7.17.
    put(r, at, {0, 5, 7, 3, 7, 4, 5, 6, 7, 8, 9, 10, 11, 12, 14, 16});
    // Y:D0A-D11  mantissa group multipliers (A/52 7.3.5 grouping:
    // 9 m1 + 3 m2 + m3, 25 m1 + 5 m2 + m3, 11 m1 + m2).
    put(r, at, {9, 3, 1, 25, 5, 1, 11, 1});
    // Y:D12-E11  CRC-16 byte table.
    for (u32 n = 0; n < 256; ++n) r[at++] = crc_byte(n);
    // Y:E12-F11  backward CRC step table T[n] = n(x) x^-8 mod P (runs the
    // CRC backwards a byte at a time). x^-1 = x^15 + x^14 + x (from
    // x (x^15 + x^14 + x) = P + 1), x^-8 = (x^-1)^8.
    {
        u32 xinv8 = 1;
        for (i32 i = 0; i < 8; ++i) xinv8 = gf_mulmod(xinv8, 0xC002);
        for (u32 n = 0; n < 256; ++n) r[at++] = gf_mulmod(n, xinv8);
    }
    // Y:F12-F15  exponent-strategy group sizes (reuse, D15, D25, D45;
    // A/52 7.1.3).
    put(r, at, {0, 1, 2, 4});
    // Y:F16-F19  per strategy: 0, then -1/grpsize in Q23.
    r[at++] = 0;
    for (i32 g : {1, 2, 4}) r[at++] = q23(-1.0 / g);
    // Y:F1A-F4B  band end edges bndtab[k] + bndsz[k], k = 0..49 (A/52 Table
    // 7.12): width 1 up to bin 28, then 3 (to 49), 6 (to 85), 12 (to 133),
    // 24 (to 253).
    {
        i32 edge = 0;
        for (i32 k = 0; k < 50; ++k) {
            edge += k < 28 ? 1 : k < 35 ? 3 : k < 41                ? 6 : k < 45                ? 12 : 24;
            r[at++] = i24(edge);
        }
    }
    // Y:F4C-F51  syncframe size in 16-bit words at 640 kbps (frmsizecod 36,
    // 37) for fscod 0, 1, 2 (A/52 Table 5.18): 640000 * 1536 / fs / 16,
    // 44.1 kHz rounded down for the even code and up for the odd one.
    for (i32 fs : {48000, 44100, 32000}) {
        const i64 num = 640000LL * 1536 / 16;
        const i32 words = static_cast<i32>(num / fs);
        r[at++] = i24(words);
        r[at++] = i24(words + (num % fs ? 1 : 0));
    }
    // Y:F52-F91  FFT-128 twiddles (-cos, +sin)(2 pi k/128), k = bitrev5(i).
    for (i32 i = 0; i < 32; ++i) {
        i32 k = 0;
        for (i32 b = 0; b < 5; ++b) k |= ((i >> b) & 1) << (4 - b);
        r[at++] = q23(-std::cos(2.0 * kPi * k / 128.0));
        r[at++] = q23(std::sin(2.0 * kPi * k / 128.0));
    }
    // Y:F92-FC1  per-acmod channel slot lists (A/52 Table 5.8 channel
    // order mapped to slots L=0 C=1 R=2 Ls=3 Rs=4, a single surround to Ls,
    // dual mono to L/R), then the LFE slot 5, padded with -1 to 6 words.
    {
        constexpr i32 kOrder[8][5] = {
            {0, 2, -1, -1, -1}, {1, -1, -1, -1, -1}, {0, 2, -1, -1, -1}, {0, 1, 2, -1, -1},
            {0, 2, 3, -1, -1},  {0, 1, 2, 3, -1},    {0, 2, 3, 4, -1},   {0, 1, 2, 3, 4},
        };
        for (const auto &row : kOrder) {
            i32 n = 0;
            for (i32 s : row)
                if (s >= 0) r[at++] = i24(s), ++n;
            r[at++] = i24(5);
            for (++n; n < 6; ++n) r[at++] = i24(-1);
        }
    }
    // Y:FC2-FC9  nfchans per acmod (A/52 Table 5.8).
    put(r, at, {2, 1, 2, 3, 3, 4, 4, 5});
    // Y:FCA-FFF  zero.
    while (at < rom.size()) r[at++] = 0;
    return rom;
}
} // namespace

std::shared_ptr<const std::array<u32, 0x800>> computed_y_rom() {
    static const auto rom = std::make_shared<const std::array<u32, 0x800>>(make_y_rom());
    return rom;
}

void core::load_computed_y_rom() {
    if (model != kind::encoder) return;
    y_rom_image = computed_y_rom(); y_rom = *y_rom_image;
}
}
