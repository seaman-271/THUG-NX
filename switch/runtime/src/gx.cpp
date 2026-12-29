// SPDX-License-Identifier: GPL-2.0-or-later
// GX write-gather-pipe decoder (phase P3): full port of
// reference/fepor-recomp/crates/gx/src/{parser,cp,bp,state,xf,vertex}.rs.
// Handles CP/XF/BP registers, display lists, TLUT loads, CPU vertex transform
// (matrices, lighting, texgen) and raises draw/copy/token/finish events with a
// render-state snapshot. Texture decode and TEV evaluation are in render.cpp
// (the software renderer sink used by the PC harness).
#include "fepor/port_hooks.h"
#include "fepor/rt.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <iterator>
#include <map>
#include <tuple>
#include <utility>
#include <vector>

namespace fepor::rt {
namespace {

// BP register numbers (bp.rs).
constexpr uint32_t kGenMode = 0x00;
constexpr uint32_t kScissorTl = 0x20;
constexpr uint32_t kScissorBr = 0x21;
constexpr uint32_t kTref = 0x28;
constexpr uint32_t kZMode = 0x40;
constexpr uint32_t kBlendMode = 0x41;
constexpr uint32_t kConstantAlpha = 0x42;
constexpr uint32_t kSetDrawDone = 0x45;
constexpr uint32_t kPeToken = 0x47;
constexpr uint32_t kPeTokenInt = 0x48;
constexpr uint32_t kEfbTl = 0x49;
constexpr uint32_t kEfbWh = 0x4A;
constexpr uint32_t kEfbAddr = 0x4B;
constexpr uint32_t kEfbStride = 0x4D;
constexpr uint32_t kClearAr = 0x4F;
constexpr uint32_t kClearGb = 0x50;
constexpr uint32_t kClearZ = 0x51;
constexpr uint32_t kTriggerCopy = 0x52;
constexpr uint32_t kScissorOffset = 0x59;
constexpr uint32_t kLoadTlut0 = 0x64;
constexpr uint32_t kLoadTlut1 = 0x65;
constexpr uint32_t kTevColorEnv = 0xC0;
constexpr uint32_t kTevReg = 0xE0;
constexpr uint32_t kAlphaCompare = 0xF3;
constexpr uint32_t kTevKsel = 0xF6;

// Main memory the parser may read (MEM1 plus slack; bounds-checked like Rust's slice get()).
constexpr size_t kRamLimit = kRamSize + kRamSlack;
constexpr int kMaxListDepth = 8;
constexpr ptrdiff_t kNeedMore = -1;

uint16_t be16(const uint8_t* b) { return (uint16_t)((uint16_t)b[0] << 8 | (uint16_t)b[1]); }
uint32_t be32(const uint8_t* b) {
    return (uint32_t)b[0] << 24 | (uint32_t)b[1] << 16 | (uint32_t)b[2] << 8 | (uint32_t)b[3];
}
float bits_float(uint32_t v) {
    float f;
    std::memcpy(&f, &v, sizeof f);
    return f;
}
// Fast big-endian scalar loads for the little-endian target.
inline uint16_t load_be16(const uint8_t* p) {
    uint16_t v;
    std::memcpy(&v, p, 2);
    return __builtin_bswap16(v);
}
inline uint32_t load_be32(const uint8_t* p) {
    uint32_t v;
    std::memcpy(&v, p, 4);
    return __builtin_bswap32(v);
}

// ---- CP registers (cp.rs)
// Groups of registers as one number that changes with every write: the sum over the registers of a hash of each
// and its value. The game goes back and forth between the same materials, and each is then found again.
inline uint64_t state_part(uint32_t where, uint32_t value) {
    uint64_t x = (uint64_t(where) << 32 | value) * 0x9E3779B97F4A7C15ull;
    x ^= x >> 32;
    x *= 0xD6E8FEB86659FD93ull;
    return x ^ x >> 32;
}

struct Cp {
    uint32_t vcd_lo = 0, vcd_hi = 0;
    uint32_t vat_a[8] = {}, vat_b[8] = {}, vat_c[8] = {};
    uint32_t array_base[16] = {}, array_stride[16] = {};
    uint32_t mat_idx_a = 0, mat_idx_b = 0;
    uint64_t material_key = 0;  // of the registers that material lists set (see MaterialLists), see state_part()

    // Whether load() would change nothing.
    bool has(uint8_t reg, uint32_t value) const {
        const size_t n = reg & 0x0F;
        switch (reg & 0xF0) {
            case 0x30: return mat_idx_a == value;
            case 0x40: return mat_idx_b == value;
            case 0x50: return vcd_lo == value;
            case 0x60: return vcd_hi == value;
            case 0x70: return vat_a[n & 7] == value;
            case 0x80: return vat_b[n & 7] == value;
            case 0x90: return vat_c[n & 7] == value;
            case 0xA0: return array_base[n] == (value & 0x01FFFFFFu);
            case 0xB0: return array_stride[n] == (value & 0xFFu);
            default: return true;
        }
    }
    uint32_t get(uint8_t reg) const {  // of_material() only
        switch (reg & 0xF0) {
            case 0x30: return mat_idx_a;
            case 0x40: return mat_idx_b;
            case 0x70: return vat_a[reg & 7];
            case 0x80: return vat_b[reg & 7];
            default: return vat_c[reg & 7];
        }
    }
    // Not the arrays and the vertex layout: every model sets those.
    static bool of_material(uint8_t reg) { return (reg >= 0x30 && reg < 0x50) || (reg >= 0x70 && reg < 0xA0); }
    void load(uint8_t reg, uint32_t value) {
        if (of_material(reg) && !has(reg, value)) material_key += state_part(0x300 + reg, value) - state_part(0x300 + reg, get(reg));
        set(reg, value);
    }
    void set(uint8_t reg, uint32_t value) {  // without the key
        const size_t n = reg & 0x0F;
        switch (reg & 0xF0) {
            case 0x30: mat_idx_a = value; break;
            case 0x40: mat_idx_b = value; break;
            case 0x50: vcd_lo = value; break;
            case 0x60: vcd_hi = value; break;
            case 0x70: vat_a[n & 7] = value; break;
            case 0x80: vat_b[n & 7] = value; break;
            case 0x90: vat_c[n & 7] = value; break;
            case 0xA0: array_base[n] = value & 0x01FFFFFFu; break;
            case 0xB0: array_stride[n] = value & 0xFFu; break;
            default: break;
        }
    }
};

enum class Form { None, Direct, Index8, Index16 };

constexpr Form form_from_bits(uint32_t b) {
    switch (b & 3) {
        case 0: return Form::None;
        case 1: return Form::Direct;
        case 2: return Form::Index8;
        default: return Form::Index16;
    }
}

enum class Comp { U8, I8, U16, I16, F32 };

constexpr Comp comp_from_bits(uint32_t b) {
    switch (b & 7) {
        case 0: return Comp::U8;
        case 1: return Comp::I8;
        case 2: return Comp::U16;
        case 3: return Comp::I16;
        default: return Comp::F32;
    }
}

constexpr size_t comp_size(Comp c) {
    switch (c) {
        case Comp::U8:
        case Comp::I8: return 1;
        case Comp::U16:
        case Comp::I16: return 2;
        default: return 4;
    }
}

enum class ColorFmt { Rgb565, Rgb888, Rgb888x, Rgba4444, Rgba6666, Rgba8888 };

constexpr ColorFmt color_from_bits(uint32_t b) {
    switch (b & 7) {
        case 0: return ColorFmt::Rgb565;
        case 1: return ColorFmt::Rgb888;
        case 2: return ColorFmt::Rgb888x;
        case 3: return ColorFmt::Rgba4444;
        case 4: return ColorFmt::Rgba6666;
        default: return ColorFmt::Rgba8888;
    }
}

constexpr size_t color_size(ColorFmt f) {
    switch (f) {
        case ColorFmt::Rgb565:
        case ColorFmt::Rgba4444: return 2;
        case ColorFmt::Rgb888:
        case ColorFmt::Rgba6666: return 3;
        default: return 4;
    }
}

struct VertexFormat {
    bool pos_mtx_idx = false;
    bool tex_mtx_idx[8] = {};
    Form pos = Form::None;
    bool pos_xyz = false;
    Comp pos_fmt = Comp::F32;
    uint32_t pos_shift = 0;
    Form normal = Form::None;
    bool normal_nbt = false;
    Comp normal_fmt = Comp::F32;
    Form color[2] = {Form::None, Form::None};
    bool color_alpha[2] = {false, false};
    ColorFmt color_fmt[2] = {ColorFmt::Rgb565, ColorFmt::Rgb565};
    Form tex[8] = {};
    bool tex_st[8] = {};
    Comp tex_fmt[8] = {};
    uint32_t tex_shift[8] = {};
};

constexpr VertexFormat make_vertex_format(const Cp& cp, size_t vat) {
    VertexFormat f;
    const uint32_t lo = cp.vcd_lo, hi = cp.vcd_hi;
    const uint32_t a = cp.vat_a[vat & 7], b = cp.vat_b[vat & 7], c = cp.vat_c[vat & 7];
    f.pos_mtx_idx = (lo & 1) != 0;
    for (int i = 0; i < 8; i++) f.tex_mtx_idx[i] = ((lo >> (1 + i)) & 1) != 0;
    f.pos = form_from_bits(lo >> 9);
    f.pos_xyz = (a & 1) != 0;
    f.pos_fmt = comp_from_bits(a >> 1);
    f.pos_shift = (a >> 4) & 31;
    f.normal = form_from_bits(lo >> 11);
    f.normal_nbt = ((a >> 9) & 1) != 0;
    f.normal_fmt = comp_from_bits(a >> 10);
    f.color[0] = form_from_bits(lo >> 13);
    f.color[1] = form_from_bits(lo >> 15);
    f.color_alpha[0] = ((a >> 13) & 1) != 0;
    f.color_alpha[1] = ((a >> 17) & 1) != 0;
    f.color_fmt[0] = color_from_bits(a >> 14);
    f.color_fmt[1] = color_from_bits(a >> 18);
    for (int i = 0; i < 8; i++) f.tex[i] = form_from_bits(hi >> (2 * i));
    f.tex_st[0] = ((a >> 21) & 1) != 0;
    f.tex_fmt[0] = comp_from_bits(a >> 22);
    f.tex_shift[0] = (a >> 25) & 31;
    constexpr int kBFields[3][3] = {{0, 1, 4}, {9, 10, 13}, {18, 19, 22}};
    for (int i = 0; i < 3; i++) {
        f.tex_st[1 + i] = ((b >> kBFields[i][0]) & 1) != 0;
        f.tex_fmt[1 + i] = comp_from_bits(b >> kBFields[i][1]);
        f.tex_shift[1 + i] = (b >> kBFields[i][2]) & 31;
    }
    f.tex_st[4] = ((b >> 27) & 1) != 0;
    f.tex_fmt[4] = comp_from_bits(b >> 28);
    f.tex_shift[4] = c & 31;
    constexpr int kCFields[3][3] = {{5, 6, 9}, {14, 15, 18}, {23, 24, 27}};
    for (int i = 0; i < 3; i++) {
        f.tex_st[5 + i] = ((c >> kCFields[i][0]) & 1) != 0;
        f.tex_fmt[5 + i] = comp_from_bits(c >> kCFields[i][1]);
        f.tex_shift[5 + i] = (c >> kCFields[i][2]) & 31;
    }
    return f;
}

constexpr size_t index_size(Form f) { return f == Form::Index8 ? 1 : f == Form::Index16 ? 2 : 0; }

// vertex.rs vertex_size().
size_t vertex_size(const VertexFormat& f) {
    size_t n = (f.pos_mtx_idx ? 1 : 0);
    for (int i = 0; i < 8; i++)
        if (f.tex_mtx_idx[i]) n++;
    n += f.pos == Form::Direct ? (size_t)(2 + (f.pos_xyz ? 1 : 0)) * comp_size(f.pos_fmt) : index_size(f.pos);
    n += f.normal == Form::Direct ? (size_t)(3 + 6 * (f.normal_nbt ? 1 : 0)) * comp_size(f.normal_fmt)
                                  : index_size(f.normal);
    for (int c = 0; c < 2; c++) n += f.color[c] == Form::Direct ? color_size(f.color_fmt[c]) : index_size(f.color[c]);
    for (int t = 0; t < 8; t++)
        n += f.tex[t] == Form::Direct ? (size_t)(1 + (f.tex_st[t] ? 1 : 0)) * comp_size(f.tex_fmt[t])
                                      : index_size(f.tex[t]);
    return n;
}

// ---- XF (xf.rs): matrix memory and registers
struct Xf {
    std::vector<uint32_t> mem = std::vector<uint32_t>(0x1000, 0);
    uint32_t regs[0x60] = {};
    uint32_t version = 1;      // bumps on every XF write; keys cached vertex decode setup
    uint32_t mat_version = 1;  // bumps on matrix memory writes; keys the matrix caches
    uint64_t material_key = 0;  // of the registers that material lists set (see MaterialLists), see state_part()
    uint64_t state_key = 0;    // viewport and projection

    static bool of_material(size_t addr) { return addr >= 0x1000 && addr != 0x1008; }  // 1008: part of the vertex layout
    void write(size_t addr, uint32_t value) {
        // Do not invalidate cached setup for a redundant register upload.
        if (addr >= 0x1000 && addr < 0x1060 && regs[addr - 0x1000] == value) return;
        // How many colours and coordinates a vertex has: every draw says it, and we know it from elsewhere.
        if (addr == 0x1008) {
            regs[8] = value;
            return;
        }
        // Models load the same matrices before each of their pieces.
        if (addr < 0x1000 && mem[addr] == value) return;
        if (addr < 0x500) mat_version++;
        // Vertex decode setup only reads XF control registers (0x1000+), projection
        // regs there, and light data at 0x600..0x6FF. Matrix writes (the common
        // per-object XF update) do not invalidate it.
        if (addr >= 0x1000 || (addr >= 0x600 && addr < 0x700)) version++;
        if (addr < 0x1000) {
            mem[addr] = value;
        } else if (addr >= 0x1000 && addr < 0x1000 + 0x60) {
            const uint64_t change = state_part(uint32_t(addr), value) - state_part(uint32_t(addr), regs[addr - 0x1000]);
            if (of_material(addr)) material_key += change;
            if (addr >= 0x101A && addr <= 0x1026) state_key += change;
            regs[addr - 0x1000] = value;
        }
    }
    float f(size_t addr) const { return bits_float(mem[addr]); }
    uint32_t reg(size_t addr) const { return regs[addr - 0x1000]; }
    float regf(size_t addr) const { return bits_float(reg(addr)); }

    void pos_matrix(size_t idx, float out[3][4]) const {
        const size_t b = (idx & 0x3F) * 4;
        for (int r = 0; r < 3; r++)
            for (int c = 0; c < 4; c++) out[r][c] = f(b + (size_t)r * 4 + (size_t)c);
    }
    void normal_matrix(size_t idx, float out[3][3]) const {
        const size_t b = 0x400 + (idx & 0x1F) * 3;
        for (int r = 0; r < 3; r++)
            for (int c = 0; c < 3; c++) out[r][c] = f(b + (size_t)r * 3 + (size_t)c);
    }
    void projection(float out[4][4]) const {
        float p[6];
        for (int i = 0; i < 6; i++) p[i] = regf(0x1020 + (size_t)i);
        if (reg(0x1026) == 0) {
            const float m[4][4] = {
                {p[0], 0.0f, p[1], 0.0f},
                {0.0f, p[2], p[3], 0.0f},
                {0.0f, 0.0f, p[4], p[5]},
                {0.0f, 0.0f, -1.0f, 0.0f},
            };
            std::memcpy(out, m, sizeof m);
        } else {
            const float m[4][4] = {
                {p[0], 0.0f, 0.0f, p[1]},
                {0.0f, p[2], 0.0f, p[3]},
                {0.0f, 0.0f, p[4], p[5]},
                {0.0f, 0.0f, 0.0f, 1.0f},
            };
            std::memcpy(out, m, sizeof m);
        }
    }
    void viewport(float out[6]) const {
        const float wd = regf(0x101A), ht = regf(0x101B), zr = regf(0x101C);
        const float xo = regf(0x101D), yo = regf(0x101E), zf = regf(0x101F);
        const float cx = xo - 342.0f, cy = yo - 342.0f;
        const float far = zf / 16777215.0f;
        const float near = (zf - zr) / 16777215.0f;
        out[0] = cx - wd;
        out[1] = cy + ht;
        out[2] = 2.0f * wd;
        out[3] = -2.0f * ht;
        out[4] = near;
        out[5] = far;
    }
};

// ---- BP (bp.rs): TEV, textures, blending, depth, scissor, copy
struct Bp {
    uint32_t regs[256] = {};
    uint32_t mask = 0xFFFFFFu;  // register 0xFE: the bits the next write changes
    int32_t tev_regs[4][4] = {};
    uint8_t konst[4][4] = {};
    uint64_t state_key = 0;      // see state_part()
    uint32_t tev_raw[2][8] = {};  // the last writes to registers 0xE0 to 0xE7: colours, constants

    // Not the copies, tokens and palettes. The colours and constants share their registers: see write().
    static bool of_state(size_t reg) { return (reg < 0x44 || reg >= 0x80) && (reg < kTevReg || reg >= kTevReg + 8); }

    static int32_t sext11(uint32_t v) {
        uint32_t x = v & 0x7FFu;
        return (int32_t)(x & 0x400u ? x | ~0x7FFu : x);
    }

    void write(size_t reg, uint32_t value) {
        value &= 0x00FFFFFFu;
        if (regs[reg] != value && of_state(reg))
            state_key += state_part(uint32_t(reg), value) - state_part(uint32_t(reg), regs[reg]);
        if (reg >= kTevReg && reg < kTevReg + 8) {
            const uint32_t raw = tev_raw[value >> 23 & 1][reg - kTevReg];
            const uint32_t where = 0x100 + (value >> 23 & 1) * 8 + uint32_t(reg - kTevReg);
            if (raw != value) state_key += state_part(where, value) - state_part(where, raw);
        }
        set(reg, value);
    }
    // Without the key: whoever calls this knows it.
    void set(size_t reg, uint32_t value) {
        regs[reg] = value;
        if (reg >= kTevReg && reg < kTevReg + 8) {
            tev_raw[value >> 23 & 1][reg - kTevReg] = value;
            const size_t i = (reg - kTevReg) / 2;
            const int32_t lo = sext11(value), hi = sext11(value >> 12);
            const bool is_konst = ((value >> 23) & 1) != 0;
            const bool second = (reg & 1) != 0;
            auto c8 = [](int32_t v) -> uint8_t { return (uint8_t)std::clamp(v, 0, 255); };
            if (is_konst) {
                if (second) {
                    konst[i][2] = c8(lo);
                    konst[i][1] = c8(hi);
                } else {
                    konst[i][0] = c8(lo);
                    konst[i][3] = c8(hi);
                }
            } else if (second) {
                tev_regs[i][2] = lo;
                tev_regs[i][1] = hi;
            } else {
                tev_regs[i][0] = lo;
                tev_regs[i][3] = hi;
            }
        }
    }

    void tex_regs(size_t map, uint32_t& mode0, uint32_t& mode1, uint32_t& img0, uint32_t& img3, uint32_t& tlut) const {
        const size_t m0 = map < 4 ? 0x80 : 0xA0;
        const size_t m1 = map < 4 ? 0x84 : 0xA4;
        const size_t i0 = map < 4 ? 0x88 : 0xA8;
        const size_t i3 = map < 4 ? 0x94 : 0xB4;
        const size_t tl = map < 4 ? 0x98 : 0xB8;
        const size_t n = map & 3;
        mode0 = regs[m0 + n];
        mode1 = regs[m1 + n];
        img0 = regs[i0 + n];
        img3 = regs[i3 + n];
        tlut = regs[tl + n];
    }

    // Fog registers: A 0xEE and C 0xF1 are 1.8.11 floats, B 0xEF is a 24-bit
    // magnitude with its shift in 0xF0, 0xF2 the colour, 0xE8-0xED the range
    // correction: ten 4.8 factors, one per 32 columns away from the centre.
    void fog_state(GxFog& f) const {
        f = GxFog{};
        const uint32_t ra = regs[0xEE], rc = regs[0xF1], curve = (rc >> 21) & 7;
        if (curve == 0) return;
        const bool ortho = ((rc >> 20) & 1) != 0;
        auto small_float = [](uint32_t v) {
            return bits_float(((v >> 19) & 1) << 31 | ((v >> 11) & 0xFF) << 23 | (v & 0x7FF) << 12);
        };
        float a = small_float(ra), c = small_float(rc);
        if (((ra >> 11) & 0xFF) == 0xFF || ((rc >> 11) & 0xFF) == 0xFF) {
            // Degenerate range (start == end): everything or nothing is fogged.
            a = 0.0f;
            c = ((ra | rc) >> 19) & 1 ? 1e9f : -1e9f;
        }
        const float unit = 16777215.0f / (float)(1u << (regs[0xF0] & 31));
        f.a[0] = ortho ? a : a * 16777216.0f / unit;
        f.a[1] = (float)regs[0xEF] / unit;
        f.a[2] = c;
        f.a[3] = (float)curve;
        f.b[0] = (float)((regs[0xF2] >> 16) & 0xFF) / 255.0f;
        f.b[1] = (float)((regs[0xF2] >> 8) & 0xFF) / 255.0f;
        f.b[2] = (float)(regs[0xF2] & 0xFF) / 255.0f;
        if ((regs[0xE8] >> 10) & 1) {
            // The factors are sqrt(1 + (k * distance)^2); the outermost gives k.
            uint32_t edge = 256;
            for (int i = 0xE9; i <= 0xED; i++) edge = std::max({edge, regs[i] & 0xFFF, (regs[i] >> 12) & 0xFFF});
            const float e = (float)edge / 256.0f;
            f.b[3] = (e * e - 1.0f) / (320.0f * 320.0f);
            f.c[0] = (float)(int32_t)(regs[0xE8] & 0x3FF) - 342.0f;
        }
        f.c[3] = ortho ? 1.0f : 0.0f;
        // Fog of strength zero (A = 0, C >= 0) changes no pixel, and Tony Hawk's Underground leaves it on for
        // nearly everything. Without it the renderer can use its fast shaders. Curves 6 and 7 are not zero there.
        if (a == 0.0f && c >= 0.0f && curve < 6) f = GxFog{};
    }

