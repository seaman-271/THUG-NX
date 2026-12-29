// SPDX-License-Identifier: GPL-2.0-or-later
// Native versions of hot guest routines: SDK matrix, vertex-format, fog
// and square-root code, and the block steps of the film decoder. The
// recompiled originals are kept as f_<address>_exact and still run whenever the
// input is outside what a native version handles.
//
// Registers the PowerPC ABI lets a callee destroy are not reproduced. Memory
// is, bit for bit, except in mtx_concat: one fused single-precision step can
// differ in the last bit from Gekko's double-then-single rounding in rare ties.
//
// PC builds check all of this on live game data: FEPOR_NATIVE_CHECK=<n> runs
// both versions on every n-th call and compares the whole guest memory.
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <iterator>
#include <unordered_map>
#include <vector>

#if defined(__aarch64__)
#include <arm_neon.h>
#endif
#if !defined(__SWITCH__)
#include <cstdio>
#include <cstdlib>
#include <map>
#include <string>
#endif

#include "fepor/port_hooks.h"
#include "fepor/ppc.h"
#include "fepor/rt.h"

#pragma clang fp contract(off)

extern "C" void fepor_fifo_write(const void* src, int size);

#define NATIVE_LIST(X) \
    X(80203844) X(80203810) X(80203f04) X(80203a08) X(802303a4) \
    X(801f6164) X(801f4ff8) X(801f5334) X(801f6cf4) X(801f477c) \
    X(8024d84c) X(8024d958) X(8024db84) X(80076540) X(80072f34) X(8007805c) \
    X(800d98f0) X(80076170) X(800762c0) X(80215080) \
    X(8001a9b8) X(8001aafc) X(8000a8c4) X(800ee63c) X(8021ac30) \
    X(8000c45c) X(80078690)
#define X(a) void f_##a##_exact(fepor::Context& __restrict c);
NATIVE_LIST(X)
#undef X

