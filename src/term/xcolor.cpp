// SPDX-License-Identifier: LGPL-2.0-or-later AND MIT
//
// A port of Xlib's colour-spec parsing (src/ParseCol.c, src/xcms/*.c) for a
// default TrueColor visual with 8 bits per RGB channel: the configuration
// xterm runs with, so toe answers colour queries with exactly xterm's values.
//
// Ported from Xlib, which carries this notice:
//   Code and supporting documentation (c) Copyright 1990 1991 Tektronix, Inc.
//   All Rights Reserved. Copyright 1985, 1987, 1998 The Open Group.
//   Permission to use, copy, modify, distribute, and sell this software and
//   its documentation for any purpose is hereby granted without fee, provided
//   that the above copyright notice appear in all copies and that both that
//   copyright notice and this permission notice appear in supporting
//   documentation. THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY
//   KIND, EXPRESS OR IMPLIED.
//
// The arithmetic is Xlib's own (its Newton roots, rational sine/cosine and
// AGM arctangent), not <cmath>: the results must round the same way.

#include "toe/term/xcolor.hpp"

#include <algorithm>
#include <array>
#include <cfloat>
#include <cstdio>
#include <cstdlib>
#include <string>

namespace toe::term {

namespace {

struct IRec {
    unsigned short value;
    double intensity;
};

#include "xcolor_tables.inc"

using Vec3 = std::array<double, 3>;

// ── Xlib math (cmsMath.c, cmsTrig.c) ──────────────────────────────────────

double cube_root(double a) {
    if (a == 0.) return 0.;
    const double abs_a = a < 0. ? -a : a;
    double cur = abs_a > 1. ? abs_a / 8. : abs_a * 8.;
    double delta;
    do {
        delta = (cur - abs_a / (cur * cur)) / 3.;
        cur -= delta;
        if (delta < 0.) delta = -delta;
    } while (delta >= cur * DBL_EPSILON);
    return a < 0. ? -cur : cur;
}

double square_root(double a) {
    if (a <= 0.) return 0.;
    double cur = a > 1. ? a / 4. : a * 4.;
    double delta;
    do {
        delta = (cur - a / cur) / 2.;
        cur -= delta;
        if (delta < 0.) delta = -delta;
    } while (delta >= cur * DBL_EPSILON);
    return cur;
}

constexpr double kPi = 3.14159265358979323846264338327950;
constexpr double kTwoPi = 6.28318530717958620;
constexpr double kHalfPi = 1.57079632679489660;
constexpr double kFourthPi = 0.785398163397448280;
constexpr double kX6Underflows = 4.209340e-52;
constexpr double kMaxError = 0.000001;
constexpr int kMaxIter = 10000;
constexpr double kDMaxPowTwo = static_cast<double>(0x7FFFFFFF) * static_cast<double>(1L << ((64 - 11) - 32 + 1));

constexpr double cos_p[] = {0.12905394659037374438e7, -0.37456703915723204710e6, 0.13432300986539084285e5,
                            -0.11231450823340933092e3};
constexpr double cos_q[] = {0.12905394659037373590e7, 0.23467773107245835052e5, 0.20969518196726306286e3, 1.0};
constexpr double sin_p[] = {0.20664343336995858240e7, -0.18160398797407332550e6, 0.35999306949636188317e4,
                            -0.20107483294588615719e2};
constexpr double sin_q[] = {0.26310659102647698963e7, 0.39270242774649000308e5, 0.27811919481083844087e3, 1.0};

double fabs_(double x) { return x < 0.0 ? -x : x; }

double modulo_f(double val, double *dp) {
    const double abs = fabs_(val);
    double ip;
    if (abs >= kDMaxPowTwo) {
        ip = val;
    } else {
        ip = abs + kDMaxPowTwo;
        ip -= kDMaxPowTwo;
        if (ip > abs) ip -= 1.0;
        ip = fabs_(ip);
    }
    *dp = ip;
    return val - ip;
}

double modulo(double value, double base) {
    double intpart;
    value /= base;
    value = modulo_f(value, &intpart);
    return value * base;
}

double polynomial(int order, const double *coeffs, double x) {
    coeffs += order;
    double r = *coeffs--;
    while (order-- > 0) r = *coeffs-- + (x * r);
    return r;
}

double sine(double x);

double cosine(double x) {
    if (x < -kPi || x > kPi) {
        x = modulo(x, kTwoPi);
        if (x > kPi) x -= kTwoPi;
        else if (x < -kPi) x += kTwoPi;
    }
    if (x > kHalfPi) return -cosine(x - kPi);
    if (x < -kHalfPi) return -cosine(x + kPi);
    if (x > kFourthPi) return sine(kHalfPi - x);
    if (x < -kFourthPi) return sine(kHalfPi + x);
    if (x < kX6Underflows && x > -kX6Underflows) return square_root(1.0 - (x * x));
    const double y = x / kFourthPi, yt2 = y * y;
    return polynomial(3, cos_p, yt2) / polynomial(3, cos_q, yt2);
}

double sine(double x) {
    if (x < -kPi || x > kPi) {
        x = modulo(x, kTwoPi);
        if (x > kPi) x -= kTwoPi;
        else if (x < -kPi) x += kTwoPi;
    }
    if (x > kHalfPi) return -sine(x - kPi);
    if (x < -kHalfPi) return -sine(x + kPi);
    if (x > kFourthPi) return cosine(kHalfPi - x);
    if (x < -kFourthPi) return -cosine(kHalfPi + x);
    if (x < kX6Underflows && x > -kX6Underflows) return x;
    const double y = x / kFourthPi, yt2 = y * y;
    return y * (polynomial(3, sin_p, yt2) / polynomial(3, sin_q, yt2));
}

double arc_tangent(double x) {
    if (x == 0.0) return 0.0;
    const double maxerror = x < 1.0 ? x * kMaxError : kMaxError;
    double ai = square_root(1.0 / (1.0 + (x * x))), bi = 1.0, a1 = 0.0, b1 = 0.0;
    for (int i = 0; i < kMaxIter; ++i) {
        a1 = (ai + bi) / 2.0;
        b1 = square_root(a1 * bi);
        if (a1 == b1) break;
        if (fabs_(a1 - b1) < maxerror) break;
        ai = a1;
        bi = b1;
    }
    const double l = a1 > b1 ? b1 : a1;
    a1 = square_root(1 + (x * x));
    return x / (a1 * l);
}

double degrees(double r) { return r * 180.0 / kPi; }
double radians(double d) { return d * kPi / 180.0; }

// ── the default device profile (LRGB.c Default_RGB_SCCData) ───────────────

constexpr double kXYZtoRGB[3][3] = {
    {3.48340481253539000, -1.52176374927285200, -0.55923133354049780},
    {-1.07152751306193600, 1.96593795204372400, 0.03673691339553462},
    {0.06351179790497788, -0.20020501000496480, 0.81070942031648220},
};
constexpr double kRGBtoXYZ[3][3] = {
    {0.38106149108714790, 0.32025712365352110, 0.24834578525933100},
    {0.20729745115140850, 0.68054638776373240, 0.11215616108485920},
    {0.02133944350088028, 0.14297193020246480, 1.24172892629665500},
};

Vec3 mat_vec(const double (&m)[3][3], const Vec3 &in) {
    Vec3 out{};
    for (int i = 0; i < 3; ++i) {
        out[static_cast<std::size_t>(i)] = 0.0;
        for (int j = 0; j < 3; ++j) out[static_cast<std::size_t>(i)] += m[i][j] * in[static_cast<std::size_t>(j)];
    }
    return out;
}

// Screen white point: the matrix row sums, Y forced to exactly 1.
Vec3 white_xyz() {
    return {kRGBtoXYZ[0][0] + kRGBtoXYZ[0][1] + kRGBtoXYZ[0][2], 1.0,
            kRGBtoXYZ[2][0] + kRGBtoXYZ[2][1] + kRGBtoXYZ[2][2]};
}

constexpr double kDblEps = DBL_EPSILON; // XMY_DBL_EPSILON

// ── device-independent conversions (uvY.c xyY.c Lab.c Luv.c HVC.c) ────────

struct UvY {
    double u, v, Y;
};

UvY xyz_to_uvy(const Vec3 &c, const UvY &white) {
    const double div = c[0] + (15.0 * c[1]) + (3.0 * c[2]);
    if (div == 0.0) return {white.u, white.v, c[1]};
    return {4.0 * c[0] / div, 9.0 * c[1] / div, c[1]};
}

UvY white_uvy() {
    const Vec3 w = white_xyz();
    const double div = w[0] + (15.0 * w[1]) + (3.0 * w[2]);
    return {4.0 * w[0] / div, 9.0 * w[1] / div, w[1]};
}

std::optional<Vec3> uvy_to_xyz(const UvY &c) {
    if (c.Y < 0.0 - kDblEps || c.Y > 1.0 + kDblEps) return std::nullopt;
    double div = (6.0 * c.u) - (16.0 * c.v) + 12.0;
    double x, y;
    if (div == 0.0) {
        const UvY w = white_uvy();
        div = (6.0 * w.u) - (16.0 * w.v) + 12.0;
        if (div == 0) return std::nullopt;
        x = 9.0 * w.u / div;
        y = 4.0 * w.v / div;
    } else {
        x = 9.0 * c.u / div;
        y = 4.0 * c.v / div;
    }
    const double z = 1.0 - x - y;
    return Vec3{y != 0.0 ? x * c.Y / y : x, c.Y, y != 0.0 ? z * c.Y / y : z};
}

std::optional<Vec3> xyy_to_xyz(double cx, double cy, double cY) {
    if (cx < 0.0 - kDblEps || cx > 1.0 + kDblEps || cy < 0.0 - kDblEps || cy > 1.0 + kDblEps ||
        cY < 0.0 - kDblEps || cY > 1.0 + kDblEps)
        return std::nullopt;
    constexpr double EPS = 0.00001;
    double div = (-2 * cx) + (12 * cy) + 3;
    if (div == 0.0) return Vec3{0, 0, 0};
    const double u = (4 * cx) / div, v = (9 * cy) / div;
    div = (6.0 * u) - (16.0 * v) + 12.0;
    double x, y;
    if (div == 0.0) {
        // (Xlib reads an uninitialised whitePt here; unreachable for valid x,y.)
        const UvY w = white_uvy();
        if ((div = (6.0 * w.u) - (16.0 * w.v) + 12.0) == 0.0) div = EPS;
        x = 9.0 * w.u / div;
        y = 4.0 * w.u / div;
    } else {
        x = 9.0 * u / div;
        y = 4.0 * v / div;
    }
    const double z = 1.0 - x - y;
    if (y == 0.0) y = EPS;
    return Vec3{x * cY / y, cY, z * cY / y};
}

std::optional<Vec3> lab_to_xyz(double L, double a, double b) {
    if (L < 0.0 - kDblEps || L > 100.0 + kDblEps) return std::nullopt;
    const Vec3 w = white_xyz();
    double tmpL = (L + 16.0) / 116.0;
    Vec3 out{};
    out[1] = tmpL * tmpL * tmpL;
    if (out[1] < 0.008856) {
        tmpL = L / 9.03292;
        out[0] = w[0] * ((a / 3893.5) + tmpL);
        out[1] = tmpL;
        out[2] = w[2] * (tmpL - (b / 1557.4));
    } else {
        double t = tmpL + (a / 5.0);
        out[0] = w[0] * t * t * t;
        t = tmpL - (b / 2.0);
        out[2] = w[2] * t * t * t;
    }
    return out;
}

std::optional<UvY> luv_to_uvy(double L, double u, double v) {
    if (L < 0.0 - kDblEps || L > 100.0 + kDblEps) return std::nullopt;
    const UvY w = white_uvy();
    UvY out{};
    if (L < 7.99953624) {
        out.Y = L / 903.29;
    } else {
        const double t = (L + 16.0) / 116.0;
        out.Y = t * t * t;
    }
    if (L == 0.0) {
        out.u = w.u;
        out.v = w.v;
    } else {
        const double t = 13.0 * (L / 100.0);
        out.u = u / t + w.u;
        out.v = v / t + w.v;
    }
    return out;
}

// TekHVC
constexpr double u_BR = 0.7127, v_BR = 0.4931, HVC_EPS = 0.001, CHROMA_SCALE_FACTOR = 7.50725;

struct Hvc {
    double H, V, C;
};

double theta_offset() {
    const UvY w = white_uvy();
    const double div = u_BR - w.u;
    const double slopeuv = (v_BR - w.v) / div;
    return degrees(arc_tangent(slopeuv));
}

// _XcmsTekHVC_CheckModify
bool hvc_check_modify(Hvc &c) {
    if (c.V < 0.0 - kDblEps || c.V > 100.0 + kDblEps || c.C < 0.0 - kDblEps) return false;
    if (c.V < 0.0) c.V = 0.0 + kDblEps;
    else if (c.V > 100.0) c.V = 100.0 - kDblEps;
    if (c.C < 0.0) c.C = 0.0 - kDblEps;
    if (c.H < 0.0) {
        const int n = static_cast<int>(-c.H / 360.0);
        c.H += (n + 1) * 360.0;
        if (c.H >= 360.0) c.H -= 360.0;
    } else if (c.H >= 360.0) {
        const int n = static_cast<int>(c.H / 360.0);
        c.H -= n * 360.0;
    }
    return true;
}

bool hvc_valid(const Hvc &c) { // XcmsTekHVC_ValidSpec (modifies a copy)
    Hvc t = c;
    return hvc_check_modify(t);
}

std::optional<UvY> hvc_to_uvy(Hvc c) {
    if (!hvc_check_modify(c)) return std::nullopt;
    const UvY w = white_uvy();
    UvY out{};
    if (c.V == 0.0 || c.V == 100.0) {
        out.Y = c.V == 100.0 ? 1.0 : 0.0;
        out.u = w.u;
        out.v = w.v;
        return out;
    }
    double h = c.H + theta_offset();
    while (h < 0.0) h += 360.0;
    while (h >= 360.0) h -= 360.0;
    h = radians(h);
    const double u = (cosine(h) * c.C) / (c.V * CHROMA_SCALE_FACTOR);
    const double v = (sine(h) * c.C) / (c.V * CHROMA_SCALE_FACTOR);
    out.u = u + w.u;
    out.v = v + w.v;
    if (c.V < 7.99953624) {
        out.Y = c.V / 903.29;
    } else {
        const double t = (c.V + 16.0) / 116.0;
        out.Y = t * t * t;
    }
    return out;
}

Hvc uvy_to_hvc(const UvY &c) {
    const UvY w = white_uvy();
    const double u = c.u - w.u, v = c.v - w.v;
    double theta = 0.0;
    if (u != 0.0) theta = degrees(arc_tangent(v / u));
    double lo = 0.0, hi = 360.0;
    if (u > 0.0 && v > 0.0) { lo = 0.0; hi = 90.0; }
    else if (u < 0.0 && v > 0.0) { lo = 90.0; hi = 180.0; }
    else if (u < 0.0 && v < 0.0) { lo = 180.0; hi = 270.0; }
    else if (u > 0.0 && v < 0.0) { lo = 270.0; hi = 360.0; }
    while (theta < lo) theta += 90.0;
    while (theta >= hi) theta -= 90.0;
    const double L2 = c.Y < 0.008856 ? c.Y * 903.29 : (cube_root(c.Y) * 116.0) - 16.0;
    Hvc out{};
    out.C = L2 * CHROMA_SCALE_FACTOR * square_root((u * u) + (v * v));
    if (out.C < 0.0) theta = 0.0;
    out.V = L2;
    out.H = theta - theta_offset();
    while (out.H < -HVC_EPS) out.H += 360.0;
    while (out.H >= 360.0 + HVC_EPS) out.H -= 360.0;
    return out;
}

// ── RGBi and the gamut ────────────────────────────────────────────────────

constexpr double LRGB_EPS = 0.001;

// XcmsCIEXYZToRGBi with NO gamut compression: the raw intensities.
Vec3 xyz_to_rgbi_raw(const Vec3 &xyz) { return mat_vec(kXYZtoRGB, xyz); }

bool out_of_gamut(const Vec3 &t) {
    return std::min({t[0], t[1], t[2]}) < -LRGB_EPS || std::max({t[0], t[1], t[2]}) > (1.0 + LRGB_EPS);
}

Vec3 rgbi_to_xyz(const Vec3 &rgbi) { return mat_vec(kRGBtoXYZ, rgbi); }

Hvc rgbi_to_hvc(const Vec3 &rgbi) {
    const Vec3 xyz = rgbi_to_xyz(rgbi);
    return uvy_to_hvc(xyz_to_uvy(xyz, white_uvy()));
}

std::optional<Vec3> hvc_to_xyz(const Hvc &c) {
    auto uvy = hvc_to_uvy(c);
    if (!uvy) return std::nullopt;
    return uvy_to_xyz(*uvy);
}

// _XcmsTekHVCQueryMaxVCRGB
std::optional<Hvc> query_max_vc_rgb(double hue, Vec3 *rgb_return) {
    auto xyz = hvc_to_xyz(Hvc{hue, 40.0, 120.0});
    if (!xyz) return std::nullopt;
    Vec3 t = xyz_to_rgbi_raw(*xyz); // out-of-range values are kept on purpose
    const double small = std::min({t[0], t[1], t[2]});
    for (double &x : t) x -= small;
    const double large = std::max({t[0], t[1], t[2]});
    for (double &x : t) x /= large;
    if (rgb_return) *rgb_return = t;
    Hvc out = rgbi_to_hvc(t);
    out.H = hue;
    return out;
}

// XcmsTekHVCQueryMaxC
std::optional<Hvc> query_max_c(double hue, double value) {
    constexpr int MAXBISECTCOUNT = 100;
    constexpr double EPS = 0.001;
    Hvc tmp{hue, value, 100.0};
    if (!hvc_check_modify(tmp)) return std::nullopt;
    Vec3 rgb_saved{};
    auto max_vc = query_max_vc_rgb(tmp.H, &rgb_saved);
    if (!max_vc) return std::nullopt;
    if (value <= max_vc->V) {
        tmp.C = value * max_vc->C / max_vc->V;
        if (!hvc_check_modify(tmp)) return std::nullopt;
        return tmp;
    }
    double nValue = value, savedValue = value;
    double lastChroma = -1.0, lastValue = -1.0, prevValue;
    const double maxDist = 100.0 - max_vc->V;
    double rFactor = 1.0;
    int nCount;
    for (nCount = 0; nCount < MAXBISECTCOUNT; ++nCount) {
        prevValue = lastValue;
        lastValue = tmp.V;
        lastChroma = tmp.C;
        const double nT = (nValue - max_vc->V) / maxDist * rFactor;
        const Vec3 rgbi{rgb_saved[0] * (1.0 - nT) + nT, rgb_saved[1] * (1.0 - nT) + nT,
                        rgb_saved[2] * (1.0 - nT) + nT};
        tmp = rgbi_to_hvc(rgbi);
        if (tmp.V <= savedValue + EPS && tmp.V >= savedValue - EPS) {
            tmp.H = hue;
            if (!hvc_check_modify(tmp)) return std::nullopt;
            return tmp;
        }
        nValue += savedValue - tmp.V;
        if (nValue < max_vc->V) {
            nValue = max_vc->V;
            rFactor *= 0.5;
        } else if (nValue > 100.0) {
            tmp.H = hue;
            if (fabs_(lastValue - savedValue) < fabs_(tmp.V - savedValue)) {
                tmp.V = lastValue;
                tmp.C = lastChroma;
            }
            if (!hvc_check_modify(tmp)) return std::nullopt;
            return tmp;
        } else if (tmp.V <= prevValue + EPS && tmp.V >= prevValue - EPS) {
            rFactor *= 0.5;
        }
    }
    if (fabs_(lastValue - savedValue) < fabs_(tmp.V - savedValue)) {
        tmp.V = lastValue;
        tmp.C = lastChroma;
    }
    tmp.H = hue;
    return tmp;
}

// XcmsCIEXYZToRGBi with the default compression (XcmsTekHVCClipC), then the
// final clamp to [0, 1].
std::optional<Vec3> xyz_to_rgbi(Vec3 xyz) {
    Vec3 t = xyz_to_rgbi_raw(xyz);
    if (out_of_gamut(t)) {
        // TekHVCClipC: to TekHVC, reduce chroma at this hue/value, back.
        const Hvc hvc = uvy_to_hvc(xyz_to_uvy(xyz, white_uvy()));
        Hvc probe = hvc;
        if (!hvc_valid(probe)) return std::nullopt;
        auto clipped = query_max_c(hvc.H, hvc.V);
        if (!clipped) return std::nullopt;
        auto back = hvc_to_xyz(*clipped);
        if (!back) return std::nullopt;
        t = xyz_to_rgbi_raw(*back);
    }
    for (double &x : t) x = std::clamp(x, 0.0, 1.0);
    return t;
}

// XcmsRGBiToRGB via _XcmsTableSearch (bits_per_rgb = 8): intensity -> the
// device value whose 8-bit level is nearest, as a 16-bit value.
unsigned short intensity_to_value(double intensity, const IRec *tbl, std::size_t n) {
    constexpr int bits = 8;
    constexpr unsigned short mask = 0xff00;
    const IRec key{0, intensity};
    const auto cmp = [](const IRec &a, const IRec &b) { return a.intensity < b.intensity ? -1 : a.intensity > b.intensity ? 1 : 0; };
    const IRec *lo = tbl, *hi = tbl + (n - 1), *mid = tbl, *last = hi;
    if (cmp(key, *lo) <= 0) return static_cast<unsigned short>(lo->value & mask);
    while (mid != last) {
        last = mid;
        mid = lo + (static_cast<std::size_t>(hi - lo) / 2);
        const int r = cmp(key, *mid);
        if (r == 0) return static_cast<unsigned short>(mid->value & mask);
        if (r < 0) hi = mid;
        else lo = mid;
    }
    // _XcmsIntensityInterpolation
    const int shift = 16 - bits;
    const long max_color = (1 << bits) - 1;
    const double ratio = (key.intensity - lo->intensity) / (hi->intensity - lo->intensity);
    long target = hi->value - lo->value;
    target = static_cast<long>(static_cast<double>(target) * ratio);
    target += lo->value;
    long up = ((target >> shift) * 0xFFFF) / max_color, down;
    if (up < target) {
        down = up;
        up = (std::min((down >> shift) + 1, max_color) * 0xFFFF) / max_color;
    } else {
        down = (std::max((up >> shift) - 1, 0L) * 0xFFFF) / max_color;
    }
    const long v = (up - target) < (target - down) ? up : down;
    return static_cast<unsigned short>(v & mask);
}

XColor16 rgbi_to_report(const Vec3 &rgbi) {
    const auto chan = [](unsigned short v) { return static_cast<std::uint16_t>((v >> 8) * 0x101); };
    return {chan(intensity_to_value(rgbi[0], kRed, std::size(kRed))),
            chan(intensity_to_value(rgbi[1], kGreen, std::size(kGreen))),
            chan(intensity_to_value(rgbi[2], kBlue, std::size(kBlue)))};
}

XColor16 rgb16_to_report(unsigned r, unsigned g, unsigned b) {
    const auto chan = [](unsigned v) { return static_cast<std::uint16_t>(((v & 0xffff) >> 8) * 0x101); };
    return {chan(r), chan(g), chan(b)};
}

// ── parsing ───────────────────────────────────────────────────────────────

int hexval(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return -1;
}

// sscanf(s, "%lf/%lf/%lf") — Xlib's float form parser (C locale).
bool scan3(const std::string &s, double &a, double &b, double &c) {
    return std::sscanf(s.c_str(), "%lf/%lf/%lf", &a, &b, &c) == 3;
}

std::optional<XColor16> parse_hash(std::string_view s) {
    const std::size_t len = s.size();
    if (len != 3 && len != 6 && len != 9 && len != 12) return std::nullopt;
    const std::size_t n = len / 3;
    unsigned v[3] = {0, 0, 0};
    for (std::size_t ch = 0; ch < 3; ++ch) {
        for (std::size_t i = 0; i < n; ++i) {
            const int h = hexval(s[ch * n + i]);
            if (h < 0) return std::nullopt;
            v[ch] = (v[ch] << 4) | static_cast<unsigned>(h);
        }
        v[ch] <<= 16 - n * 4; // shift, not scale ("old broken semantics")
    }
    return rgb16_to_report(v[0], v[1], v[2]);
}

std::optional<XColor16> parse_rgb(std::string_view s) {
    unsigned v[3] = {0, 0, 0};
    std::size_t i = 0;
    for (int ch = 0; ch < 3; ++ch) {
        int n = 0;
        unsigned x = 0;
        while (i < s.size() && s[i] != '/') {
            if (++n > 4) return std::nullopt;
            const int h = hexval(s[i++]);
            if (h < 0) return std::nullopt;
            x = (x << 4) | static_cast<unsigned>(h);
        }
        if (n == 0) return std::nullopt;
        if (i >= s.size() && ch < 2) return std::nullopt;
        v[ch] = x * 0xFFFF / ((1u << (n * 4)) - 1);
        ++i; // skip '/'
    }
    return rgb16_to_report(v[0], v[1], v[2]);
}

std::optional<XColor16> parse_named(std::string_view lower) {
    const auto it = std::lower_bound(std::begin(kNames), std::end(kNames), lower,
                                     [](const NamedColor &c, std::string_view k) { return c.name < k; });
    if (it == std::end(kNames) || it->name != lower) return std::nullopt;
    return XColor16{static_cast<std::uint16_t>(it->r * 0x101), static_cast<std::uint16_t>(it->g * 0x101),
                    static_cast<std::uint16_t>(it->b * 0x101)};
}

} // namespace

std::optional<XColor16> parse_x_color(std::string_view spec) {
    std::string s(spec);
    for (char &c : s)
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + 32);
    if (s.empty()) return std::nullopt;
    if (s[0] == '#') return parse_hash(std::string_view(s).substr(1));