    void render_state(const Xf& xf, GxRenderState& s) const {
        fog_state(s.fog);
        s.used_tex = 0;
        s.nuv = 0;
        const uint32_t gen = regs[kGenMode];
        s.num_tex_gens = gen & 15;
        s.num_colors = (gen >> 4) & 7;
        s.num_tev_stages = ((gen >> 10) & 15) + 1;
        s.cull = (uint8_t)((gen >> 14) & 3);
        std::memcpy(s.tev_regs, tev_regs, sizeof s.tev_regs);
        std::memcpy(s.konst, konst, sizeof s.konst);
        s.alpha_compare = regs[kAlphaCompare];
        s.z_mode = regs[kZMode];
        s.blend_mode = regs[kBlendMode];
        s.constant_alpha = regs[kConstantAlpha];
        s.color_update = ((regs[kBlendMode] >> 3) & 1) != 0;
        s.alpha_update = ((regs[kBlendMode] >> 4) & 1) != 0;
        s.pe_control = regs[0x43];
        xf.viewport(s.viewport);
        s.perspective = xf.reg(0x1026) == 0;
        // scissor: top-left and bottom-right are inclusive and carry a +342 bias; the offset is in units of 2
        const uint32_t tl = regs[kScissorTl], br = regs[kScissorBr];
        const uint32_t off = regs[kScissorOffset];
        const int32_t ox = (int32_t)(off & 0x1FF) * 2 - 342;
        const int32_t oy = (int32_t)((off >> 10) & 0x1FF) * 2 - 342;
        int32_t x0 = (int32_t)((tl >> 12) & 0x7FF) - 342 - ox;
        const int32_t y0 = (int32_t)(tl & 0x7FF) - 342 - oy;
        const int32_t x1 = (int32_t)((br >> 12) & 0x7FF) - 342 - ox;
        const int32_t y1 = (int32_t)(br & 0x7FF) - 342 - oy;
        // The 16:9 patch narrows the 2D picture (0..640 becomes 76..556) but the
        // game still sets its clip rectangles in 640 units, so they cut at the wrong
        // columns: the unit screen's portrait box let the hair and shoulder through.
        // Place them like the picture.
        const float px = xf.regf(0x1020), pc = xf.regf(0x1021);
        s.wide2d = !s.perspective && std::abs(px * (2560.0f / 3.0f) - 2.0f) < 0.01f &&
                   std::abs(pc * (2560.0f / 3.0f) + 1952.0f / 3.0f) < 1.0f;
        int32_t w = std::max(0, x1 - x0 + 1);
        if (s.wide2d && w > 0 && (x0 > 0 || x0 + w < 608)) {
            auto column = [&](int32_t x) {
                return (int32_t)std::lround(s.viewport[0] + (0.5f + 0.5f * (px * (float)x + pc)) * s.viewport[2]);
            };
            const int32_t l = x0 > 0 ? column(x0) : x0, r = x0 + w < 608 ? column(x0 + w) : x0 + w;
            x0 = l;
            w = std::max(0, r - l);
        }
        // The offset moves the whole picture, not just the box: the skater's shadow is drawn around the middle
        // of the screen and lands in the corner that way.
        s.viewport[0] -= (float)ox;
        s.viewport[1] -= (float)oy;
        s.scissor[0] = x0;
        s.scissor[1] = y0;
        s.scissor[2] = w;
        s.scissor[3] = std::max(0, y1 - y0 + 1);
        // swap tables: KSEL registers 0..7 hold table n/2 entries (even: r,g; odd: b,a)
        for (int t = 0; t < 4; t++) {
            const uint32_t even = regs[kTevKsel + 2 * t], odd = regs[kTevKsel + 2 * t + 1];
            s.swaps[t][0] = (uint8_t)(even & 3);
            s.swaps[t][1] = (uint8_t)((even >> 2) & 3);
            s.swaps[t][2] = (uint8_t)(odd & 3);
            s.swaps[t][3] = (uint8_t)((odd >> 2) & 3);
        }
        const uint32_t nstages = std::min<uint32_t>(s.num_tev_stages, 16);
        int map_tc[8];
        for (int m = 0; m < 8; m++) map_tc[m] = -1;
        for (uint32_t n = 0; n < nstages; n++) {
            const uint32_t order = regs[kTref + n / 2];
            const uint32_t ksel = regs[kTevKsel + n / 2];
            const uint32_t shift = (n & 1) == 0 ? 0 : 12;
            const uint32_t ks = (n & 1) == 0 ? (ksel >> 4) : (ksel >> 14);
            GxTevStage& st = s.tev[n];
            st.color_env = regs[kTevColorEnv + 2 * n];
            st.alpha_env = regs[kTevColorEnv + 2 * n + 1];
            st.texmap = (uint8_t)((order >> shift) & 7);
            st.texcoord = (uint8_t)((order >> (shift + 3)) & 7);
            st.tex_enable = (uint8_t)((order >> (shift + 6)) & 1);
            st.chan = (uint8_t)((order >> (shift + 7)) & 7);
            st.konst_color = (uint8_t)(ks & 31);
            st.konst_alpha = (uint8_t)((ks >> 5) & 31);
            if (st.tex_enable) {
                const int tm = st.texmap & 7;
                s.used_tex |= 1u << tm;
                if (map_tc[tm] < 0) map_tc[tm] = st.texcoord & 7;
                const uint8_t tc = (uint8_t)((st.texcoord & 7) + 1);
                if (tc > s.nuv) s.nuv = tc;
            }
        }
        s.ind.reset();
        const uint32_t lookups = std::min<uint32_t>((gen >> 16) & 7, 4);
        bool indirect = false;
        for (uint32_t n = 0; n < nstages && lookups; n++) indirect |= (regs[0x10 + n] & 0x1FFFFFu) != 0;
        std::shared_ptr<GxIndirect> ind;
        if (indirect) {
            s.ind = ind = std::make_shared<GxIndirect>();
            for (uint32_t n = 0; n < nstages; n++) {
                ind->cmd[n][0] = (int32_t)(regs[0x10 + n] & 0x1FFFFFu);
                ind->cmd[n][1] = s.tev[n].chan;
            }
            for (uint32_t i = 0; i < lookups; i++) {
                const uint32_t order = regs[0x27] >> (6 * i), shift = regs[0x25 + i / 2] >> (8 * (i & 1));
                const int tm = order & 7, tc = (order >> 3) & 7;
                ind->lookup[i][0] = tm, ind->lookup[i][1] = tc;
                ind->lookup[i][2] = shift & 15, ind->lookup[i][3] = (shift >> 4) & 15;
                s.used_tex |= 1u << tm;
                s.nuv = std::max<uint8_t>(s.nuv, (uint8_t)(tc + 1));
            }
            const auto s11 = [](uint32_t v) { return (float)((int32_t)(v << 21) >> 21); };
            for (int i = 0; i < 3; i++) {
                const uint32_t* c = &regs[0x06 + 3 * i];
                const int e = (int)((c[0] >> 22 & 3) | (c[1] >> 22 & 3) << 2 | (c[2] >> 22 & 3) << 4);
                for (int k = 0; k < 3; k++) {
                    ind->mtx[2 * i][k] = std::ldexp(s11(c[k]), e - 27);
                    ind->mtx[2 * i + 1][k] = std::ldexp(s11(c[k] >> 11), e - 27);
                }
                ind->mtx[2 * i][3] = std::ldexp(1.0f, e - 17);
            }
        }
        s.used_tex &= 0xFFu;
        for (int m = 0; m < 8; m++) {
            // Only maps used by an active TEV stage are read by any sink.
            if ((s.used_tex & (1u << m)) == 0) continue;
            uint32_t mode0, mode1, img0, img3, tlut;
            tex_regs((size_t)m, mode0, mode1, img0, img3, tlut);
            GxTextureDesc& t = s.textures[m];
            t.uv_s = 1.0f;
            t.uv_t = 1.0f;
            t.addr = (img3 & 0x00FFFFFFu) << 5;
            t.width = (img0 & 0x3FF) + 1;
            t.height = ((img0 >> 10) & 0x3FF) + 1;
            t.format = (uint8_t)((img0 >> 20) & 15);
            t.wrap_s = (uint8_t)(mode0 & 3);
            t.wrap_t = (uint8_t)((mode0 >> 2) & 3);
            t.mag_linear = (uint8_t)((mode0 >> 4) & 1);
            // GX min filter is bits 5-7 with its linear bit in bit 7 (hardware
            // values: 0 near, 4 linear, 1/5 mip near, 2/6 mip linear).
            t.min_linear = (uint8_t)((mode0 >> 7) & 1);
            {
                const uint32_t mm = (mode0 >> 5) & 3;  // 3 is reserved: no mips
                t.mip_mode = (uint8_t)(mm == 3 ? 0 : mm);
                t.max_lod = (uint8_t)((mode1 >> 8) & 0xFF);
            }
            t.tlut_offset = tlut & 0x3FF;
            t.tlut_format = (uint8_t)((tlut >> 10) & 3);
            // Hardware scales S/T by (SU_TS+1) texels. The renderer samples
            // normalized coordinates, so fold any manual scale (which differs
            // from the texture size) into a per-map UV multiplier.
            const int tc = map_tc[m];
            if (tc >= 0) {
                const uint32_t ss = regs[0x30 + 2 * tc] & 0xFFFFu;
                const uint32_t ts = regs[0x31 + 2 * tc] & 0xFFFFu;
                if (t.width != 0 && ss != t.width - 1) t.uv_s = (float)(ss + 1) / (float)t.width;
                if (t.height != 0 && ts != t.height - 1) t.uv_t = (float)(ts + 1) / (float)t.height;
            }
            if (ind) {
                // The shader works in texels here.
                t.uv_s = t.uv_t = 1.0f;
                ind->size[m][2] = 1.0f / (float)t.width;
                ind->size[m][3] = 1.0f / (float)t.height;
            }
        }
        if (ind)
            for (int c = 0; c < 8; c++) {
                ind->size[c][0] = (float)((regs[0x30 + 2 * c] & 0xFFFFu) + 1);
                ind->size[c][1] = (float)((regs[0x31 + 2 * c] & 0xFFFFu) + 1);
            }
    }
};

// ---- vertex decode (vertex.rs)
struct Reader {
    const uint8_t* d = nullptr;
    size_t len = 0;
    size_t pos = 0;
    const uint8_t* take(size_t n, size_t& got) {
        // exec() checked avail >= 3 + count*size and one vertex consumes exactly
        // size bytes, so a read inside the vertex never passes data_len.
        const uint8_t* p = d + pos;
        pos += n;
        got = n;
        return p;
    }
    uint8_t u8() {
        size_t got = 0;
        const uint8_t* p = take(1, got);
        return got ? p[0] : 0;
    }
    size_t index(Form f) {
        if (f == Form::Index8) return u8();
        size_t got = 0;
        const uint8_t* p = take(2, got);
        return got == 2 ? (size_t)be16(p) : 0;
    }
};

float read_comp(const uint8_t* src, size_t len, size_t at, Comp c, uint32_t shift) {
    const uint32_t sh = std::min<uint32_t>(shift, 31);
    const float scale = bits_float((127u - sh) << 23);
    switch (c) {
        case Comp::U8:
            if (__builtin_expect(at + 1 <= len, 1)) return (float)src[at] * scale;
            break;
        case Comp::I8:
            if (__builtin_expect(at + 1 <= len, 1)) return (float)(int8_t)src[at] * scale;
            break;
        case Comp::U16:
            if (__builtin_expect(at + 2 <= len, 1)) return (float)((uint16_t)src[at] << 8 | src[at + 1]) * scale;
            break;
        case Comp::I16:
            if (__builtin_expect(at + 2 <= len, 1))
                return (float)(int16_t)((uint16_t)src[at] << 8 | src[at + 1]) * scale;
            break;
        default:
            if (__builtin_expect(at + 4 <= len, 1))
                return bits_float((uint32_t)src[at] << 24 | (uint32_t)src[at + 1] << 16 | (uint32_t)src[at + 2] << 8 |
                                  (uint32_t)src[at + 3]);
            break;
    }
    auto b = [&](size_t i) -> uint8_t { return at + i < len ? src[at + i] : 0; };
    switch (c) {
        case Comp::U8: return (float)b(0) * scale;
        case Comp::I8: return (float)(int8_t)b(0) * scale;
        case Comp::U16: return (float)((uint16_t)b(0) << 8 | b(1)) * scale;
        case Comp::I16: return (float)(int16_t)((uint16_t)b(0) << 8 | b(1)) * scale;
        default: {
            const uint32_t v = (uint32_t)b(0) << 24 | (uint32_t)b(1) << 16 | (uint32_t)b(2) << 8 | b(3);
            return bits_float(v);
        }
    }
}

// Exact (float)v / (float)max values for the colour component widths, built
// with the same division so the results are bit-identical to computing it per
// channel, without a floating-point divide per component.
struct ColorTables {
    float d255[256], d63[64], d31[32], d15[16];
    ColorTables() {
        for (int i = 0; i < 256; i++) d255[i] = (float)i / 255.0f;
        for (int i = 0; i < 64; i++) d63[i] = (float)i / 63.0f;
        for (int i = 0; i < 32; i++) d31[i] = (float)i / 31.0f;
        for (int i = 0; i < 16; i++) d15[i] = (float)i / 15.0f;
    }
};
const ColorTables g_col_tab;

void decode_color(const uint8_t* src, size_t len, ColorFmt fmt, float out[4]) {
    uint8_t pad[4] = {0, 0, 0, 0};
    if (__builtin_expect(len < color_size(fmt), 0)) {
        const size_t n = std::min<size_t>(len, 4);
        std::memcpy(pad, src, n);
        src = pad;
    }
    auto bb = [&](size_t i) -> uint32_t { return src[i]; };
    switch (fmt) {
        case ColorFmt::Rgb565: {
            const uint32_t v = load_be16(src);
            out[0] = g_col_tab.d31[(v >> 11) & 31];
            out[1] = g_col_tab.d63[(v >> 5) & 63];
            out[2] = g_col_tab.d31[v & 31];
            out[3] = 1.0f;
            break;
        }
        case ColorFmt::Rgb888:
        case ColorFmt::Rgb888x:
            out[0] = g_col_tab.d255[bb(0)];
            out[1] = g_col_tab.d255[bb(1)];
            out[2] = g_col_tab.d255[bb(2)];
            out[3] = 1.0f;
            break;
        case ColorFmt::Rgba4444: {
            const uint32_t v = load_be16(src);
            out[0] = g_col_tab.d15[(v >> 12) & 15];
            out[1] = g_col_tab.d15[(v >> 8) & 15];
            out[2] = g_col_tab.d15[(v >> 4) & 15];
            out[3] = g_col_tab.d15[v & 15];
            break;
        }
        case ColorFmt::Rgba6666: {
            const uint32_t v = bb(0) << 16 | bb(1) << 8 | bb(2);
            out[0] = g_col_tab.d63[(v >> 18) & 63];
            out[1] = g_col_tab.d63[(v >> 12) & 63];
            out[2] = g_col_tab.d63[(v >> 6) & 63];
            out[3] = g_col_tab.d63[v & 63];
            break;
        }
        default: {
            const uint32_t v = load_be32(src);
            out[0] = g_col_tab.d255[(v >> 24) & 255];
            out[1] = g_col_tab.d255[(v >> 16) & 255];
            out[2] = g_col_tab.d255[(v >> 8) & 255];
            out[3] = g_col_tab.d255[v & 255];
            break;
        }
    }
}

void packed_rgba(uint32_t v, float out[4]) {
    out[0] = (float)(v >> 24) / 255.0f;
    out[1] = (float)((v >> 16) & 255) / 255.0f;
    out[2] = (float)((v >> 8) & 255) / 255.0f;
    out[3] = (float)(v & 255) / 255.0f;
}

struct Chan {
    bool vertex_colour = false;
    bool vertex_alpha = false;
    bool vertex_ambient = false;
    bool lit = false;
    uint32_t diffuse_func = 0;
    float mat[4] = {0, 0, 0, 0};
    float amb[4] = {0, 0, 0, 0};
    float lights_pos[8][3] = {};
    float lights_col[8][3] = {};
    size_t n_lights = 0;
    // Set when a light needs the falloff or specular terms below; the common
    // constant falloff is folded into lights_col instead.
    bool attenuated = false, specular = false;
    float lights_dir[8][3] = {};
    float lights_cos[8][3] = {}, lights_dist[8][3] = {};  // a0 + a1*x + a2*x^2
};

// A plain full-screen layer (the darkening behind the difficulty window, fades)
// covers x 0..608 or 0..640 of the 2D picture, which 16:9 narrows. Reach the edges.
void widen_layer(GxDrawCall& d) {
    if (d.vertices.size() != 4 || !d.vertices[0].pos[3]) return;
    const float* vp = d.state->viewport;
    float x[4], y[4];
    for (int i = 0; i < 4; i++) {
        const float* p = d.vertices[i].pos;
        x[i] = vp[0] + (0.5f + 0.5f * p[0] / p[3]) * vp[2];
        y[i] = vp[1] + (0.5f - 0.5f * p[1] / p[3]) * vp[3];
    }
    const auto [l, r] = std::minmax({x[0], x[1], x[2], x[3]});
    const auto [t, b] = std::minmax({y[0], y[1], y[2], y[3]});
    if (l > 77.0f || r < 531.0f || t > 1.0f || b < 447.0f) return;  // does not cover the 4:3 picture
    const float mid = 0.5f * (l + r), left = l, right = r;
    for (int i = 0; i < 4; i++)
        if (x[i] != left && x[i] != right) return;
    for (int i = 0; i < 4; i++) {
        float* p = d.vertices[i].pos;
        p[0] = (x[i] < mid ? -1.0f : 1.0f) * p[3];
    }
}

// The clouds, flashes and glows of a spell are squares a little larger than a 4:3
// screen, and the wide picture shows their left edge. Enlarge them around their own
// centre until they cover it; width and height grow alike, so nothing is stretched.
// Pictures with exactly the 4:3 width (backdrops, movies) stay as they are.
void cover_wide_picture(GxDrawCall& d) {
    constexpr float kWidth = 608.0f, kHeight = 448.0f;
    if (d.vertices.empty()) return;
    const float w = d.vertices[0].pos[3];
    if (!(w > 0.0f)) return;
    const float* vp = d.state->viewport;
    float low[2] = {1e9f, 1e9f}, high[2] = {-1e9f, -1e9f};
    for (const auto& v : d.vertices) {
        if (v.pos[3] != w) return;
        for (int k = 0; k < 2; k++) {
            low[k] = std::min(low[k], v.pos[k] / w);
            high[k] = std::max(high[k], v.pos[k] / w);
        }
    }
    const float left = vp[0] + (0.5f + 0.5f * low[0]) * vp[2], right = vp[0] + (0.5f + 0.5f * high[0]) * vp[2];
    const float top = vp[1] + (0.5f - 0.5f * high[1]) * vp[3], bottom = vp[1] + (0.5f - 0.5f * low[1]) * vp[3];
    if (left <= 0.0f && right >= kWidth) return;
    if (left > 77.0f || right < 531.0f || top > 1.0f || bottom < kHeight - 1.0f) return;
    if (right - left < 480.0f || bottom - top < kHeight + 16.0f) return;
    const float x = 0.5f * (left + right), y = 0.5f * (top + bottom);
    const float scale = std::max(x, kWidth - x) / (0.5f * (right - left)) * 1.002f;
    const float cx = 0.5f * (low[0] + high[0]) * w, cy = 0.5f * (low[1] + high[1]) * w;
    // An off-centre layer must still reach the top and bottom.
    if (y - (y - top) * scale > 1.0f) return;
    for (auto& v : d.vertices) {
        v.pos[0] = cx + (v.pos[0] - cx) * scale;
        v.pos[1] = cy + (v.pos[1] - cy) * scale;
    }
}

// The hardware normalises the transformed normal before lighting, so scaled
// models (battle ground, cliffs) are lit like unscaled ones.
inline void unit_normal(float n[3]) {
    const float inv = 1.0f / std::max(std::sqrt(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]), 1e-6f);
    for (int k = 0; k < 3; k++) n[k] *= inv;
}

// GX light sum with falloff: spot (x = angle to the light direction, distance in
// the divisor) or specular (x = normal against the half angle in lights_dir).
// map.vert has the same code for the GPU path.
void add_attenuated_lights(const Chan& ch, const float view[3], const float n_view[3], float lit[3]) {
    auto dot = [](const float a[3], const float b[3]) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; };
    auto unit = [&](float v[3]) {
        const float inv = 1.0f / std::max(std::sqrt(dot(v, v)), 1e-6f);
        for (int k = 0; k < 3; k++) v[k] *= inv;
    };
    float n[3] = {n_view[0], n_view[1], n_view[2]};
    unit(n);
    for (size_t li = 0; li < ch.n_lights; li++) {
        const float *ca = ch.lights_cos[li], *da = ch.lights_dist[li];
        float l[3], x, y;
        for (int k = 0; k < 3; k++) l[k] = ch.lights_pos[li][k] - (ch.specular ? 0.0f : view[k]);
        if (ch.specular) {
            unit(l);
            x = y = dot(n, l) >= 0.0f ? std::max(0.0f, dot(n, ch.lights_dir[li])) : 0.0f;
        } else {
            y = std::sqrt(dot(l, l));
            unit(l);
            x = std::max(0.0f, dot(l, ch.lights_dir[li]));
        }
        const float den = da[0] + da[1] * y + da[2] * y * y;
        float m = den != 0.0f ? std::max(0.0f, ca[0] + ca[1] * x + ca[2] * x * x) / den : 0.0f;
        if (ch.diffuse_func != 0) m *= std::max(0.0f, dot(n, l));
        for (int k = 0; k < 3; k++) lit[k] += ch.lights_col[li][k] * m;
    }
}

struct TexGen {
    bool stq = false;
    bool abc1 = false;
    uint32_t ty = 0;
    uint32_t row = 0;
};

// XF-derived vertex decode constants. XF registers change far less often than
// draws, so this is rebuilt only when Xf::version moves.
struct DecodeSetup {
    uint32_t xf_version = 0;
    bool valid = false;
    float proj[4][4];
    float zr = 0.0f, zf = 0.0f;
    size_t num_chan = 0, num_tex = 0;
    bool lighting = false;
    bool perspective = true;
    Chan chans[2];
    TexGen texgens[8];
    // Matrix memories read per vertex (skinning switches matrix per vertex):
    // loaded on first use after a matrix write, then read directly.
    uint32_t mat_version = 0xFFFFFFFFu;
    uint64_t pm_valid = 0;
    uint64_t pm_ident = 0;  // cached matrix is exactly identity
    float pm[64][3][4];
    uint32_t nm_valid = 0;
    uint32_t nm_ident = 0;
    float nm[32][3][3];
};

void update_decode_setup(const Xf& xf, DecodeSetup& ds) {
    ds.xf_version = xf.version;
    ds.valid = true;
    xf.projection(ds.proj);
    ds.zr = xf.regf(0x101C);
    ds.zf = xf.regf(0x101F);
    ds.num_chan = (size_t)std::min<uint32_t>(xf.reg(0x1009), 2);
    ds.num_tex = (size_t)std::min<uint32_t>(xf.reg(0x103F), 8);
    ds.perspective = xf.reg(0x1026) == 0;
    for (int c = 0; c < 2; c++) {
        Chan& ch = ds.chans[c];
        ch.n_lights = 0;
        ch.attenuated = false;
        const uint32_t ctrl = xf.reg(0x100E + (size_t)c);
        const uint32_t mask = ((ctrl >> 2) & 15) | (((ctrl >> 11) & 15) << 4);
        const uint32_t falloff = (ctrl >> 9) & 3;  // 0, 2 none, 1 specular, 3 spot
        ch.diffuse_func = (ctrl >> 7) & 3;
        ch.specular = falloff == 1;
        for (int l = 0; l < 8; l++) {
            if (((mask >> l) & 1) == 0) continue;
            const size_t lb = 0x600 + (size_t)l * 16;
            float lc[4];
            packed_rgba(xf.mem[lb + 3], lc);
            // A black light adds nothing (battle scenery has four of them).
            if (lc[0] == 0.0f && lc[1] == 0.0f && lc[2] == 0.0f) continue;
            if (falloff & 1) {
                float ca[3], da[3];
                for (int k = 0; k < 3; k++) {
                    ca[k] = xf.f(lb + 4 + (size_t)k);
                    da[k] = xf.f(lb + 7 + (size_t)k);
                }
                if (ch.specular && ch.diffuse_func != 0) {
                    const float len = std::sqrt(da[0] * da[0] + da[1] * da[1] + da[2] * da[2]);
                    if (len > 0.0f)
                        for (float& v : da) v /= len;
                }
                if (falloff == 3 && ca[1] == 0.0f && ca[2] == 0.0f && da[1] == 0.0f && da[2] == 0.0f) {
                    const float m = da[0] != 0.0f ? std::max(0.0f, ca[0]) / da[0] : 0.0f;
                    for (int k = 0; k < 3; k++) lc[k] *= m;
                    ca[0] = da[0] = 1.0f;
                } else {
                    ch.attenuated = true;
                }
                for (int k = 0; k < 3; k++) {
                    ch.lights_dir[ch.n_lights][k] = xf.f(lb + 13 + (size_t)k);
                    ch.lights_cos[ch.n_lights][k] = ca[k];
                    ch.lights_dist[ch.n_lights][k] = da[k];
                }
            }
            ch.lights_pos[ch.n_lights][0] = xf.f(lb + 10);
            ch.lights_pos[ch.n_lights][1] = xf.f(lb + 11);
            ch.lights_pos[ch.n_lights][2] = xf.f(lb + 12);
            ch.lights_col[ch.n_lights][0] = lc[0];
            ch.lights_col[ch.n_lights][1] = lc[1];
            ch.lights_col[ch.n_lights][2] = lc[2];
            ch.n_lights++;
        }
        ch.vertex_colour = (ctrl & 1) != 0;
        ch.vertex_alpha = (xf.reg(0x1010 + (size_t)c) & 1) != 0;
        ch.vertex_ambient = ((ctrl >> 6) & 1) != 0;
        ch.lit = ((ctrl >> 1) & 1) != 0;
        packed_rgba(xf.reg(0x100C + (size_t)c), ch.mat);
        packed_rgba(xf.reg(0x100A + (size_t)c), ch.amb);
        // Lit alpha (no light reaches it): material x ambient. The game's sprites carry their opacity this way.
        const uint32_t actrl = xf.reg(0x1010 + (size_t)c);
        if (actrl >> 1 & 1) {
            const bool lights = ((actrl >> 2) & 15) | ((actrl >> 11) & 15);
            if (!lights && !(actrl & 1) && !(actrl >> 6 & 1)) {
                ch.mat[3] *= ch.amb[3];
            } else if (!lights && !(actrl & 1) && ch.mat[3] == 1.0f) {
                ch.vertex_alpha = true;  // material 1 x the vertex's own (text)
            } else {
                static std::atomic<uint32_t> told{0};
                if (told.exchange(actrl) != actrl) log_printf("gx: alpha control %x of channel %d is not exact\n", actrl, c);
            }
        }
    }
    ds.lighting = false;
    for (size_t c = 0; c < ds.num_chan; c++)
        if (ds.chans[c].lit) ds.lighting = true;
    for (int n = 0; n < 8; n++) {
        const uint32_t info = xf.reg(0x1040 + (size_t)std::min(n, 7));
        ds.texgens[n].stq = ((info >> 1) & 1) != 0;
        ds.texgens[n].abc1 = ((info >> 2) & 1) != 0;
        ds.texgens[n].ty = (info >> 4) & 7;
        ds.texgens[n].row = (info >> 7) & 31;
    }
}

inline float comp_scale(uint32_t shift) {
    const uint32_t sh = std::min<uint32_t>(shift, 31);
    return bits_float((127u - sh) << 23);
}
inline bool fbits_is(float x, uint32_t bits) {
    uint32_t u;
    std::memcpy(&u, &x, 4);
    return u == bits;
}
// Exact identity only (+1.0 and +0.0 bit patterns, never -0.0 or NaN).
bool mat34_identity(const float m[3][4]) {
    return fbits_is(m[0][0], 0x3F800000u) && fbits_is(m[0][1], 0) && fbits_is(m[0][2], 0) && fbits_is(m[0][3], 0) &&
           fbits_is(m[1][0], 0) && fbits_is(m[1][1], 0x3F800000u) && fbits_is(m[1][2], 0) && fbits_is(m[1][3], 0) &&
           fbits_is(m[2][0], 0) && fbits_is(m[2][1], 0) && fbits_is(m[2][2], 0x3F800000u) && fbits_is(m[2][3], 0);
}
bool mat33_identity(const float m[3][3]) {
    return fbits_is(m[0][0], 0x3F800000u) && fbits_is(m[0][1], 0) && fbits_is(m[0][2], 0) && fbits_is(m[1][0], 0) &&
           fbits_is(m[1][1], 0x3F800000u) && fbits_is(m[1][2], 0) && fbits_is(m[2][0], 0) && fbits_is(m[2][1], 0) &&
           fbits_is(m[2][2], 0x3F800000u);
}
inline float read_fixed(const uint8_t* src, size_t at, Comp c, float scale) {
    switch (c) {
        case Comp::U8: return (float)src[at] * scale;
        case Comp::I8: return (float)(int8_t)src[at] * scale;
        case Comp::U16: return (float)((uint16_t)src[at] << 8 | src[at + 1]) * scale;
        case Comp::I16: return (float)(int16_t)((uint16_t)src[at] << 8 | src[at + 1]) * scale;
        default:
            return bits_float((uint32_t)src[at] << 24 | (uint32_t)src[at + 1] << 16 | (uint32_t)src[at + 2] << 8 |
                              (uint32_t)src[at + 3]);
    }
}