namespace {
using namespace fepor;

// Host pointer to n bytes of guest RAM, or null.
FEPOR_INLINE uint8_t* ram(const Context& c, uint32_t ea, uint32_t n) {
    const uint32_t at = ea & 0x3FFFFFFFu;
    return __builtin_expect(at <= kRamSize - n, 1) ? c.ram + at : nullptr;
}
FEPOR_INLINE uint32_t g32(const uint8_t* p) {
    uint32_t v;
    std::memcpy(&v, p, 4);
    return __builtin_bswap32(v);
}
FEPOR_INLINE void p32(uint8_t* p, uint32_t v) {
    v = __builtin_bswap32(v);
    std::memcpy(p, &v, 4);
}
FEPOR_INLINE int32_t gs16(const uint8_t* p) { return (int16_t)(p[0] << 8 | p[1]); }
FEPOR_INLINE float gf(const uint8_t* p) { return std::bit_cast<float>(g32(p)); }
FEPOR_INLINE void pf(uint8_t* p, float v) { p32(p, std::bit_cast<uint32_t>(v)); }
// Gekko's single-precision fused step: one rounding to double, one to single.
FEPOR_INLINE float fused(float a, float c, float b) { return (float)std::fma((double)a, (double)c, (double)b); }

// Special-purpose registers.
constexpr uint32_t kSprGqr0 = 912, kSprGqr5 = 917;  // how paired-single loads and stores convert
constexpr uint32_t kGqrInteger = 0x00040004u;       // set: to or from integers instead of floats

// Interrupts stay as responsive as with the original loop's back-edges.
FEPOR_INLINE void ticks(Context& c, uint32_t n) {
    if (__builtin_expect(fepor_ticks > n, 1)) {
        fepor_ticks -= n;
        return;
    }
    fepor_ticks = 0;
    fepor_poll(&c);
}

// ---- matrices

bool mtx_concat(Context& c) {  // PSMTXConcat(a, b, ab)
    const uint8_t* a = ram(c, c.r[3], 48);
    const uint8_t* b = ram(c, c.r[4], 48);
    uint8_t* o = ram(c, c.r[5], 48);
    if (!a || !b || !o || (c.spr[kSprGqr0] & kGqrInteger)) return false;
#if defined(__aarch64__)
    const auto ld = [](const uint8_t* p) { return vreinterpretq_f32_u8(vrev32q_u8(vld1q_u8(p))); };
    const auto st = [](uint8_t* p, float32x4_t v) { vst1q_u8(p, vrev32q_u8(vreinterpretq_u8_f32(v))); };
    const float32x4_t b0 = ld(b), b1 = ld(b + 16), b2 = ld(b + 32);
    const float32x4_t unit = {0.0f, 0.0f, 0.0f, 1.0f};
    float32x4_t row[3];
    for (int i = 0; i < 3; i++) {
        const float32x4_t r = ld(a + 16 * i);
        float32x4_t v = vmulq_laneq_f32(b0, r, 0);
        v = vfmaq_laneq_f32(v, b1, r, 1);
        v = vfmaq_laneq_f32(v, b2, r, 2);
        const float32x4_t t = vfmaq_laneq_f32(v, unit, r, 3);
        row[i] = vcombine_f32(vget_low_f32(v), vget_high_f32(t));
    }
    for (int i = 0; i < 3; i++) st(o + 16 * i, row[i]);
#else
    float A[12], B[12], O[12];
    for (int i = 0; i < 12; i++) A[i] = gf(a + 4 * i), B[i] = gf(b + 4 * i);
    for (int i = 0; i < 3; i++)
        for (int k = 0; k < 4; k++) {
            const float* r = A + 4 * i;
            float v = std::fma(B[8 + k], r[2], std::fma(B[4 + k], r[1], B[k] * r[0]));
            if (k >= 2) v = std::fma(k == 3 ? 1.0f : 0.0f, r[3], v);
            O[4 * i + k] = v;
        }
    for (int i = 0; i < 12; i++) pf(o + 4 * i, O[i]);
#endif
    return true;
}

bool mtx_copy(Context& c) {  // PSMTXCopy(src, dst)
    const uint8_t* a = ram(c, c.r[3], 48);
    uint8_t* o = ram(c, c.r[4], 48);
    if (!a || !o || (a != o && a < o + 48 && o < a + 48) || (c.spr[kSprGqr0] & kGqrInteger)) return false;
    if (a != o) std::memcpy(o, a, 48);
    return true;
}

// XF register load: header, then the matrix words, which are already big-endian.
bool load_pos_mtx(Context& c) {  // GXLoadPosMtxImm(m, id)
    const uint8_t* a = ram(c, c.r[3], 48);
    if (!a || (c.spr[kSprGqr0] & kGqrInteger)) return false;
    uint8_t small[53];
    const bool room = size_t(fepor_fifo_end - fepor_fifo_at) >= sizeof small;
    uint8_t* const out = room ? fepor_fifo_at : small;
    out[0] = 0x10;
    p32(out + 1, (c.r[4] << 2) | 0xB0000u);
    std::memcpy(out + 5, a, 48);
    if (room) fepor_fifo_at += sizeof small;
    else fepor_fifo_write(small, sizeof small);
    return true;
}

bool mtx_mult_vec(Context& c) {  // PSMTXMultVec(m, src, dst)
    const uint8_t *m = ram(c, c.r[3], 48), *v = ram(c, c.r[4], 12);
    uint8_t* o = ram(c, c.r[5], 12);
    if (!m || !v || !o || (c.spr[kSprGqr0] & kGqrInteger)) return false;
    const float x = gf(v), y = gf(v + 4), z = gf(v + 8);
    float r[3];
    for (int i = 0; i < 3; i++) {
        const uint8_t* w = m + 16 * i;
        r[i] = fused(gf(w + 8), z, gf(w) * x) + fused(gf(w + 12), 1.0f, gf(w + 4) * y);
    }
    for (int i = 0; i < 3; i++) pf(o + 4 * i, r[i]);
    return true;
}
bool mtx_inv_xpose(Context& c) {  // PSMTXInvXpose(m, inverse transposed)
    const uint8_t* m = ram(c, c.r[3], 48);
    uint8_t* o = ram(c, c.r[4], 48);
    if (!m || !o || (c.spr[kSprGqr0] & kGqrInteger)) return false;
    const float a = gf(m), b = gf(m + 4), d = gf(m + 8), e = gf(m + 16), f = gf(m + 20), g = gf(m + 24),
                h = gf(m + 32), i = gf(m + 36), j = gf(m + 40);
    const auto cross = [](float p, float q, float r, float s) { return (float)std::fma((double)p, (double)q, -(double)(r * s)); };
    // As the library pairs them: first product fused, second rounded.
    const float c00 = cross(f, j, i, g), c01 = cross(g, h, j, e), c02 = cross(e, i, f, h);
    const float c10 = cross(i, d, b, j), c11 = cross(j, a, d, h), c12 = cross(b, h, a, i);
    const float c20 = cross(b, g, f, d), c21 = cross(d, e, g, a), c22 = cross(a, f, b, e);
    const float det = fused(h, c20, fused(e, c10, a * c00));
    if (det == 0.0f || det != det) return false;
    const double est = fres((double)det);
    const float s = (float)est, two = s + s, sq = s * s;
    const float inv = -(float)std::fma((double)det, (double)sq, -(double)two);
    pf(o, c00 * inv), pf(o + 4, c01 * inv), pf(o + 8, c02 * inv);
    pf(o + 16, c10 * inv), pf(o + 20, c11 * inv), pf(o + 24, c12 * inv);
    pf(o + 32, c20 * inv), pf(o + 36, c21 * inv), pf(o + 40, c22 * inv);
    p32(o + 12, 0), p32(o + 28, 0), p32(o + 44, 0);
    c.r[3] = 1;
    return true;
}

// ---- entry points

// ---- The film decoder (VID1): what it does to every block of 8 x 8 pixels or coefficients

// n bytes in main memory or in the locked cache, or null.
FEPOR_INLINE uint8_t* mem(const Context& c, uint32_t ea, uint32_t n) {
    if (uint8_t* p = ram(c, ea, n)) return p;
    return lc_ptr(ea, n);
}
FEPOR_INLINE void p16(uint8_t* p, int32_t v) {
    const uint16_t h = __builtin_bswap16((uint16_t)v);
    std::memcpy(p, &h, 2);
}

// 801f6164: coefficients times the quantiser, limited to 12 bits.
bool vid_dequant(Context& c) {
    const uint8_t* const from = mem(c, c.r[4], 128);
    uint8_t* const to = mem(c, c.r[3], 128);
    if (!from || !to) return false;
    const int32_t q = c.r[5] & 0xFF, twice = q * 2, add = q & 1 ? q : q - 1;
    int16_t v[64];
    std::memcpy(v, from, 128);
    for (int i = 0; i < 64; i++) {
        const int32_t x = (int16_t)__builtin_bswap16((uint16_t)v[i]);
        const int32_t sign = x >> 31, size = ((x ^ sign) - sign) * twice + add;
        const int32_t most = 2047 - sign, limited = size > most ? most : size;
        v[i] = (int16_t)__builtin_bswap16((uint16_t)(x ? (limited ^ sign) - sign : 0));
    }
    std::memcpy(to, v, 128);
    c.r[3] += 128;
    c.r[4] += 128;
    return true;
}

// A block of the picture is two halves of 32 bytes (4 rows of 8), one tile row apart.

// 801f4ff8: adds the differences.
bool vid_add(Context& c) {
    uint8_t* const half[2] = {mem(c, c.r[11], 32), mem(c, c.r[12], 32)};
    const uint8_t* const by = mem(c, c.r[15], 128);
    if (!half[0] || !half[1] || !by || c.spr[918] != 0x40004u || c.spr[919] != 0x70000u) return false;
    for (int h = 0; h < 2; h++) {
        uint8_t px[32];
        int16_t d[32];
        std::memcpy(px, half[h], 32);
        std::memcpy(d, by + h * 64, 64);
        for (int i = 0; i < 32; i++) {
            const int32_t v = px[i] + (int16_t)__builtin_bswap16((uint16_t)d[i]);
            px[i] = (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v);
        }
        std::memcpy(half[h], px, 32);
    }
    c.r[11] += 24;
    c.r[12] += 24;
    c.r[15] += 112;
    return true;
}

// 801f5334: the average of two blocks, rounded up.
bool vid_average(Context& c) {
    const uint32_t a = c.r[11], b = c.r[12], down = c.r[8];
    uint8_t* const to[2] = {mem(c, a, 32), mem(c, a + down, 32)};
    const uint8_t* const with[2] = {mem(c, b, 32), mem(c, b + down, 32)};
    if (!to[0] || !to[1] || !with[0] || !with[1] || c.spr[919] != 0x40004u || c.f[8].x != .5 || c.f[8].y != .5) return false;
    for (int h = 0; h < 2; h++) {
        uint8_t x[32], y[32];
        std::memcpy(x, to[h], 32);
        std::memcpy(y, with[h], 32);
        for (int i = 0; i < 32; i++) x[i] = (uint8_t)((x[i] + y[i] + 1) >> 1);
        std::memcpy(to[h], x, 32);
    }
    c.r[11] = a + 24;
    c.r[12] = b + 24;
    c.r[15] = a + down + 24;
    c.r[16] = b + down + 24;
    return true;
}

// 801f6cf4: a block from the picture before, moved by half pixels. Pictures lie in tiles of 8 x 4.
bool vid_move(Context& c) {
    const uint32_t stride = c.r[5], from = c.r[4], dst = c.r[3] + (c.r[6] * 4 & 0xFFE0u) + c.r[7] * stride;
    const uint8_t* const vec = mem(c, c.r[8], 8);
    uint8_t* const half[2] = {mem(c, dst & ~31u, 32), mem(c, (dst + stride * 4) & ~31u, 32)};
    if (!vec || !half[0] || !half[1] || ((dst | stride * 4) & 31) || c.r[9] > 1) return false;
    const int32_t mx = (int32_t)g32(vec), my = (int32_t)g32(vec + 4);
    const bool hx = mx & 1, hy = my & 1;
    // As the original divides: towards zero.
    const uint32_t x = c.r[6] + (uint32_t)((mx - hx) / 2), y = c.r[7] + (uint32_t)((my - hy) / 2);
    const uint32_t column = x * 4 & ~31u, skip = x & 7;
    uint8_t px[9][16];
    for (uint32_t i = 0; i < 8u + hy; i++) {
        const uint8_t* const row = ram(c, from + stride * ((y + i) & ~3u) + ((y + i) & 3) * 8 + column, 40);
        if (!row) return false;
        uint8_t line[24] = {};
        std::memcpy(line, row, 8);
        std::memcpy(line + 8, row + 32, 8);
        std::memcpy(px[i], line + skip, 16);
    }
    const int32_t less = (int32_t)c.r[9];
    uint8_t out[64];
    for (int i = 0; i < 8; i++) {
        const uint8_t *const p = px[i], *const n = px[i + hy];
        uint8_t* const o = out + i * 8;
        if (!hx && !hy) std::memcpy(o, p, 8);
        else if (hx && hy)
            for (int k = 0; k < 8; k++) o[k] = (uint8_t)((p[k] + p[k + 1] + n[k] + n[k + 1] + 2 - less) >> 2);
        else
            for (int k = 0; k < 8; k++) o[k] = (uint8_t)((p[k] + n[k + hx] + 1 - less) >> 1);
    }
    std::memcpy(half[0], out, 32);
    std::memcpy(half[1], out + 32, 32);
    c.r[3] = dst + stride * 4 + 32;
    return true;
}

// 801f477c: the inverse transform, first along the rows, then along the columns, all 8 at once.
// Single-precision steps in the order of the original, so that the rounding is the same.
struct Eight {
    float v[8];
    friend FEPOR_INLINE Eight operator+(Eight a, Eight b) { for (int i = 0; i < 8; i++) a.v[i] += b.v[i]; return a; }
    friend FEPOR_INLINE Eight operator-(Eight a, Eight b) { for (int i = 0; i < 8; i++) a.v[i] -= b.v[i]; return a; }
    friend FEPOR_INLINE Eight operator*(Eight a, float b) { for (int i = 0; i < 8; i++) a.v[i] *= b; return a; }
};
FEPOR_INLINE Eight madd(Eight a, float b, Eight c) { for (int i = 0; i < 8; i++) a.v[i] = __builtin_fmaf(a.v[i], b, c.v[i]); return a; }
FEPOR_INLINE Eight msub(Eight a, float b, Eight c) { for (int i = 0; i < 8; i++) a.v[i] = __builtin_fmaf(a.v[i], b, -c.v[i]); return a; }

FEPOR_INLINE void vid_butterfly(Eight* x, const float* k) {  // k: the constants of f24 to f31
    const Eight a = msub(x[1], k[7], x[7] * k[1]), d = madd(x[7], k[7], x[1] * k[1]);
    const Eight b = msub(x[5], k[3], x[3] * k[5]), e = madd(x[3], k[3], x[5] * k[5]);
    const Eight s = (x[0] + x[4]) * k[4], t = (x[0] - x[4]) * k[4];
    const Eight g = msub(x[2], k[6], x[6] * k[2]), h = madd(x[6], k[6], x[2] * k[2]);
    const Eight p = d + e, q = a + b, r = s + h, u = s - h, w = t + g, z = t - g;
    const Eight m = a - b, n = d - e, i = (n - m) * k[0], j = (n + m) * k[0];
    x[0] = r + p, x[1] = w + j, x[2] = z + i, x[3] = u + q;
    x[4] = u - q, x[5] = z - i, x[6] = w - j, x[7] = r - p;
}

bool vid_transform(Context& c) {
    constexpr uint32_t kConstants = 0x801F4AE8u, kScratch = 0x803CE678u;
    uint8_t* const at = mem(c, c.r[3], 128);
    if (!at) return false;
    const uint8_t* const table = c.ram + (kConstants & 0x3FFFFFFFu);
    float k[10];
    for (int i = 0; i < 10; i++) k[i] = gf(table + i * 4);
    int16_t in[64];
    std::memcpy(in, at, 128);
    Eight x[8];
    for (int row = 0; row < 8; row++)
        for (int i = 0; i < 8; i++) x[i].v[row] = (float)(int16_t)__builtin_bswap16((uint16_t)in[row * 8 + i]);
    vid_butterfly(x, k);
    Eight y[8];
    for (int row = 0; row < 8; row++)
        for (int i = 0; i < 8; i++) y[row].v[i] = x[i].v[row];
#if !defined(__SWITCH__)  // nothing reads it again; for the comparison only
    for (int i = 0; i < 64; i++) p32(c.ram + (kScratch & 0x3FFFFFFFu) + i * 4, std::bit_cast<uint32_t>(y[i / 8].v[i % 8]));
#else
    (void)kScratch;
#endif
    vid_butterfly(y, k);
    int16_t out[64];
    for (int row = 0; row < 8; row++)
        for (int i = 0; i < 8; i++) {
            float v = y[row].v[i] + k[8];
            const float down = v + k[9];
            v = v >= 0.f ? v : down;
            const int32_t whole = v <= -32768.f ? -32768 : v >= 32767.f ? 32767 : (int32_t)v;
            out[row * 8 + i] = (int16_t)__builtin_bswap16((uint16_t)whole);
        }
    std::memcpy(at, out, 128);
    return true;
}

// ---- The bodies of skaters and pedestrians: vertices are x y z and the normal, six 16-bit numbers

constexpr uint32_t kVertex = 12;
constexpr uint32_t kSigned16 = 7;  // number format in a GQR

// 2^scale of a GQR half.
FEPOR_INLINE float gqr_scale(uint32_t half, bool store) {
    const int s = int32_t(half << 18) >> 26;
    return std::bit_cast<float>(uint32_t(127 + (store ? s : -s)) << 23);
}
struct Skin {
    float load, store, weight;
#if defined(__aarch64__)
    using V = float32x4_t;
    static V set(const uint8_t* p) { return V{gf(p), gf(p + 4), gf(p + 8), 0}; }
    static V madd(V a, float b, V c) { return vfmaq_n_f32(c, a, b); }
    static V mul(V a, float b) { return vmulq_n_f32(a, b); }
#else
    struct V { float v[3]; };
    static V set(const uint8_t* p) { return {{gf(p), gf(p + 4), gf(p + 8)}}; }
    static V madd(V a, float b, V c) {
        for (int i = 0; i < 3; i++) c.v[i] = fused(a.v[i], b, c.v[i]);
        return c;
    }
    static V mul(V a, float b) {
        for (float& x : a.v) x *= b;
        return a;
    }
#endif
    struct Matrix {
        V x, y, z, move;
        explicit Matrix(const uint8_t* m) : x(set(m)), y(set(m + 12)), z(set(m + 24)), move(set(m + 36)) {}
    };
    struct Vertex { V at, normal; };

