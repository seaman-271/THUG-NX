// SPDX-License-Identifier: GPL-2.0-or-later
// FEPOR_DUMP_TEV sink for tools/tev-check.sh: forwards to the inner sink (or
// counts XFB copies when there is none) and writes each new TEV -> GLSL shader
// variant once, for offline compilation with uam.
#include "tev_dump_sink.h"

#define XXH_INLINE_ALL
#include <xxhash.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <map>
#include <set>
#include <unordered_map>
#include <utility>

#include "../../render/tev_spec.h"
#include "fepor/tev_glsl.h"
#include "fepor/tex.h"

namespace fepor::rt {
namespace {

class TevDumpSink final : public GxSink {
public:
    TevDumpSink(std::string dir, std::unique_ptr<GxSink> inner) : dir_(std::move(dir)), inner_(std::move(inner)) {}

    void on_draw(GxDrawCall& d, const uint8_t* ram, const GxTluts& tluts) override {
        if (inner_) inner_->on_draw(d, ram, tluts);
        const GxRenderState& s = *d.state;
        bool changed = false;
        const uint64_t key = tev_shader_key(s);
        if (frags_.insert(key).second) {
            char name[64];
            std::snprintf(name, sizeof name, "frag_%016llx.glsl", (unsigned long long)key);
            write(name, tev_glsl_frag(s));
            changed = true;
        }
        const int nuv = tev_tex_inputs(s);
        if (verts_.insert(nuv).second) {
            char name[32];
            std::snprintf(name, sizeof name, "vert_%d.glsl", nuv);
            write(name, tev_glsl_vert(nuv));
            changed = true;
        }
        if (changed) write_summary();
    }

    void on_copy(const GxCopyEfb& c, const uint8_t* ram, const GxTluts& tluts) override {
        if (inner_) {
            inner_->on_copy(c, ram, tluts);
        } else if (c.to_xfb) {
            g_stats.game_frames += 1;  // the frame clock of FEPOR_PAD_CLOCK=frames
        }
    }

    void on_finish() override {
        if (inner_) inner_->on_finish();
    }

    void on_token(uint16_t t) override {
        if (inner_) inner_->on_token(t);
    }

    void on_poke(const GxPoke& p) override { if (inner_) inner_->on_poke(p); }
    bool peek_efb(uint32_t x, uint32_t y, bool depth, uint32_t& out) override {
        return inner_ ? inner_->peek_efb(x, y, depth, out) : false;
    }

private:
    void write(const char* name, const std::string& src) {
        const std::string path = dir_ + "/" + name;
        if (FILE* f = std::fopen(path.c_str(), "wb")) {
            std::fwrite(src.data(), 1, src.size(), f);
            std::fclose(f);
        } else {
            std::fprintf(stderr, "tev: cannot write %s\n", path.c_str());
        }
    }

    void write_summary() {
        const std::string path = dir_ + "/summary.txt";
        if (FILE* f = std::fopen(path.c_str(), "wb")) {
            std::fprintf(f, "frag %zu\nvert %zu\n", frags_.size(), verts_.size());
            std::fclose(f);
        }
    }