    const auto colon = s.find(':');
    if (colon == std::string::npos) return parse_named(s);
    const std::string prefix = s.substr(0, colon);
    const std::string rest = s.substr(colon + 1);

    if (prefix == "rgb") return parse_rgb(rest);

    double a, b, c;
    if (!scan3(rest, a, b, c)) return std::nullopt;
    std::optional<Vec3> xyz;
    if (prefix == "rgbi") {
        // Xlib does not range-check RGBi: out-of-range intensities go through
        // the table search's extrapolation (and 16-bit wrap) as-is.
        return rgbi_to_report({a, b, c});
    } else if (prefix == "ciexyz") {
        xyz = Vec3{a, b, c};
    } else if (prefix == "cieuvy") {
        xyz = uvy_to_xyz({a, b, c});
    } else if (prefix == "ciexyy") {
        xyz = xyy_to_xyz(a, b, c);
    } else if (prefix == "cielab") {
        xyz = lab_to_xyz(a, b, c);
    } else if (prefix == "cieluv") {
        if (auto uvy = luv_to_uvy(a, b, c)) xyz = uvy_to_xyz(*uvy);
    } else if (prefix == "tekhvc") {
        xyz = hvc_to_xyz({a, b, c});
    } else {
        return std::nullopt;
    }
    if (!xyz) return std::nullopt;
    auto rgbi = xyz_to_rgbi(*xyz);
    if (!rgbi) return std::nullopt;
    return rgbi_to_report(*rgbi);
}

} // namespace toe::term