    // Only for the number formats the game uses here.
    bool take(const Context& c) {
        const uint32_t v = c.spr[918], w = c.spr[919];
        if ((c.spr[kSprGqr0] & kGqrInteger) || (v & 7) != kSigned16 || (v >> 16 & 7) != kSigned16 || (w >> 16 & 7) != kSigned16) return false;
        load = gqr_scale(v >> 16, false);
        store = gqr_scale(v, true);
        weight = gqr_scale(w >> 16, false);
        return true;
    }
    FEPOR_INLINE Vertex turn(const Matrix& m, const float* n) const {
        const V at = madd(m.z, n[2], madd(m.y, n[1], madd(m.x, n[0], m.move)));
        return {at, madd(m.z, n[5], madd(m.y, n[4], mul(m.x, n[3])))};
    }
    FEPOR_INLINE void read(const uint8_t* p, float* n) const {
#if defined(__aarch64__)
        // Two overlapping halves: never past the end of the vertex.
        const int16x4_t a = vreinterpret_s16_u8(vrev16_u8(vld1_u8(p))), b = vreinterpret_s16_u8(vrev16_u8(vld1_u8(p + 4)));
        vst1q_f32(n, vmulq_n_f32(vcvtq_f32_s32(vmovl_s16(a)), load));
        vst1q_f32(n + 2, vmulq_n_f32(vcvtq_f32_s32(vmovl_s16(b)), load));
#else
        for (int i = 0; i < 6; i++) n[i] = float(gs16(p + 2 * i)) * load;
#endif
    }
    FEPOR_INLINE void write(uint8_t* p, const Vertex& v) const {
#if defined(__aarch64__)
        const int16x4_t a = vqmovn_s32(vcvtq_s32_f32(vmulq_n_f32(v.at, store)));
        const int16x4_t b = vqmovn_s32(vcvtq_s32_f32(vmulq_n_f32(v.normal, store)));
        const uint64_t lo = vget_lane_u64(vreinterpret_u64_u8(vrev16_u8(vreinterpret_u8_s16(a))), 0) & 0xFFFFFFFFFFFFull;
        const uint64_t hi = vget_lane_u64(vreinterpret_u64_u8(vrev16_u8(vreinterpret_u8_s16(b))), 0);
        const uint64_t first = lo | hi << 48;
        const uint32_t last = uint32_t(hi >> 16);
        std::memcpy(p, &first, 8);
        std::memcpy(p + 8, &last, 4);
#else
        for (int i = 0; i < 6; i++) {
            const float x = (i < 3 ? v.at.v[i] : v.normal.v[i - 3]) * store;
            const int32_t n = x != x ? 0 : x <= -32768.0f ? -32768 : x >= 32767.0f ? 32767 : int32_t(x);
            p[2 * i] = uint8_t(n >> 8), p[2 * i + 1] = uint8_t(n);
        }
#endif
    }
};
constexpr uint32_t kMostVertices = 0x10000;
FEPOR_INLINE bool apart(const uint8_t* a, const uint8_t* b, size_t n) { return a == b || a + n <= b || b + n <= a; }

// One bone: (matrix, from, to, count)
bool skin_one(Context& c) {
    const uint32_t n = c.r[6];
    if (n < 2 || n > kMostVertices) return false;
    const uint8_t *m = ram(c, c.r[3], 48), *from = ram(c, c.r[4], n * kVertex);
    uint8_t* to = ram(c, c.r[5], n * kVertex);
    Skin k;
    if (!m || !from || !to || !apart(from, to, n * kVertex) || !k.take(c)) return false;
    const Skin::Matrix a(m);
    float v[6];
    for (uint32_t i = 0; i < n; i++, from += kVertex, to += kVertex) {
        k.read(from, v);
        k.write(to, k.turn(a, v));
    }
    ticks(c, n - 1);
    return true;
}

// Two bones: (matrix, matrix, two weights for each vertex, from, to, count)
bool skin_two(Context& c) {
    const uint32_t n = c.r[8];
    if (n < 2 || n > kMostVertices) return false;
    const uint8_t *m0 = ram(c, c.r[3], 48), *m1 = ram(c, c.r[4], 48), *w = ram(c, c.r[5], n * 4), *from = ram(c, c.r[6], n * kVertex);
    uint8_t* to = ram(c, c.r[7], n * kVertex);
    Skin k;
    if (!m0 || !m1 || !w || !from || !to || !apart(from, to, n * kVertex) || !k.take(c)) return false;
    const Skin::Matrix a(m0), b(m1);
    float v[6];
    for (uint32_t i = 0; i < n; i++, from += kVertex, to += kVertex, w += 4) {
        k.read(from, v);
        const float w0 = float(gs16(w)) * k.weight, w1 = float(gs16(w + 2)) * k.weight;
        const Skin::Vertex p = k.turn(a, v), q = k.turn(b, v);
        k.write(to, {Skin::madd(q.at, w1, Skin::mul(p.at, w0)), Skin::madd(q.normal, w1, Skin::mul(p.normal, w0))});
    }
    ticks(c, n - 1);
    return true;
}

// A third bone, added to some vertices: (matrix, count, from, to, which, weights)
bool skin_add(Context& c) {
    const uint32_t n = c.r[4];
    if (n < 1 || n > kMostVertices) return false;
    const uint8_t *m = ram(c, c.r[3], 48), *from = ram(c, c.r[5], n * kVertex), *which = ram(c, c.r[7], n * 2), *w = ram(c, c.r[8], n * 2);
    uint8_t* to = ram(c, c.r[6], 0x10000 * kVertex);
    Skin k;
    if (!m || !from || !to || !which || !w || !k.take(c)) return false;
    const Skin::Matrix a(m);
    float v[6], old[6];
    for (uint32_t i = 0; i < n; i++, from += kVertex, which += 2, w += 2) {
        uint8_t* const o = to + uint32_t(which[0] << 8 | which[1]) * kVertex;
        k.read(from, v);
        k.read(o, old);
        const float by = float(gs16(w)) * k.weight;
        const Skin::Vertex p = k.turn(a, v);
        k.write(o, {Skin::madd(p.at, by, Skin::V{old[0], old[1], old[2]}), Skin::madd(p.normal, by, Skin::V{old[3], old[4], old[5]})});
    }
    ticks(c, n - 1);
    return true;
}

// ---- What the camera sees: spheres of x y z and radius

constexpr uint32_t kView = 0x8034E2CCu;        // the camera: its matrix is at +0x2c, the edges of the picture at +0x130
constexpr uint32_t kHiders = 0x8034BFF0u;      // large walls: five planes each, and how much they hid
constexpr uint32_t kHiderSize = 0x5C, kHiderHits = 0x50, kMostHiders = 64;
constexpr uint32_t kHiderSet = 0x80405478u, kHiderCount = 0x8040547Cu;

struct View {
    float m[12], left, up, side, over, near, far;
    explicit View(const uint8_t* p) {
        for (int i = 0; i < 12; i++) m[i] = gf(p + 0x2C + 4 * i);
        left = gf(p + 0x130), up = gf(p + 0x134), side = gf(p + 0x138), over = gf(p + 0x13C), near = gf(p + 0x140), far = gf(p + 0x144);
    }
    FEPOR_INLINE bool sees(const uint8_t* s) const {
        const float x = gf(s), y = gf(s + 4), z = gf(s + 8), r = gf(s + 12);
        const auto row = [&](const float* w) { return fused(w[2], z, w[0] * x) + fused(w[3], 1.0f, w[1] * y); };
        const float pz = row(m + 8);
        if (r < pz - near || r < far - pz) return false;
        const float px = row(m), a = left * pz, b = side * px;
        if (r < a - b || r < a + b) return false;
        const float py = row(m + 4), d = over * py, e = up * pz;
        return !(r < e - d || r < e + d);
    }
};

// Behind a wall? Counts it there.
FEPOR_INLINE bool hidden(const uint8_t* s, uint8_t* walls, uint32_t count, uint32_t set, uint32_t by) {
    const float x = gf(s), y = gf(s + 4), z = gf(s + 8), r = -gf(s + 12);
    for (uint32_t i = 0; i < count; i++) {
        const uint8_t* p = walls + i * kHiderSize;
        int k = 0;
        for (; k < 5; k++, p += 16)
            if (fused(gf(p + 8), z, fused(gf(p), x, gf(p + 4) * y)) - gf(p + 12) >= r) break;
        if (k < 5) continue;
        uint8_t* const hits = walls + i * kHiderSize + kHiderHits + set * 4;
        p32(hits, g32(hits) + by);
        return true;
    }
    return false;
}

bool sphere_seen(Context& c) {  // (sphere)
    const uint8_t* s = ram(c, c.r[3], 16);
    if (!s || (c.spr[kSprGqr0] & kGqrInteger)) return false;
    c.r[3] = View(ram(c, kView, 0x148)).sees(s);
    return true;
}
bool sphere_hidden(Context& c) {  // (sphere, how much to count)
    const uint8_t* s = ram(c, c.r[3], 16);
    const uint32_t count = g32(ram(c, kHiderCount, 4)), set = g32(ram(c, kHiderSet, 4));
    if (!s || count > kMostHiders || set > 2) return false;
    c.r[3] = hidden(s, ram(c, kHiders, kMostHiders * kHiderSize), count, set, c.r[4]);
    return true;
}

// Marks which parts of a model or a level to draw: (model, flags). Hundreds of them in different
// places of memory for each picture: ask for the next ones early.
bool mark_seen(Context& c) {
    const uint8_t* model = ram(c, c.r[3], 0x58);
    if (!model || (c.spr[kSprGqr0] & kGqrInteger)) return false;
    const uint32_t n = uint32_t(model[0x56] << 8 | model[0x57]);
    const uint8_t* list = ram(c, g32(model + 0x50), n * 4 + 4);
    const uint32_t walls = g32(ram(c, kHiderCount, 4)), set = g32(ram(c, kHiderSet, 4));
    const bool behind = c.r[4] & 4;
    if (!list || (behind && (walls > kMostHiders || set > 2))) return false;
    constexpr uint32_t kPart = 0x14;
    for (uint32_t i = 0; i < n; i++)
        if (!ram(c, g32(list + 4 * i), kPart)) return false;
    const uint8_t* const camera = ram(c, kView, 0x1C0);
    uint8_t* const wall = ram(c, kHiders, kMostHiders * kHiderSize);
    const View view(camera);
    const uint32_t groups = g32(camera + 0x1BC);
    uint32_t seen = 0;
    for (uint32_t i = 0; i < n; i++) {
        if (i + 12 < n) __builtin_prefetch(ram(c, g32(list + 4 * i + 48), kPart), 1);
        if (i + 6 < n)
            if (const uint8_t* s = ram(c, g32(ram(c, g32(list + 4 * i + 24), kPart) + 0x10), 0x20)) __builtin_prefetch(s + 0x10);
        uint8_t* const part = ram(c, g32(list + 4 * i), kPart);
        uint32_t flags = uint32_t(part[4] << 8 | part[5]);
        bool on = false;
        if ((flags & 2) && (g32(part + 8) & groups)) {
            const uint8_t* s = ram(c, g32(part + 0x10), 0x20);
            on = s && view.sees(s + 0x10) && !(behind && hidden(s + 0x10, wall, walls, set, 1));
        }
        seen += on;
        flags = on ? flags | 8 : flags & 0xFFF7u;
        part[4] = uint8_t(flags >> 8), part[5] = uint8_t(flags);
    }
    c.r[3] = seen;
    ticks(c, n);
    return true;
}

// ---- Is a box in the light of a shadow? Its eight corners through the matrix of the light, against -1 to 1.

constexpr float kFarthest = 1e6f;  // the game's empty box is larger
FEPOR_INLINE bool in_light(const uint8_t* matrix, const float (&low)[3], const float (&high)[3]) {
    float m[8];
    for (int i = 0; i < 8; i++) m[i] = gf(matrix + 4 * i);
    uint32_t outside = 0xFF;
    for (uint32_t i = 0; i < 8 && outside; i++) {
        const float x = (i & 4 ? high : low)[0], y = (i & 2 ? high : low)[1], z = (i & 1 ? high : low)[2];
        const float px = fused(m[2], z, m[0] * x) + fused(m[3], 1.0f, m[1] * y);
        const float py = fused(m[6], z, m[4] * x) + fused(m[7], 1.0f, m[5] * y);
        outside &= (px > 1.0f ? 1u : px < -1.0f ? 2u : 0u) | (py > 1.0f ? 4u : py < -1.0f ? 8u : 0u);
    }
    return !outside;
}
bool box_in_light(Context& c) {  // (matrix, box)
    const uint8_t *m = ram(c, c.r[3], 48), *b = ram(c, c.r[4], 28);
    if (!m || !b || (c.spr[kSprGqr0] & kGqrInteger)) return false;
    c.r[3] = in_light(m, {gf(b), gf(b + 4), gf(b + 8)}, {gf(b + 16), gf(b + 20), gf(b + 24)});
    return true;
}
// sqrtf of the game's maths library: newlib's, which finds the root bit by bit, rounded to nearest.
bool square_root(Context& c) {
    const float x = float(c.f[1].x);
    if (x == 0) return true;
    if (!(x >= 0x1p-126f && x <= 0x1.fffffep127f)) return false;
    c.f[1].x = double(std::sqrt(x));  // the other half of the register stays
    return true;
}

bool sphere_in_light(Context& c) {  // (matrix, sphere): its box
    const uint8_t *m = ram(c, c.r[3], 48), *s = ram(c, c.r[4], 16);
    if (!m || !s || (c.spr[kSprGqr0] & kGqrInteger)) return false;
    const float r = gf(s + 12);
    float low[3], high[3];
    for (int i = 0; i < 3; i++) {
        const float at = gf(s + 4 * i);
        low[i] = at - r, high[i] = at + r;
        if (!(low[i] <= high[i]) || low[i] < -kFarthest || high[i] > kFarthest) return false;
    }
    c.r[3] = in_light(m, low, high);
    return true;
}

// ---- Collision: does a line meet a triangle? (start, line, corner, corner, corner, where to put how far along)
// Called for every triangle near a wheel, a wall or the camera.
bool line_hits(Context& c) {
    constexpr uint32_t kNumbers = 0x80257B28u;  // 0, the smallest determinant, the slack of an edge, 1
    const uint8_t *s = ram(c, c.r[3], 16), *d = ram(c, c.r[4], 16), *a = ram(c, c.r[5], 16), *b = ram(c, c.r[6], 16), *e = ram(c, c.r[7], 16);
    uint8_t* const where = ram(c, c.r[8], 4);
    if (!s || !d || !a || !b || !e || !where) return false;
    const uint8_t* const number = ram(c, kNumbers, 16);
    const float ax = gf(a), ay = gf(a + 4), az = gf(a + 8), dx = gf(d), dy = gf(d + 4), dz = gf(d + 8);
    const float bx = gf(b) - ax, by = gf(b + 4) - ay, bz = gf(b + 8) - az;
    const float ex = gf(e) - ax, ey = gf(e + 4) - ay, ez = gf(e + 8) - az;
    const float px = fused(dy, ez, -(dz * ey)), py = fused(dz, ex, -(dx * ez)), pz = fused(dx, ey, -(dy * ex));
    const float det = fused(bz, pz, fused(bx, px, by * py));
    const float zero = gf(number);
    c.r[3] = 0;
    if (det < gf(number + 4)) return true;
    const float sx = gf(s) - ax, sy = gf(s + 4) - ay, sz = gf(s + 8) - az;
    const float u = fused(sz, pz, fused(sx, px, sy * py)), most = det * gf(number + 8);
    if (u < zero || u > most) return true;
    const float qx = fused(sy, bz, -(sz * by)), qy = fused(sz, bx, -(sx * bz)), qz = fused(sx, by, -(sy * bx));
    const float v = fused(dz, qz, fused(dx, qx, dy * qy));
    if (v < zero || u + v > most) return true;
    const float one = gf(number + 12), t = fused(ez, qz, fused(ex, qx, ey * qy)) * (one / det);
    pf(where, t);
    c.r[3] = t <= one && t >= zero;
    return true;
}

// ---- Loading.

// Copies between main memory and the audio memory. The game does them 16 KB at a time and waits for each.
constexpr uint32_t kCopyDone = 0u - 0x6C3Cu;  // from r13: the last transfer is over
bool to_audio_memory(Context& c) {  // (where, from, size): whole lines of 32 bytes
    const uint32_t n = (c.r[5] + 31) & ~31u;
    const uint8_t* const from = ram(c, c.r[4], n);
    uint8_t* const to = fepor::rt::machine().hw.aram(c.r[3] & ~31u, n);
    uint8_t* const done = ram(c, c.r[13] + kCopyDone, 4);
    if (!from || !to || !done || c.r[5] > (16u << 20)) return false;
    std::memcpy(to, from, n);
    p32(done, 1);
    ticks(c, n / 64);
    return true;
}
bool from_audio_memory(Context& c) {  // (where, from, size)
    const uint32_t n = c.r[5];
    if (n > (16u << 20)) return false;
    uint8_t* const to = ram(c, c.r[3], n);
    const uint8_t* const from = fepor::rt::machine().hw.aram(c.r[4], n);
    uint8_t* const done = ram(c, c.r[13] + kCopyDone, 4);
    if (!to || !from || !done) return false;
    if (n) {
        std::memcpy(to, from, n);
        fepor::memory_written(c.r[3] & 0x3FFFFFFFu, n);
        p32(done, 1);
    }
    ticks(c, n / 64);
    return true;
}

// Animations are read from the audio memory piece by piece, some 270 for each picture, and the game stands still
// until the interrupt says that a piece has arrived. Copy it at once instead. Only when no other transfer is under
// way: one of them may be on the way to the same place.
bool request_audio_memory(Context& c) {  // (request, owner, direction, priority, from, to, size, what to call then)
    constexpr uint32_t kPieceArrived = 0x800227FCu;           // clears the byte the game waits for
    constexpr uint32_t kArriving = 0u - 0x7D30u;              // from r13: that byte
    constexpr uint32_t kQueues = 0u - 0x6820u;                // from r13: waiting (two lists), then what runs now
    if (c.r[10] != kPieceArrived || c.r[5] != 1) return false;
    const uint32_t n = c.r[9];
    const uint8_t* const busy = ram(c, c.r[13] + kQueues, 0x20);
    uint8_t* const arriving = ram(c, c.r[13] + kArriving, 1);
    if (!busy || !arriving || !n || n > 0x10000 || ((n | c.r[7] | c.r[8]) & 31)) return false;
    if (g32(busy) | g32(busy + 8) | g32(busy + 0x18) | g32(busy + 0x1C)) return false;
    uint8_t* const to = ram(c, c.r[8], n);
    const uint8_t* const from = fepor::rt::machine().hw.aram(c.r[7], n);
    if (!to || !from) return false;
#ifndef __SWITCH__
    if (static const bool check = std::getenv("FEPOR_PIECE_CHECK"); check) {  // leave it to the game and look later (one wrong per level load: its buffer is reused)
        static std::vector<uint8_t> want;
        static const uint8_t* at = nullptr;
        static unsigned right = 0, wrong = 0;
        if (at) ++(std::memcmp(at, want.data(), want.size()) ? wrong : right);
        if ((right + wrong) % 5000 == 1) std::fprintf(stderr, "pieces: %u right, %u wrong\n", right, wrong);
        want.assign(from, from + n), at = to;
        return false;
    }
#endif
    std::memcpy(to, from, n);
    fepor::memory_written(c.r[8] & 0x3FFFFFFFu, n);
    *arriving = 0;
    return true;
}

// Every script is packed (LZSS, 4 KB back, 3 to 18 bytes) when it is loaded. The game looks for the longest
// match in a tree; here lists of the places where the same three bytes begin. The packed text is as valid.
// Returns the packed size. out must have room for size * 9 / 8 + 2 bytes.
uint32_t pack_script(const uint8_t* in, uint32_t size, uint8_t* out) {
    constexpr uint32_t kRing = 4096, kStart = 0xFEE, kFar = 4078, kLongest = 18, kSlots = 4096;
    constexpr int kTries = 128;
    static int32_t first[kSlots];
    static int32_t before[kRing];  // of a place: the one before it with the same bytes
    std::fill(std::begin(first), std::end(first), -1);
    const auto slot = [&](uint32_t i) { return ((uint32_t(in[i]) << 16 | uint32_t(in[i + 1]) << 8 | in[i + 2]) * 2654435761u) >> 20; };
    uint32_t n = 0, flags = 0;
    int items = 8;
    for (uint32_t i = 0; i < size;) {
        if (items == 8) out[flags = n++] = 0, items = 0;
        const uint32_t most = std::min(kLongest, size - i);
        uint32_t length = 2, place = 0;
        if (most >= 3) {
            int tries = kTries;
            for (int32_t p = first[slot(i)]; p >= 0 && i - uint32_t(p) <= kFar && tries--; p = before[uint32_t(p) % kRing]) {
                if (in[uint32_t(p) + length] != in[i + length] || std::memcmp(in + p, in + i, 3)) continue;
                uint32_t k = 3;
                while (k < most && in[uint32_t(p) + k] == in[i + k]) k++;
                if (k <= length) continue;
                length = k, place = uint32_t(p);
                if (k == most) break;
            }
        }
        const uint32_t step = length > 2 ? length : 1;
        if (length > 2) {
            const uint32_t at = (kStart + place) % kRing;
            out[n++] = uint8_t(at);
            out[n++] = uint8_t((at >> 4 & 0xF0) | (length - 3));
        } else {
            out[flags] |= uint8_t(1u << items);
            out[n++] = in[i];
        }
        items++;
        for (const uint32_t end = i + step; i < end; i++) {
            if (i + 3 > size) continue;
            int32_t& head = first[slot(i)];
            before[i % kRing] = head;
            head = int32_t(i);
        }
    }
    return n;
}
bool pack(Context& c) {  // (from, to, size)
    const uint32_t size = c.r[5];
    if (size == 0 || size > (1u << 20)) return false;
    const uint8_t* const in = ram(c, c.r[3], size);
    if (!in) return false;
    static std::vector<uint8_t> packed;
    if (packed.size() < size * 9 / 8 + 8) packed.resize(size * 9 / 8 + 8);
    const uint32_t n = pack_script(in, size, packed.data());
    uint8_t* const out = ram(c, c.r[4], n);
    if (!out) return false;
    if (n < size) std::memcpy(out, packed.data(), n);  // else the game keeps the script as it is
#ifndef __SWITCH__
    static const bool test = std::getenv("FEPOR_LOAD_CHECK") != nullptr;
    static unsigned long long scripts = 0, before = 0, ours = 0, theirs = 0, wrong = 0;
    if (test) {
        std::vector<uint8_t> ring(4096, 0x20), back;
        uint32_t at = 0xFEE, p = 0;
        const auto put = [&](uint8_t b) { back.push_back(b), ring[at] = b, at = (at + 1) & 4095; };
        for (uint32_t bits = 0; p < n;) {
            if (((bits >>= 1) & 0x100) == 0) bits = packed[p++] | 0xFF00u;
            if (p >= n) break;
            if (bits & 1) put(packed[p++]);
            else {
                const uint32_t from = packed[p] | (packed[p + 1] & 0xF0u) << 4, count = (packed[p + 1] & 15u) + 3;
                p += 2;
                for (uint32_t k = 0; k < count; k++) put(ring[(from + k) & 4095]);
            }
        }
        wrong += back.size() != size || std::memcmp(back.data(), in, size) != 0;
        Context copy = c;
        f_8000a8c4_exact(copy);
        scripts++, before += size, ours += n, theirs += copy.r[3];
        if (n < size) std::memcpy(out, packed.data(), n);
        if (scripts % 500 == 0)
            std::fprintf(stderr, "pack check: %llu scripts, %llu bytes, ours %llu, the game's %llu, wrong %llu\n", scripts, before, ours, theirs, wrong);
    }
#endif
    c.r[3] = n;
    ticks(c, size / 16);
    return true;
}

// The other way: from the audio memory. The game fetches every byte through a function and a window of 16 KB.
#ifndef __SWITCH__
uint32_t unpacked_from = 0, unpacked_to = 0;  // for check()
#endif
bool unpack(Context& c) {  // (from, to, packed size)
    constexpr uint32_t kRing = 0x802E6584u, kWindow = 0x4000;
    constexpr uint32_t kFrom = 0u - 0x6CD0u, kSize = 0u - 0x7F88u, kLeft = 0u - 0x7F84u, kAt = 0u - 0x7F80u;  // from r13
    const uint32_t n = c.r[5];
    uint8_t* const ring = ram(c, kRing, 4096);
    uint8_t* const to = ram(c, c.r[4], 1);
    const uint8_t* const from = fepor::rt::machine().hw.aram(c.r[3], n);
    uint8_t* const here = ram(c, c.r[13] - 0x8000u, 0x8000u);
    if (!ring || !to || !from || !here || !n || n > (16u << 20)) return false;
    const auto own = [&](uint32_t offset) { return here + (offset + 0x8000u); };
    if (g32(own(kLeft))) return false;
    std::memset(ring, 0x20, 0xFEE);
    const uint8_t* in = from;
    const uint8_t* const end = from + n;
    uint8_t* out = to;
    uint8_t* const last = c.ram + kRamSize - 18;
    uint32_t w = 0xFEE, flags = 0;
    while (out <= last) {
        flags >>= 1;
        if (!(flags & 0x100)) {
            if (in == end) break;
            flags = *in++ | 0xFF00u;
        }
        if (in == end) break;
        if (flags & 1) {
            ring[w] = *out++ = *in++;
            w = (w + 1) & 0xFFF;
            continue;
        }
        const uint32_t low = *in++, high = in == end ? 0 : *in++;
        uint32_t place = low | (high << 4 & 0xF00);
        for (uint32_t k = (high & 15) + 3; k; k--, place++) {
            ring[w] = *out++ = ring[place & 0xFFF];
            w = (w + 1) & 0xFFF;
        }
    }
#ifndef __SWITCH__
    unpacked_from = uint32_t(to - c.ram), unpacked_to = uint32_t(out - c.ram);
#endif
    const uint32_t windows = (n + kWindow - 1) / kWindow;
    p32(own(kFrom), c.r[3] + windows * kWindow);
    p32(own(kSize), n - windows * kWindow);
    p32(own(kLeft), 0);
    p32(own(kAt), n - (windows - 1) * kWindow);
    p32(ram(c, c.r[13] + kCopyDone, 4), 1);
    ticks(c, uint32_t(out - to) / 16);
    return true;
}

// Takes the triangles out of a part of a skater that lie under clothes. The list has them for all the parts, by part:
// 12 bytes each, the part at 4. For every triangle the game went through the parts before this one again. That was
// 80 ms each time a menu made a skater. Give it the places of this part only.
bool hide_under_clothes(Context& c) {  // (mask, list, its length, part)
    const uint8_t* const part = ram(c, c.r[6], 0x14);
    const uint8_t* const strip = part ? ram(c, g32(part + 0x10), 0x30) : nullptr;
    const uint32_t n = c.r[5];
    const uint8_t* const list = n < 0x100000 ? ram(c, c.r[4], n * 12) : nullptr;
    if (!strip || !list || !n) return false;
    const uint32_t mine = g32(strip + 0x2C), mask = c.r[3];
    const auto of = [&](uint32_t i) { return uint32_t(list[i * 12 + 4] << 8 | list[i * 12 + 5]); };
    uint32_t first = n, end = 0;
    for (uint32_t i = 0; i < n; i++) {
        if (!(g32(list + i * 12) & mask)) continue;
        if (of(i) > mine) break;
        if (of(i) == mine) first = std::min(first, i), end = i + 1;
    }
    c.r[5] = end > first ? end - first : 0;
    if (c.r[5]) c.r[4] += first * 12;
    f_80078690_exact(c);
    return true;
}

// The names in scripts, each kept once. The game compares a new one with all before it.
bool find_name(Context& c) {  // (text)
    constexpr uint32_t kList = 0u - 0x7998u, kCount = 0u - 0x7994u, kFree = 0u - 0x79A0u;  // from r13
    static std::unordered_map<uint32_t, uint32_t> places;
    static uint32_t list_was = 0, known = 0;
    const uint32_t list = g32(ram(c, c.r[13] + kList, 4)), count = g32(ram(c, c.r[13] + kCount, 4));
    const uint8_t *const all = ram(c, list, 8), *const text = ram(c, c.r[3], 1);
    if (!all || !text || count > 100000 || !ram(c, list, (count + 1) * 8)) return false;
    if (list != list_was || count < known) places.clear(), known = 0, list_was = list;
    for (; known < count; known++) places.emplace(g32(all + known * 8), known);
    uint32_t crc = 0xFFFFFFFFu, n = 0;
    for (; text[n]; n++) {
        crc ^= text[n];
        for (int i = 0; i < 8; i++) crc = crc >> 1 ^ (crc & 1 ? 0xEDB88320u : 0);
    }
    if (n == 0) return false;
    uint32_t result;
    if (const auto it = places.find(crc); it != places.end()) {
        if (g32(all + it->second * 8) != crc) {
            places.clear(), known = 0;
            return false;
        }
        result = g32(all + it->second * 8 + 4);
    } else {
        result = g32(ram(c, c.r[13] + kFree, 4));
        uint8_t* const to = ram(c, result, n + 1);
        if (!to) return false;
        std::memcpy(to, text, n + 1);
        p32(ram(c, c.r[13] + kFree, 4), result + n + 1);
        uint8_t* const entry = ram(c, list + count * 8, 8);
        p32(entry, crc), p32(entry + 4, result);
        p32(ram(c, c.r[13] + kCount, 4), count + 1);
    }
    c.r[3] = result;
    ticks(c, n);
    return true;
}

#if defined(__SWITCH__)
#define NATIVE(address, name)                                      \
    void f_##address(fepor::Context& __restrict c) {               \
        if (__builtin_expect(!name(c), 0)) f_##address##_exact(c); \
    }
