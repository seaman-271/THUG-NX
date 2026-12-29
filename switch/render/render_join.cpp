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


bool joining() {
    static const bool off = std::getenv("FEPOR_NO_JOIN") != nullptr;
    return !off;
}

// Adds triangles behind the first `n` indices and returns how many there are then.
// `at`: the index of a vertex. Triangles without an area are left out.
template <class At>
uint32_t add_triangles(uint32_t* const out, uint32_t n, DkPrimitive prim, uint32_t count, At&& at) {
    const auto add = [&](uint32_t x, uint32_t y, uint32_t z) {
        uint32_t* const to = out + n;
        to[0] = x, to[1] = y, to[2] = z;
        n += (x != y) & (y != z) & (x != z) ? 3 : 0;
    };
    if (prim == DkPrimitive_Triangles) {
        for (uint32_t i = 0; i + 2 < count; i += 3) add(at(i), at(i + 1), at(i + 2));
    } else if (count >= 3) {
        uint32_t x = at(0), y = at(1);
        if (prim == DkPrimitive_TriangleFan)
            for (uint32_t i = 2; i < count; i++) {
                const uint32_t z = at(i);
                add(x, y, z);
                y = z;
            }
        else  // every second triangle of a strip is turned around
            for (uint32_t i = 2; i < count; i++) {
                const uint32_t z = at(i);
                i & 1 ? add(y, x, z) : add(x, y, z);
                x = y, y = z;
            }
    }
    return n;
}

// `order`: the index of each vertex, or null for 0, 1, 2...
uint32_t add_triangles(uint32_t* out, uint32_t n, DkPrimitive prim, uint32_t count, const uint16_t* order, uint32_t first) {
    if (order) return add_triangles(out, n, prim, count, [=](uint32_t i) { return first + order[i]; });
    return add_triangles(out, n, prim, count, [=](uint32_t i) { return first + i; });
}

}  // namespace

// True when the draw has become part of the current run.
bool Renderer::join(const DrawCall& d) {
    Run& run = run_;
    if (!run.open) return false;
    const Event& ev = d.ev;
    if (!d.map || d.limited || !in_triangles(d.prim)) return ++stats_.cutOther, false;
    if (ev.state != run.state && ev.state->serial != run.state->serial) return ++stats_.cutState, false;
    if (ev.setup != run.setup && (!ev.setup->id || ev.setup->id != run.setup->id) &&
        std::memcmp(&ev.setup->u, &run.setup->u, sizeof run.setup->u))
        return ++stats_.cutSetup, false;
    bool same = ev.used_tex == run.usedTex;
    for (int m = 0; m < 8 && same; m++)
        if (run.usedTex >> m & 1) same = ev.efb_tex[m] == run.efbTex[m] && ev.snap[m] == run.snap[m];
    if (!same) return ++stats_.cutTexture, false;

    const Slot& s = slots_[curSlot_];
    const uint64_t offset = d.vertexAddr - run.base;  // wraps when it is not behind the base
    if (d.stored != run.stored || d.stride != run.stride || !d.vertexCpu || offset % d.stride || (!d.stored && offset / d.stride + d.vertexCount > 0xFFFF) || run.indexCount + 3 * d.vertexCount > Run::kMostIndices ||
        s.vtxUsed + run_room() + 12 * d.vertexCount > kVtxSize)
        return ++stats_.cutOther, false;
    if (run.parts == 1)
        run.indexCount = add_triangles(run.indices.get(), 0, run.prim, run.vertexCount,
                      run.indexed ? reinterpret_cast<const uint16_t*>(run.cpu + run.bytes) : nullptr, run.first);
    run.indexCount = add_triangles(run.indices.get(), run.indexCount, d.prim, uint32_t(d.vertexCount),
                  d.indexed ? reinterpret_cast<const uint16_t*>(d.vertexCpu + d.vertex_bytes()) : nullptr,
                  uint32_t(offset / d.stride));
    run.low = std::min(run.low, uint32_t(offset / d.stride));
    run.high = std::max(run.high, uint32_t(offset / d.stride + d.vertexCount));
    run.parts++;
    stats_.joined++;
    return true;
}

// Everything is bound for this draw; it goes out with finish_run().
void Renderer::start_run(const DrawCall& d) {
    if (!joining() || !d.map || d.limited || !in_triangles(d.prim) || !d.vertexCpu) return;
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
    // Meshes of the store follow in any order: count from its beginning.
    const uint32_t before = d.stored ? uint32_t(d.vertexAddr - storeGpu_) : 0;
    run.base = d.vertexAddr - before;
    run.cpu = d.vertexCpu - before;
    run.first = before / d.stride;
    run.stride = d.stride;
    run.stored = d.stored;
    run.bytes = before + d.vertex_bytes();
    run.low = run.first;
    run.high = run.first + uint32_t(d.vertexCount);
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
    dkCmdBufBindVtxBuffer(s.cb, 0, run.base + uint64_t(run.low) * run.stride, (run.high - run.low) * run.stride);
    if (run.parts > 1) {
        const bool narrow = run.high - run.low <= 0xFFFF;
        const uint32_t count = run.indexCount, bytes = count * (narrow ? 2 : 4), low = run.low;
        if (count) {
            const uint32_t* const from = run.indices.get();
            if (narrow) {
                uint16_t* const to = reinterpret_cast<uint16_t*>(s.cpu + kVtxOff + s.vtxUsed);
                for (uint32_t i = 0; i < count; i++) to[i] = uint16_t(from[i] - low);
            } else {
                uint32_t* const to = reinterpret_cast<uint32_t*>(s.cpu + kVtxOff + s.vtxUsed);
                for (uint32_t i = 0; i < count; i++) to[i] = from[i] - low;
            }
            dkCmdBufBindIdxBuffer(s.cb, narrow ? DkIdxFormat_Uint16 : DkIdxFormat_Uint32, s.gpu + kVtxOff + s.vtxUsed);
            dkCmdBufDrawIndexed(s.cb, DkPrimitive_Triangles, count, 1, 0, 0, 0);
            s.vtxUsed += (bytes + 15) & ~15u;
        }
    } else if (run.indexed) {
        dkCmdBufBindIdxBuffer(s.cb, DkIdxFormat_Uint16, run.base + run.bytes);
        dkCmdBufDrawIndexed(s.cb, run.prim, run.vertexCount, 1, 0, 0, 0);
    } else {
        dkCmdBufDraw(s.cb, run.prim, run.vertexCount, 1, 0, 0);
    }
    run.indexCount = 0;
    stats_.draws++;
    stats_.runs++;
    if (++chunkDraws_ >= kChunkDraws) submit_chunk();
}

}  // namespace fepor_nx