struct AttrLoc {
    size_t off = 0, sz = 0;
};

// Inline byte layout of one vertex (fixed GX order): every present attribute
// takes its slot (direct value, or the index for an array form).
struct DecodeLayout {
    size_t size = 0;
    size_t off_pos_mtx = 0;
    size_t off_tex_mtx[8] = {};
    AttrLoc pos, nrm, col[2], tex[8];
    size_t pos_comps = 0, nrm_comps = 0;
    size_t pos_need = 0, nrm_need = 0;
    size_t col_need[2] = {}, tex_need[8] = {};
};

constexpr DecodeLayout make_layout(const VertexFormat& f) {
    DecodeLayout L;
    size_t off = 0;
    L.off_pos_mtx = off;
    if (f.pos_mtx_idx) off += 1;
    for (int i = 0; i < 8; i++) {
        L.off_tex_mtx[i] = off;
        if (f.tex_mtx_idx[i]) off += 1;
    }
    auto place = [&](Form fm, size_t elem, AttrLoc& loc) {
        loc.off = off;
        loc.sz = fm == Form::Direct ? elem : index_size(fm);
        off += loc.sz;
    };
    L.pos_comps = 2 + (f.pos_xyz ? 1 : 0);
    L.pos_need = L.pos_comps * comp_size(f.pos_fmt);
    place(f.pos, L.pos_need, L.pos);
    L.nrm_comps = 3 + 6 * (f.normal_nbt ? 1 : 0);
    L.nrm_need = L.nrm_comps * comp_size(f.normal_fmt);
    place(f.normal, L.nrm_need, L.nrm);
    for (int c = 0; c < 2; c++) {
        L.col_need[c] = color_size(f.color_fmt[c]);
        place(f.color[c], L.col_need[c], L.col[c]);
    }
    for (int t = 0; t < 8; t++) {
        L.tex_need[t] = (size_t)(1 + (f.tex_st[t] ? 1 : 0)) * comp_size(f.tex_fmt[t]);
        place(f.tex[t], L.tex_need[t], L.tex[t]);
    }
    L.size = off;
    return L;
}

struct TgPlan {
    uint8_t row, ty;
    bool abc1, stq, mtx_idx;
    size_t mtx_off, mtx_def;
};

// Per-draw decode choices that depend on the vertex format and the XF setup,
// cached until either changes.
struct DrawPlan {
    bool ch_const[2] = {false, false};
    bool ch_use_vcol[2] = {false, false};
    bool need_normal = false;  // lighting or a texgen uses the normal
    bool light_vec = false;    // a lit channel uses the diffuse term
    TgPlan tg[8] = {};
    uint32_t tc_need = 0;
    uint32_t tc_zero = 0;  // texcoords with no source attribute: keep (0, 0, 1)
    uint8_t n_texread = 0;
    uint8_t texread[8] = {};
};

DrawPlan make_draw_plan(const VertexFormat& f, const Cp& cp, const DecodeSetup& ds) {
    DrawPlan plan;
    for (int c = 0; c < 2; c++) {
        if ((size_t)c >= ds.num_chan) continue;
        const Chan& ch = ds.chans[c];
        if (!ch.lit && !ch.vertex_colour && !ch.vertex_alpha) {
            plan.ch_const[c] = true;
            continue;
        }
        const bool has_vcol = f.color[c] != Form::None;
        plan.ch_use_vcol[c] = has_vcol && (ch.vertex_colour || ch.vertex_alpha || (ch.lit && ch.vertex_ambient));
    }
    for (size_t n = 0; n < ds.num_tex; n++) {
        const TexGen& g = ds.texgens[std::min<size_t>(n, 7)];
        TgPlan& p = plan.tg[n];
        p.row = (uint8_t)g.row;
        p.ty = (uint8_t)g.ty;
        p.abc1 = g.abc1;
        p.stq = g.stq;
        p.mtx_idx = f.tex_mtx_idx[n];
        p.mtx_off = 0;  // filled by the caller (layout offset)
        p.mtx_def =
            n < 4 ? (size_t)((cp.mat_idx_a >> (6 + 6 * n)) & 0x3F) : (size_t)((cp.mat_idx_b >> (6 * (n - 4))) & 0x3F);
        if (g.ty == 0 && g.row == 1) plan.need_normal = true;
        if (g.row >= 5 && g.row <= 12) plan.tc_need |= 1u << (g.row - 5);
    }
    for (size_t c = 0; c < ds.num_chan; c++) {
        if (ds.chans[c].lit && (ds.chans[c].diffuse_func != 0 || ds.chans[c].attenuated)) {
            plan.need_normal = true;
            plan.light_vec = true;
        }
    }
    uint32_t present = 0;
    for (int t = 0; t < 8; t++) {
        if (f.tex[t] == Form::None) continue;
        present |= 1u << t;
        if ((plan.tc_need & (1u << t)) != 0) plan.texread[plan.n_texread++] = (uint8_t)t;
    }
    plan.tc_zero = plan.tc_need & ~present;
    return plan;
}

__attribute__((noinline)) void read_i16_clamped(const uint8_t* ram, uint32_t base, uint32_t stride, uint32_t idx,
                                                uint32_t shift, size_t need, size_t n, float* dst) {
    const uint64_t at = (uint64_t)base + (uint64_t)idx * stride;
    const uint8_t* src = ram;
    size_t slen = 0;
    if (at <= kRamLimit) {
        src = ram + at;
        slen = std::min<size_t>(kRamLimit - (size_t)at, need);
    }
    for (size_t i = 0; i < n; i++) dst[i] = read_comp(src, slen, i * 2, Comp::I16, shift);
}

__attribute__((noinline)) void read_i8_clamped(const uint8_t* ram, uint32_t base, uint32_t stride, uint32_t idx,
                                               uint32_t shift, size_t need, size_t n, float* dst) {
    const uint64_t at = (uint64_t)base + (uint64_t)idx * stride;
    const uint8_t* src = ram;
    size_t slen = 0;
    if (at <= kRamLimit) {
        src = ram + at;
        slen = std::min<size_t>(kRamLimit - (size_t)at, need);
    }
    for (size_t i = 0; i < n; i++) dst[i] = read_comp(src, slen, i, Comp::I8, shift);
}

// Positions. Walls have layers in the same plane, and the later one must win at equal depth: so the vertices of
// both layers have to come out the same to the last bit, whether they are transformed here or by one of the
// shaders (map.vert, rigid5.vert). All of them take these steps, in this order. A fused step rounds once, the
// same way on the CPU and the GPU. A division would not: there is none.
constexpr float kDepthSteps = 16777215.0f;
inline float fused(float a, float b, float c) {
#ifdef __aarch64__
    return __builtin_fmaf(a, b, c);
#else
    return a * b + c;  // PC: a library call for each would be slow, and nothing else draws there
#endif
}
inline float to_view(const float (&m)[4], const float* p) { return fused(m[2], p[2], fused(m[1], p[1], fused(m[0], p[0], m[3]))); }

// Fast decoder for the dominant battle-draw vertex format: indexed I16
// position / normal / texcoord arrays, one lit channel (diffuse function != 0),
// a constant second channel, and five fixed-matrix texgens (tc0, tc1, position
// x3). Produces the same values as the generic loop below; any other format
// falls back to the generic decoder.
void decode_vertices_i16_fast(const VertexFormat& f, const DecodeLayout& L, const DecodeSetup& ds, const Cp& cp,
                              float pos_scale, uint32_t nrm_shift, float nrm_scale, float t0_scale, float t1_scale,
                              const uint8_t* __restrict ram, const uint8_t* __restrict data, size_t count, size_t size,
                              const float (*pm)[4], bool pm_ident, const float (*nm)[3], bool nm_ident,
                              const float (*tgm[5])[4], const bool tgi[5], size_t ntex, const float c1[4],
                              std::vector<GxVertex>& __restrict out, uint64_t repeats = 0) {
    const float (&proj)[4][4] = ds.proj;
    const float zr = ds.zr / kDepthSteps, zf = ds.zf / kDepthSteps;
    const Chan& ch = ds.chans[0];
    const size_t nl = ch.n_lights;
    float amb[3], mat0[3];
    const float alpha0 = ch.mat[3];
    for (int k = 0; k < 3; k++) {
        amb[k] = ch.amb[k];
        mat0[k] = ch.mat[k];
    }
    float lpos[8][3], lcol[8][3];
    for (size_t li = 0; li < nl && li < 8; li++) {
        for (int k = 0; k < 3; k++) {
            lpos[li][k] = ch.lights_pos[li][k];
            lcol[li][k] = ch.lights_col[li][k];
        }
    }
    const uint32_t pos_base = cp.array_base[0], pos_stride = cp.array_stride[0];
    const uint32_t nrm_base = cp.array_base[1], nrm_stride = cp.array_stride[1];
    const uint32_t t0_base = cp.array_base[4], t0_stride = cp.array_stride[4];
    const uint32_t t1_base = cp.array_base[5], t1_stride = cp.array_stride[5];
    const size_t off_pos = L.pos.off, off_nrm = L.nrm.off;
    const size_t off_t0 = L.tex[0].off, off_t1 = L.tex[1].off;
    const uint32_t pos_shift = f.pos_shift, t0_shift = f.tex_shift[0], t1_shift = f.tex_shift[1];
    const float (*const tm0)[4] = tgm[0];
    const float (*const tm1)[4] = tgm[1];
    const float (*const tm2)[4] = tgm[2];
    const float (*const tm3)[4] = tgm[3];
    const float (*const tm4)[4] = tgm[4];
    const bool ti0 = tgi[0], ti1 = tgi[1], ti2 = tgi[2], ti3 = tgi[3], ti4 = tgi[4];

    for (size_t v = 0; v < count; ++v, repeats >>= 1) {
        if (repeats & 1) {
            std::memcpy(&out[v], &out[v - 1], sizeof(GxVertex));
            continue;
        }
        const uint8_t* vb = data + v * size;
        float p[3];
        {
            const uint32_t idx = load_be16(vb + off_pos);
            const uint64_t at = (uint64_t)pos_base + (uint64_t)idx * pos_stride;
            if (__builtin_expect(at + 6 <= kRamLimit, 1)) {
                const uint8_t* s = ram + at;
                p[0] = (float)(int16_t)load_be16(s) * pos_scale;
                p[1] = (float)(int16_t)load_be16(s + 2) * pos_scale;
                p[2] = (float)(int16_t)load_be16(s + 4) * pos_scale;
            } else {
                read_i16_clamped(ram, pos_base, pos_stride, idx, pos_shift, 6, 3, p);
            }
        }
        float nrm[3];
        {
            const uint32_t idx = load_be16(vb + off_nrm);
            const uint64_t at = (uint64_t)nrm_base + (uint64_t)idx * nrm_stride;
            if (__builtin_expect(at + 3 <= kRamLimit, 1)) {
                const uint8_t* s = ram + at;
                nrm[0] = (float)(int8_t)s[0] * nrm_scale;
                nrm[1] = (float)(int8_t)s[1] * nrm_scale;
                nrm[2] = (float)(int8_t)s[2] * nrm_scale;
            } else {
                read_i8_clamped(ram, nrm_base, nrm_stride, idx, nrm_shift, 3, 3, nrm);
            }
        }
        float t0x, t0y, t1x, t1y;
        {
            const uint32_t idx = load_be16(vb + off_t0);
            const uint64_t at = (uint64_t)t0_base + (uint64_t)idx * t0_stride;
            if (__builtin_expect(at + 4 <= kRamLimit, 1)) {
                const uint8_t* s = ram + at;
                t0x = (float)(int16_t)load_be16(s) * t0_scale;
                t0y = (float)(int16_t)load_be16(s + 2) * t0_scale;
            } else {
                float tmp[2];
                read_i16_clamped(ram, t0_base, t0_stride, idx, t0_shift, 4, 2, tmp);
                t0x = tmp[0];
                t0y = tmp[1];
            }
        }
        {
            const uint32_t idx = load_be16(vb + off_t1);
            const uint64_t at = (uint64_t)t1_base + (uint64_t)idx * t1_stride;
            if (__builtin_expect(at + 4 <= kRamLimit, 1)) {
                const uint8_t* s = ram + at;
                t1x = (float)(int16_t)load_be16(s) * t1_scale;
                t1y = (float)(int16_t)load_be16(s + 2) * t1_scale;
            } else {
                float tmp[2];
                read_i16_clamped(ram, t1_base, t1_stride, idx, t1_shift, 4, 2, tmp);
                t1x = tmp[0];
                t1y = tmp[1];
            }
        }
        float view[3];
        if (pm_ident) {
            view[0] = p[0];
            view[1] = p[1];
            view[2] = p[2];
        } else {
            for (int r = 0; r < 3; r++) view[r] = to_view(pm[r], p);
        }
        float clip[4];
        clip[0] = fused(proj[0][2], view[2], proj[0][0] * view[0]);
        clip[1] = fused(proj[1][2], view[2], proj[1][1] * view[1]);
        clip[2] = fused(proj[2][2], view[2], proj[2][3]);
        clip[3] = -view[2] + 0.0f;
        const float w = clip[3];
        float n_view[3];
        if (nm_ident) {
            n_view[0] = nrm[0];
            n_view[1] = nrm[1];
            n_view[2] = nrm[2];
        } else {
            for (int r = 0; r < 3; r++) n_view[r] = nm[r][0] * nrm[0] + nm[r][1] * nrm[1] + nm[r][2] * nrm[2];
        }
        unit_normal(n_view);
        float lit[3] = {amb[0], amb[1], amb[2]};
        for (size_t li = 0; li < nl; li++) {
            float ldir[3];
            for (int k = 0; k < 3; k++) ldir[k] = lpos[li][k] - view[k];
            const float len = std::max(std::sqrt(ldir[0] * ldir[0] + ldir[1] * ldir[1] + ldir[2] * ldir[2]), 1e-6f);
            const float inv_len = 1.0f / len;
            for (int k = 0; k < 3; k++) ldir[k] *= inv_len;
            const float ndotl = std::max(0.0f, n_view[0] * ldir[0] + n_view[1] * ldir[1] + n_view[2] * ldir[2]);
            for (int k = 0; k < 3; k++) lit[k] += lcol[li][k] * ndotl;
        }
        GxVertex& vert = out[v];
        vert.pos[0] = clip[0];
        vert.pos[1] = clip[1];
        vert.pos[2] = fused(clip[2], zr, w * zf);
        vert.pos[3] = w;
        for (int k = 0; k < 3; k++) vert.col[0][k] = std::clamp(lit[k], 0.0f, 1.0f) * mat0[k];
        vert.col[0][3] = alpha0;
        vert.col[1][0] = c1[0];
        vert.col[1][1] = c1[1];
        vert.col[1][2] = c1[2];
        vert.col[1][3] = c1[3];
        if (ti0) {
            vert.uv[0][0] = t0x;
            vert.uv[0][1] = t0y;
            vert.uv[0][2] = 1.0f;
        } else {
            const float (*m)[4] = tm0;
            vert.uv[0][0] = m[0][0] * t0x + m[0][1] * t0y + m[0][2] * 1.0f + m[0][3] * 1.0f;
            vert.uv[0][1] = m[1][0] * t0x + m[1][1] * t0y + m[1][2] * 1.0f + m[1][3] * 1.0f;
            vert.uv[0][2] = m[2][0] * t0x + m[2][1] * t0y + m[2][2] * 1.0f + m[2][3] * 1.0f;
        }
        if (ti1) {
            vert.uv[1][0] = t1x;
            vert.uv[1][1] = t1y;
            vert.uv[1][2] = 1.0f;
        } else {
            const float (*m)[4] = tm1;
            vert.uv[1][0] = m[0][0] * t1x + m[0][1] * t1y + m[0][2] * 1.0f + m[0][3] * 1.0f;
            vert.uv[1][1] = m[1][0] * t1x + m[1][1] * t1y + m[1][2] * 1.0f + m[1][3] * 1.0f;
            vert.uv[1][2] = m[2][0] * t1x + m[2][1] * t1y + m[2][2] * 1.0f + m[2][3] * 1.0f;
        }
        if (ti2) {
            vert.uv[2][0] = p[0];
            vert.uv[2][1] = p[1];
            vert.uv[2][2] = p[2];
        } else {
            const float (*m)[4] = tm2;
            vert.uv[2][0] = m[0][0] * p[0] + m[0][1] * p[1] + m[0][2] * p[2] + m[0][3] * 1.0f;
            vert.uv[2][1] = m[1][0] * p[0] + m[1][1] * p[1] + m[1][2] * p[2] + m[1][3] * 1.0f;
            vert.uv[2][2] = m[2][0] * p[0] + m[2][1] * p[1] + m[2][2] * p[2] + m[2][3] * 1.0f;
        }
        if (ti3) {
            vert.uv[3][0] = p[0];
            vert.uv[3][1] = p[1];
            vert.uv[3][2] = p[2];
        } else {
            const float (*m)[4] = tm3;
            vert.uv[3][0] = m[0][0] * p[0] + m[0][1] * p[1] + m[0][2] * p[2] + m[0][3] * 1.0f;
            vert.uv[3][1] = m[1][0] * p[0] + m[1][1] * p[1] + m[1][2] * p[2] + m[1][3] * 1.0f;
            vert.uv[3][2] = m[2][0] * p[0] + m[2][1] * p[1] + m[2][2] * p[2] + m[2][3] * 1.0f;
        }
        if (ntex > 4) {
            if (ti4) {
                vert.uv[4][0] = p[0];
                vert.uv[4][1] = p[1];
                vert.uv[4][2] = p[2];
            } else {
                const float (*m)[4] = tm4;
                vert.uv[4][0] = m[0][0] * p[0] + m[0][1] * p[1] + m[0][2] * p[2] + m[0][3] * 1.0f;
                vert.uv[4][1] = m[1][0] * p[0] + m[1][1] * p[1] + m[1][2] * p[2] + m[1][3] * 1.0f;
                vert.uv[4][2] = m[2][0] * p[0] + m[2][1] * p[1] + m[2][2] * p[2] + m[2][3] * 1.0f;
            }
        }
    }
}

// Fast decoder for the skinned lit family: per-vertex I16 position matrix
// index, indexed I16 position / normal / texcoord arrays, one lit channel, a
// constant second channel, texgen 0 = tc0 through a fixed matrix (row 5, stq
// off) and optional texgen 1 = position through a fixed matrix (row 0, abc1
// and stq on). Same values as the generic loop.
void decode_vertices_i16_skin_fast(const VertexFormat& f, const DecodeLayout& L, DecodeSetup& ds, const Xf& xf,
                                   const Cp& cp, float pos_scale, uint32_t nrm_shift, float nrm_scale, float t0_scale,
                                   const uint8_t* __restrict ram, const uint8_t* __restrict data, size_t count,
                                   size_t size, const float (*tgm[2])[4], const bool tgi[2], size_t nuv,
                                   const float c1[4], std::vector<GxVertex>& __restrict out, uint64_t repeats = 0) {
    const float (&proj)[4][4] = ds.proj;
    const float zr = ds.zr / kDepthSteps, zf = ds.zf / kDepthSteps;
    const Chan& ch = ds.chans[0];
    const size_t nl = ch.n_lights;
    float amb[3], mat0[3];
    const float alpha0 = ch.mat[3];
    for (int k = 0; k < 3; k++) {
        amb[k] = ch.amb[k];
        mat0[k] = ch.mat[k];
    }
    float lpos[8][3], lcol[8][3];
    for (size_t li = 0; li < nl && li < 8; li++) {
        for (int k = 0; k < 3; k++) {
            lpos[li][k] = ch.lights_pos[li][k];
            lcol[li][k] = ch.lights_col[li][k];
        }
    }
    const uint32_t pos_base = cp.array_base[0], pos_stride = cp.array_stride[0];
    const uint32_t nrm_base = cp.array_base[1], nrm_stride = cp.array_stride[1];
    const uint32_t t0_base = cp.array_base[4], t0_stride = cp.array_stride[4];
    const size_t off_pos = L.pos.off, off_nrm = L.nrm.off, off_t0 = L.tex[0].off;
    const size_t off_pm = L.off_pos_mtx;
    const uint32_t pos_shift = f.pos_shift, t0_shift = f.tex_shift[0];
    const float (*const tm0)[4] = tgm[0];
    const float (*const tm1)[4] = tgm[1];
    const bool ti0 = tgi[0], ti1 = tgi[1];

    for (size_t v = 0; v < count; ++v, repeats >>= 1) {
        if (repeats & 1) {
            std::memcpy(&out[v], &out[v - 1], sizeof(GxVertex));
            continue;
        }
        const uint8_t* vb = data + v * size;
        float p[3];
        {
            const uint32_t idx = load_be16(vb + off_pos);
            const uint64_t at = (uint64_t)pos_base + (uint64_t)idx * pos_stride;
            if (__builtin_expect(at + 6 <= kRamLimit, 1)) {
                const uint8_t* s = ram + at;
                p[0] = (float)(int16_t)load_be16(s) * pos_scale;
                p[1] = (float)(int16_t)load_be16(s + 2) * pos_scale;
                p[2] = (float)(int16_t)load_be16(s + 4) * pos_scale;
            } else {
                read_i16_clamped(ram, pos_base, pos_stride, idx, pos_shift, 6, 3, p);
            }
        }
        float nrm[3];
        {
            const uint32_t idx = load_be16(vb + off_nrm);
            const uint64_t at = (uint64_t)nrm_base + (uint64_t)idx * nrm_stride;
            if (__builtin_expect(at + 3 <= kRamLimit, 1)) {
                const uint8_t* s = ram + at;
                nrm[0] = (float)(int8_t)s[0] * nrm_scale;
                nrm[1] = (float)(int8_t)s[1] * nrm_scale;
                nrm[2] = (float)(int8_t)s[2] * nrm_scale;
            } else {
                read_i8_clamped(ram, nrm_base, nrm_stride, idx, nrm_shift, 3, 3, nrm);
            }
        }
        float t0x, t0y;
        {
            const uint32_t idx = load_be16(vb + off_t0);
            const uint64_t at = (uint64_t)t0_base + (uint64_t)idx * t0_stride;
            if (__builtin_expect(at + 4 <= kRamLimit, 1)) {
                const uint8_t* s = ram + at;
                t0x = (float)(int16_t)load_be16(s) * t0_scale;
                t0y = (float)(int16_t)load_be16(s + 2) * t0_scale;
            } else {
                float tmp[2];
                read_i16_clamped(ram, t0_base, t0_stride, idx, t0_shift, 4, 2, tmp);
                t0x = tmp[0];
                t0y = tmp[1];
            }
        }
        const size_t mi = (size_t)(vb[off_pm] & 0x3F);
        const uint64_t pbit = 1ull << mi;
        if (__builtin_expect((ds.pm_valid & pbit) == 0, 0)) {
            xf.pos_matrix(mi, ds.pm[mi]);
            if (mat34_identity(ds.pm[mi])) ds.pm_ident |= pbit;
            else ds.pm_ident &= ~pbit;
            ds.pm_valid |= pbit;
        }
        const float (*pm)[4] = ds.pm[mi];
        const bool pm_ident = ((ds.pm_ident >> mi) & 1ull) != 0;
        const size_t ni = mi & 31;
        const uint32_t nbit = 1u << ni;
        if (__builtin_expect((ds.nm_valid & nbit) == 0, 0)) {
            xf.normal_matrix(mi, ds.nm[ni]);
            if (mat33_identity(ds.nm[ni])) ds.nm_ident |= nbit;
            else ds.nm_ident &= ~nbit;
            ds.nm_valid |= nbit;
        }
        const float (*nm)[3] = ds.nm[ni];
        const bool nm_ident = ((ds.nm_ident >> ni) & 1u) != 0;
        float view[3];
        if (pm_ident) {
            view[0] = p[0];
            view[1] = p[1];
            view[2] = p[2];
        } else {
            for (int r = 0; r < 3; r++) view[r] = to_view(pm[r], p);
        }
        float clip[4];
        clip[0] = fused(proj[0][2], view[2], proj[0][0] * view[0]);
        clip[1] = fused(proj[1][2], view[2], proj[1][1] * view[1]);
        clip[2] = fused(proj[2][2], view[2], proj[2][3]);
        clip[3] = -view[2] + 0.0f;
        const float w = clip[3];
        float n_view[3];
        if (nm_ident) {
            n_view[0] = nrm[0];
            n_view[1] = nrm[1];
            n_view[2] = nrm[2];
        } else {
            for (int r = 0; r < 3; r++) n_view[r] = nm[r][0] * nrm[0] + nm[r][1] * nrm[1] + nm[r][2] * nrm[2];
        }
        unit_normal(n_view);
        float lit[3] = {amb[0], amb[1], amb[2]};
        for (size_t li = 0; li < nl; li++) {
            float ldir[3];
            for (int k = 0; k < 3; k++) ldir[k] = lpos[li][k] - view[k];
            const float len = std::max(std::sqrt(ldir[0] * ldir[0] + ldir[1] * ldir[1] + ldir[2] * ldir[2]), 1e-6f);
            const float inv_len = 1.0f / len;
            for (int k = 0; k < 3; k++) ldir[k] *= inv_len;
            const float ndotl = std::max(0.0f, n_view[0] * ldir[0] + n_view[1] * ldir[1] + n_view[2] * ldir[2]);
            for (int k = 0; k < 3; k++) lit[k] += lcol[li][k] * ndotl;
        }
        GxVertex& vert = out[v];
        vert.pos[0] = clip[0];
        vert.pos[1] = clip[1];
        vert.pos[2] = fused(clip[2], zr, w * zf);
        vert.pos[3] = w;
        for (int k = 0; k < 3; k++) vert.col[0][k] = std::clamp(lit[k], 0.0f, 1.0f) * mat0[k];
        vert.col[0][3] = alpha0;
        vert.col[1][0] = c1[0];
        vert.col[1][1] = c1[1];
        vert.col[1][2] = c1[2];
        vert.col[1][3] = c1[3];
        // texgen 0: tc0, row 5, abc1 off, stq off
        if (ti0) {
            vert.uv[0][0] = t0x;
            vert.uv[0][1] = t0y;
            vert.uv[0][2] = 1.0f;
        } else {
            const float (*m)[4] = tm0;
            vert.uv[0][0] = m[0][0] * t0x + m[0][1] * t0y + m[0][2] * 1.0f + m[0][3] * 1.0f;
            vert.uv[0][1] = m[1][0] * t0x + m[1][1] * t0y + m[1][2] * 1.0f + m[1][3] * 1.0f;
            vert.uv[0][2] = 1.0f;
        }
        if (nuv > 1) {
            // texgen 1: position, row 0, abc1 on, stq on
            if (ti1) {
                vert.uv[1][0] = p[0];
                vert.uv[1][1] = p[1];
                vert.uv[1][2] = p[2];
            } else {
                const float (*m)[4] = tm1;
                vert.uv[1][0] = m[0][0] * p[0] + m[0][1] * p[1] + m[0][2] * p[2] + m[0][3] * 1.0f;
                vert.uv[1][1] = m[1][0] * p[0] + m[1][1] * p[1] + m[1][2] * p[2] + m[1][3] * 1.0f;
                vert.uv[1][2] = m[2][0] * p[0] + m[2][1] * p[1] + m[2][2] * p[2] + m[2][3] * 1.0f;
            }
        }
    }
}