#else
// Runs the original, then the native version from the same state, and compares.
// Everything below the stack pointer is scratch; r3 and f1 may be results.
void check(Context& c, bool (*fn)(Context&), HostFn exact, const char* name, unsigned& calls) {
    static const unsigned every = std::getenv("FEPOR_NATIVE_CHECK") ? std::atoi(std::getenv("FEPOR_NATIVE_CHECK")) : 0;
    static const bool off = std::getenv("FEPOR_NATIVE_OFF") != nullptr;
    static const char* const only = std::getenv("FEPOR_NATIVE_ONLY");  // names, and nothing else is compared
    static unsigned long long checks = 0, bad = 0, declined = 0;
    static bool busy = false;  // the original calls another function with a native version
    if (off || busy) return exact(c);
    // Undoing a run would also undo what the disc thread loads meanwhile.
    if (every == 0 || (only && !std::strstr(only, name)) || calls++ % every || fepor::rt::machine().hw.disc_loading()) {
        if (!fn(c)) exact(c);
        return;
    }
    static std::vector<uint8_t> before(kRamSize), after(kRamSize);
    const Context start = c;
    const uint32_t t = fepor_ticks;
    fepor_ticks = 1u << 30;
    std::memcpy(before.data(), c.ram, kRamSize);
    static uint8_t lcBefore[kLcSize], lcAfter[kLcSize];
    std::memcpy(lcBefore, fepor_lc, kLcSize);
    busy = true;
    exact(c);
    busy = false;
    std::memcpy(lcAfter, fepor_lc, kLcSize);
    std::memcpy(fepor_lc, lcBefore, kLcSize);
    const Context want = c;
    std::memcpy(after.data(), c.ram, kRamSize);
    // Undo only what changed: the disc thread may be loading into other memory.
    const auto word = [](const uint8_t* p) {
        uint32_t v;
        std::memcpy(&v, p, 4);
        return v;
    };
    std::vector<uint32_t> touched;
    for (uint32_t i = 0; i < kRamSize; i += 4)
        if (word(before.data() + i) != word(after.data() + i)) touched.push_back(i);
    for (uint32_t i : touched) std::memcpy(c.ram + i, before.data() + i, 4);
    std::memcpy(&c, &start, sizeof c);
    const bool done = fn(c);
    fepor_ticks = t;
    checks++;
    if (!done) {
        declined++;
        for (uint32_t i : touched) std::memcpy(c.ram + i, after.data() + i, 4);
        std::memcpy(fepor_lc, lcAfter, kLcSize);
        std::memcpy(&c, &want, sizeof c);
        std::fprintf(stderr, "native: %s declined\n", name);
        return;
    }
    const uint32_t sp = start.r[1] & 0x3FFFFFFFu;
    const uint32_t frame = fn == unpack || fn == hide_under_clothes ? 0xC000 : 0x400;
    uint32_t diffs = 0, first = 0, worst = 0;
    for (uint32_t i = 0; i < kRamSize; i += 4) {
        if (i + frame >= sp && i < sp + 8) continue;  // the original's own frame and its LR save
        const uint32_t x = g32(after.data() + i), y = g32(c.ram + i);
        if (x == y) continue;
        if (fn == unpack && (i + 3 < unpacked_from || i >= unpacked_to) && (i < 0x2E6584 || i >= 0x2E7584)) continue;  // the original waits for the audio memory meanwhile: clocks and lists of the system
        if (!diffs++) first = i;
        if (std::getenv("FEPOR_NATIVE_LIST")) std::fprintf(stderr, "diff %06x %08x %08x\n", i, x, y);
        const uint32_t u = x > y ? x - y : y - x;
        if (u > worst) worst = u;
    }
    for (uint32_t i = 0; i < kLcSize; i++)
        if (fepor_lc[i] != lcAfter[i]) { if (!diffs++) first = 0xE0000000u + i; }
    bool r3 = (fn == mtx_inv_xpose || fn == vid_dequant || fn == vid_move || fn == sphere_seen || fn == sphere_hidden || fn == mark_seen || fn == line_hits || fn == box_in_light || fn == sphere_in_light) && want.r[3] != c.r[3];
    if (fn == vid_add || fn == vid_average)
        for (int i = 11; i <= (fn == vid_add ? 15 : 16); i++) r3 |= i != 13 && i != 14 && want.r[i] != c.r[i];
    const bool f1 = fn == square_root && (want.f[1].x != c.f[1].x || want.f[1].y != c.f[1].y);
    if (diffs || r3 || f1) {
        bad++;
        std::fprintf(stderr, "native: %s DIFFERS words %u first %06x worst %x r3 %d f1 %d\n", name, diffs, first, worst,
                     r3, f1);
    }
    static std::map<std::string, unsigned> each;
    each[name]++;
    if (only && checks % 100 == 0)
        for (const auto& [n, k] : each) std::fprintf(stderr, "native: %s compared %u\n", n.c_str(), k);
    if (checks % (only ? 100 : 2000) == 0)
        std::fprintf(stderr, "native: %llu checks, %llu different, %llu declined\n", checks, bad, declined);
}
#define NATIVE(address, name)                              \
    void f_##address(fepor::Context& __restrict c) {       \
        static unsigned calls = 0;                         \
        check(c, name, f_##address##_exact, #name, calls); \
    }
