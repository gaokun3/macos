// SPDX-License-Identifier: BSD-2-Clause-Patent AND MIT
// Pure 64-bit integer fixed-point HPP3 stylus coordinate, pressure, and tilt
// solver for kernel (-mgeneral-regs-only, zero FP/NEON instructions).
// Algorithms adapted from EGoTouchRev-rebuild (MIT, Copyright 2025 Detach2233)
// and gaokun3-dev/gaokun-android gk3pend.
#pragma once
#include <stdint.h>
#include <string.h>

namespace ego_pen {
namespace solver {

constexpr int kUnit = 1024;
constexpr int kRegionFloor = 100;
constexpr int kSensorCols = 60;
constexpr int kSensorRows = 40;
constexpr int kTiltLenCols = 1330;
constexpr int kTiltLenRows = 1418;
constexpr int kTiltHist = 10;
constexpr int kReviseCols = 1;
constexpr int kReviseRows = 5;

inline int clampInt(int v, int lo, int hi) {
    return v < lo ? lo : v > hi ? hi : v;
}

inline int tri3(int l, int c, int r) {
    int mn, den;
    if (r < l) {
        mn = c > r ? r : c - 1;
        den = c - mn;
        if (den <= 0) return kUnit / 2;
        return kUnit / 2 - (((l - mn) * kUnit) / den) / 2;
    }
    mn = c > l ? l : c - 1;
    den = c - mn;
    if (den <= 0) return kUnit / 2;
    return (((r - mn) * kUnit) / den) / 2 + kUnit / 2;
}

// Fixed-point cubic pitch compensation (scaled by 10^9, zero FP).
// pitch_cols: k1=-1.710915149, k2=+0.005959772, k3=-5.113556e-6
// pitch_rows: k1=-1.449572650, k2=+0.004745726, k3=-3.739316e-6
inline int pitchComp(int coor, int64_t k1_e9, int64_t k2_e9, int64_t k3_e9) {
    const int rem = ((coor % kUnit) + kUnit) % kUnit;
    const int64_t x = rem < 0x201 ? (0x200 - rem) : (rem - 0x200);
    const int64_t x2 = x * x;
    const int64_t x3 = x2 * x;
    const int64_t num = k1_e9 * x + k2_e9 * x2 + k3_e9 * x3;
    const int comp = int(num / 1000000000LL);
    return rem >= 0x201 ? (coor - comp) : (coor + comp);
}

inline int colBound(int k, int p0, int p1) {
    if (k <= 10) return k * p0;
    if (k <= 50) return 10 * p0 + (k - 10) * p1;
    return 10 * p0 + 40 * p1 + (k - 50) * p0;
}

inline int colPitchMap(int col, unsigned panelKind) {
    if (panelKind == 0) return col;
    const int p0 = (panelKind == 2) ? 126 : 132;
    const int p1 = (panelKind == 2) ? 129 : 126;
    const int k = col < 0 ? 0 : (col >= kSensorCols * kUnit ? kSensorCols - 1 : col / kUnit);
    const int lo = colBound(k, p0, p1);
    return int((int64_t(lo) * kUnit + int64_t(col - k * kUnit) * (colBound(k + 1, p0, p1) - lo)) / 128);
}

inline int edgePos(int peak, int inner) {
    const int q = peak > 0 ? int((int64_t(inner) * 1000) / peak) : 0;
    if (q >= 1000) return kUnit - 1;
    if (q >= 200) return (550 + (q - 200) * 55 / 100) * kUnit / 1000;
    if (q <= 50) return 0;
    return 550 * (q - 50) / 150 * kUnit / 1000;
}

inline int solveAxis(const int *p, int pk, int lo, int hi) {
    if (pk == lo && pk + 1 <= 8) return pk * kUnit + edgePos(p[pk], p[pk + 1]);
    if (pk == hi && pk - 1 >= 0) return (pk + 1) * kUnit - edgePos(p[pk], p[pk - 1]);
    return pk * kUnit + tri3(pk ? p[pk - 1] : 0, p[pk], pk < 8 ? p[pk + 1] : 0);
}

inline int edgeIndex(int idx) {
    return (idx >= 0 && idx <= 8) ? idx : -1;
}

inline int solveLocalRegion(const int *g, int ar, int ac, int &col, int &row, int peakRelative) {
    uint8_t in[81] = {};
    int stack[81], sp = 0;
    int r0 = 4, r1 = 4, c0 = 4, c1 = 4;
    int pc[9], pr[9], ic = 4, ir = 4;
    int seed = 40, count = 0;
    const int rlo = (4 - ar < 0) ? 0 : (4 - ar);
    const int rhi = (4 + kSensorRows - 1 - ar > 8) ? 8 : (4 + kSensorRows - 1 - ar);
    const int clo = (4 - ac < 0) ? 0 : (4 - ac);
    const int chi = (4 + kSensorCols - 1 - ac > 8) ? 8 : (4 + kSensorCols - 1 - ac);

    if (peakRelative) {
        if (ar < 0 || ar >= kSensorRows || ac < 0 || ac >= kSensorCols)
            return solveLocalRegion(g, ar, ac, col, row, 0);
        for (int i = rlo; i <= rhi; ++i)
            for (int j = clo; j <= chi; ++j)
                if (g[i * 9 + j] > g[seed]) seed = i * 9 + j;
        if (g[seed] <= kRegionFloor)
            return solveLocalRegion(g, ar, ac, col, row, 0);
        r0 = r1 = seed / 9;
        c0 = c1 = seed % 9;
    }

    in[seed] = 1;
    stack[sp++] = seed;
    while (sp) {
        const int k = stack[--sp], r = k / 9, c = k % 9;
        if (peakRelative && ++count >= 10)
            return solveLocalRegion(g, ar, ac, col, row, 0);
        if (r < r0) r0 = r;
        if (r > r1) r1 = r;
        if (c < c0) c0 = c;
        if (c > c1) c1 = c;
        for (int dr = -1; dr <= 1; ++dr) {
            for (int dc = -1; dc <= 1; ++dc) {
                const int nr = r + dr, nc = c + dc, n = nr * 9 + nc;
                if (nr < rlo || nr > rhi || nc < clo || nc > chi || in[n] || g[n] <= kRegionFloor)
                    continue;
                if (peakRelative && ((dr == 0) == (dc == 0) || g[n] <= (g[seed] >> 1)))
                    continue;
                in[n] = 1;
                stack[sp++] = n;
            }
        }
    }

    for (int i = 0; i < 9; ++i) {
        pc[i] = pr[i] = 0;
        for (int j = r0; j <= r1 && i >= clo && i <= chi; ++j)
            pc[i] += g[j * 9 + i] > 0 ? g[j * 9 + i] : 0;
        for (int j = c0; j <= c1 && i >= rlo && i <= rhi; ++j)
            pr[i] += g[i * 9 + j] > 0 ? g[i * 9 + j] : 0;
    }
    for (int i = 0; i < 9; ++i) {
        if (pc[i] > pc[ic]) ic = i;
        if (pr[i] > pr[ir]) ir = i;
    }
    col = pitchComp(solveAxis(pc, ic, edgeIndex(4 - ac), edgeIndex(4 + kSensorCols - 1 - ac)),
                    -1710915149LL, 5959772LL, -5114LL);
    row = pitchComp(solveAxis(pr, ir, edgeIndex(4 - ar), edgeIndex(4 + kSensorRows - 1 - ar)),
                    -1449572650LL, 4745726LL, -3739LL);
    return peakRelative != 0;
}

// Pure integer 4096-level factory pressure curve (EGoTouchRev MapPressure).
// 33-point LUT across [0..4096] step 128 for x > 127; exact quadratic for 12..127.
inline int mapPressure(int x) {
    if (x >= 4095) return 4095;
    if (x <= 11) return x > 1 ? 1 : (x < 0 ? 0 : x);
    if (x <= 127) return (x * x) / 127;
    // Exact factory quartic evaluated at x = 128*k (k=1..32):
    static constexpr uint16_t lut[33] = {
           0,  128,  617, 1081, 1510, 1903, 2261, 2585,
        2875, 3133, 3360, 3559, 3732, 3882, 4010, 4095,
        4095, 4095, 4095, 4095, 4095, 4095, 4095, 4095,
        4095, 4095, 4095, 4095, 4095, 4095, 4095, 4095, 4095,
    };
    const int idx = x >> 7;
    const int frac = x & 127;
    const int a = lut[idx], b = lut[idx + 1];
    return a + ((b - a) * frac) / 128;
}

inline int isqrtU32(uint32_t x) {
    int r = 0, bit = 0x8000;
    while (bit && x < uint32_t(bit)) bit >>= 1;
    for (; bit; bit >>= 1) {
        r += bit;
        if (x < uint32_t(r * r)) r -= bit;
    }
    return r;
}

// Integer asin LUT: input diff/len in [-1, 1] -> degrees [-90, 90].
inline int tiltDeg(int diff, int len) {
    if (diff <= -len) return -90;
    if (diff >= len) return 90;
    const bool neg = diff < 0;
    const uint32_t num = uint32_t(neg ? -diff : diff);
    // Map [0, len] -> [0, 64] with linear interpolation (error < 0.1 deg).
    static constexpr uint8_t asinDeg64[65] = {
         0,  1,  2,  3,  4,  4,  5,  6,  7,  8,  9, 10, 11, 12, 13, 14,
        14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29,
        30, 31, 32, 33, 34, 35, 36, 37, 39, 40, 41, 42, 43, 45, 46, 47,
        49, 50, 51, 53, 54, 56, 58, 59, 61, 63, 65, 67, 70, 72, 76, 80, 90,
    };
    const uint32_t scaled = (num * 64U * 256U) / uint32_t(len);
    const unsigned idx = scaled >> 8;
    const unsigned frac = scaled & 255U;
    int deg = (idx >= 64U) ? 90 : int(asinDeg64[idx]) + int((int(asinDeg64[idx + 1]) - int(asinDeg64[idx])) * int(frac) / 256);
    return neg ? -deg : deg;
}

inline int tiltLenLimit(int ratio) {
    static constexpr int th[4] = {20, 50, 65, 80};
    static constexpr int sc[4] = {0, 500, 750, 1000};
    int scale = 1000;
    if (ratio <= th[0]) return 0;
    if (ratio > th[3]) return kTiltLenCols;
    for (int i = 0; i < 3; ++i) {
        if (th[i] < ratio && ratio <= th[i + 1]) {
            scale = sc[i] + (ratio - th[i]) * (sc[i + 1] - sc[i]) / (th[i + 1] - th[i]);
            break;
        }
    }
    return kTiltLenCols * scale / 1000;
}

inline int sum3x3(const int *g, int pr, int pc) {
    int s = 0;
    for (int r = pr - 1; r <= pr + 1; ++r)
        for (int c = pc - 1; c <= pc + 1; ++c)
            if (r >= 0 && r < 9 && c >= 0 && c < 9 && g[r * 9 + c] > 0)
                s += g[r * 9 + c];
    return s;
}

inline bool solveTx2(const int *g2, int a2r, int a2c, int &col, int &row, int &sig) {
    int v[81], pk = -1, pv = 99;
    for (int k = 0; k < 81; ++k) {
        v[k] = g2[k] > 0 ? g2[k] : 0;
        if (v[k] > pv) { pv = v[k]; pk = k; }
    }
    if (pk < 0) return false;
    const int r0 = (pk / 9 - 2 < 0) ? 0 : (pk / 9 - 2);
    const int r1 = (pk / 9 + 2 > 8) ? 8 : (pk / 9 + 2);
    const int c0 = (pk % 9 - 2 < 0) ? 0 : (pk % 9 - 2);
    const int c1 = (pk % 9 + 2 > 8) ? 8 : (pk % 9 + 2);
    int64_t tot = 0, w = 0, wc = 0, wr = 0;
    int n = 0;
    for (int r = r0; r <= r1; ++r)
        for (int c = c0; c <= c1; ++c, ++n) tot += v[r * 9 + c];
    const int64_t base = tot / n;
    for (int r = r0; r <= r1; ++r) {
        for (int c = c0; c <= c1; ++c) {
            const int64_t x = v[r * 9 + c] - base;
            if (x > 0) { w += x; wc += c * x; wr += r * x; }
        }
    }
    col = (w ? int(wc * kUnit / w) : (pk % 9) * kUnit) + kUnit / 2 + (a2c - 4) * kUnit;
    row = (w ? int(wr * kUnit / w) : (pk / 9) * kUnit) + kUnit / 2 + (a2r - 4) * kUnit;
    sig = sum3x3(v, pk / 9, pk % 9);
    return true;
}

struct TiltState {
    int ratio[kTiltHist], ratioN;
    int dc[kTiltHist], dr[kTiltHist], dN;
    int tc[kTiltHist], tr[kTiltHist];
    int lastDc, lastDr;
    int outC, outR, haveOut, prevPress;
    int rc[kTiltHist], rr[kTiltHist], rN, smC, smR, revPrevPress;