// Exact VCD/VAT signatures measured in GFEE01. Share the reference layout
// builder and all XF, lighting, array bounds and matrix logic with the fallback.
struct MapFormat {
    uint32_t lo, hi, a, uv, b = 0xba9d4ea7, c = 0x53a9d4ea;
    constexpr VertexFormat format() const {
        Cp regs{};
        regs.vcd_lo = lo;
        regs.vcd_hi = hi;
        regs.vat_a[0] = a;
        regs.vat_b[0] = b;
        regs.vat_c[0] = c;
        return make_vertex_format(regs, 0);
    }
};
// The most common ones get a CPU decoder of their own, for draws the GPU path refuses.
constexpr MapFormat mapFormats[] = {{},
                                    {0x6600, 0x03, 0x54f76c09, 1},
                                    {0x7e00, 0x03, 0x54f76c67, 1},
                                    {0x7e00, 0x03, 0x54f76c67, 0},
                                    {0x7e00, 0x03, 0x54f76c09, 1},
                                    {0x7e00, 0x03, 0x54f76c09, 2},
                                    {0x7e00, 0x0f, 0x54f76c67, 2},
                                    {0x6600, 0x0f, 0x54f76c09, 2},
                                    {0x6600, 0x3f, 0x54f76c09, 3},
                                    {0x7e00, 0x3f, 0x54f76c67, 3},
                                    {0x7e00, 0x0f, 0x54f76c09, 2},
                                    {0x0200, 0x01, 0x41377009, 1, 0xc8241209, 0x04824120},
                                    {0x0200, 0x01, 0x41377009, 2, 0xc8241209, 0x04824120}};

// What map.vert can read: 16-bit indices to s16 positions, s8 or s16 normals,
// RGBA8 colours and up to two sets of s16 texture coordinates; or float positions
// with normals, one matrix and up to one set of coordinates; or float positions
// without normals and up to two sets (most of a level in this game); or, in twice the
// room, float positions with or without normals and up to four sets (its walls with several layers).
struct MapShape {
    bool ok = false, indexed = false, color = false, wide = false;  // wide: s16 normals
    bool real = false;  // float positions
    bool bare = false;  // no normals
    bool skip = false;  // bare, but the vertices do have a normal that nothing uses
    bool twice = false;  // float positions and more than fits into 24 bytes: 48, see pack_twice()
    uint8_t uvs = 0;
};

// without_normals: the draw's lights and generators do not look at them.
constexpr MapShape map_shape(const VertexFormat& f, bool without_normals = false) {
    MapShape s;
    s.indexed = f.pos_mtx_idx;
    s.color = f.color[0] != Form::None;
    s.skip = without_normals && f.normal == Form::Index16 && !f.normal_nbt && f.pos_fmt == Comp::F32 && !f.pos_mtx_idx;
    s.bare = f.normal == Form::None || s.skip;
    s.wide = !s.bare && f.normal_fmt == Comp::I16;
    for (int i = 0; i < 4; i++)
        if (f.tex[i] != Form::None) s.uvs = uint8_t(i + 1);
    if (f.pos != Form::Index16 || !f.pos_xyz || (f.pos_fmt != Comp::I16 && f.pos_fmt != Comp::F32)) return s;
    s.real = f.pos_fmt == Comp::F32;
    s.twice = s.real && (s.uvs > 2 || (s.uvs > 1 && !s.bare));
    if (s.real ? s.indexed : s.uvs > 2) return s;  // no room in the packet
    if (s.bare ? !s.real : f.normal != Form::Index16 || f.normal_nbt || (!s.wide && f.normal_fmt != Comp::I8)) return s;
    // Byte 9 of a vertex selects the matrix; wide normals need it themselves.
    if (s.wide && s.indexed) return s;
    constexpr ColorFmt kRgba8 = MapFormat{0x6600, 0x03, 0x54f76c09, 1}.format().color_fmt[0];
    if (s.color &&
        (f.color[0] != Form::Index16 || f.color_fmt[0] != kRgba8 || !f.color_alpha[0]))
        return s;
    if (f.color[1] != Form::None) return s;
    for (int i = 0; i < 8; i++)
        if (f.tex_mtx_idx[i] || (i >= 4 && f.tex[i] != Form::None)) return s;
    for (int i = 0; i < s.uvs; i++)
        if (f.tex[i] != Form::Index16 || !f.tex_st[i] || f.tex_fmt[i] != Comp::I16) return s;
    s.ok = true;
    return s;
}

// Decode one draw's vertices into GxVertex (view-space colours, clip-space
// positions, texture coordinates): the same results as the reference decoder,
// with the per-vertex byte layout and per-draw choices computed once up front.
template <unsigned Mode = 0>
void decode_vertices(unsigned& path, const VertexFormat& __restrict dynamic_f, const DecodeLayout& __restrict dynamic_L,
                     const DrawPlan& __restrict plan, const Cp& __restrict cp, const Xf& __restrict xf,
                     DecodeSetup& __restrict ds, const uint8_t* __restrict ram, const uint8_t* __restrict data,
                     size_t data_len, size_t count, size_t stride, uint32_t uv_count,
                     std::vector<GxVertex>& __restrict out, uint64_t repeats = 0) {
    static constexpr auto fixed_f = mapFormats[Mode].format();
    static constexpr auto fixed_L = make_layout(fixed_f);
    const auto& f = Mode ? fixed_f : dynamic_f;
    const auto& L = Mode ? fixed_L : dynamic_L;
    const size_t size = Mode ? fixed_L.size : stride;
    uint32_t nuv = Mode ? mapFormats[Mode].uv : uv_count;
    if constexpr (Mode) path = 2 + Mode;
    if (count == 0) {
        out.clear();
        return;
    }
    if (out.size() != count) {
        out.clear();
        out.resize(count);
    }
    if (__builtin_expect(!ds.valid || ds.xf_version != xf.version, 0)) update_decode_setup(xf, ds);
    const float (&proj)[4][4] = ds.proj;
    const float zr = ds.zr / kDepthSteps, zf = ds.zf / kDepthSteps;
    const size_t num_chan = ds.num_chan;
    const size_t num_tex = ds.num_tex;
    if (nuv > 8) nuv = 8;
    const size_t tex_n = std::min(num_tex, (size_t)nuv);  // texgens the TEV stages read
    // Local copy: the matrix caches in ds are written inside the loop, so a
    // pointer into ds would reload channel fields for every vertex.
    Chan lchan[2] = {ds.chans[0], ds.chans[1]};
    const Chan* chans = lchan;
    const TexGen* texgens = ds.texgens;
    const bool lighting = ds.lighting;

    const size_t pos_comps = L.pos_comps;
    const size_t pos_need = L.pos_need;
    const size_t nrm_need = L.nrm_need;
    const size_t off_pos = L.pos.off, off_norm = L.nrm.off;
    const size_t off_col[2] = {L.col[0].off, L.col[1].off};
    const size_t off_tex[8] = {L.tex[0].off, L.tex[1].off, L.tex[2].off, L.tex[3].off,
                               L.tex[4].off, L.tex[5].off, L.tex[6].off, L.tex[7].off};
    const size_t col_need[2] = {L.col_need[0], L.col_need[1]};
    const size_t tex_need[8] = {L.tex_need[0], L.tex_need[1], L.tex_need[2], L.tex_need[3],
                                L.tex_need[4], L.tex_need[5], L.tex_need[6], L.tex_need[7]};
    (void)data_len;
    if (ds.mat_version != xf.mat_version) {
        ds.mat_version = xf.mat_version;
        ds.pm_valid = 0;
        ds.pm_ident = 0;
        ds.nm_valid = 0;
        ds.nm_ident = 0;
    }
    auto get_pm = [&](size_t idx) -> const float (*)[4] {
        idx &= 63;
        const uint64_t bit = 1ull << idx;
        if ((ds.pm_valid & bit) == 0) {
            xf.pos_matrix(idx, ds.pm[idx]);
            if (mat34_identity(ds.pm[idx])) ds.pm_ident |= bit;
            else ds.pm_ident &= ~bit;
            ds.pm_valid |= bit;
        }
        return ds.pm[idx];
    };
    auto get_nm = [&](size_t idx) -> const float (*)[3] {
        idx &= 31;
        const uint32_t bit = 1u << idx;
        if ((ds.nm_valid & bit) == 0) {
            xf.normal_matrix(idx, ds.nm[idx]);
            if (mat33_identity(ds.nm[idx])) ds.nm_ident |= bit;
            else ds.nm_ident &= ~bit;
            ds.nm_valid |= bit;
        }
        return ds.nm[idx];
    };

    const float pos_scale = comp_scale(f.pos_shift);
    const uint32_t nrm_shift = (f.normal_fmt == Comp::I8 || f.normal_fmt == Comp::U8)     ? 6
                               : (f.normal_fmt == Comp::I16 || f.normal_fmt == Comp::U16) ? 14
                                                                                          : 0;
    const float nrm_scale = comp_scale(nrm_shift);
    float tex_scale[8];
    for (int t = 0; t < 8; t++) tex_scale[t] = comp_scale(f.tex_shift[t]);
    const Comp pos_fmt = f.pos_fmt;
    const Comp nrm_fmt = f.normal_fmt;
    const Form pos_form = f.pos, nrm_form = f.normal;
    const ColorFmt color_fmt[2] = {f.color_fmt[0], f.color_fmt[1]};
    const Comp tex_fmt[8] = {f.tex_fmt[0], f.tex_fmt[1], f.tex_fmt[2], f.tex_fmt[3],
                             f.tex_fmt[4], f.tex_fmt[5], f.tex_fmt[6], f.tex_fmt[7]};
    const bool tex_st[8] = {f.tex_st[0], f.tex_st[1], f.tex_st[2], f.tex_st[3],
                            f.tex_st[4], f.tex_st[5], f.tex_st[6], f.tex_st[7]};

    // Source bytes of one attribute: inline in the vertex, or the indexed
    // element of the CP array (clamped to main memory like the reference).
    auto read_attr = [&](Form fm, const uint8_t* vb, size_t in_off, size_t need, size_t arr_n, const uint8_t*& src,
                         size_t& slen) {
        if (fm == Form::Direct) {
            src = vb + in_off;
            slen = need;
        } else {
            const size_t idx = fm == Form::Index8 ? (size_t)vb[in_off] : (size_t)load_be16(vb + in_off);
            const uint64_t at = (uint64_t)cp.array_base[arr_n] + (uint64_t)idx * cp.array_stride[arr_n];
            if (at > kRamLimit) {
                src = ram;
                slen = 0;
            } else {
                src = ram + at;
                slen = std::min<size_t>(kRamLimit - (size_t)at, need);
            }
        }
    };

    // Convert n components of one attribute with the component-format switch
    // hoisted out of the component loop and one bounds check for the whole
    // element (the reference reads per component and clamps at the end).
    auto read_vals = [&](const uint8_t* src, size_t slen, Comp c, uint32_t shift, float scale, size_t n, float* dst) {
        const size_t csz = comp_size(c);
        if (__builtin_expect(slen >= n * csz, 1)) {
            switch (c) {
                case Comp::U8:
                    for (size_t i = 0; i < n; i++) dst[i] = (float)src[i] * scale;
                    return;
                case Comp::I8:
                    for (size_t i = 0; i < n; i++) dst[i] = (float)(int8_t)src[i] * scale;
                    return;
                case Comp::U16:
                    for (size_t i = 0; i < n; i++) dst[i] = (float)load_be16(src + 2 * i) * scale;
                    return;
                case Comp::I16:
                    for (size_t i = 0; i < n; i++) dst[i] = (float)(int16_t)load_be16(src + 2 * i) * scale;
                    return;
                default:
                    for (size_t i = 0; i < n; i++) dst[i] = bits_float(load_be32(src + 4 * i));
                    return;
            }
        }
        for (size_t i = 0; i < n; i++) dst[i] = read_comp(src, slen, i * csz, c, shift);
    };

    const bool ch_const[2] = {plan.ch_const[0], plan.ch_const[1]};
    const bool ch_use_vcol[2] = {plan.ch_use_vcol[0], plan.ch_use_vcol[1]};
    const TgPlan* tg = plan.tg;
    const uint32_t tc_zero = plan.tc_zero;
    (void)num_chan;
    (void)texgens;
    (void)chans;

    const size_t fixed_pm = (size_t)(cp.mat_idx_a & 0x3F);
    // Matrices that do not vary per vertex are fetched once per draw.
    const bool pos_var = f.pos_mtx_idx;
    const float (*pm_fixed)[4] = pos_var ? nullptr : get_pm(fixed_pm);
    const bool pm_fixed_ident = !pos_var && ((ds.pm_ident >> fixed_pm) & 1ull) != 0;
    const float (*nm_fixed)[3] = (lighting && !pos_var) ? get_nm(fixed_pm) : nullptr;
    const bool nm_fixed_ident = lighting && !pos_var && ((ds.nm_ident >> (fixed_pm & 31)) & 1u) != 0;
    const float (*tg_fixed[8])[4] = {};
    bool tg_ident[8] = {};
    for (size_t n = 0; n < tex_n; n++) {
        if (!tg[n].mtx_idx && tg[n].ty == 0) {
            const size_t midx = tg[n].mtx_def & 63;
            tg_fixed[n] = get_pm(midx);
            tg_ident[n] = ((ds.pm_ident >> midx) & 1ull) != 0;
        }
    }
    float chan_const[2][4];
    bool chan_const_out[2];
    for (int c = 0; c < 2; c++) {
        if ((size_t)c >= num_chan) {
            chan_const[c][0] = chan_const[c][1] = chan_const[c][2] = chan_const[c][3] = 1.0f;
            chan_const_out[c] = true;
        } else if (ch_const[c]) {
            for (int k = 0; k < 4; k++) chan_const[c][k] = chans[c].mat[k];
            chan_const_out[c] = true;
        } else {
            chan_const_out[c] = false;
        }
    }

    // Constant-light contribution for channels that add all light colours
    // without a per-vertex angle term (diffuse function 0, fixed ambient):
    // same additions in the same order as the per-vertex loop below.
    float chan_lit_static[2][3] = {};
    bool chan_lit_static_ok[2] = {false, false};
    for (int c = 0; c < 2; c++) {
        const Chan& ch = lchan[c];
        if (!ch.lit || ch.diffuse_func != 0 || ch.attenuated || ch.vertex_ambient) continue;
        for (int k = 0; k < 3; k++) {
            float acc = ch.amb[k];
            for (size_t li = 0; li < ch.n_lights; li++) acc += ch.lights_col[li][k];
            chan_lit_static[c][k] = acc;
        }
        chan_lit_static_ok[c] = true;
    }

    const bool chan_ok = num_chan >= 1 && !chan_const_out[0] && chan_const_out[1] && lchan[0].lit &&
                         lchan[0].diffuse_func != 0 && !lchan[0].attenuated && !lchan[0].vertex_colour &&
                         !lchan[0].vertex_alpha && !lchan[0].vertex_ambient;
    const bool no_vcol = f.color[0] == Form::None && f.color[1] == Form::None;
    const bool posi16 = f.pos_xyz && f.pos == Form::Index16 && f.pos_fmt == Comp::I16 && pos_comps == 3 &&
                        f.normal == Form::Index16 && f.normal_fmt == Comp::I8 && !f.normal_nbt && plan.need_normal &&
                        no_vcol && ds.perspective && plan.tc_zero == 0;
    bool fast_i16 = false;
    if (posi16 && !f.pos_mtx_idx && (nuv == 4 || nuv == 5) && num_tex == nuv && chan_ok && plan.n_texread == 2 &&
        plan.texread[0] == 0 && plan.texread[1] == 1 && f.tex[0] == Form::Index16 && f.tex[1] == Form::Index16 &&
        tex_fmt[0] == Comp::I16 && tex_fmt[1] == Comp::I16 && tex_st[0] && tex_st[1] && tg[0].row == 5 &&
        tg[1].row == 6 && tg[0].ty == 0 && tg[1].ty == 0 && !tg[0].abc1 && !tg[1].abc1 && tg[0].stq && tg[1].stq &&
        !tg[0].mtx_idx && !tg[1].mtx_idx) {
        fast_i16 = true;
        for (size_t n = 2; n < nuv; n++)
            if (tg[n].row != 0 || tg[n].ty != 0 || !tg[n].abc1 || !tg[n].stq || tg[n].mtx_idx) fast_i16 = false;
    }
    if (fast_i16) {
        const float (*tgm[5])[4] = {tg_fixed[0], tg_fixed[1], tg_fixed[2], tg_fixed[3], tg_fixed[4]};
        const bool tgi[5] = {tg_ident[0], tg_ident[1], tg_ident[2], tg_ident[3], tg_ident[4]};
        path = 1;
        decode_vertices_i16_fast(f, L, ds, cp, pos_scale, nrm_shift, nrm_scale, tex_scale[0], tex_scale[1], ram, data,
                                 count, size, pm_fixed, pm_fixed_ident, nm_fixed, nm_fixed_ident, tgm, tgi, nuv,
                                 chan_const[1], out, repeats);
        return;
    }
    if (posi16 && f.pos_mtx_idx && (nuv == 1 || nuv == 2) && num_tex == nuv && chan_ok && plan.n_texread == 1 &&
        plan.texread[0] == 0 && f.tex[0] == Form::Index16 && tex_fmt[0] == Comp::I16 && tex_st[0] && tg[0].row == 5 &&
        tg[0].ty == 0 && !tg[0].abc1 && !tg[0].stq && !tg[0].mtx_idx &&
        (nuv == 1 || (tg[1].row == 0 && tg[1].ty == 0 && tg[1].abc1 && tg[1].stq && !tg[1].mtx_idx))) {
        const float (*tgm[2])[4] = {tg_fixed[0], tg_fixed[1]};
        const bool tgi[2] = {tg_ident[0], tg_ident[1]};
        path = 2;
        decode_vertices_i16_skin_fast(f, L, ds, xf, cp, pos_scale, nrm_shift, nrm_scale, tex_scale[0], ram, data, count,
                                      size, tgm, tgi, nuv, chan_const[1], out, repeats);
        return;
    }
    for (size_t v = 0; v < count; ++v, repeats >>= 1) {
        if (repeats & 1) {
            std::memcpy(&out[v], &out[v - 1], sizeof(GxVertex));
            continue;
        }
        const uint8_t* vb = data + v * size;
        const size_t pos_mtx = pos_var ? (size_t)(vb[L.off_pos_mtx] & 0x3F) : fixed_pm;

        float p[3];
        if (pos_form == Form::Direct && pos_fmt == Comp::F32 && pos_comps == 3) {
            // Common GX layout: three big-endian floats inline in the vertex.
            p[0] = bits_float(load_be32(vb + off_pos));
            p[1] = bits_float(load_be32(vb + off_pos + 4));
            p[2] = bits_float(load_be32(vb + off_pos + 8));
        } else if (pos_form != Form::None) {
            const uint8_t* src;
            size_t slen;
            read_attr(pos_form, vb, off_pos, pos_need, 0, src, slen);
            read_vals(src, slen, pos_fmt, f.pos_shift, pos_scale, pos_comps, p);
            if (pos_comps < 3) p[2] = 0.0f;
        } else {
            p[0] = p[1] = p[2] = 0.0f;
        }
        float nrm[3];
        if (nrm_form != Form::None && plan.need_normal) {
            if (nrm_form == Form::Direct && nrm_fmt == Comp::F32) {
                nrm[0] = bits_float(load_be32(vb + off_norm));
                nrm[1] = bits_float(load_be32(vb + off_norm + 4));
                nrm[2] = bits_float(load_be32(vb + off_norm + 8));
            } else {
                const uint8_t* src;
                size_t slen;
                read_attr(nrm_form, vb, off_norm, nrm_need, 1, src, slen);
                read_vals(src, slen, nrm_fmt, nrm_shift, nrm_scale, 3, nrm);
            }
        } else {
            nrm[0] = nrm[1] = nrm[2] = 0.0f;
        }
        float vcol[2][4];
        bool have_vcol[2] = {false, false};
        for (int c = 0; c < 2; c++) {
            if (!ch_use_vcol[c]) continue;
            const Form cf = f.color[c];
            if (cf == Form::Direct) {
                decode_color(vb + off_col[c], col_need[c], color_fmt[c], vcol[c]);
            } else {
                const uint8_t* src;
                size_t slen;
                read_attr(cf, vb, off_col[c], col_need[c], 2 + (size_t)c, src, slen);
                decode_color(src, slen, color_fmt[c], vcol[c]);
            }
            have_vcol[c] = true;
        }
        float tc[8][3];
        for (uint32_t m = tc_zero; m != 0; m &= m - 1) {
            const int t = __builtin_ctz(m);
            tc[t][0] = 0.0f;
            tc[t][1] = 0.0f;
            tc[t][2] = 1.0f;
        }
        for (int ti = 0; ti < plan.n_texread; ti++) {
            const int t = plan.texread[ti];
            if (f.tex[t] == Form::Direct && tex_fmt[t] == Comp::F32) {
                tc[t][0] = bits_float(load_be32(vb + off_tex[t]));
                tc[t][1] = tex_st[t] ? bits_float(load_be32(vb + off_tex[t] + 4)) : 0.0f;
                tc[t][2] = 1.0f;
                continue;
            }
            const uint8_t* src;
            size_t slen;
            read_attr(f.tex[t], vb, off_tex[t], tex_need[t], 4 + (size_t)t, src, slen);
            if (tex_st[t]) {
                read_vals(src, slen, tex_fmt[t], f.tex_shift[t], tex_scale[t], 2, tc[t]);
                tc[t][2] = 1.0f;
            } else {
                read_vals(src, slen, tex_fmt[t], f.tex_shift[t], tex_scale[t], 1, tc[t]);
                tc[t][1] = 0.0f;
                tc[t][2] = 1.0f;
            }
        }

        const float (*pm)[4] = pos_var ? get_pm(pos_mtx) : pm_fixed;
        const bool pm_ident = pos_var ? (((ds.pm_ident >> pos_mtx) & 1ull) != 0) : pm_fixed_ident;
        float view[3];
        if (pm_ident) {
            view[0] = p[0];
            view[1] = p[1];
            view[2] = p[2];
        } else {
            for (int r = 0; r < 3; r++) view[r] = to_view(pm[r], p);
        }
        float clip[4];
        if (ds.perspective) {
            clip[0] = fused(proj[0][2], view[2], proj[0][0] * view[0]);
            clip[1] = fused(proj[1][2], view[2], proj[1][1] * view[1]);
            clip[2] = fused(proj[2][2], view[2], proj[2][3]);
            clip[3] = -view[2] + 0.0f;
        } else {
            clip[0] = fused(proj[0][0], view[0], proj[0][3]);
            clip[1] = fused(proj[1][1], view[1], proj[1][3]);
            clip[2] = fused(proj[2][2], view[2], proj[2][3]);
            clip[3] = proj[3][3] + 0.0f;
        }
        const float w = clip[3];
        float n_view[3] = {0, 0, 0};
        if (lighting && plan.light_vec) {
            bool nm_ident = nm_fixed_ident;
            const float (*nm)[3] = nm_fixed;
            if (pos_var) {
                const size_t ni = pos_mtx & 31;
                nm_ident = ((ds.nm_ident >> ni) & 1u) != 0;
                if (!nm_ident) nm = get_nm(pos_mtx);
            }
            if (nm_ident) {
                n_view[0] = nrm[0];
                n_view[1] = nrm[1];
                n_view[2] = nrm[2];
            } else {
                for (int r = 0; r < 3; r++) n_view[r] = nm[r][0] * nrm[0] + nm[r][1] * nrm[1] + nm[r][2] * nrm[2];
            }
            unit_normal(n_view);
        }
        GxVertex& vert = out[v];
        vert.pos[0] = clip[0];
        vert.pos[1] = clip[1];
        vert.pos[2] = fused(clip[2], zr, w * zf);
        vert.pos[3] = w;
        for (int c = 0; c < 2; c++) {
            if (chan_const_out[c]) {
                vert.col[c][0] = chan_const[c][0];
                vert.col[c][1] = chan_const[c][1];
                vert.col[c][2] = chan_const[c][2];
                vert.col[c][3] = chan_const[c][3];
                continue;
            }
            const Chan& ch = chans[c];
            float base_rgb[3];
            if (ch.vertex_colour) {
                if (have_vcol[c]) {
                    base_rgb[0] = vcol[c][0];
                    base_rgb[1] = vcol[c][1];
                    base_rgb[2] = vcol[c][2];
                } else {
                    for (int k = 0; k < 3; k++) base_rgb[k] = ch.mat[k];
                }
            } else {
                for (int k = 0; k < 3; k++) base_rgb[k] = ch.mat[k];
            }
            float alpha;
            if (ch.vertex_alpha) alpha = have_vcol[c] ? vcol[c][3] : ch.mat[3];
            else alpha = ch.mat[3];
            float rgb[3] = {base_rgb[0], base_rgb[1], base_rgb[2]};
            if (ch.lit) {
                float lit[3];
                if (chan_lit_static_ok[c]) {
                    lit[0] = chan_lit_static[c][0];
                    lit[1] = chan_lit_static[c][1];
                    lit[2] = chan_lit_static[c][2];
                } else {
                    if (ch.vertex_ambient) {
                        if (have_vcol[c]) {
                            lit[0] = vcol[c][0];
                            lit[1] = vcol[c][1];
                            lit[2] = vcol[c][2];
                        } else {
                            lit[0] = ch.amb[0];
                            lit[1] = ch.amb[1];
                            lit[2] = ch.amb[2];
                        }
                    } else {
                        lit[0] = ch.amb[0];
                        lit[1] = ch.amb[1];
                        lit[2] = ch.amb[2];
                    }
                    if (ch.attenuated) {
                        add_attenuated_lights(ch, view, n_view, lit);
                    } else if (ch.diffuse_func == 0) {
                        for (size_t li = 0; li < ch.n_lights; li++)
                            for (int k = 0; k < 3; k++) lit[k] += ch.lights_col[li][k];
                    } else {
                        for (size_t li = 0; li < ch.n_lights; li++) {
                            float ldir[3];
                            for (int k = 0; k < 3; k++) ldir[k] = ch.lights_pos[li][k] - view[k];
                            const float len =
                                std::max(std::sqrt(ldir[0] * ldir[0] + ldir[1] * ldir[1] + ldir[2] * ldir[2]), 1e-6f);
                            const float inv_len = 1.0f / len;
                            for (int k = 0; k < 3; k++) ldir[k] *= inv_len;
                            const float ndotl =
                                std::max(0.0f, n_view[0] * ldir[0] + n_view[1] * ldir[1] + n_view[2] * ldir[2]);
                            for (int k = 0; k < 3; k++) lit[k] += ch.lights_col[li][k] * ndotl;
                        }
                    }
                }
                for (int k = 0; k < 3; k++) rgb[k] = std::clamp(lit[k], 0.0f, 1.0f) * base_rgb[k];
            }
            vert.col[c][0] = rgb[0];
            vert.col[c][1] = rgb[1];
            vert.col[c][2] = rgb[2];
            vert.col[c][3] = alpha;
        }
        for (size_t n = 0; n < tex_n; n++) {
            const TgPlan& g = tg[n];
            float src[3] = {0, 0, 0};
            if (g.row == 0) {
                src[0] = p[0];
                src[1] = p[1];
                src[2] = p[2];
            } else if (g.row == 1) {
                src[0] = nrm[0];
                src[1] = nrm[1];
                src[2] = nrm[2];
            } else if (g.row == 2) {
                src[0] = vert.col[0][0];
                src[1] = vert.col[0][1];
                src[2] = vert.col[0][2];
            } else if (g.row >= 5 && g.row <= 12) {
                const size_t s = g.row - 5;
                src[0] = tc[s][0];
                src[1] = tc[s][1];
                src[2] = tc[s][2];
            }
            if (g.ty != 0) {
                vert.uv[n][0] = src[0];
                vert.uv[n][1] = src[1];
                vert.uv[n][2] = 1.0f;
                continue;
            }
            const float input[4] = {src[0], src[1], g.abc1 ? src[2] : 1.0f, 1.0f};
            bool ident;
            const float (*m)[4];
            if (g.mtx_idx) {
                const size_t mi = (size_t)(vb[g.mtx_off] & 0x3F);
                ident = ((ds.pm_ident >> mi) & 1ull) != 0;
                m = ident ? nullptr : get_pm(mi);
            } else {
                ident = tg_ident[n];
                m = tg_fixed[n];
            }
            if (ident) {
                vert.uv[n][0] = input[0];
                vert.uv[n][1] = input[1];
                vert.uv[n][2] = g.stq ? input[2] : 1.0f;
                continue;
            }
            const float s = m[0][0] * input[0] + m[0][1] * input[1] + m[0][2] * input[2] + m[0][3] * input[3];
            const float t = m[1][0] * input[0] + m[1][1] * input[1] + m[1][2] * input[2] + m[1][3] * input[3];
            const float q =
                g.stq ? m[2][0] * input[0] + m[2][1] * input[1] + m[2][2] * input[2] + m[2][3] * input[3] : 1.0f;
            vert.uv[n][0] = s;
            vert.uv[n][1] = t;
            vert.uv[n][2] = q;
        }
        for (size_t n = tex_n; n < nuv; n++) {
            vert.uv[n][0] = 0.0f;
            vert.uv[n][1] = 0.0f;
            vert.uv[n][2] = 1.0f;
        }
    }
}

