// SPDX-License-Identifier: GPL-2.0-or-later
// The game sends every strip of its scenery as a draw of its own, often a few thousand per
// picture with a handful of triangles each. Strips that follow each other with the same state,
// matrices and textures go to the GPU as one list of triangles, in the same order.
#include <cstdlib>
#include <cstring>

#include "draw_call.h"
#include "render_dk.h"
#include "renderer.h"

namespace fepor_nx {

namespace {

constexpr uint32_t kStride = MeshInfo::kVertexBytes;
constexpr uint32_t kMostIndices = 48 * 1024;

bool joining() {
    static const bool off = std::getenv("FEPOR_NO_JOIN") != nullptr;
    return !off;
}

bool in_triangles(DkPrimitive prim) {
    return prim == DkPrimitive_Triangles || prim == DkPrimitive_TriangleStrip || prim == DkPrimitive_TriangleFan;
}

// `order`: the index of each vertex, or null for 0, 1, 2...
void add_triangles(std::vector<uint16_t>& out, DkPrimitive prim, uint32_t count, const uint16_t* order, uint32_t first) {
    const auto at = [&](uint32_t i) { return uint16_t(first + (order ? order[i] : i)); };
    const auto add = [&](uint32_t a, uint32_t b, uint32_t c) {
        const uint16_t x = at(a), y = at(b), z = at(c);
        if (x != y && y != z && x != z) out.insert(out.end(), {x, y, z});
    };
    if (prim == DkPrimitive_Triangles)
        for (uint32_t i = 0; i + 2 < count; i += 3) add(i, i + 1, i + 2);
    else if (prim == DkPrimitive_TriangleFan)
        for (uint32_t i = 1; i + 1 < count; i++) add(0, i, i + 1);
    else  // every second triangle of a strip is turned around
        for (uint32_t i = 0; i + 2 < count; i++) i & 1 ? add(i + 1, i, i + 2) : add(i, i + 1, i + 2);
}

}  // namespace

// True when the draw has become part of the current run.
bool Renderer::join(const DrawCall& d) {
    Run& run = run_;
    if (!run.open) return false;
    const Event& ev = d.ev;
    if (!d.map || d.limited || !in_triangles(d.prim)) return ++stats_.cutOther, false;
    if (ev.state != run.state && std::memcmp(ev.state.get(), run.state.get(), sizeof *run.state)) return ++stats_.cutState, false;
    if (ev.setup != run.setup && (!ev.setup->id || ev.setup->id != run.setup->id) &&
        std::memcmp(&ev.setup->u, &run.setup->u, sizeof run.setup->u))
        return ++stats_.cutSetup, false;
    bool same = ev.used_tex == run.usedTex;
    for (int m = 0; m < 8 && same; m++)
        if (run.usedTex >> m & 1) same = ev.efb_tex[m] == run.efbTex[m] && ev.snap[m] == run.snap[m];
    if (!same) return ++stats_.cutTexture, false;

    const Slot& s = slots_[curSlot_];
    const uint64_t offset = d.vertexAddr - run.base;  // wraps when the map region was full
    if (offset % kStride || offset / kStride + d.vertexCount > 0xFFFF || run.indices.size() + 3 * d.vertexCount > kMostIndices ||
        s.vtxUsed + run_room() + 6 * d.vertexCount > kVtxSize)
        return ++stats_.cutOther, false;
    const uint8_t* const memory = s.cpu + (run.base - s.gpu);
    if (run.parts == 1)
        add_triangles(run.indices, run.prim, run.vertexCount,
                      run.indexed ? reinterpret_cast<const uint16_t*>(memory + run.bytes) : nullptr, 0);
    add_triangles(run.indices, d.prim, uint32_t(d.vertexCount),
                  d.indexed ? reinterpret_cast<const uint16_t*>(memory + offset + d.vertex_bytes()) : nullptr,
                  uint32_t(offset / kStride));
    run.bytes = uint32_t(offset) + d.vertex_bytes();
    run.parts++;
    stats_.joined++;
    return true;
}

// Everything is bound for this draw; it goes out with finish_run().
void Renderer::start_run(const DrawCall& d) {
    const Slot& s = slots_[curSlot_];
    if (!joining() || !d.map || d.limited || !in_triangles(d.prim) || d.vertexAddr < s.gpu + kMapOff) return;
    Run& run = run_;
    run.open = true;
    run.state = d.ev.state;
    run.setup = d.ev.setup;
    run.usedTex = d.ev.used_tex;
    for (int m = 0; m < 8; m++) {
        if (!(run.usedTex >> m & 1)) continue;
        run.snap[m] = d.ev.snap[m];
        run.efbTex[m] = d.ev.efb_tex[m];
    }
    run.base = d.vertexAddr;
    run.bytes = d.vertex_bytes();
    run.prim = d.prim;
    run.vertexCount = uint32_t(d.vertexCount);
    run.indexed = d.indexed;
    run.parts = 1;
}

void Renderer::finish_run() {
    Run& run = run_;
    if (!run.open) return;
    run.open = false;
    Slot& s = slots_[curSlot_];
    dkCmdBufBindVtxBuffer(s.cb, 0, run.base, run.bytes);
    if (run.parts > 1) {
        const uint32_t bytes = uint32_t(run.indices.size() * 2);
        if (bytes) {
            std::memcpy(s.cpu + kVtxOff + s.vtxUsed, run.indices.data(), bytes);
            dkCmdBufBindIdxBuffer(s.cb, DkIdxFormat_Uint16, s.gpu + kVtxOff + s.vtxUsed);
            dkCmdBufDrawIndexed(s.cb, DkPrimitive_Triangles, bytes / 2, 1, 0, 0, 0);
            s.vtxUsed += (bytes + 15) & ~15u;
        }
    } else if (run.indexed) {
        dkCmdBufBindIdxBuffer(s.cb, DkIdxFormat_Uint16, run.base + run.bytes);
        dkCmdBufDrawIndexed(s.cb, run.prim, run.vertexCount, 1, 0, 0, 0);
    } else {
        dkCmdBufDraw(s.cb, run.prim, run.vertexCount, 1, 0, 0);
    }
    run.indices.clear();
    run.state.reset();
    run.setup.reset();
    for (auto& snap : run.snap) snap.reset();
    stats_.draws++;
    stats_.runs++;
    if (++chunkDraws_ >= kChunkDraws) submit_chunk();
}

}  // namespace fepor_nx