#endif

}  // namespace

NATIVE(80203844, mtx_concat)
NATIVE(80203810, mtx_copy)
NATIVE(80203f04, mtx_mult_vec)
NATIVE(80203a08, mtx_inv_xpose)
NATIVE(802303a4, load_pos_mtx)
NATIVE(801f6164, vid_dequant)
NATIVE(801f4ff8, vid_add)
NATIVE(801f5334, vid_average)
NATIVE(801f6cf4, vid_move)
NATIVE(801f477c, vid_transform)
NATIVE(8024d84c, skin_one)
NATIVE(8024d958, skin_two)
NATIVE(8024db84, skin_add)
NATIVE(80076540, sphere_seen)
NATIVE(80072f34, sphere_hidden)
NATIVE(8007805c, mark_seen)
NATIVE(800d98f0, line_hits)
NATIVE(80076170, box_in_light)
NATIVE(800762c0, sphere_in_light)
NATIVE(80215080, square_root)
NATIVE(8001a9b8, to_audio_memory)
NATIVE(8001aafc, from_audio_memory)
NATIVE(8000a8c4, pack)
NATIVE(800ee63c, find_name)
NATIVE(8021ac30, request_audio_memory)
NATIVE(8000c45c, unpack)
NATIVE(80078690, hide_under_clothes)

Trail fepor::trails[kTrails];