    void reset() { memset(this, 0, sizeof(*this)); }
    static void push(int *b, int v) {
        for (int i = kTiltHist - 1; i > 0; --i) b[i] = b[i - 1];
        b[0] = v;
    }
    static int avgN(const int *b, int have, int n) {
        if (n > have) n = have;
        if (n <= 0) return 0;
        int s = 0;
        for (int i = 0; i < n; ++i) s += b[i];
        return s / n;
    }
    static int jitter1(int prev, int cur) {
        return prev < cur ? cur - 1 : (cur < prev ? cur + 1 : cur);
    }
    void update(int t1c, int t1r, int t2c, int t2r, int sig1, int sig2, int press) {
        if (!haveOut || !prevPress) {
            ratioN = dN = lastDc = lastDr = 0;
            for (int i = 0; i < kTiltHist; ++i)
                ratio[i] = dc[i] = dr[i] = tc[i] = tr[i] = 0;
        }
        int r = sig1 ? (sig2 * 100 / sig1) : 0;
        if (r > 500) r = 500;
        push(ratio, r);
        if (ratioN < kTiltHist) ++ratioN;
        const int lim = tiltLenLimit(avgN(ratio, ratioN, 3));
        int curDc = t1c - t2c, curDr = t1r - t2r;
        if (dN == 0) {
            curDc = clampInt(curDc, -lim, lim);
            curDr = clampInt(curDr, -lim, lim);
        } else if (curDc > lim || curDc < -lim || curDr > lim || curDr < -lim) {
            curDc = (curDc + lastDc * 7) / 8;
            curDr = (curDr + lastDr * 7) / 8;
        }
        push(dc, curDc);
        push(dr, curDr);
        if (dN < kTiltHist) ++dN;
        curDc = avgN(dc, dN, 5);
        curDr = avgN(dr, dN, 5);
        lastDc = curDc;
        lastDr = curDr;
        if (curDc > lim || curDc < -lim || curDr > lim || curDr < -lim) {
            curDc = dc[0];
            curDr = dr[0];
        }
        int mag = isqrtU32(uint32_t(curDc * curDc + curDr * curDr));
        if (!mag) mag = 1;
        if (lim < mag) {
            curDc = lim * curDc / mag;
            curDr = lim * curDr / mag;
        }
        int curTc = tiltDeg(curDc, kTiltLenCols);
        int curTr = tiltDeg(curDr, kTiltLenRows);
        push(tc, curTc);
        push(tr, curTr);
        if (prevPress && outC) {
            curTc = avgN(tc, dN, 5);
            curTr = avgN(tr, dN, 5);
        }
        outC = jitter1(outC, curTc);
        outR = jitter1(outR, curTr);
        haveOut = 1;
        prevPress = press;
    }
    void revise(int press, int &col, int &row) {
        int oc = kReviseCols * outC, orr = kReviseRows * outR;
        if (revPrevPress && !press) rN = 0;
        revPrevPress = press;
        if (press) {
            if (rN) {
                oc = clampInt(oc, smC - 15, smC + 15);
                orr = clampInt(orr, smR - 15, smR + 15);
            }
            push(rc, oc);
            push(rr, orr);
            if (rN < kTiltHist) ++rN;
            smC = avgN(rc, rN, 5);
            smR = avgN(rr, rN, 5);
        } else {
            smC = oc;
            smR = orr;
        }
        col += smC;
        row += smR;
    }
};

struct StaleFilter {
    int prev[81];
    int par = -100, pac = -100;
    bool held = false;
    bool check(const int *g, int ar, int ac) {
        const int dr = ar - par, dc = ac - pac;
        bool hit = false;
        if (dr >= -3 && dr <= 3 && dc >= -3 && dc <= 3) {
            for (int i = 3; i < 6 && !hit; ++i) {
                for (int j = 3; j < 6; ++j) {
                    const int x = i + dr, y = j + dc;
                    if (x >= 0 && x < 9 && y >= 0 && y < 9 &&
                        g[i * 9 + j] >= (i == 4 || j == 4 ? 100 : 300) &&
                        g[i * 9 + j] == prev[x * 9 + y]) {
                        hit = true;
                        break;
                    }
                }
            }
        }
        memcpy(prev, g, sizeof(prev));
        par = ar;
        pac = ac;
        hit = hit && !held;
        held = hit;
        return hit;
    }
};

// Speed-adaptive integer position filter (0..25599 x 0..15999, 1/10 landscape px).
// Light smoothing for slow strokes (prevents staircase), instant tracking on fast moves.
struct SmoothFilter {
    int x = 0, y = 0;
    bool active = false;
    void reset() { active = false; }
    void apply(int &nx, int &ny, bool restart) {
        if (restart || !active) {
            x = nx; y = ny; active = true;
            return;
        }
        const int dx = nx - x, dy = ny - y;
        const int dist = isqrtU32(uint32_t(dx * dx + dy * dy));
        // alpha in [32..256]/256: slow (<2px) -> ~35% blend, medium (6px) -> ~65%, fast (>14px) -> 100%
        const int alpha = clampInt(64 + dist * 2, 64, 256);
        x += (dx * alpha) / 256;
        y += (dy * alpha) / 256;
        nx = x;
        ny = y;
    }
};

} // namespace solver
} // namespace ego_pen
