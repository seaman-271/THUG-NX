// SPDX-License-Identifier: GPL-2.0-or-later
// Vertices the CPU has transformed, as the shaders read them. The game lays its screens out itself.
#include <algorithm>
#include <cmath>
#include <cstring>

#include "draw_call.h"
#include "renderer.h"

namespace fepor_nx {

namespace {

uint8_t color_byte(float x) {
    // Same rounding as lround(x * 255) for x in [0, 1], without a libm call.
    if (!(x > 0.0f)) return 0;
    if (x >= 1.0f) return 255;
    return (uint8_t)(int)(x * 255.0f + 0.5f);
}

}  // namespace

// Position f32x4, two colours unorm8x4, then the texture coordinate sets f32x3.
void Renderer::write_vertex(const DrawCall& d, const SpriteBatch& batch, const GxVertex& v, uint8_t* out) const {
    const SpriteCell& cell = batch.cell;
    const SpriteRect& rect = batch.rect;
    const float* viewport = d.st.viewport;
    float pos[4] = {v.pos[0], v.pos[1], v.pos[2], v.pos[3]};
    bool inner = false;  // edge of a bar in the middle of the screen
    if (batch.align)
        for (int j = 0; j < 2; ++j) pos[j] += rect.snap[j][v.pos[j] == rect.edge[j] ? 0 : 1];
    if (batch.grow) {
        const NativeGrid grid = this->grid();
        const float x = 2.f * pos[3] * (kGuestWidth / grid.w) / (16.f * viewport[2]);
        const float y = 2.f * pos[3] * (kGuestHeight / grid.h) / (16.f * viewport[3]);
        pos[0] += v.pos[0] == rect.edge[0] ? -x : x;
        pos[1] += v.pos[1] == rect.edge[1] ? y : -y;
    }
    if (cell.shift != 0) pos[0] += 2.f * cell.shift * pos[3] / viewport[2];
    if (cell.fill != SpriteCell::Fill::None) {
        const float x = viewport[0] + (.5f + .5f * pos[0] / pos[3]) * viewport[2] - kGuestCentre;
        const float y = viewport[1] + (.5f - .5f * pos[1] / pos[3]) * viewport[3] - kGuestHeight * .5f;
        constexpr float kMore = kGuestWidth / kNarrowWidth - 1.f;
        const bool bar = cell.fill >= SpriteCell::Fill::BarLeft;
        if (!bar || std::abs(x) > kGuestCentre * .5f) pos[0] += 2.f * x * kMore * pos[3] / viewport[2];
        else inner = true;
        if (cell.fill == SpriteCell::Fill::Picture) pos[1] -= 2.f * y * kMore * pos[3] / viewport[3];
    }
    if (cell.drop != 0) pos[1] -= 2.f * cell.drop * pos[3] / viewport[3];
    std::memcpy(out, pos, 16);
    for (int k = 0; k < 4; k++) out[16 + k] = color_byte(v.col[0][k]);
    for (int k = 0; k < 4; k++) out[20 + k] = color_byte(v.col[1][k]);
    const uint32_t nuv = d.traits.nuv;
    std::memcpy(out + 24, v.uv, 12 * nuv);
    if (inner && nuv) {
        const float u = v.uv[0][0] + cell.uExtend;
        std::memcpy(out + 24, &u, 4);
    }
    if (cell.clampUv && nuv) {
        const float uv[2] = {std::clamp(v.uv[0][0], cell.uvLow[0], cell.uvHigh[0]),
                             std::clamp(v.uv[0][1], cell.uvLow[1], cell.uvHigh[1])};
        std::memcpy(out + 24, uv, 8);
    }
}

void Renderer::upload_sprite_vertices(Slot& s, DrawCall& d) {
    uint8_t* out = s.cpu + kVtxOff + s.vtxUsed;
    s.vtxUsed += (d.vertex_bytes() + 15) & ~15u;
    const SpriteBatch batch{};  // nothing is moved: the game lays its screens out for the picture it has
    const std::vector<GxVertex>& verts = d.ev.verts;
    const auto put = [&](size_t index) {
        write_vertex(d, batch, verts[index], out);
        out += d.stride;
    };
    if (d.ev.prim == GxPrim::Quads) {
        for (size_t quad = 0; quad + 3 < verts.size(); quad += 4)
            for (int corner : {0, 1, 2, 0, 2, 3}) put(quad + corner);
    } else {
        for (size_t i = 0; i < d.vertexCount; i++) put(i);
    }
}

}  // namespace fepor_nx