#ifndef __SWITCH__
// FEPOR_CENSUS=1: what the game asks of the graphics chip, for planning the renderer.
struct Census {
    const bool on = std::getenv("FEPOR_CENSUS") != nullptr;
    uint64_t draws = 0, ind_draws = 0, ztex = 0, fog = 0, tev[17] = {}, ind[5] = {}, copies[2][64] = {}, lit = 0;
    uint64_t frame_draws = 0, most = 0, frames = 0, busy[6] = {}, active_ind = 0, dst_alpha = 0, peeks = 0;
    void draw(const uint32_t* r, uint32_t groups) {
        const uint32_t gen = r[0], stages = ((gen >> 10) & 15) + 1, ni = (gen >> 16) & 7;
        draws += groups, frame_draws += groups, tev[stages] += groups, ind[std::min(ni, 4u)] += groups;
        bool uses = false;
        for (uint32_t i = 0; i < stages; i++) uses |= ni && (r[0x10 + i] & 0x1FFFFF) != 0;
        active_ind += uses ? groups : 0;
        ztex += (r[0xF5] >> 2 & 3) ? groups : 0;
        fog += (r[0xF1] >> 21 & 7) ? groups : 0;
        dst_alpha += (r[0x42] >> 8 & 1) ? groups : 0;
    }
    uint64_t ind_seen = 0, ind_said = 0;
    void copy(const GxCopyEfb& c) {
        copies[c.half_scale][c.to_xfb ? 63 : c.format & 31]++;
        if (!c.to_xfb) return;
        most = std::max(most, frame_draws);
        busy[frame_draws < 250 ? 0 : frame_draws < 500 ? 1 : frame_draws < 1000 ? 2 : frame_draws < 2000 ? 3 : frame_draws < 4000 ? 4 : 5]++;
        if (active_ind != ind_seen && frames > ind_said + 200)
            log_printf("census: indirect draws in frame %llu\n", (unsigned long long)frames), ind_said = frames;
        ind_seen = active_ind;
        frame_draws = 0;
        if (++frames % 3000) return;
        std::string s = "census: frames " + std::to_string(frames) + " draws " + std::to_string(draws) + " most " + std::to_string(most);
        const auto add = [&](const char* n, uint64_t v) { if (v) s += std::string(" ") + n + "=" + std::to_string(v); };
        for (int i = 0; i < 6; i++) add((const char*[]){"<250", "<500", "<1000", "<2000", "<4000", ">4000"}[i], busy[i]);
        for (int i = 1; i <= 16; i++) add(("tev" + std::to_string(i)).c_str(), tev[i]);
        for (int i = 1; i < 5; i++) add(("indstages" + std::to_string(i)).c_str(), ind[i]);
        add("indirect_used", active_ind), add("ztex", ztex), add("fog", fog), add("dstalpha", dst_alpha);
        for (int h = 0; h < 2; h++) for (int f = 0; f < 63; f++) add((std::string(h ? "halfcopy" : "copy") + std::to_string(f)).c_str(), copies[h][f]);
        log_printf("%s\n", s.c_str());
    }
} g_census;
#endif

}  // namespace

struct Gx::Impl {
    struct FmtEntry {
        uint32_t lo = 0, hi = 0, a = 0, b = 0, c = 0;
        bool valid = false;
        VertexFormat f;
        DecodeLayout layout;
        MapShape shape, full, bare;  // the one for the plan: with the normals or without
        DrawPlan plan;
        uint32_t plan_xf = 0, plan_mat_a = 0, plan_mat_b = 0;
        bool plan_valid = false;
        size_t size = 0;
    };
    Cp cp;
    Xf xf;
    Bp bp;
    // The game calls a list of some 30 register writes before every piece of a model: 1,400 in a picture, 300 KB. They
    // are part of the level, and it goes back and forth between a few hundred of them. What such a list changes depends
    // only on the registers before it, so that is remembered for the last few of those: mostly a handful of writes.
    struct MaterialLists {
        static constexpr size_t kMost = 1024, kPlaces = 4096, kBefore = 4, kChanges = 30;
        struct Change {
            uint32_t where, value;  // where: BP register, 0x300 + CP register, or XF address
        };
        struct alignas(64) Step {
            uint64_t after[4] = {};  // the keys of BP, CP and XF (two)
            uint32_t count = 0;
            Change changes[kChanges];
        };
        struct alignas(64) Place {
            uint32_t addr = 0, size = 0;
            uint64_t blocks = 0, pages = 0;  // memory stamps: the list is what it was
            uint64_t before[kBefore] = {};   // the keys that `steps` start from; 0: free
            std::unique_ptr<Step[]> steps;
            uint32_t due = 0;   // when to compare it all the same
            uint32_t next = 0;  // the place of the list after this one, last time
            uint32_t seen[kBefore] = {};
            bool plain = false, restless = false;
            std::vector<uint8_t> bytes;
        };
        uint32_t last = 0;
        // Like Meshes::follow(): the lists of a picture come in the order of the one before.
        void follow(uint32_t at) {
            if (places[last].next != at) places[last].next = at;
            last = at;
            const Place& one = places[places[at].next];
            if (const char* const steps = reinterpret_cast<const char*>(one.steps.get()))
                for (size_t i = 0; i < 2; i++) __builtin_prefetch(steps + 64 * i);
            const char* const two = reinterpret_cast<const char*>(&places[one.next]);
            __builtin_prefetch(two);
            __builtin_prefetch(two + 64);
        }
        std::vector<Place> places = std::vector<Place>(kPlaces);
        static constexpr size_t kWays = 4;
        struct Tag {
            uint32_t addr = 0, seen = 0;
        };
        std::vector<Tag> tags = std::vector<Tag>(kPlaces);  // of the places, so that a search reads only the right one
        uint64_t known = 0, run = 0, silent = 0;

        static bool plain(const uint8_t* d, size_t size) {
            for (size_t at = 0; at < size;) {
                const uint8_t op = d[at];
                if (op == 0) {
                    at++;
                } else if (op == 0x61) {
                    // 0x44 to 0x7F do something when written. 0xFE masks the write after it. It has to be in this list.
                    if (size - at < 5 || (d[at + 1] >= 0x44 && d[at + 1] < 0x80)) return false;
                    if (d[at + 1] == 0xFE && (size - at < 10 || d[at + 5] != 0x61 || d[at + 6] == 0xFE)) return false;
                    at += 5;
                } else if (op == 0x08) {
                    if (size - at < 6 || !Cp::of_material(d[at + 1])) return false;
                    at += 6;
                } else if (op == 0x10) {
                    if (size - at < 5) return false;
                    const uint32_t h = be32(d + at + 1);
                    const size_t count = ((h >> 16) & 15) + 1, first = h & 0xFFFF;
                    if (size - at < 5 + 4 * count) return false;
                    for (size_t i = 0; i < count; i++)
                        if (!Xf::of_material(first + i) || first + i >= 0x1060) return false;
                    at += 5 + 4 * count;
                } else {
                    return false;
                }
            }
            return true;
        }
        // The place of this list, with its bytes looked at. Null: not one of these.
        Place* find(size_t addr, size_t size, const uint8_t* list, uint32_t frame) {
            size_t at = ((uint32_t(addr >> 5) * 2654435761u) >> 22) * kWays, oldest = at;
            const size_t end = at + kWays;
            for (; at < end && tags[at].addr != addr; at++)
                if (frame - tags[at].seen > frame - tags[oldest].seen) oldest = at;
            if (at == end) at = oldest;
            tags[at] = {uint32_t(addr), frame};
            follow(uint32_t(at));
            Place& p = places[at];
            const bool same = p.addr == addr && p.size == size;
            if (same && !p.restless && int32_t(frame - p.due) < 0) {
                const uint64_t blocks = fepor::memory_stamp_blocks(uint32_t(addr), uint32_t(size));
                if (blocks == p.blocks) return p.plain ? &p : nullptr;
                if (fepor::memory_stamp(uint32_t(addr), uint32_t(size)) == p.pages) {
                    p.blocks = blocks;
                    return p.plain ? &p : nullptr;
                }
            }
            // The stamps first, then the bytes.
            const uint64_t blocks = fepor::memory_stamp_blocks(uint32_t(addr), uint32_t(size));
            const uint64_t pages = fepor::memory_stamp(uint32_t(addr), uint32_t(size));
            if (!same || std::memcmp(p.bytes.data(), list, size)) {
                if (same && pages == p.pages) {
                    p.restless = true;
                    if (silent++ < 8) log_printf("material-v1: the list at %08zx changed without a word\n", addr);
                } else if (!same) {
                    p.restless = false;
                }
                p.addr = uint32_t(addr), p.size = uint32_t(size);
                p.bytes.assign(list, list + size);
                p.plain = plain(p.bytes.data(), size);
                if (p.plain && !p.steps) p.steps = std::make_unique<Step[]>(kBefore);
                for (uint64_t& before : p.before) before = 0;
            }
            p.blocks = blocks, p.pages = pages;
            p.due = frame + 32 + uint32_t((uint32_t(addr >> 5) * 2654435761u) >> 27);  // spread over the pictures
            return p.plain ? &p : nullptr;
        }
    } materials;

    // Run a material list. False when it holds something else than register writes.
    bool run_material(size_t addr, size_t size, const uint8_t* ram_list, uint32_t frame) {
        if (bp.mask != 0xFFFFFFu) return false;
        MaterialLists::Place* const p = materials.find(addr, size, ram_list, frame);
        if (!p) return false;
        const uint64_t before = (bp.state_key + cp.material_key + xf.material_key) | 1;
        size_t free = 0;
        for (size_t i = 0; i < MaterialLists::kBefore; i++) {
            if (p->before[i] == before) {
                const MaterialLists::Step& step = p->steps[i];
                p->seen[i] = frame;
                ++materials.known;
                if (!step.count) return true;
                for (uint32_t k = 0; k < step.count; k++) {
                    const auto [where, value] = step.changes[k];
                    if (where < 0x100) bp.set(where, value);
                    else if (where < 0x1000) cp.set(uint8_t(where), value);
                    else xf.regs[where - 0x1000] = value, xf.version++;
                }
                bp.state_key = step.after[0], cp.material_key = step.after[1];
                xf.material_key = step.after[2], xf.state_key += step.after[3];
                state_dirty = true;
                return true;
            }
            if (p->before[free] && (!p->before[i] || frame - p->seen[i] > frame - p->seen[free])) free = i;
        }
        ++materials.run;
        MaterialLists::Step& step = p->steps[free];
        p->before[free] = 0;
        step.count = 0;
        bool fits = true;
        const auto note = [&](uint32_t where, uint32_t value) {
            if (step.count == MaterialLists::kChanges) fits = false;
            else step.changes[step.count++] = {where, value};
        };
        const uint64_t projection = xf.state_key;
        const uint8_t* const d = p->bytes.data();
        for (size_t at = 0; at < size;) {
            const uint8_t op = d[at];
            if (op == 0) {
                at++;
            } else if (op == 0x61) {
                const uint32_t word = be32(d + at + 1), reg = word >> 24;
                uint32_t v = word & 0x00FFFFFFu;
                at += 5;
                if (reg == 0xFE) {
                    bp.mask = v;
                    continue;
                }
                v = (bp.regs[reg] & ~bp.mask) | (v & bp.mask);
                bp.mask = 0xFFFFFFu;
                // Colours and constants share their registers, and the keys do not say which one was last.
                if (bp.regs[reg] == v && !(reg >= kTevReg && reg < kTevReg + 8)) continue;
                bp.write(reg, v);
                state_dirty = true;
                note(reg, v);
            } else if (op == 0x08) {
                const uint32_t v = be32(d + at + 2);
                if (!cp.has(d[at + 1], v)) cp.load(d[at + 1], v), note(0x300 + d[at + 1], v);
                at += 6;
            } else {
                const uint32_t h = be32(d + at + 1);
                const size_t count = ((h >> 16) & 15) + 1, first = h & 0xFFFF;
                for (size_t i = 0; i < count; i++) {
                    const uint32_t v = be32(d + at + 5 + 4 * i);
                    if (xf.regs[first + i - 0x1000] == v) continue;
                    xf.write(first + i, v);
                    state_dirty = true;
                    note(uint32_t(first + i), v);
                }
                at += 5 + 4 * count;
            }
        }
        if (fits) {
            p->before[free] = before;
            p->seen[free] = frame;
            step.after[0] = bp.state_key, step.after[1] = cp.material_key, step.after[2] = xf.material_key;
            step.after[3] = xf.state_key - projection;
        }
        return true;
    }
    GxTluts tluts;
    std::vector<uint8_t> buf;
    std::vector<GxVertex> verts;  // reused vertex buffer (keeps its capacity)
    GxDrawCall draw;              // reused draw call (state + vertex buffer)
    std::vector<GxDrawCall> hair;  // the ends of hair that wait, see hand_over()
    size_t hair_count = 0;
    // Worker-owned rings. An event in flight keeps its own reference.
    // The queue usually holds a few dozen draws, and walking all the slots (24 MB of
    // vertices) would make every draw a write to cold memory. Start over as soon as the
    // first slots are free again; probe other groups only when the renderer is far behind.
    template <class T>
    struct Ring {
        static constexpr unsigned kSlots = 8192, kHot = 256;  // twice the event queue
        std::shared_ptr<T> slots[kSlots];
        unsigned next = 0;
        template <class Make>
        std::shared_ptr<T> take(Make&& make) {
            const auto idle = [&](unsigned i) { return !slots[i] || slots[i].use_count() == 1; };
            if (next >= kHot && idle(0) && idle(kHot / 2)) next = 0;
            for (unsigned i = 0; i < kSlots / kHot; ++i, next += kHot) {
                next &= kSlots - 1;
                if (!idle(next)) continue;
                std::atomic_thread_fence(std::memory_order_acquire);  // the renderer's last reads are done
                auto& slot = slots[next++];
                if (!slot) slot = make();
                return slot;
            }
            return make();
        }
    };
    Ring<MapMesh> meshRing;
    Ring<MapSetup> setupRing;

    // Matrices map.vert has room for: for indexed transforms, tex[1..4] can hold two extra
    // pairs of position and normal matrices, less with more texgens.
    unsigned max_matrices() const {
        const unsigned gens = draw.state->nuv;
        return gens <= 1 ? 3 : gens <= 3 ? 2 : 1;
    }

    // Whether map.vert can draw this with the current state, apart from the vertices.
    bool fits(const MapShape& shape, const DrawPlan& plan) const {
        const unsigned gens = draw.state->nuv;
        if ((!dec.perspective && draw.state->wide2d) || dec.num_tex < gens || gens > 6 || (shape.bare && plan.need_normal)) return false;
        // A one-stage draw can pick any of the first three coordinate sets.
        if (gens > 3 && draw.state->num_tev_stages < 2) return false;
        if (dec.num_chan > 1 && !plan.ch_const[1]) return false;
        for (unsigned i = 0; i < gens; ++i) {
            const unsigned row = plan.tg[i].row;
            if (plan.tg[i].mtx_idx || row > 4u + shape.uvs || row == 3 || row == 4) return false;
        }
        if (dec.chans[0].attenuated && dec.chans[0].n_lights > 2) return false;
        // The sixth coordinate set uses the slots of lights 4-7.
        return gens <= 5 || !(dec.chans[0].attenuated || dec.chans[0].n_lights > 4);
    }

    // What pack() found out about the vertices.
    struct Packed {
        unsigned ids[3] = {}, used = 0;  // the matrices they choose, in the order of the pairs
        // Where each array was read. The arrays in their order; those a draw does not have are left out.
        struct Range {
            uint32_t at = 0, size = 0;
            bool operator==(const Range&) const = default;
        } read[7];
    };

    // Three 16-bit components (1 = 16384) in 11, 11 and 10 bits: the float positions leave no more room.
    static uint32_t pack_normal(const uint8_t* p) {
        const auto part = [&](int i, int most) {
            const int v = int16_t(load_be16(p + 2 * i)) * most;
            return uint32_t(std::clamp((v + (v < 0 ? -8192 : 8192)) / 16384, -most, most));
        };
        return part(0, 1023) << 21 | (part(1, 1023) & 0x7FF) << 10 | (part(2, 511) & 0x3FF);
    }

    // Pack the vertices of one draw for map.vert. False when the shader cannot draw them.
    template <bool indexed, bool color, bool wide, unsigned uvs, bool real = false, bool bare = false, bool skip = false>
    bool pack(const uint8_t* ram, const uint8_t* indices, size_t count, uint8_t (*to)[24], Packed& found) const {
        constexpr size_t size = (indexed ? 1 : 0) + (bare && !skip ? 2 : 4) + (color ? 2 : 0) + 2 * uvs;
        const unsigned maxIds = max_matrices();
        const bool farPair = maxIds < 3;  // byte 9 selects the pair per vertex: 0 and 1, or 0 and 2
        unsigned ids[3] = {}, used = 0;
        // Local copies; the stores into the mesh may alias cp.
        constexpr unsigned kColor = bare ? 1 : 2;  // after the positions and the normals
        constexpr unsigned kUv = kColor + (color ? 1 : 0);
        constexpr unsigned kArrays = kUv + uvs;
        uint64_t abase[kArrays], astride[kArrays];
        uint32_t least[kArrays], most[kArrays];
        for (unsigned k = 0; k < kArrays; ++k) {
            const unsigned array = k < kColor ? k : k < kUv ? 2 : 4 + k - kUv;
            abase[k] = cp.array_base[array];
            astride[k] = cp.array_stride[array];
            least[k] = 0xFFFF;
            most[k] = 0;
        }
        // The attributes lie scattered in main memory. Work out where, some vertices at a
        // time, and ask for them, so that several fetches overlap; then put them together.
        // Vertices repeated by collect() are not worth a branch here.
        constexpr size_t kBlock = 16;
        for (size_t first = 0; first < count; first += kBlock) {
            const size_t n = std::min(kBlock, count - first);
            uint64_t at[kBlock][kArrays], last = 0;
            uint32_t pair[kBlock];
            for (size_t i = 0; i < n; ++i, indices += size) {
                if constexpr (indexed) {
                    const unsigned mi = indices[0] & 63;
                    unsigned id = 0;
                    while (id < used && ids[id] != mi) ++id;
                    if (id == maxIds) return false;
                    if (id == used) ids[used++] = mi;
                    pair[i] = farPair && id ? 2 : id;
                }
                for (unsigned k = 0; k < kArrays; ++k) {
                    const uint32_t index = load_be16(indices + (indexed ? 1 : 0) + 2 * (k + (skip && k ? 1 : 0)));
                    least[k] = std::min(least[k], index);
                    most[k] = std::max(most[k], index);
                    const uint64_t a = abase[k] + index * astride[k];
                    at[i][k] = a;
                    last = std::max(last, a);
                    __builtin_prefetch(ram + (a & 0x01FFFFFFu));
                }
            }
            if (last + 12 > kRamLimit) return false;  // eight or twelve bytes are read below, whatever the size
            for (size_t i = 0; i < n; ++i) {
                const auto word = [&](unsigned k) {
                    uint64_t w;
                    std::memcpy(&w, ram + at[i][k], 8);
                    return w;
                };
                if constexpr (real) {
                    // Bytes 0-11 position, 12-15 colour, 16-19 coordinates, 20-22 normal or 20-23 the
                    // second coordinates. A 16-bit normal: 11, 11 and 10 bits in 20-23.
                    uint32_t z;
                    std::memcpy(&z, ram + at[i][0] + 8, 4);
                    uint64_t out[3] = {word(0), z, 0};
                    if constexpr (!bare && !wide) out[2] = (word(1) & 0xFFFFFFull) << 32;
                    if constexpr (!bare && wide) out[2] = uint64_t(__builtin_bswap32(pack_normal(ram + at[i][1]))) << 32;
                    if constexpr (uvs == 2) out[2] = word(kUv + 1) << 32;
                    if constexpr (color) out[1] |= word(kColor) << 32;
                    if constexpr (uvs != 0) out[2] |= word(kUv) & 0xFFFFFFFFull;
                    std::memcpy(to[first + i], out, sizeof out);
                    continue;
                }
                // Bytes 0-5 position, 6-8 normal (6-11 with 16-bit components), 9 matrix pair,
                // 12-15 colour, 16-23 coordinates.
                const uint64_t normal = word(1);
                uint64_t out[3] = {(word(0) & 0xFFFFFFFFFFFFull) | normal << 48,
                                   normal >> 16 & (wide ? 0xFFFFFFFFull : 0xFFull), 0};
                if constexpr (indexed) out[1] |= uint64_t(pair[i]) << 8;
                if constexpr (color) out[1] |= word(2) << 32;
                if constexpr (uvs == 1) out[2] = word(kUv) & 0xFFFFFFFFull;
                if constexpr (uvs == 2) out[2] = (word(kUv) & 0xFFFFFFFFull) | word(kUv + 1) << 32;
                std::memcpy(to[first + i], out, sizeof out);
            }
        }
        std::copy(ids, ids + 3, found.ids);
        found.used = used;
        for (unsigned k = 0; k < kArrays; ++k)
            found.read[k] = {uint32_t(abase[k] + least[k] * astride[k]), uint32_t((most[k] - least[k]) * astride[k] + 12)};
        return true;
    }