    std::string dir_;
    std::unique_ptr<GxSink> inner_;
    std::set<uint64_t> frags_;
    std::set<int> verts_;
};

// FEPOR_DRAW_LOG=from:to:file lists every draw of these frames: where, how it is combined, which textures.
class DrawLogSink final : public GxSink {
public:
    DrawLogSink(uint64_t from, uint64_t to, FILE* out, std::unique_ptr<GxSink> inner)
        : from_(from), to_(to), out_(out), inner_(std::move(inner)) {}
    void on_draw(GxDrawCall& d, const uint8_t* ram, const GxTluts& tluts) override {
        const uint64_t frame = g_stats.game_frames;
        if (frame >= from_ && frame <= to_) {
            const GxRenderState& s = *d.state;
            fepor_spec::Key k;
            const int32_t none[8] = {-1, -1, -1, -1, -1, -1, -1, -1};
            fepor_spec::make_key(s, s.used_tex, none, k);
            std::fprintf(out_, "f%llu d%u prim%d n%zu%s%s ", (unsigned long long)frame, n_++, (int)d.prim,
                         d.vertices.size(), s.perspective ? " 3d" : "", s.ind ? " IND" : "");
            for (uint32_t i = 0; i < k.n; i++) std::fprintf(out_, i ? ".%x" : "%x", k.w[i]);
            std::fprintf(out_, " blend%x z%x ac%x cu%d au%d fog%d cull%d", s.blend_mode, s.z_mode, s.alpha_compare,
                         s.color_update, s.alpha_update, s.fog.on(), s.cull);
            for (int r = 0; r < 4; r++)
                std::fprintf(out_, " c%d(%d,%d,%d,%d)", r, s.tev_regs[r][0], s.tev_regs[r][1], s.tev_regs[r][2],
                             s.tev_regs[r][3]);
            for (int r = 0; r < 4; r++)
                std::fprintf(out_, " k%d(%d,%d,%d,%d)", r, s.konst[r][0], s.konst[r][1], s.konst[r][2], s.konst[r][3]);
            for (uint32_t i = 0; i < s.num_tev_stages; i++) std::fprintf(out_, " ks%u(%d,%d)", i, s.tev[i].konst_color, s.tev[i].konst_alpha);
            for (int r = 0; r < 4; r++) std::fprintf(out_, " sw%d(%d%d%d%d)", r, s.swaps[r][0], s.swaps[r][1], s.swaps[r][2], s.swaps[r][3]);
            for (int m = 0; m < 8; m++)
                if (s.used_tex >> m & 1)
                    std::fprintf(out_, " t%d(%x %ux%u f%d)", m, s.textures[m].addr, s.textures[m].width,
                                 s.textures[m].height, (int)s.textures[m].format);
            std::fprintf(out_, " sc(%d,%d,%d,%d) vp(%g,%g,%g,%g)", s.scissor[0], s.scissor[1], s.scissor[2], s.scissor[3],
                         s.viewport[0], s.viewport[1], s.viewport[2], s.viewport[3]);
            for (size_t i = 0; i < d.vertices.size() && i < 4; i++) {
                const GxVertex& v = d.vertices[i];
                std::fprintf(out_, " v(%.3f,%.3f,%.3f,%.3f|%.2f,%.2f,%.2f,%.2f|%.3f,%.3f,%.3f)", v.pos[0], v.pos[1],
                             v.pos[2], v.pos[3], v.col[0][0], v.col[0][1], v.col[0][2], v.col[0][3], v.uv[0][0],
                             v.uv[0][1], v.uv[0][2]);
            }
            std::fputc('\n', out_);
        }
        if (inner_) inner_->on_draw(d, ram, tluts);
    }
    void on_copy(const GxCopyEfb& c, const uint8_t* ram, const GxTluts& tluts) override {
        const uint64_t frame = g_stats.game_frames;
        if (frame >= from_ && frame <= to_)
            std::fprintf(out_, "f%llu copy %u,%u %ux%u to %x xfb%d fmt%d clear%d\n", (unsigned long long)frame, c.x, c.y,
                         c.width, c.height, c.dest, c.to_xfb, c.format, c.clear);
        n_ = 0;
        std::fflush(out_);
        if (inner_) inner_->on_copy(c, ram, tluts);
    }
    void on_finish() override { if (inner_) inner_->on_finish(); }
    void on_token(uint16_t t) override { if (inner_) inner_->on_token(t); }
    void on_poke(const GxPoke& p) override { if (inner_) inner_->on_poke(p); }
    bool peek_efb(uint32_t x, uint32_t y, bool depth, uint32_t& out) override {
        return inner_ ? inner_->peek_efb(x, y, depth, out) : false;
    }

private:
    uint64_t from_, to_;
    FILE* out_;
    unsigned n_ = 0;
    std::unique_ptr<GxSink> inner_;
};

// FEPOR_SPEC_KEYS=file: every TEV configuration (render/tev_spec.h key) seen, one line each, for shaders/spec_keys.txt.
class KeySink final : public GxSink {
public:
    KeySink(FILE* out, std::unique_ptr<GxSink> inner) : out_(out), inner_(std::move(inner)) {}
    void on_draw(GxDrawCall& d, const uint8_t* ram, const GxTluts& tluts) override {
        const GxRenderState& s = *d.state;
        if (!s.ind && fepor_spec::spec_candidate(s)) {
            int32_t copy[8];
            for (int m = 0; m < 8; m++) copy[m] = (s.used_tex >> m & 1) && copies_.count(s.textures[m].addr & 0x3FFFFFF) ? 0 : -1;
            fepor_spec::Key k;
            fepor_spec::make_key(s, s.used_tex, copy, k);
            if (seen_.insert(k.hash).second) {
                for (uint32_t i = 0; i < k.n; i++) std::fprintf(out_, i ? ".%x" : "%x", k.w[i]);
                std::fputs(" 1\n", out_);
                std::fflush(out_);
            }
        }
        if (inner_) inner_->on_draw(d, ram, tluts);
    }
    void on_copy(const GxCopyEfb& c, const uint8_t* ram, const GxTluts& tluts) override {
        if (!c.to_xfb) copies_.insert(c.dest & 0x3FFFFFF);
        if (inner_) inner_->on_copy(c, ram, tluts);
    }
    void on_finish() override { if (inner_) inner_->on_finish(); }
    void on_token(uint16_t t) override { if (inner_) inner_->on_token(t); }
    void on_poke(const GxPoke& p) override { if (inner_) inner_->on_poke(p); }
    bool peek_efb(uint32_t x, uint32_t y, bool depth, uint32_t& out) override {
        return inner_ ? inner_->peek_efb(x, y, depth, out) : false;
    }

private:
    FILE* out_;
    std::unique_ptr<GxSink> inner_;
    std::set<uint64_t> seen_;
    std::set<uint32_t> copies_;
};

// FEPOR_TEX_USE=file: how large every texture gets on a 1920x1080 screen, for tools/slim_pack.py. A line per texture:
// name as Dolphin's (without the palette), frames, then the pixels covered at 2^(i/4) screen pixels per texel, i from -8 on.
class TexUseSink final : public GxSink {
public:
    TexUseSink(std::string path, std::unique_ptr<GxSink> inner) : path_(std::move(path)), inner_(std::move(inner)) {}
    ~TexUseSink() override { write(); }
    void on_draw(GxDrawCall& d, const uint8_t* ram, const GxTluts& tluts) override {
        const GxRenderState& s = *d.state;
        uint32_t done = 0;
        for (uint32_t n = 0; n < std::min<uint32_t>(s.num_tev_stages, 16); n++) {
            const GxTevStage& t = s.tev[n];
            const uint32_t pair = 1u << (t.texmap & 7);
            if (!t.tex_enable || done & pair) continue;
            done |= pair;
            const GxTextureDesc& x = s.textures[t.texmap & 7];
            if (!x.width || !x.height || copies_.count(x.addr & 0x3FFFFFF)) continue;
            Use& use = find(x, ram);
            const float su = x.uv_s * float(x.width), sv = x.uv_t * float(x.height);
            const auto tri = [&](size_t a, size_t b, size_t c) {
                add(use, s, d.vertices[a], d.vertices[b], d.vertices[c], t.texcoord & 7, su, sv);
            };
            const size_t count = d.vertices.size();
            if (d.prim == GxPrim::Triangles) for (size_t i = 0; i + 2 < count; i += 3) tri(i, i + 1, i + 2);
            else if (d.prim == GxPrim::Quads) for (size_t i = 0; i + 3 < count; i += 4) tri(i, i + 1, i + 2), tri(i, i + 2, i + 3);
            else if (d.prim == GxPrim::TriangleStrip) for (size_t i = 2; i < count; i++) tri(i - 2, i - 1, i);
            else if (d.prim == GxPrim::TriangleFan) for (size_t i = 2; i < count; i++) tri(0, i - 1, i);
        }
        if (inner_) inner_->on_draw(d, ram, tluts);
    }
    void on_copy(const GxCopyEfb& c, const uint8_t* ram, const GxTluts& tluts) override {
        if (!c.to_xfb) copies_.insert(c.dest & 0x3FFFFFF);
        else if (++frame_ % 1200 == 0) write();
        if (inner_) inner_->on_copy(c, ram, tluts);
    }
    void on_finish() override { if (inner_) inner_->on_finish(); }
    void on_token(uint16_t t) override { if (inner_) inner_->on_token(t); }
    void on_poke(const GxPoke& p) override { if (inner_) inner_->on_poke(p); }
    bool peek_efb(uint32_t x, uint32_t y, bool depth, uint32_t& out) override {
        return inner_ ? inner_->peek_efb(x, y, depth, out) : false;
    }

private:
    static constexpr int kBins = 32;
    struct Use { double area[kBins] = {}; uint64_t frames = 0, last = ~0ull; };
    struct Seen { uint64_t check = 0; Use* use = nullptr; };
    Use& find(const GxTextureDesc& x, const uint8_t* ram) {
        const uint32_t a = x.addr & 0x3FFFFFF;
        const size_t size = image_size(x.format, x.width, x.height);
        const uint64_t place = uint64_t(a) << 28 | uint64_t(x.format) << 24 | uint64_t(x.width) << 12 | x.height;
        uint64_t check = size;
        for (int i = 0; i < 16; i++) {  // enough to notice other contents
            uint64_t v;
            std::memcpy(&v, ram + a + (size - 8) / 15 * i / 8 * 8, 8);
            check = (check ^ v) * 0x9E3779B97F4A7C15ull;
            check ^= check >> 29;
        }
        Seen& seen = seen_[place];
        if (!seen.use || seen.check != check) {
            char name[64];
            std::snprintf(name, sizeof name, "%ux%u %016llx %u", x.width, x.height,
                          (unsigned long long)XXH64(ram + a, size, 0), x.format);
            seen.use = &uses_[name];
            seen.check = check;
        }
        if (seen.use->last != frame_) seen.use->last = frame_, seen.use->frames++;
        return *seen.use;
    }
    static void add(Use& use, const GxRenderState& s, const GxVertex& a, const GxVertex& b, const GxVertex& c, int set,
                    float su, float sv) {
        const GxVertex* v[3] = {&a, &b, &c};
        float x[3], y[3], u[3], w[3];
        for (int i = 0; i < 3; i++) {
            if (v[i]->pos[3] <= 0.05f || v[i]->uv[set][2] == 0) return;
            const float px = v[i]->pos[0] / v[i]->pos[3], py = v[i]->pos[1] / v[i]->pos[3];
            // 640 x 528 pixels of the console are 2022 x 1188 when docked in 16:9.
            x[i] = px * std::fabs(s.viewport[2] / 2) * (2022.f / 640), y[i] = py * std::fabs(s.viewport[3] / 2) * 2.25f;
            u[i] = v[i]->uv[set][0] / v[i]->uv[set][2] * su, w[i] = v[i]->uv[set][1] / v[i]->uv[set][2] * sv;
        }
        const float hx = std::fabs(s.viewport[2] / 2) * (2022.f / 640), hy = std::fabs(s.viewport[3] / 2) * 2.25f;
        const float left = std::max(-hx, std::min({x[0], x[1], x[2]})), right = std::min(hx, std::max({x[0], x[1], x[2]}));
        const float low = std::max(-hy, std::min({y[0], y[1], y[2]})), high = std::min(hy, std::max({y[0], y[1], y[2]}));
        if (right <= left || high <= low) return;
        const float du1 = u[1] - u[0], du2 = u[2] - u[0], dw1 = w[1] - w[0], dw2 = w[2] - w[0];
        const float dx1 = x[1] - x[0], dx2 = x[2] - x[0], dy1 = y[1] - y[0], dy2 = y[2] - y[0];
        const float screen = std::fabs(dx1 * dy2 - dx2 * dy1), det = du1 * dw2 - du2 * dw1;
        if (screen < 1 || std::fabs(det) < 1e-4f) return;
        // Screen pixels per texel along the more stretched direction.
        const float xu = (dx1 * dw2 - dx2 * dw1) / det, xw = (dx2 * du1 - dx1 * du2) / det;
        const float yu = (dy1 * dw2 - dy2 * dw1) / det, yw = (dy2 * du1 - dy1 * du2) / det;
        const float half = (xu * xu + xw * xw + yu * yu + yw * yw) / 2, area = xu * yw - xw * yu;
        const float stretch = std::sqrt(half + std::sqrt(std::max(0.f, half * half - area * area)));
        const int bin = std::clamp(int(std::floor(std::log2(stretch) * 4)) + 8, 0, kBins - 1);
        use.area[bin] += std::min(screen / 2, (right - left) * (high - low));
    }
    void write() {
        FILE* out = std::fopen(path_.c_str(), "w");
        if (!out) return;
        for (const auto& [name, use] : uses_) {
            std::fprintf(out, "%s %llu", name.c_str(), (unsigned long long)use.frames);
            for (const double v : use.area) std::fprintf(out, " %.0f", v);
            std::fputc('\n', out);
        }
        std::fclose(out);
    }
    std::string path_;
    std::unique_ptr<GxSink> inner_;
    std::map<std::string, Use> uses_;
    std::unordered_map<uint64_t, Seen> seen_;
    std::set<uint32_t> copies_;
    uint64_t frame_ = 0;
};

}  // namespace

std::unique_ptr<GxSink> make_tex_use_sink(const char* path, std::unique_ptr<GxSink> inner) {
    return std::make_unique<TexUseSink>(path, std::move(inner));
}

std::unique_ptr<GxSink> make_key_sink(const char* path, std::unique_ptr<GxSink> inner) {
    FILE* out = std::fopen(path, "w");
    return out ? std::make_unique<KeySink>(out, std::move(inner)) : std::move(inner);
}

std::unique_ptr<GxSink> make_draw_log_sink(const char* spec, std::unique_ptr<GxSink> inner) {
    unsigned long long from = 0, to = 0;
    char path[256];
    FILE* out = std::sscanf(spec, "%llu:%llu:%255s", &from, &to, path) == 3 ? std::fopen(path, "w") : nullptr;
    if (!out) return inner;
    return std::make_unique<DrawLogSink>(from, to, out, std::move(inner));
}

std::unique_ptr<GxSink> make_tev_dump_sink(const std::string& dir, std::unique_ptr<GxSink> inner) {
    return std::make_unique<TevDumpSink>(dir, std::move(inner));
}

}  // namespace fepor::rt