    // Two packets for each vertex. Bytes 0-11 position, 12-15 colour, 16-31 four sets of coordinates, 32-35 the normal
    // (three signed bytes, or pack_normal()). These draws are small and nearly all of them stay as they are.
    bool pack_twice(const MapShape& shape, const uint8_t* ram, const uint8_t* indices, size_t count, uint8_t (*to)[24],
                    Packed& found) const {
        const bool normals = !shape.bare, passed = normals || shape.skip;  // skip: there, but not for us
        const unsigned kColor = normals ? 2 : 1, kUv = kColor + shape.color, arrays = kUv + shape.uvs;
        uint64_t abase[7], astride[7];
        uint32_t least[7], most[7];
        for (unsigned k = 0; k < arrays; ++k) {
            const unsigned array = k < kColor ? k : k < kUv ? 2 : 4 + k - kUv;
            abase[k] = cp.array_base[array];
            astride[k] = cp.array_stride[array];
            least[k] = 0xFFFF;
            most[k] = 0;
        }
        const size_t size = 2 * (arrays + (passed && !normals));
        for (size_t i = 0; i < count; ++i, indices += size) {
            const uint8_t* at[7];
            for (unsigned k = 0; k < arrays; ++k) {
                const uint32_t index = load_be16(indices + 2 * (k + (shape.skip && k ? 1 : 0)));
                least[k] = std::min(least[k], index);
                most[k] = std::max(most[k], index);
                const uint64_t a = abase[k] + index * astride[k];
                if (a + 12 > kRamLimit) return false;
                at[k] = ram + a;
            }
            uint8_t out[48] = {};
            std::memcpy(out, at[0], 12);
            if (shape.color) std::memcpy(out + 12, at[kColor], 4);
            for (unsigned k = 0; k < shape.uvs; ++k) std::memcpy(out + 16 + 4 * k, at[kUv + k], 4);
            if (normals && shape.wide) {
                const uint32_t n = __builtin_bswap32(pack_normal(at[1]));
                std::memcpy(out + 32, &n, 4);
            } else if (normals) {
                std::memcpy(out + 32, at[1], 3);
            }
            std::memcpy(to[2 * i], out, sizeof out);
        }
        found.used = 0;
        for (unsigned k = 0; k < arrays; ++k)
            found.read[k] = {uint32_t(abase[k] + least[k] * astride[k]), uint32_t((most[k] - least[k]) * astride[k] + 12)};
        return true;
    }

    bool pack(const MapShape& shape, const uint8_t* ram, const uint8_t* indices, size_t count, uint8_t (*to)[24],
              Packed& found) const {
        if (shape.twice) return pack_twice(shape, ram, indices, count, to, found);
        if (shape.bare) {
            const auto bare = [&]<bool color, bool skip>() {
                if (shape.uvs == 2) return pack<false, color, false, 2, true, true, skip>(ram, indices, count, to, found);
                if (shape.uvs == 1) return pack<false, color, false, 1, true, true, skip>(ram, indices, count, to, found);
                return pack<false, color, false, 0, true, true, skip>(ram, indices, count, to, found);
            };
            if (shape.skip) return shape.color ? bare.template operator()<true, true>() : bare.template operator()<false, true>();
            return shape.color ? bare.template operator()<true, false>() : bare.template operator()<false, false>();
        }
        if (shape.real) {
            const auto one = [&]<bool color, bool wide>() {
                return shape.uvs ? pack<false, color, wide, 1, true>(ram, indices, count, to, found)
                                 : pack<false, color, wide, 0, true>(ram, indices, count, to, found);
            };
            if (shape.wide) return shape.color ? one.template operator()<true, true>() : one.template operator()<false, true>();
            return shape.color ? one.template operator()<true, false>() : one.template operator()<false, false>();
        }
        const auto with_uvs = [&]<bool indexed, bool color, bool wide>() {
            if (shape.uvs == 2) return pack<indexed, color, wide, 2>(ram, indices, count, to, found);
            if (shape.uvs == 1) return pack<indexed, color, wide, 1>(ram, indices, count, to, found);
            return pack<indexed, color, wide, 0>(ram, indices, count, to, found);
        };
        const auto with_color = [&]<bool indexed, bool wide>() {
            return shape.color ? with_uvs.template operator()<indexed, true, wide>()
                               : with_uvs.template operator()<indexed, false, wide>();
        };
        if (shape.indexed) return with_color.template operator()<true, false>();
        return shape.wide ? with_color.template operator()<false, true>()
                          : with_color.template operator()<false, false>();
    }

    // Packed vertices of the models drawn before. A model is a display list that stays in
    // memory, and most of them never change. The game announces what it writes, as it must
    // for the Wii's GPU (memory_written); the numbers of those announcements tell whether
    // the list and the arrays it points to are still the same. Everything is packed again
    // and compared now and then, in case something writes without saying so: "mesh-v1".
    struct MeshEntry {
        struct Key {
            uint32_t at = 0xFFFFFFFFu, avail = 0, start = 0;  // the command, the rest of its list, its first bytes
            uint32_t lo = 0, hi = 0, a = 0, b = 0, c = 0, most = 0;
            uint32_t base[7] = {}, stride[7] = {};
            bool operator==(const Key&) const = default;
        } key;
        std::shared_ptr<MapMesh> mesh;  // null: seen, but not kept (yet)
        uint64_t blocks = 0, pages = 0;       // stamps of the list and the arrays
        Packed::Range list, read[7];
        unsigned ids[3] = {}, used = 0;
        uint32_t groups = 0, original = 0, consumed = 0;  // see DrawBatch
        uint32_t seen = 0, due = 0;                       // frames
        uint32_t next = 0;                                // the entry of the draw after this one, last time
        bool ranges = false;                              // `list` and `read` are valid
        // Seen changing without a word: this game animates vertex colours and leaves it to the cache
        // to write them back some time. Such a model is packed for every picture.
        bool restless = false;

        // Whether nothing was written since memory_writes() was `then`.
        bool older(uint32_t then) const {
            bool all = fepor::memory_older(list.at, list.size, then);
            for (const auto& r : read)
                if (r.size) all = all && fepor::memory_older(r.at, r.size, then);
            return all;
        }
        uint64_t stamp(uint64_t (*of)(uint32_t, uint32_t)) const {
            uint64_t sum = of(list.at, list.size);
            for (const auto& r : read)
                if (r.size) sum += of(r.at, r.size);
            return sum;
        }
    };
    struct Meshes {
        static constexpr size_t kEntries = 16384, kProbes = 4, kMostBytes = 24u << 20;
        std::vector<MeshEntry> entries = std::vector<MeshEntry>(kEntries);
        // Part of the hash of each entry's key, and when it was seen: a search reads no entry but the right one.
        struct Tag {
            uint32_t hash = 0, seen = 0;
        };
        std::vector<Tag> tags = std::vector<Tag>(kEntries);
        size_t bytes = 0;
        uint32_t frame = 0;
        const bool checkAll = std::getenv("FEPOR_CHECK_MEMORY") != nullptr;
        uint64_t hits = 0, kept = 0, packed = 0, looked = 0, silent = 0;

        // Characters are put together anew for every picture, somewhere else each time. Their meshes serve the passes
        // of one picture; a mesh that the next picture does not draw is not kept.
        std::vector<uint32_t> made, before;           // entries that got a mesh in this picture and in the last one
        static constexpr size_t kStep = 64;           // packets
        std::deque<std::shared_ptr<MapMesh>> spare[2 * MapMesh::limit / kStep + 1];  // their memory by size, the oldest first
        std::shared_ptr<MapMesh> take(size_t packets) {
            const size_t steps = (packets + kStep - 1) / kStep;
            auto& of = spare[steps];
            if (!of.empty() && of.front().use_count() == 1) {
                std::atomic_thread_fence(std::memory_order_acquire);  // the renderer's last reads are done
                auto mesh = std::move(of.front());
                of.pop_front();
                mesh->id = 0;
                return mesh;
            }
            return std::make_shared<MapMesh>(steps * kStep);
        }
        void forget_unused() {
            for (const uint32_t at : before) {
                MeshEntry& e = entries[at];
                if (!e.mesh || e.seen == frame) continue;
                auto mesh = e.mesh;
                drop(e);
                auto& of = spare[mesh->room / kStep];
                if (of.size() < 256) of.push_back(std::move(mesh));
            }
            before.swap(made);
            made.clear();
        }
        void clear() {
            for (auto& e : entries) e = MeshEntry{};
            for (auto& t : tags) t = Tag{};
            bytes = 0;
        }
        void next_frame() {
            forget_unused();
            if (bytes > kMostBytes) clear();
            if (++frame % 120 || !(hits + packed)) return;
            log_printf("mesh-v1: %llu draws known, %llu packed, %llu new, %llu looked at again, "
                       "%llu changed without a word, %zu KB kept\n",
                       (unsigned long long)hits, (unsigned long long)packed, (unsigned long long)kept,
                       (unsigned long long)looked, (unsigned long long)silent, bytes >> 10);
            hits = packed = kept = looked = 0;
        }
        void drop(MeshEntry& e) {
            if (e.mesh) bytes -= size_t(e.mesh->room) * 24;
            e.mesh.reset();
        }
        // The entry of a draw, a new one if there is none.
        MeshEntry* find(const FmtEntry& fc, const Cp& cp, unsigned most, uint32_t at, size_t avail, const uint8_t* d) {
            typename MeshEntry::Key key;
            key.at = at;
            key.avail = uint32_t(avail);
            key.start = uint32_t(d[0]) << 16 | be16(d + 1);
            key.lo = fc.lo, key.hi = fc.hi, key.a = fc.a, key.b = fc.b, key.c = fc.c;
            key.most = most | (fc.shape.skip ? 256 : 0);  // the same list packed without its normals is another mesh
            const auto array = [&](unsigned k, unsigned n) {
                key.base[k] = cp.array_base[n];
                key.stride[k] = cp.array_stride[n];
            };
            array(0, 0), array(1, 1);
            if (fc.shape.color) array(2, 2);
            for (unsigned i = 0; i < fc.shape.uvs; ++i) array(3 + i, 4 + i);
            uint64_t h = (uint64_t(at) << 32 | key.base[0]) * 0x9E3779B97F4A7C15ull;
            h = (h ^ h >> 32 ^ most) * 0x9E3779B97F4A7C15ull;
            const uint32_t hash = uint32_t(h) | 1;
            const size_t first = (h >> 40) % (kEntries / kProbes) * kProbes;
            size_t oldest = first;
            for (size_t i = first; i < first + kProbes; ++i) {
                if (tags[i].hash == hash && entries[i].key == key) {
                    MeshEntry& e = entries[i];
                    e.seen = tags[i].seen = frame;
                    follow(e);
                    return &e;
                }
                if (frame - tags[i].seen > frame - tags[oldest].seen) oldest = i;
            }
            tags[oldest] = {hash, frame};
            MeshEntry* const worst = &entries[oldest];
            drop(*worst);
            *worst = MeshEntry{};
            worst->key = key;
            worst->seen = frame;
            follow(*worst);
            return worst;
        }
        // A picture draws nearly the same models in the same order as the one before. Their entries, lists and
        // meshes are all over the memory: ask for those of the next two draws while this one is worked on.
        MeshEntry* last = nullptr;
        const uint8_t* ram = nullptr;
        void follow(MeshEntry& e) {
            const uint32_t at = uint32_t(&e - entries.data());
            if (last && last->next != at) last->next = at;
            last = &e;
            const MeshEntry& one = entries[e.next];  // asked for during the draw before
            if (one.key.at < kRamLimit - 256 && ram) {
                const uint8_t* const list = ram + one.key.at;
                __builtin_prefetch(list - (one.key.at >= 64 ? 64 : 0));
                __builtin_prefetch(list);
                __builtin_prefetch(ram + std::min<size_t>(one.key.at + one.consumed, kRamLimit - 1));
            }
            __builtin_prefetch(one.mesh.get());
            const uint8_t* const two = reinterpret_cast<const uint8_t*>(&entries[one.next]);
            for (size_t i = 0; i < sizeof(MeshEntry); i += 64) __builtin_prefetch(two + i);
        }
        bool unchanged(MeshEntry& e) {
            if (!e.mesh || e.restless) return false;
            const uint64_t blocks = e.stamp(fepor::memory_stamp_blocks);
            if (blocks == e.blocks) return true;
            if (e.stamp(fepor::memory_stamp) != e.pages) return false;
            e.blocks = blocks;
            return true;
        }
        // Spread the complete looks over the frames.
        void look_later(MeshEntry& e) { e.due = frame + 32 + uint32_t((e.key.at * 2654435761u) >> 27); }
    } meshes;

    // Pack a draw and remember it, from the second time on: then it is known where its vertices are.
    bool pack_draw(const FmtEntry& fc, const uint8_t* ram, const uint8_t* indices, size_t count, MeshEntry* known,
                   size_t groups, size_t original, size_t consumed) {
        if (!count || count > MapMesh::limit || !ram) return false;
        // The stamps first, then the bytes: what is written meanwhile counts as a change later.
        uint64_t blocks = 0, pages = 0;
        const bool keep = known && known->ranges;
        const uint32_t written = fepor::memory_writes();
        const size_t packets = fc.shape.twice ? 2 * count : count;
        std::shared_ptr<MapMesh> mesh;
        if (keep) {
            blocks = known->stamp(fepor::memory_stamp_blocks);
            pages = known->stamp(fepor::memory_stamp);
            // Characters in battle move every second picture: the memory of the last pose will do.
            if (known->mesh && known->mesh.use_count() == 1 && known->mesh->count == count) {
                std::atomic_thread_fence(std::memory_order_acquire);  // the renderer's last reads are done
                mesh = known->mesh;
                mesh->id = 0;
            } else {
                mesh = meshes.take(packets);
            }
            meshes.drop(*known);
        } else if (known && !known->restless) {
            mesh = meshes.take(packets);
        } else if (fc.shape.twice) {
            mesh = std::make_shared<MapMesh>(packets);
        } else {
            mesh = meshRing.take([] { return std::make_shared<MapMesh>(MapMesh::limit); });
        }
        Packed found;
        if (!pack(fc.shape, ram, indices, count, mesh->bytes.get(), found)) return false;
        mesh->count = uint32_t(count);
        mesh->twice = fc.shape.twice;
        ++meshes.packed;
        if (known) {
            const typename Packed::Range list{known->key.at, uint32_t(consumed)};
            bool sure = keep && list == known->list && std::equal(found.read, found.read + 7, known->read);
            if (!sure) {
                known->list = list;
                std::copy(found.read, found.read + 7, known->read);
                known->ranges = true;
                if (!keep && !known->restless) {
                    // The first time. The stamps are from after the packing: good if nothing was written since it began.
                    blocks = known->stamp(fepor::memory_stamp_blocks);
                    pages = known->stamp(fepor::memory_stamp);
                    sure = known->older(written);
                }
            }
            if (sure) {
                static uint64_t next = 0;
                mesh->id = ++next;
                known->mesh = mesh;
                known->blocks = blocks;
                known->pages = pages;
                std::copy(found.ids, found.ids + 3, known->ids);
                known->used = found.used;
                known->groups = uint32_t(groups);
                known->original = uint32_t(original);
                known->consumed = uint32_t(consumed);
                meshes.look_later(*known);
                meshes.bytes += size_t(mesh->room) * 24;
                meshes.made.push_back(uint32_t(known - meshes.entries.data()));
                ++meshes.kept;
            }
        }
        set_up(fc, found.ids, found.used);
        draw.map = mesh;
        draw.vertices.clear();
        return true;
    }

    // Everything the contents of a MapSetup depend on.
    struct SetupKey {
        uint32_t xf = 0, matrices = 0, mat_a = 0, mat_b = 0, lo = 0, hi = 0, a = 0, b = 0, c = 0, gens = 0, used = 0;
        unsigned ids[3] = {};
        bool operator==(const SetupKey&) const = default;
    } setupKey;
    std::shared_ptr<const MapSetup> setup;  // the last one

    // The matrices, lights and coordinate generators for map.vert.
    void set_up(const FmtEntry& fc, const unsigned (&matrices)[3], unsigned used) {
        const MapShape& shape = fc.shape;
        const DrawPlan& plan = fc.plan;
        const unsigned gens = draw.state->nuv;
        unsigned ids[3] = {unsigned(cp.mat_idx_a & 63), 0, 0};
        if (shape.indexed) std::copy(matrices, matrices + 3, ids);
        else used = 1;
        const SetupKey key{xf.version, xf.mat_version, cp.mat_idx_a, cp.mat_idx_b, fc.lo, fc.hi, fc.a, fc.b, fc.c,
                           gens,       used,           {ids[0], ids[1], ids[2]}};
        if (setup && key == setupKey) {
            draw.setup = setup;
            return;
        }
        setup.reset();
        const auto next = setupRing.take([] { return std::make_shared<MapSetup>(); });
        static uint64_t last = 0;
        next->id = ++last;
        auto& u = next->u;
        for (unsigned j = 0; j < used; ++j) {
            const unsigned slotId = gens > 1 && j ? 2 : j;
            auto* pm = j ? u.tex[2 * slotId - 1] : u.pm;
            auto* nm = j ? u.tex[2 * slotId] : u.nm;
            xf.pos_matrix(ids[j], pm);
            float rows[3][3];
            xf.normal_matrix(ids[j], rows);
            for (int i = 0; i < 3; i++) std::memcpy(nm[i], rows[i], 12);
        }
        // Normal transforms use xyz only.
        u.nm[0][3] = shape.real ? 0.f : comp_scale(fc.f.pos_shift);  // the draw's own scales, see near(); 0: floats
        u.nm[1][3] = float(gens);
        // Negative UV scale selects signed 16-bit normals in map.vert.
        u.nm[2][3] = (shape.wide ? -1.f : 1.f) * comp_scale(fc.f.tex_shift[0]);
        std::memcpy(u.proj, dec.proj, sizeof u.proj);
        u.depth[0] = dec.zr / kDepthSteps;
        u.depth[1] = dec.zf / kDepthSteps;
        u.depth[2] = plan.need_normal ? 1.f : 0.f;
        const auto& ch = dec.chans[0];
        const bool active = dec.num_chan != 0;
        for (int i = 0; i < 4; i++) {
            u.mat[i] = active ? ch.mat[i] : 1.f;
            u.amb[i] = ch.amb[i];
            u.second[i] = dec.num_chan > 1 ? dec.chans[1].mat[i] : 1.f;
        }
        u.amb[3] = comp_scale(fc.f.tex_shift[1]);  // the lights have no alpha: the scale of the second coordinates
        u.flags[0] = active && shape.color && ch.vertex_colour;
        u.flags[1] = active && shape.color && ch.vertex_alpha;
        u.flags[2] = active && shape.color && ch.vertex_ambient;
        u.flags[3] = active && ch.lit ? (ch.diffuse_func ? 2.f : 1.f) : 0.f;
        u.depth[3] = float(ch.n_lights);
        for (size_t i = 0; i < ch.n_lights; i++) {
            std::memcpy(u.lp[i], ch.lights_pos[i], 12);
            std::memcpy(u.lc[i], ch.lights_col[i], 12);
        }
        // The lights have no alpha: the scales of the third and fourth coordinates, and whether there are any.
        u.lc[0][3] = shape.twice ? comp_scale(fc.f.tex_shift[2]) : 0.f;
        u.lc[1][3] = shape.twice ? comp_scale(fc.f.tex_shift[3]) : 0.f;
        u.lc[2][3] = shape.twice ? 1.f : 0.f;
        if (active && ch.lit && ch.attenuated) {
            // Falloff terms of at most two lights use the slots of lights 4-7.
            u.flags[3] = ch.diffuse_func ? 4.f : 3.f;
            for (size_t i = 0; i < ch.n_lights; i++) {
                std::memcpy(u.lp[4 + 2 * i], ch.lights_dir[i], 12);
                std::memcpy(u.lp[5 + 2 * i], ch.lights_cos[i], 12);
                std::memcpy(u.lc[4 + 2 * i], ch.lights_dist[i], 12);
                u.lp[4 + 2 * i][3] = ch.specular ? 1.f : 0.f;
            }
        }
        for (unsigned i = 0; i < gens; i++) {
            const auto& t = plan.tg[i];
            xf.pos_matrix(t.mtx_def & 63, i < 5 ? u.tex[i] : &u.lp[4]);
            float* const info = i < 5 ? u.info[i] : u.lp[7];
            info[0] = float(t.row);
            info[1] = float(t.ty);
            info[2] = t.abc1;
            info[3] = t.stq;
        }
        setupKey = key;
        setup = next;
        draw.setup = next;
    }

    FmtEntry fmt_cache[64];     // vertex formats, by the CP registers they come from
    DecodeSetup dec;            // XF-derived vertex decode constants (cached until XF changes)
    bool state_dirty = true;    // BP/XF display state changed since the last draw
    // One object for equal render states. The registers often differ only in what the state does not use, so there are
    // two tables: by the registers, and by what came out.
    struct StateStore {
        using State = std::shared_ptr<const GxRenderState>;
        static constexpr size_t kSets = 2048, kWays = 4;
        struct Slot {
            uint64_t key = 0;
            uint32_t seen = 0;
            State state;
        };
        std::vector<Slot> byRegisters = std::vector<Slot>(kSets * kWays), byContents = std::vector<Slot>(kSets * kWays);
        uint64_t now = 0;  // of the last one given out
        GxRenderState work{};
        uint64_t built = 0, made = 0;

        // The slot with this key, or the one unused for longest (its state is another one's, or null).
        static Slot& look(std::vector<Slot>& table, uint64_t key, uint32_t frame) {
            Slot* const set = &table[(key >> 20) % kSets * kWays];
            Slot* worst = set;
            for (size_t i = 0; i < kWays; ++i) {
                if (set[i].state && set[i].key == key) {
                    set[i].seen = frame;
                    return set[i];
                }
                if (!worst->state) continue;
                if (!set[i].state || frame - set[i].seen > frame - worst->seen) worst = &set[i];
            }
            return *worst;
        }
        // `build` fills `work`.
        template <class Build>
        const State& get(uint64_t key, uint32_t frame, uint32_t& serial, Build&& build) {
            Slot& slot = look(byRegisters, key, frame);
            if (slot.state && slot.key == key) return slot.state;
            build(work);
            ++built;
            uint64_t sum = 0;
            GxRenderState::each_used(work, [&](size_t from, size_t to) {
                if (from == GxRenderState::kPlain) from += sizeof work.serial;
                for (; from < to; from += 8) {
                    uint64_t part = 0;
                    std::memcpy(&part, reinterpret_cast<const char*>(&work) + from, std::min<size_t>(8, to - from));
                    sum = (sum ^ part) * 0x9E3779B97F4A7C15ull;
                    sum ^= sum >> 29;
                }
                return true;
            });
            Slot& same = look(byContents, sum, frame);
            if (!same.state || same.key != sum || !same.state->same_used(work)) {
                // Nobody else has it: write into the old one.
                std::shared_ptr<GxRenderState> fresh;
                if (same.state && same.state.use_count() == 1) {
                    std::atomic_thread_fence(std::memory_order_acquire);
                    fresh = std::const_pointer_cast<GxRenderState>(same.state);
                } else {
                    fresh = std::make_shared<GxRenderState>();
                }
                fresh->copy_used(work);
                fresh->serial = ++serial;
                ++made;
                same.key = sum;
                same.seen = frame;
                same.state = std::move(fresh);
            }
            slot.key = key;
            slot.seen = frame;
            slot.state = same.state;
            return slot.state;
        }
    } states;
    uint32_t tlut_serial = 0;   // bumped on every TLUT load (palette hash cache key)
    uint32_t state_serial = 0;  // of the last GxRenderState made
    bool lost = false;
    size_t zero_run = 0;
};

namespace {

// The bounding box of the pixel engine: the part of the EFB drawn on since registers 0x55 and 0x56 were
// cleared. The game clears it, draws a character or a crowd, waits for a token, reads the box and copies
// that part of the picture into a texture. Here it comes from the corners of the primitives, so it can be a
// little larger than on the console, which looks at the pixels.
struct BoundingBox {
    bool& on = g_bounding_box_on;
    int32_t left = 1023, right = 0, top = 1023, bottom = 0;

    void clear(uint32_t reg, uint32_t v) {
        if (reg == 0x55) left = v & 0x3FF, right = v >> 10 & 0x3FF;
        else top = v & 0x3FF, bottom = v >> 10 & 0x3FF;
        on = true;
        g_bounding_box_read.store(false, std::memory_order_relaxed);
        publish();
    }
    void publish() const {
        g_bounding_box.store((uint64_t)left | (uint64_t)right << 16 | (uint64_t)top << 32 | (uint64_t)bottom << 48,
                             std::memory_order_release);
    }
    bool active() {
        if (on && g_bounding_box_read.load(std::memory_order_relaxed)) on = false;
        return on;
    }
    void add(const GxDrawCall& d) {
        const GxRenderState& st = *d.state;
        const int32_t x0 = std::max(0, st.scissor[0]), x1 = std::min(639, st.scissor[0] + st.scissor[2] - 1);
        const int32_t y0 = std::max(0, st.scissor[1]), y1 = std::min(527, st.scissor[1] + st.scissor[3] - 1);
        if (x1 < x0 || y1 < y0) return;
        const float* vp = st.viewport;
        auto primitive = [&](std::initializer_list<size_t> corners) {
            float lx = 1e9f, hx = -1e9f, ly = 1e9f, hy = -1e9f;
            unsigned behind = 0;
            for (const size_t i : corners) {
                const float* p = d.vertices[i].pos;
                if (!(p[3] > 1e-4f)) {
                    ++behind;
                    continue;
                }
                const float x = vp[0] + (p[0] / p[3] * 0.5f + 0.5f) * vp[2];
                const float y = vp[1] + (0.5f - 0.5f * p[1] / p[3]) * vp[3];
                lx = std::min(lx, x), hx = std::max(hx, x), ly = std::min(ly, y), hy = std::max(hy, y);
            }
            if (behind == corners.size()) return;
            if (behind) lx = ly = 0, hx = hy = 1023;  // through the camera plane: anywhere
            if (!(hx > (float)x0 && lx <= (float)x1 && hy > (float)y0 && ly <= (float)y1)) return;
            left = std::min(left, std::max(x0, (int32_t)std::floor(std::max(lx, 0.f))));
            top = std::min(top, std::max(y0, (int32_t)std::floor(std::max(ly, 0.f))));
            right = std::max(right, std::min(x1, (int32_t)std::ceil(std::min(hx, 1023.f))));
            bottom = std::max(bottom, std::min(y1, (int32_t)std::ceil(std::min(hy, 1023.f))));
        };
        const size_t n = d.vertices.size();
        switch (d.prim) {
            case GxPrim::Triangles: for (size_t i = 2; i < n; i += 3) primitive({i - 2, i - 1, i}); break;
            case GxPrim::Quads: for (size_t i = 3; i < n; i += 4) primitive({i - 3, i - 2, i - 1, i}); break;
            case GxPrim::TriangleStrip: for (size_t i = 2; i < n; ++i) primitive({i - 2, i - 1, i}); break;
            case GxPrim::TriangleFan: for (size_t i = 2; i < n; ++i) primitive({0, i - 1, i}); break;
            case GxPrim::Lines: for (size_t i = 1; i < n; i += 2) primitive({i - 1, i}); break;
            case GxPrim::LineStrip: for (size_t i = 1; i < n; ++i) primitive({i - 1, i}); break;
            case GxPrim::Points: for (size_t i = 0; i < n; ++i) primitive({i}); break;
        }
    }
};
BoundingBox g_box;  // the decoder is one thread

// Gives a draw to the renderer. Hair fades out at its ends and still closes the depth there. What the game draws after
// the skaters (the view out of a window, trees) is then missing around the head, and the sky shows as a bright fringe.
// Hair is the only thing with this alpha test. Draw it twice: only what is more than half solid closes the depth, and
// then the soft ends lie over it without depth. Later pictures may cover the ends, but there is no fringe.
// A head has many such pieces in a row: their ends wait for the last one, so the renderer changes its state only twice.
void draw_ends(Gx::Impl& s, const uint8_t* ram, GxSink& sink) {
    for (size_t i = 0; i < s.hair_count; i++) sink.on_draw(s.hair[i], ram, s.tluts);
    s.hair_count = 0;
}

void hand_over(Gx::Impl& s, GxDrawCall& draw, const uint8_t* ram, GxSink& sink) {
    constexpr uint32_t kHairTest = 0x361414, kSolidTest = 0x368080, kFade = 0x4A1, kFadeBits = 0xFE1, kWriteDepth = 0x10;
    const GxRenderState& now = *draw.state;
    if (__builtin_expect(now.alpha_compare != kHairTest, 1) || (now.blend_mode & kFadeBits) != kFade || !(now.z_mode & kWriteDepth)) {
        if (__builtin_expect(s.hair_count != 0, 0)) draw_ends(s, ram, sink);
        return sink.on_draw(draw, ram, s.tluts);
    }
    const auto given = draw.state;
    const auto variant = [&](uint64_t which, auto&& change) {
        return s.states.get(state_part(0x400 + uint32_t(which), given->serial), s.meshes.frame, s.state_serial, [&](GxRenderState& to) {
            to.copy_used(*given);
            change(to);
        });
    };
    if (s.hair_count == s.hair.size()) s.hair.emplace_back();
    GxDrawCall& ends = s.hair[s.hair_count++];
    ends.map = draw.map, ends.setup = draw.setup, ends.prim = draw.prim, ends.vertices = draw.vertices;
    ends.tlut_serial = draw.tlut_serial;
    ends.state = variant(0, [](GxRenderState& to) { to.z_mode &= ~kWriteDepth; });
    draw.state = variant(1, [](GxRenderState& to) { to.alpha_compare = kSolidTest; });
    sink.on_draw(draw, ram, s.tluts);
    draw.state = given;
}

void bp_write(Gx::Impl& s, GxStats& stats, uint32_t reg, uint32_t value, const uint8_t* ram, GxSink* sink) {
    uint32_t v = value & 0x00FFFFFFu;
    reg &= 0xFFu;
    if (reg == 0xFE) {
        s.bp.mask = v;
        return;
    }
    if (__builtin_expect(s.bp.mask != 0xFFFFFFu, 0)) {
        v = (s.bp.regs[reg] & ~s.bp.mask) | (v & s.bp.mask);
        s.bp.mask = 0xFFFFFFu;
    }
    // Games often rewrite the same BP values before every draw of a model; an
    // unchanged register does not make the render state stale.
    const bool changed = s.bp.regs[reg] != v;
    s.bp.write(reg, v);
    if (changed) s.state_dirty = true;
    switch (reg) {
        case kTriggerCopy: {
            stats.copies += 1;
            const uint32_t* r = s.bp.regs;
            const uint32_t tl = r[kEfbTl], wh = r[kEfbWh];
            const uint32_t ar = r[kClearAr], gb = r[kClearGb];
            const uint32_t f = (v >> 3) & 15;
            GxCopyEfb c;
            c.x = tl & 0x3FF;
            c.y = (tl >> 10) & 0x3FF;
            c.width = (wh & 0x3FF) + 1;
            c.height = ((wh >> 10) & 0x3FF) + 1;
            c.dest = r[kEfbAddr] << 5;
            c.stride = (r[kEfbStride] & 0x3FF) << 5;
            c.to_xfb = ((v >> 14) & 1) != 0;
            c.clear = ((v >> 11) & 1) != 0;
            c.clear_color[0] = (uint8_t)(ar & 255);
            c.clear_color[1] = (uint8_t)((gb >> 8) & 255);
            c.clear_color[2] = (uint8_t)(gb & 255);
            c.clear_color[3] = (uint8_t)((ar >> 8) & 255);
            // The SDK's own start-up colour (64,64,64) would flash for a frame after a
            // reset, where the console still shows a black screen.
            if (c.to_xfb && c.clear_color[0] == 64 && c.clear_color[1] == 64 && c.clear_color[2] == 64)
                c.clear_color[0] = c.clear_color[1] = c.clear_color[2] = 0;
            c.clear_z = r[kClearZ];
            c.half_scale = ((v >> 9) & 1) != 0;
            c.format = (uint8_t)(f / 2 + (f & 1) * 8);
            c.intensity = (uint8_t)((v >> 15) & 1);
            c.color_update = ((r[kBlendMode] >> 3) & 1) != 0;
            c.alpha_update = ((r[kBlendMode] >> 4) & 1) != 0;
            c.z_update = ((r[kZMode] >> 4) & 1) != 0;
            c.pe_control = r[0x43];
            if (c.to_xfb) {
                s.meshes.next_frame();
                g_box.on = false;
            }
#ifndef __SWITCH__
            if (g_census.on) g_census.copy(c);
#endif
            if (sink && s.hair_count) draw_ends(s, ram, *sink);
            if (sink) sink->on_copy(c, ram, s.tluts);
            break;
        }
        case 0x55:
        case 0x56: g_box.clear(reg, v); break;
        case kSetDrawDone:
            if (g_box.on) g_box.publish();
            if (sink && s.hair_count) draw_ends(s, ram, *sink);
            if (sink) sink->on_finish();
            break;
        case kPeToken:
        case kPeTokenInt:
            if (g_box.on) g_box.publish();
            if (sink) sink->on_token((uint16_t)(v & 0xFFFFu));
            break;
        case kLoadTlut1: {
            s.tlut_serial++;
            // main memory is mirrored every 32 MiB: the register has junk bits above the address
            const size_t src = (((s.bp.regs[kLoadTlut0] & 0x00FFFFFFu) << 5) & 0x01FFFFFFu);
            const size_t tmem = v & 0x3FFu;
            const size_t count = (v >> 10) & 0x7FFu;
            if (src <= kRamLimit && count * 32 <= kRamLimit - src) {
                std::vector<uint8_t>& colours = s.tluts[tmem];
                colours.assign(ram + src, ram + src + count * 32);
                if (sink) sink->on_tlut(uint32_t(tmem), colours);
            }
            break;
        }
        default: break;
    }
}

// Merge only complete, adjacent draws of the identical opcode. All state,
// array bindings and VAT slots are unchanged until the next non-draw command.
// Never retain a pointer across a FIFO chunk or display-list boundary.
struct DrawBatch {
    static constexpr size_t kMost = MapMesh::limit;
    uint8_t bytes[kMost * 10];
    // Bit i marks a copy of vertex i-1, within this draw only. None in draws of more than 64 vertices.
    uint64_t repeats = 0;
    size_t groups = 1, original = 0, vertices = 0, consumed = 0;
    // Bit i: a vertex uses matrix i.
    static uint64_t matrices(const uint8_t* v, size_t n, size_t stride) {
        uint64_t seen = 0;
        for (size_t i = 0; i < n; ++i) seen |= 1ull << (v[i * stride] & 63);
        return seen;
    }
    // most: matrices map.vert has room for in one draw; 0 when the vertices do not choose any.
    // room: 64 vertices, or kMost for draws the GPU transforms.
    void collect(const uint8_t* d, size_t avail, size_t stride, GxPrim prim, size_t n, unsigned most, size_t room) {
        vertices = original = n;
        consumed = 3 + n * stride;
        if (!stride || stride > 10 || n < 3 || n >= room - 2 || consumed > avail) return;
        const bool strip = prim == GxPrim::TriangleStrip;
        unsigned unit = prim == GxPrim::Triangles ? 3 : prim == GxPrim::Quads ? 4 : 0;
        if (!strip && (!unit || n % unit)) return;
        uint64_t used = most ? matrices(d + 3, n, stride) : 0;
        if (std::popcount(used) > int(most)) most = 0;  // for the CPU, whatever follows
        for (;;) {
            // Display lists end in zeros up to the next 32 bytes. They may stand between two draws.
            size_t start = consumed;
            while (start < avail && !d[start]) ++start;
            if (avail - start < 3 || d[start] != d[0]) break;
            const uint8_t* next = d + start;
            const size_t m = be16(next + 1);
            const size_t pad = strip ? 2 + (vertices & 1) : 0;
            if (m < 3 || (!strip && m % unit) || vertices + pad + m > room || 3 + m * stride > avail - start) break;
            if (most) {
                const uint64_t all = used | matrices(next + 3, m, stride);
                if (std::popcount(all) > int(most)) break;
                used = all;
            }
            if (groups == 1) std::memcpy(bytes, d + 3, n * stride);
            if (strip) {
                // Repeated endpoints create zero-area bridge triangles. Make
                // the next strip start at an even index to preserve winding.
                std::memcpy(bytes + vertices * stride, bytes + (vertices - 1) * stride, stride);
                for (size_t j = 1; j < pad; ++j) std::memcpy(bytes + (vertices + j) * stride, next + 3, stride);
                // Last endpoint repeats once. The first endpoint of the
                // following strip repeats through its first actual vertex.
                if (vertices < 64) repeats |= (1ull | (((1ull << (pad - 1)) - 1) << 2)) << vertices;
                vertices += pad;
            }
            std::memcpy(bytes + vertices * stride, next + 3, m * stride);
            vertices += m;
            original += m;
            consumed = start + 3 + m * stride;
            ++groups;
        }
        if (vertices > 64) repeats = 0;
    }
};

// Now and then: whether a model that nobody announced a change of really is what was packed.
bool still_same(Gx::Impl& s, Gx::Impl::MeshEntry& known, const Gx::Impl::FmtEntry& fc, const uint8_t* d, size_t avail,
                GxPrim prim, const uint8_t* ram) {
    auto& meshes = s.meshes;
    if (!meshes.checkAll && int32_t(meshes.frame - known.due) < 0) return true;
    ++meshes.looked;
    meshes.look_later(known);
    DrawBatch batch;
    const size_t count = be16(d + 1);
    if (avail >= 3 + count * fc.size)
        batch.collect(d, avail, fc.size, prim, count, fc.shape.indexed ? s.max_matrices() : 0, DrawBatch::kMost);
    uint8_t bytes[2 * MapMesh::limit][24];
    const size_t each = fc.shape.twice ? 48 : 24;
    Gx::Impl::Packed found;
    if (batch.vertices == known.mesh->count &&
        s.pack(fc.shape, ram, batch.groups > 1 ? batch.bytes : d + 3, batch.vertices, bytes, found) &&
        !std::memcmp(bytes, known.mesh->bytes.get(), batch.vertices * each) && found.used == known.used &&
        std::equal(found.ids, found.ids + 3, known.ids))
        return true;
    if (meshes.silent++ < 8) {
        size_t i = 0, changed = 0;
        if (batch.vertices == known.mesh->count)
            for (size_t k = batch.vertices * each; k-- > 0;)
                if (bytes[k / 24][k % 24] != known.mesh->bytes[k / 24][k % 24]) i = k, ++changed;
        log_printf("mesh-v1: the model at %08x (format %x %x %x) changed without a word: %zu of %u vertices, %zu bytes, "
                   "first at vertex %zu byte %zu; arrays %08x+%x %08x+%x %08x+%x\n",
                   known.key.at, known.key.lo, known.key.hi, known.key.a, batch.vertices, known.mesh->count, changed,
                   i / each, i % each, found.read[0].at, found.read[0].size, found.read[1].at, found.read[1].size,
                   found.read[2].at, found.read[2].size);
    }
    meshes.drop(known);
    known.restless = true;
    return false;
}

// The grid of a map is thousands of short line strips, and every snowflake is a draw of one
// point. Put neighbouring ones together, strips as separate lines, under the same rules as
// DrawBatch.
struct LineBatch {
    static constexpr size_t kMost = 512;  // vertices; a point will need four
    std::vector<uint8_t> bytes;
    size_t strips = 0, original = 0, vertices = 0, consumed = 0;
    bool collect(const uint8_t* d, size_t avail, size_t stride, bool points) {
        strips = original = vertices = consumed = 0;
        const size_t most = points ? kMost / 4 : kMost;
        bytes.resize(most * stride);
        while (avail - consumed >= 3 && d[consumed] == d[0]) {
            const uint8_t* strip = d + consumed;
            const size_t n = be16(strip + 1), lines = n > 1 ? n - 1 : 0;
            if (3 + n * stride > avail - consumed || vertices + (points ? n : 2 * lines) > most) break;
            if (points) {
                std::memcpy(bytes.data() + vertices * stride, strip + 3, n * stride);
                vertices += n;
            } else {
                for (size_t i = 0; i < lines; ++i, vertices += 2)
                    std::memcpy(bytes.data() + vertices * stride, strip + 3 + i * stride, 2 * stride);
            }
            original += n;
            consumed += 3 + n * stride;
            ++strips;
        }
        return strips > 1;
    }
};

// A point is a square of up to 42 pixels around its place, and its texture coordinates grow
// by a set amount towards the right and the bottom (libogc: GX_SetPointSize,
// GX_EnableTexOffsets). Snowflakes are drawn like this. Points out of view are left out.
void points_to_quads(const Gx::Impl& s, GxDrawCall& draw) {
    constexpr float kOffsets[8] = {0.f, 1 / 16.f, 1 / 8.f, 1 / 4.f, 1 / 2.f, 1.f, 1.f, 1.f};
    const uint32_t sizes = s.bp.regs[0x22];
    const float size = float(sizes >> 8 & 255) / 6.f, offset = kOffsets[sizes >> 19 & 7];
    const GxRenderState& st = *draw.state;
    const float width = std::fabs(st.viewport[2]), height = std::fabs(st.viewport[3]);
    if (size <= 1.f || !(width > 0.f) || !(height > 0.f)) return;
    // A 16:9 picture is as wide as a 4:3 one here; what is square in the world stays square.
    const float shape = std::fabs(s.dec.proj[0][0] * width / (s.dec.proj[1][1] * height));
    const float right = size * std::min(shape, 1.f) / width, up = size / height;
    static std::vector<GxVertex> quads;  // the decoder is one thread
    quads.clear();
    for (const GxVertex& point : draw.vertices) {
        const float w = point.pos[3], x = right * w, y = up * w;
        if (!(w > 0.f) || std::fabs(point.pos[0]) > w + x || std::fabs(point.pos[1]) > w + y) continue;
        for (const unsigned corner : {0u, 1u, 3u, 2u}) {
            const bool atRight = corner & 1, atBottom = corner & 2;
            GxVertex& v = quads.emplace_back(point);
            v.pos[0] += atRight ? x : -x;
            v.pos[1] += atBottom ? -y : y;
            for (unsigned n = 0; n < st.nuv && n < 8; ++n) {
                if (!(s.bp.regs[0x30 + 2 * n] >> 19 & 1)) continue;
                if (atRight) v.uv[n][0] += offset * v.uv[n][2];
                if (atBottom) v.uv[n][1] += offset * v.uv[n][2];
            }
        }
    }
    draw.vertices.swap(quads);
    draw.prim = GxPrim::Quads;
}


#ifndef __SWITCH__
struct MapCheck {  // FEPOR_MAP_CHECK=1: map.vert, line by line, against the CPU decoder
    const bool on = std::getenv("FEPOR_MAP_CHECK") != nullptr;
    struct Kind { uint64_t draws = 0, vertices = 0, bad = 0; double pos = 0, col = 0, uv = 0, z = 0; };
    std::map<unsigned, Kind> kinds;
    uint64_t told = 0;
    void tell() {  // twenty seconds of play each time, the totals so far
        for (auto& [k, c] : kinds)
            std::fprintf(stderr, "mapcheck: %s%s%s%s uvs %u%s: %llu draws, %llu vertices, worst position %.6f pixels, colour %.4f, coordinates %.6f, depth %.1f, %llu draws off\n",
                         k & 1 ? "float" : "s16", k & 2 ? " wide" : "", k & 4 ? " bare" : "", k & 8 ? " skip" : "", k >> 5 & 7, k & 16 ? "" : " ORTHO",
                         (unsigned long long)c.draws, (unsigned long long)c.vertices, c.pos, c.col, c.uv, c.z, (unsigned long long)c.bad);
    }
    void compare(const MapMesh& mesh, const MapUniform& u, const std::vector<GxVertex>& want, unsigned gens, const MapShape& shape, bool persp) {
        Kind& kind = kinds[shape.real | shape.wide << 1 | shape.bare << 2 | shape.skip << 3 | persp << 4 | shape.uvs << 5];
        kind.draws++;
        if (g_stats.game_frames >= told + 600) told = g_stats.game_frames, std::fprintf(stderr, "mapcheck: frame %llu\n", (unsigned long long)told), tell();
        const auto dot4 = [](const float* m, const float* v) { return m[0] * v[0] + m[1] * v[1] + m[2] * v[2] + m[3] * v[3]; };
        bool bad = false;
        for (uint32_t i = 0; i < mesh.count && i < want.size(); i++) {
            const uint8_t* b = mesh.bytes[mesh.twice ? 2 * i : i];
            const auto s16 = [&](int at) { return float(int16_t(b[at] << 8 | b[at + 1])); };
            const auto f32 = [&](int at) { return std::bit_cast<float>(be32(b + at)); };
            const bool real = u.nm[0][3] == 0, wide = u.nm[2][3] < 0;
            float p[4] = {s16(0) * u.nm[0][3], s16(2) * u.nm[0][3], s16(4) * u.nm[0][3], 1}, n[4] = {0, 0, 0, 0};
            if (real) p[0] = f32(0), p[1] = f32(4), p[2] = f32(8);
            const int raw = mesh.twice ? 32 : real ? 20 : 6;
            for (int k = 0; k < 3; k++) n[k] = float(int8_t(b[raw + k])) * (u.depth[2] / 64);
            if (wide && real) {
                const int32_t q = int32_t(be32(b + raw));
                n[0] = float(q >> 21) / 1023 * u.depth[2], n[1] = float(q << 11 >> 21) / 1023 * u.depth[2], n[2] = float(q << 22 >> 22) / 511 * u.depth[2];
            } else if (wide) for (int k = 0; k < 3; k++) n[k] = s16(6 + 2 * k) * (u.depth[2] / 16384);
            const float a[3] = {s16(16) * std::fabs(u.nm[2][3]), s16(18) * std::fabs(u.nm[2][3]), 1}, bb[3] = {s16(20) * u.amb[3], s16(22) * u.amb[3], 1};
            float cc[3] = {0, 0, 1}, ee[3] = {0, 0, 1};
            if (u.lc[2][3] != 0) cc[0] = s16(24) * u.lc[0][3], cc[1] = s16(26) * u.lc[0][3], ee[0] = s16(28) * u.lc[1][3], ee[1] = s16(30) * u.lc[1][3];
            const int slot = real ? 0 : b[9];
            const float(*pm)[4] = u.pm; const float(*nm)[4] = u.nm;
            if (!wide && slot) pm = &u.tex[0][0] + (slot * 6 - 3), nm = pm + 3;
            float view[4] = {to_view(pm[0], p), to_view(pm[1], p), to_view(pm[2], p), 1}, normal[3];
            for (int k = 0; k < 3; k++) normal[k] = nm[k][0] * n[0] + nm[k][1] * n[1] + nm[k][2] * n[2];
            float col[4];
            for (int k = 0; k < 4; k++) col[k] = (k < 3 ? u.flags[0] : u.flags[1]) != 0 ? b[12 + k] / 255.f : u.mat[k];
            if (u.flags[3] > 2.5f) continue;  // falloff: not ported here
            if (u.flags[3] != 0) {
                const float len = std::max(std::sqrt(normal[0] * normal[0] + normal[1] * normal[1] + normal[2] * normal[2]), 1e-6f);
                float lit[3];
                for (int k = 0; k < 3; k++) normal[k] /= len, lit[k] = u.flags[2] != 0 ? b[12 + k] / 255.f : u.amb[k];
                for (int l = 0; l < int(u.depth[3]); l++) {
                    float d[3];
                    for (int k = 0; k < 3; k++) d[k] = u.lp[l][k] - view[k];
                    const float dl = std::max(std::sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]), 1e-6f);
                    const float m = u.flags[3] == 1 ? 1 : std::max(0.f, (normal[0] * d[0] + normal[1] * d[1] + normal[2] * d[2]) / dl);
                    for (int k = 0; k < 3; k++) lit[k] += u.lc[l][k] * m;
                }
                for (int k = 0; k < 3; k++) col[k] *= std::clamp(lit[k], 0.f, 1.f);
            }
            const float w = u.proj[3][3] != 0 ? 1 : -view[2];
            const float x = u.proj[3][3] != 0 ? u.proj[0][0] * view[0] + u.proj[0][3] : u.proj[0][0] * view[0] + u.proj[0][2] * view[2];
            const float y = u.proj[3][3] != 0 ? u.proj[1][1] * view[1] + u.proj[1][3] : u.proj[1][1] * view[1] + u.proj[1][2] * view[2];
            const GxVertex& v = want[i];
            kind.vertices++;
            double pos = std::fabs(w - v.pos[3]) / std::max(1.f, std::fabs(w)), cd = 0, ud = 0;
            if (w > 1 && v.pos[3] > 1e-4f || u.proj[3][3] != 0) pos = std::max({pos, std::fabs(x / w - v.pos[0] / v.pos[3]) * 320., std::fabs(y / w - v.pos[1] / v.pos[3]) * 240.});
            for (int k = 0; k < 4; k++) cd = std::max(cd, (double)std::fabs(std::clamp(col[k], 0.f, 1.f) - std::clamp(v.col[0][k], 0.f, 1.f)));
            for (unsigned g = 0; g < gens && g < 5; g++) {
                const int r = int(u.info[g][0]);
                const float* from = r == 0 ? p : r == 1 ? n : r == 5 ? a : r == 6 ? bb : r == 7 ? cc : r == 8 ? ee : nullptr;
                if (!from || u.info[g][1] != 0) continue;
                const float q[4] = {from[0], from[1], u.info[g][2] != 0 ? from[2] : 1.f, 1};
                for (int k = 0; k < 2; k++) ud = std::max(ud, (double)std::fabs(dot4(u.tex[g][k], q) - v.uv[g][k]) / std::max(1.f, std::fabs(v.uv[g][k])));
            }
            // Depth in steps of the 24-bit buffer: the layers of a wall may be in one plane.
            const float zc = fused(u.proj[2][2], view[2], u.proj[2][3]);
            const float dz = w > 1 || u.proj[3][3] != 0 ? std::fabs((fused(zc, u.depth[0], w * u.depth[1]) - v.pos[2]) / w * kDepthSteps) : 0;
            kind.z = std::max(kind.z, (double)dz);
            kind.pos = std::max(kind.pos, pos), kind.col = std::max(kind.col, cd), kind.uv = std::max(kind.uv, ud);
            bad |= pos > .05 || cd > .02 || ud > .01;
        }
        kind.bad += bad;
    }
} g_map_check;
struct FormatCensus {  // FEPOR_FORMATS=from:to frames: vertex formats and how they are decoded
    unsigned from = 0, to = 0; bool done = false;
    std::map<std::tuple<uint32_t,uint32_t,uint32_t,uint32_t,uint32_t,unsigned,unsigned,unsigned>, std::array<uint64_t,3>> n;
    uint64_t ops[256] = {}, lists = 0, listDraws = 0;
    FormatCensus() { if (const char* e = std::getenv("FEPOR_FORMATS")) std::sscanf(e, "%u:%u", &from, &to); }
    bool on() const { return to && g_stats.game_frames >= from && g_stats.game_frames < to; }
    void end() {
        if (done || !to || g_stats.game_frames < to) return;
        done = true;
        const double f = to - from;
        for (int i = 0; i < 256; i++) if (ops[i]) std::fprintf(stderr, "fmt: op %02x %.1f a frame\n", i, ops[i] / f);
        std::vector<std::pair<decltype(n)::key_type, std::array<uint64_t,3>>> v(n.begin(), n.end());
        std::sort(v.begin(), v.end(), [](auto& a, auto& b) { return a.second[0] > b.second[0]; });
        for (auto& [k, c] : v) std::apply([&](auto... x) { std::fprintf(stderr, "fmt: %.1f draws %.1f groups %.1f vertices |", c[0] / f, c[1] / f, c[2] / f); ((std::fprintf(stderr, " %x", unsigned(x))), ...); std::fputc('\n', stderr); }, k);
    }
} g_formats;
#endif

// Commands that change nothing: the padding of the display lists (this game has 5,000 small ones in a
// frame, with 20 bytes of zeros each) and registers written again with the value they have. Returns where
// the next command that matters starts.
[[gnu::always_inline]] inline size_t skip_idle(const Gx::Impl& s, const uint8_t* d, size_t pos, size_t size) {
    if (s.lost) return pos;
#ifndef __SWITCH__
    if (g_formats.to) return pos;
#endif
    for (;;) {
        while (pos < size && d[pos] == 0 && size - pos >= 8) {
            uint64_t eight;
            std::memcpy(&eight, d + pos, 8);
            if (eight) {
                pos += size_t(std::countr_zero(eight)) >> 3;  // little-endian: the first byte is the lowest
                break;
            }
            pos += 8;
        }
        while (pos < size && d[pos] == 0) ++pos;
        if (size - pos < 6) return pos;
        const uint8_t op = d[pos];
        if (op == 0x61) {
            const uint32_t v = be32(d + pos + 1), reg = v >> 24;
            // 0x44 to 0x7F do something when written (copies, finish, tokens, palettes).
            if (reg == 0xFE || s.bp.mask != 0xFFFFFFu) return pos;  // a masked write
            if ((reg >= 0x44 && reg < 0x80) || s.bp.regs[reg] != (v & 0x00FFFFFFu)) return pos;
            // Colours and constants share their registers: the last value says which one it was.
            pos += 5;
        } else if (op == 0x08) {
            if (!s.cp.has(d[pos + 1], be32(d + pos + 2))) return pos;
            pos += 6;
        } else if (op == 0x10) {
            // One XF register or a block, all with their old values.
            const uint32_t h = be32(d + pos + 1);
            const size_t count = ((h >> 16) & 15) + 1, addr = h & 0xFFFF, bytes = 5 + 4 * count;
            if (size - pos < bytes) return pos;
            const uint32_t* const old = addr + count <= 0x1000 ? &s.xf.mem[addr] : addr >= 0x1000 && addr + count <= 0x1060 ? &s.xf.regs[addr - 0x1000] : nullptr;
            if (!old) return pos;
            for (size_t i = 0; i < count; ++i)
                if (old[i] != be32(d + pos + 5 + 4 * i)) return pos;
            pos += bytes;
        } else {
            return pos;
        }
        if (pos == size) return pos;
    }
}

// The register writes up to the next draw, list or command that does more than set a register. exec() keeps twenty
// registers and 4 KB of stack for the draws; calling it for each of these small commands took a tenth of the time.
[[gnu::noinline]] size_t run_registers(Gx::Impl& s, const uint8_t* d, size_t pos, const size_t size, const uint8_t* ram) {
    while ((pos = skip_idle(s, d, pos, size)) < size) {
        if (s.lost) return pos;
#ifndef __SWITCH__
        if (g_formats.to) return pos;
#endif
        const size_t left = size - pos;
        const uint8_t* const at = d + pos;
        const uint8_t op = at[0];
        if (left < 6) return pos;
        if (op == 0x61) {
            const uint32_t word = be32(at + 1), reg = word >> 24;
            uint32_t v = word & 0x00FFFFFFu;
            if (reg == 0xFE) {
                s.bp.mask = v;
            } else {
                if (reg >= 0x44 && reg < 0x80) return pos;  // see skip_idle()
                if (__builtin_expect(s.bp.mask != 0xFFFFFFu, 0)) {
                    v = (s.bp.regs[reg] & ~s.bp.mask) | (v & s.bp.mask);
                    s.bp.mask = 0xFFFFFFu;
                }
                const bool changed = s.bp.regs[reg] != v;
                s.bp.write(reg, v);
                if (changed) s.state_dirty = true;
            }
            pos += 5;
        } else if (op == 0x08) {
            s.cp.load(at[1], be32(at + 2));
            pos += 6;
        } else if (op == 0x10) {
            const uint32_t h = be32(at + 1);
            const size_t count = ((h >> 16) & 15) + 1, addr = h & 0xFFFF;
            if (left < 5 + 4 * count) return pos;
            const auto before = s.xf.version;
            for (size_t i = 0; i < count; i++) s.xf.write(addr + i, be32(at + 5 + 4 * i));
            if (addr + count > 0x1000 && s.xf.version != before) s.state_dirty = true;
            pos += 5 + 4 * count;
        } else if (op == 0x20 || op == 0x28 || op == 0x30 || op == 0x38) {
            const uint32_t v = be32(at + 1);
            const size_t count = ((v >> 12) & 15) + 1, addr = v & 0xFFF, n = 12 + size_t(op - 0x20) / 8;
            const uint64_t base = uint64_t(s.cp.array_base[n]) + uint64_t(v >> 16) * s.cp.array_stride[n];
            for (size_t i = 0; i < count; i++)
                if (base + 4 * i + 4 <= kRamLimit) s.xf.write(addr + i, be32(ram + base + 4 * i));
            if (addr + count > 0x1000) s.state_dirty = true;
            pos += 5;
        } else {
            return pos;
        }
    }
    return pos;
}

#ifndef __SWITCH__
// FEPOR_MATERIAL_CHECK=1: run the lists the slow way as well and compare all registers.
ptrdiff_t exec(Gx::Impl& s, GxStats& stats, const uint8_t* d, size_t avail, const uint8_t* ram, GxSink* sink, int depth);
static const bool g_material_check = std::getenv("FEPOR_MATERIAL_CHECK") != nullptr;
static void check_material(Gx::Impl& s, GxStats& stats, size_t addr, const uint8_t* list, size_t size, const uint8_t* ram, GxSink* sink, int depth) {
    static uint64_t looked = 0, wrong = 0;
    static Xf xfBefore;
    const Bp bp = s.bp;
    const Cp cp = s.cp;
    const bool dirty = s.state_dirty;
    xfBefore = s.xf;
    if (!s.run_material(addr, size, list, s.meshes.frame)) return;
    static Xf xfFast;
    const Bp bpFast = s.bp;
    const Cp cpFast = s.cp;
    const bool dirtyFast = s.state_dirty;
    xfFast = s.xf;
    s.bp = bp, s.cp = cp, s.xf = xfBefore, s.state_dirty = dirty;
    for (size_t pos = 0; pos < size;) {
        const ptrdiff_t n = exec(s, stats, list + pos, size - pos, ram, sink, depth + 1);
        if (n == kNeedMore) break;
        pos += size_t(n);
    }
    const Bp& a = bpFast; const Bp& b = s.bp;
    const bool same = !std::memcmp(a.regs, b.regs, sizeof a.regs) && !std::memcmp(a.tev_regs, b.tev_regs, sizeof a.tev_regs) &&
                      !std::memcmp(a.tev_raw, b.tev_raw, sizeof a.tev_raw) && !std::memcmp(a.konst, b.konst, sizeof a.konst) &&
                      a.mask == b.mask && a.state_key == b.state_key && !std::memcmp(&cpFast, &s.cp, sizeof cpFast) &&
                      !std::memcmp(xfFast.regs, s.xf.regs, sizeof xfFast.regs) && xfFast.material_key == s.xf.material_key &&
                      xfFast.state_key == s.xf.state_key && (dirtyFast || !s.state_dirty) &&
                      (xfFast.version != xfBefore.version || s.xf.version == xfBefore.version);
    wrong += !same;
    s.bp = bp, s.cp = cp, s.xf = xfBefore, s.state_dirty = dirty;  // and once more for real
    if (++looked % 200000 == 0)
        std::fprintf(stderr, "materials: %llu looked at, %llu wrong, %llu known, %llu run\n", (unsigned long long)looked, (unsigned long long)wrong, (unsigned long long)s.materials.known, (unsigned long long)s.materials.run);
}
#endif

// Run one command at d[0..avail). Returns bytes consumed, or kNeedMore when the
// command continues past the data present (a burst boundary or a truncated list).
ptrdiff_t exec(Gx::Impl& s, GxStats& stats, const uint8_t* d, size_t avail, const uint8_t* ram, GxSink* sink,
               int depth) {
    const uint8_t op = d[0];
    if (s.lost) {
        // GXFlush pads the pipe to 32 bytes with zeros: a run of them is where the game's commands start again.
        if (op == 0) {
            s.zero_run += 1;
            if (s.zero_run >= 8) {
                s.lost = false;
                s.zero_run = 0;
            }
        } else {
            s.zero_run = 0;
        }
        return 1;
    }
#ifndef __SWITCH__
    static const char* const opsFile = std::getenv("FEPOR_OPS");  // FEPOR_OPS=file, FEPOR_FORMATS=a:b: every command
    if (__builtin_expect(opsFile && g_formats.on(), 0)) {
        static FILE* const f = std::fopen(opsFile, "w");
        if (op) {
            std::fprintf(f, "%*s%02x", depth * 2, "", op);
            const size_t n = op == 0x61 ? 5 : op == 0x08 ? 6 : op == 0x40 ? 9 : op == 0x10 && avail >= 5 ? 5 + 4 * ((be32(d + 1) >> 16 & 15) + 1) : 3;
            for (size_t i = 1; i < n && i < avail; ++i) std::fprintf(f, "%s%02x", i % 4 == 1 ? " " : "", d[i]);
            std::fputc('\n', f);
        }
    }
    if (__builtin_expect(g_formats.to, 0)) { if (g_formats.on()) g_formats.ops[op & 0x80 ? op & 0xF8 : op]++; else g_formats.end(); }
#endif
    switch (op) {
        // NOP, the "reset" and metrics opcodes, and vertex cache invalidation.
        case 0x00:
        case 0x01:
        case 0x44:
        case 0x48: return 1;
        case 0x08: {  // CP register load
            if (avail < 6) return kNeedMore;
            s.cp.load(d[1], be32(d + 2));
            return 6;
        }
        case 0x10: {  // XF register load
            if (avail < 5) return kNeedMore;
            const uint32_t h = be32(d + 1);
            const size_t count = (size_t)(((h >> 16) & 0xF) + 1);
            const size_t addr = h & 0xFFFF;
            if (avail < 5 + 4 * count) return kNeedMore;
            const auto before = s.xf.version;
            for (size_t i = 0; i < count; i++) s.xf.write(addr + i, be32(d + 5 + 4 * i));
            if (addr + count > 0x1000 && s.xf.version != before) s.state_dirty = true;
            return (ptrdiff_t)(5 + 4 * count);
        }
        case 0x20:
        case 0x28:
        case 0x30:
        case 0x38: {  // indexed XF load
            if (avail < 5) return kNeedMore;
            const uint32_t v = be32(d + 1);
            const size_t index = v >> 16;
            const size_t count = (size_t)(((v >> 12) & 15) + 1);
            const size_t addr = v & 0xFFF;
            const size_t n = 12 + (size_t)(op - 0x20) / 8;
            const uint64_t base = (uint64_t)s.cp.array_base[n] + (uint64_t)index * s.cp.array_stride[n];
            for (size_t i = 0; i < count; i++) {
                const uint64_t at = base + 4 * i;
                if (at + 4 <= kRamLimit) s.xf.write(addr + i, be32(ram + at));
            }
            if (addr + count > 0x1000) s.state_dirty = true;
            return 5;
        }
        case 0x40: {  // display list in main memory
            if (avail < 9) return kNeedMore;
            const size_t addr = (size_t)(be32(d + 1) & 0x01FFFFFFu);
            size_t size = (size_t)be32(d + 5), used = 9;
            // The game calls long rows of small lists, one strip each, that also lie in a row in memory: one list.
            // DrawBatch then makes one draw of many of them.
            while (size <= 0x10000 && avail - used >= 9 && d[used] == 0x40 &&
                   (be32(d + used + 1) & 0x01FFFFFFu) == addr + size && be32(d + used + 5) <= 0x10000) {
                size += be32(d + used + 5);
                used += 9;
            }
            if (depth < kMaxListDepth && addr <= kRamLimit && size <= kRamLimit - addr) {
                const uint8_t* list = ram + addr;
                size_t pos = 0;
                const bool material = size && size <= Gx::Impl::MaterialLists::kMost && list[0] == 0x61 && !s.lost;
#ifndef __SWITCH__
                if (material && __builtin_expect(g_material_check, 0)) check_material(s, stats, addr, list, size, ram, sink, depth);
#endif
                if (material && s.run_material(addr, size, list, s.meshes.frame)) return (ptrdiff_t)used;
                while ((pos = run_registers(s, list, pos, size, ram)) < size) {
                    const ptrdiff_t n = exec(s, stats, list + pos, size - pos, ram, sink, depth + 1);
                    if (n == kNeedMore) break;  // a truncated list
                    pos += (size_t)n;
                }
            }
            // A list is self-contained: what is wrong inside it does not carry over.
            s.lost = false;
            s.zero_run = 0;
            return (ptrdiff_t)used;
        }
        case 0x61: {  // BP register write
            if (avail < 5) return kNeedMore;
            const uint32_t v = be32(d + 1);
            bp_write(s, stats, (v >> 24) & 0xFFu, v & 0x00FFFFFFu, ram, sink);
            return 5;
        }
        default: break;
    }
    if (op >= 0x80 && op <= 0xBF) {  // draw: header + count vertices of the current VAT format
        if (avail < 3) return kNeedMore;
        const size_t count = be16(d + 1);
        const uint32_t vat = op & 7;
        const uint64_t format = (uint64_t(s.cp.vcd_lo) << 32 | s.cp.vcd_hi) * 0x9E3779B97F4A7C15ull ^
                                (uint64_t(s.cp.vat_a[vat]) << 32 | (s.cp.vat_b[vat] + s.cp.vat_c[vat])) * 0xD6E8FEB86659FD93ull;
        auto& fc = s.fmt_cache[format >> 58];
        if (__builtin_expect(!fc.valid || fc.lo != s.cp.vcd_lo || fc.hi != s.cp.vcd_hi || fc.a != s.cp.vat_a[vat] ||
                                 fc.b != s.cp.vat_b[vat] || fc.c != s.cp.vat_c[vat],
                             0)) {
            fc.f = make_vertex_format(s.cp, vat);
            fc.layout = make_layout(fc.f);
            fc.shape = fc.full = map_shape(fc.f);
            fc.bare = map_shape(fc.f, true);
            fc.size = vertex_size(fc.f);
            fc.plan_valid = false;
            fc.lo = s.cp.vcd_lo;
            fc.hi = s.cp.vcd_hi;
            fc.a = s.cp.vat_a[vat];
            fc.b = s.cp.vat_b[vat];
            fc.c = s.cp.vat_c[vat];
            fc.valid = true;
        }
        const size_t size = fc.size;
        const size_t need = 3 + count * size;
        if (avail < need) return kNeedMore;
        GxPrim prim;
        bool valid = true;
        switch ((op >> 3) & 7) {
            case 0: prim = GxPrim::Quads; break;
            case 2: prim = GxPrim::Triangles; break;
            case 3: prim = GxPrim::TriangleStrip; break;
            case 4: prim = GxPrim::TriangleFan; break;
            case 5: prim = GxPrim::Lines; break;
            case 6: prim = GxPrim::LineStrip; break;
            case 7: prim = GxPrim::Points; break;
            default:
                valid = false;
                prim = GxPrim::Triangles;
                break;
        }
        if (valid) {
            GxDrawCall& draw = s.draw;
            draw.map.reset();
            draw.setup.reset();
            draw.prim = prim;
            s.verts.swap(draw.vertices);
            if (!s.dec.valid || s.dec.xf_version != s.xf.version) update_decode_setup(s.xf, s.dec);
            if (!fc.plan_valid || fc.plan_xf != s.xf.version || fc.plan_mat_a != s.cp.mat_idx_a ||
                fc.plan_mat_b != s.cp.mat_idx_b) {
                fc.plan = make_draw_plan(fc.f, s.cp, s.dec);
                for (size_t n = 0; n < s.dec.num_tex && n < 8; n++) fc.plan.tg[n].mtx_off = fc.layout.off_tex_mtx[n];
                fc.shape = !fc.plan.need_normal && fc.bare.ok ? fc.bare : fc.full;
                fc.plan_xf = s.xf.version;
                fc.plan_mat_a = s.cp.mat_idx_a;
                fc.plan_mat_b = s.cp.mat_idx_b;
                fc.plan_valid = true;
            }
            if (s.state_dirty) {
                // Often a register changes and gets its old value back before the next draw.
                const uint64_t key = s.bp.state_key + s.xf.state_key;
                if (key != s.states.now || !draw.state) {
                    draw.state = s.states.get(key, s.meshes.frame, s.state_serial, [&](GxRenderState& to) { s.bp.render_state(s.xf, to); });
                    s.states.now = key;
                }
#ifndef __SWITCH__
                static const bool check = std::getenv("FEPOR_STATE_CHECK") != nullptr;
                if (__builtin_expect(check, 0)) {
                    static uint64_t looked = 0, wrong = 0;
                    static GxRenderState again;
                    s.bp.render_state(s.xf, again);
                    again.ind = again.ind && draw.state->ind && !std::memcmp(again.ind.get(), draw.state->ind.get(), sizeof(GxIndirect)) ? draw.state->ind : again.ind;
                    wrong += !draw.state->same_used(again);
                    if (++looked % 200000 == 0) std::fprintf(stderr, "states: %llu looked at, %llu wrong, %llu built, %llu different ones\n", (unsigned long long)looked, (unsigned long long)wrong, (unsigned long long)s.states.built, (unsigned long long)s.states.made);
                }
#endif
                s.state_dirty = false;
            }
            const bool batching = gpuMapEnabled.load(std::memory_order_relaxed);
            const bool boxed = __builtin_expect(g_box.active(), 0);  // the box needs the corners on the screen
            const bool model = batching && !boxed && fc.shape.ok && s.fits(fc.shape, fc.plan);
            // Commands in main memory stay where they are: a model that did not change is
            // already packed.
            Gx::Impl::MeshEntry* const known =
                model && count && prim != GxPrim::Points && prim != GxPrim::LineStrip && d >= ram && d < ram + kRamSize
                    ? s.meshes.find(fc, s.cp, s.max_matrices(), uint32_t(d - ram), avail, d)
                    : nullptr;
            if (known && s.meshes.unchanged(*known) && still_same(s, *known, fc, d, avail, prim, ram)) {
                ++s.meshes.hits;
                draw.map = known->mesh;
                draw.vertices.clear();
                s.set_up(fc, known->ids, known->used);
#ifndef __SWITCH__
                if (g_census.on) g_census.draw(s.bp.regs, known->groups);
#endif
                stats.draws += known->groups;
                stats.vertices += known->original;
                draw.tlut_serial = s.tlut_serial;
                if (sink) hand_over(s, draw, ram, *sink);
                s.verts.swap(draw.vertices);
                return (ptrdiff_t)known->consumed;
            }
            DrawBatch batch;
            if (batching) batch.collect(d, avail, size, prim, count, model && fc.shape.indexed ? s.max_matrices() : 0,
                                        model ? DrawBatch::kMost : 64);
            bool merged = batch.groups > 1;
            size_t submitted = merged ? batch.vertices : count;
            const uint8_t* indices = merged ? batch.bytes : d + 3;
            static LineBatch lines;  // the decoder is one thread
            const bool points = prim == GxPrim::Points;
            if (batching && (points || prim == GxPrim::LineStrip) && draw.state->perspective &&
                lines.collect(d, avail, size, points)) {
                merged = true;
                if (!points) draw.prim = GxPrim::Lines;
                submitted = lines.vertices;
                indices = lines.bytes.data();
                batch.groups = lines.strips;
                batch.original = lines.original;
                batch.consumed = lines.consumed;
            }
            unsigned path = 0;
            auto decode = [&]<unsigned M>() {
                decode_vertices<M>(path, fc.f, fc.layout, fc.plan, s.cp, s.xf, s.dec, ram, indices, submitted * size,
                                   submitted, size, draw.state->nuv, draw.vertices, batch.repeats);
            };
            if (model && s.pack_draw(fc, ram, indices, submitted, known, batch.groups, batch.original,
                                     merged ? batch.consumed : need)) {
                path = 31;  // distinct from the CPU decoders 3..18
#ifndef __SWITCH__
                if (__builtin_expect(g_map_check.on, 0)) {  // the CPU decoder's vertices for the same draw
                    unsigned any = 0;
                    decode_vertices<0>(any, fc.f, fc.layout, fc.plan, s.cp, s.xf, s.dec, ram, indices, submitted * size,
                                       submitted, size, draw.state->nuv, draw.vertices, 0);
                    g_map_check.compare(*draw.map, draw.setup->u, draw.vertices, draw.state->nuv, fc.shape, draw.state->perspective);
                    draw.vertices.clear();
                }
#endif
            } else {
                auto exact = [&]<unsigned M>() {
                    const auto& k = mapFormats[M];
                    if (path || fc.lo != k.lo || fc.hi != k.hi || fc.a != k.a || fc.b != k.b || fc.c != k.c || draw.state->nuv != k.uv) return;
                    decode.template operator()<M>();
                };
                [&]<unsigned... I>(std::integer_sequence<unsigned, I...>) {
                        (exact.template operator()<I + 1>(), ...);
                    }(std::make_integer_sequence<unsigned, std::size(mapFormats) - 1>());
                if (!path) decode.template operator()<0>();
            }
            if (draw.prim == GxPrim::Points && !draw.map) points_to_quads(s, draw);
#ifndef __SWITCH__
                if (static int n = std::getenv("FEPOR_FILMS") ? 12 : 0; n > 0 && draw.state->used_tex && g_stats.game_frames > 60) {
                    n--;
                    std::fprintf(stderr, "film draw: stages %u used %x vertices %zu viewport %.0f %.0f %.0f %.0f", draw.state->num_tev_stages, draw.state->used_tex, draw.vertices.size(), draw.state->viewport[0], draw.state->viewport[1], draw.state->viewport[2], draw.state->viewport[3]);
                    for (int m = 0; m < 4; m++) if (draw.state->used_tex >> m & 1) std::fprintf(stderr, " | %d: format %u %ux%u", m, draw.state->textures[m].format, draw.state->textures[m].width, draw.state->textures[m].height);
                    std::fprintf(stderr, "\n");
                }
#endif
            if (__builtin_expect(draw.state->wide2d && submitted <= 16, 0)) {
                if (draw.state->used_tex) cover_wide_picture(draw);
                else if (submitted == 4) widen_layer(draw);
            }
#ifndef __SWITCH__
            if (g_census.on) g_census.draw(s.bp.regs, batch.groups);
            if (g_formats.on()) {
                auto& e = g_formats.n[{fc.lo, fc.hi, fc.a, fc.b, fc.c, draw.state->nuv, path | (unsigned)prim << 8, (unsigned)depth << 8 | model | fc.plan.need_normal << 1 | s.dec.chans[0].lit << 2 | s.dec.chans[0].attenuated << 3 | (unsigned)s.dec.chans[0].n_lights << 4 | (unsigned)s.dec.chans[0].vertex_alpha << 12 | (unsigned)s.dec.num_tex << 16}];
                e[0]++, e[1] += batch.groups, e[2] += submitted;
            }
#endif
            if (draw.map || !draw.vertices.empty()) stats.draws += batch.groups;  // the game sends some without vertices
            stats.vertices += merged ? batch.original : count;
            draw.tlut_serial = s.tlut_serial;
            if (boxed) g_box.add(draw);
            if (sink && (draw.map || !draw.vertices.empty())) hand_over(s, draw, ram, *sink);
            s.verts.swap(draw.vertices);
            if (merged) return (ptrdiff_t)batch.consumed;
        }
        return (ptrdiff_t)need;
    }
    // The stream is out of step: skip to the next run of zero bytes (the game's next flush).
    stats.unknown += 1;
    if (!s.lost && stats.unknown <= 8) {
        log_printf(
            "gx: command 0x%02x is not valid here; the stream is out of step, skipping to the next flush "
            "(number %llu)\n",
            op, (unsigned long long)stats.unknown);
    }
    s.lost = true;
    s.zero_run = 0;
    return 1;
}

}  // namespace

// The sink and the renderer tell states and palettes apart by these numbers, so a
// new decoder (soft reset, save state) goes on counting.
static uint32_t g_last_state = 0, g_last_tlut = 0;

Gx::Gx() : impl_(new Impl()) {
    impl_->state_serial = g_last_state;
    impl_->tlut_serial = g_last_tlut + 1;
}
Gx::~Gx() {
    g_last_state = impl_->state_serial;
    g_last_tlut = impl_->tlut_serial;
}

void Gx::feed(const uint8_t* data, size_t len, const uint8_t* ram, GxSink* sink) {
    stats.bytes += len;
    Impl& s = *impl_;
    s.meshes.ram = ram;
    if (!s.buf.empty()) {
        // The last burst ended inside a command. Put that one together, with a little more at a time, and go on in place.
        const size_t held = s.buf.size();
        size_t taken = 0, pos = 0;
        while (pos < held) {
            const ptrdiff_t n = exec(s, stats, s.buf.data() + pos, s.buf.size() - pos, ram, sink, 0);
            if (n != kNeedMore) {
                pos += (size_t)n;
                continue;
            }
            if (taken == len) {  // still not all of it
                if (pos) s.buf.erase(s.buf.begin(), s.buf.begin() + (ptrdiff_t)pos);
                return;
            }
            const size_t more = std::min(len - taken, std::max<size_t>(64, taken));
            s.buf.insert(s.buf.end(), data + taken, data + taken + more);
            taken += more;
        }
        s.buf.clear();
        data += pos - held;
        len -= pos - held;
    }
    size_t pos = 0;
    while ((pos = run_registers(s, data, pos, len, ram)) < len) {
        const ptrdiff_t n = exec(s, stats, data + pos, len - pos, ram, sink, 0);
        if (n == kNeedMore) break;
        pos += (size_t)n;
    }
    if (pos < len) s.buf.assign(data + pos, data + len);
}

}  // namespace fepor::rt
