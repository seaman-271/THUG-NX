// SPDX-License-Identifier: GPL-2.0-or-later
// One GX draw: vertices, textures, uniforms, shader and fixed-function state.
// Everything is compared with what the command list has bound already, because
// neighbouring draws mostly share it.
#include <algorithm>
#include <cmath>
#include <cstring>

#include "draw_call.h"
#include "render_dk.h"
#include "renderer.h"

namespace fepor_nx {

using fepor::rt::log_printf;

// ---- Vertices

namespace {

constexpr uint32_t kPacket = MeshInfo::kVertexBytes;  // map.vert: one for each vertex, or two (MapMesh::twice)

uint32_t align16(uint32_t bytes) { return (bytes + 15) & ~15u; }

}  // namespace

bool set_topology(DrawCall& d) {
    const size_t n = d.input_vertices();
    size_t least = 3;
    switch (d.ev.prim) {
        case GxPrim::Quads:
            least = 4;
            d.prim = DkPrimitive_Triangles;
            d.vertexCount = n / 4 * 6;
            break;
        case GxPrim::Triangles:
            d.prim = DkPrimitive_Triangles;
            d.vertexCount = n - n % 3;
            break;
        case GxPrim::TriangleStrip:
            d.prim = DkPrimitive_TriangleStrip;
            d.vertexCount = n;
            break;
        case GxPrim::TriangleFan:
            d.prim = DkPrimitive_TriangleFan;
            d.vertexCount = n;
            break;
        case GxPrim::Lines:
            least = 2;
            d.prim = DkPrimitive_Lines;
            d.vertexCount = n - n % 2;
            break;
        case GxPrim::LineStrip:
            least = 2;
            d.prim = DkPrimitive_LineStrip;
            d.vertexCount = n;
            break;
        case GxPrim::Points:
            least = 1;
            d.prim = DkPrimitive_Points;
            d.vertexCount = n;
            break;
    }
    return n >= least;
}

bool Renderer::clip_scissor(DrawCall& d) const {
    const int32_t* scissor = d.st.scissor;
    // No height clips every pixel: text boxes opening or closing, clipped
    // strips of scrolling text.
    if (scissor[3] <= 0) return false;
    d.left = std::max(0, scissor[0]);
    d.top = std::max(0, scissor[1]);
    d.right = std::min((int)fepor::rt::kEfbW - 1, scissor[0] + scissor[2] - 1);
    d.bottom = std::min((int)fepor::rt::kEfbH - 1, scissor[1] + scissor[3] - 1);
    if (d.left > d.right || d.top > d.bottom) return false;
    const NativeGrid grid = this->grid();
    d.pixelLeft = std::clamp(grid.x(d.left), 0, (int)efbW_ - 1);
    d.pixelTop = std::clamp(grid.y(d.top), 0, (int)efbH_ - 1);
    d.pixelRight = std::clamp(grid.x(d.right + 1) - 1, 0, (int)efbW_ - 1);
    d.pixelBottom = std::clamp(grid.y(d.bottom + 1) - 1, 0, (int)efbH_ - 1);
    return d.pixelLeft <= d.pixelRight && d.pixelTop <= d.pixelBottom;
}

// Quads become two triangles each.
static const uint8_t* triangles_of(const DrawCall& d, uint8_t* triangles) {
    const uint8_t* const src = d.map->bytes[0];
    if (d.ev.prim != GxPrim::Quads) return src;
    size_t to = 0;
    for (size_t quad = 0; quad + 3 < d.map->count; quad += 4)
        for (int corner : {0, 1, 2, 0, 2, 3}) std::memcpy(triangles + d.stride * to++, src + d.stride * (quad + corner), d.stride);
    return triangles;
}

// Only map and battle scenery. The layout checks need to see the shadows and the draws that show an EFB copy.
bool Renderer::hidden(const DrawCall& d, const MeshInfo& mesh) const {
    const uint32_t stages = d.traits.stages;
    const bool scenery = d.st.perspective && (stages >= 3 || (!d.traits.shadow && d.ev.efb_tex[0] < 0));
    return scenery && mesh.outside(d.setup->u, d.st.viewport, d.left, d.top, d.right, d.bottom);
}

// Where the mesh of this draw is in the store. Null when it is not, or not yet.
StoredMesh* Renderer::stored_mesh(const DrawCall& d) {
    if (!storeMem_) return nullptr;
    const uint32_t count = uint32_t(d.vertexCount);
    if (StoredMesh* const known = meshStore_.find(d.map->id)) return known->count == count && known->prim == d.ev.prim ? known : nullptr;
    if (!count || !meshStore_.lasts(d.map->id)) return nullptr;
    const uint32_t bytes = d.vertex_bytes();
    const bool measured = count <= MeshInfo::kMaxVertices && !d.map->twice && in_triangles(d.prim);
    uint32_t offset;
    if (!meshStore_.place(bytes + (measured ? 2 * count : 0), offset)) return nullptr;
    StoredMesh* const mesh = meshStore_.add(d.map->id);
    if (!mesh) return nullptr;
    mesh->offset = offset;
    uint8_t triangles[fepor::rt::MapMesh::limit * 6 / 4 * 2 * kPacket];
    const uint8_t* const src = triangles_of(d, triangles);
    uint8_t* const dst = storeCpu_ + mesh->offset;
    std::memcpy(dst, src, bytes);
    if (measured) {
        uint16_t indices[MeshInfo::kMaxVertices];
        mesh->info.build(src, count, indices, d.setup->u.nm[0][3] == 0.f);
        mesh->info.count = count;
        mesh->indexed = count >= 12 && mesh->info.worth_indexing();
        if (mesh->indexed) std::memcpy(dst + bytes, indices, 2 * count);
    }
    mesh->measured = measured;
    mesh->prim = d.ev.prim;
    mesh->count = count;
    ++stats_.mapPlaced;
    return mesh;
}

// Packed vertices that map.vert transforms. The slot keeps them from frame to
// frame, with what is known about the mesh. Returns false when the whole draw
// is outside the scissor.
bool Renderer::upload_map_vertices(Slot& s, DrawCall& d) {
    ++stats_.mapDraws;
    if (const StoredMesh* const kept = d.map->id ? stored_mesh(d) : nullptr) {
        ++stats_.mapStored;
        d.stored = true;
        d.vertexCpu = storeCpu_ + kept->offset;
        d.vertexAddr = storeGpu_ + kept->offset;
        const bool counted = kept->measured && kept->count >= 12;
        if (counted) {
            stats_.meshInput += kept->count;
            if (hidden(d, kept->info)) {
                ++stats_.meshRejected;
                stats_.meshHidden += kept->count;
                return false;
            }
        }
        if (kept->indexed) {
            d.indexed = true;
            ++stats_.meshIndexed;
            stats_.meshRepeated += kept->count - kept->info.unique;
        }
        add_marks(d, counted ? &kept->info : nullptr);
        return true;
    }
    const uint32_t stride = d.stride;
    uint8_t triangles[fepor::rt::MapMesh::limit * 6 / 4 * 2 * kPacket];
    const uint8_t* const src = triangles_of(d, triangles);
    const uint32_t count = uint32_t(d.vertexCount), bytes = d.vertex_bytes();
    const bool mesh =
        count >= 12 && count <= MeshInfo::kMaxVertices && !d.map->twice &&
        in_triangles(d.prim);
    // With room for indices, in whole vertices: finish_run() counts from an earlier draw.
    const uint32_t total = (bytes + (mesh ? count * 2 : 0u) + stride - 1) / stride * stride;
    if (s.mapUsed + total > kMapSize) {
        add_marks(d, nullptr);
        std::memcpy(s.cpu + kVtxOff + s.vtxUsed, src, bytes);
        s.vtxUsed += align16(bytes);
        return true;
    }

    const uint32_t offset = s.mapUsed;
    uint8_t* dst = s.cpu + kMapOff + offset;
    d.vertexAddr = s.gpu + kMapOff + offset;
    d.vertexCpu = dst;
    // The slot's memory still has what the same draw of its last frame put here.
    const MeshInfo* const last = mesh && s.meshNumber < s.meshCache.size() ? &s.meshCache[s.meshNumber] : nullptr;
    const bool known_same = last && d.map->id && last->mesh == d.map->id && last->prim == d.ev.prim &&
                            last->generation + 1 == s.meshGeneration && last->offset == offset && last->count == count;
    const bool same = offset + bytes <= s.mapValid && (known_same || std::memcmp(dst, src, bytes) == 0);
    if (same) ++stats_.mapReused;
    else std::memcpy(dst, src, bytes);
    bool changed = !same, visible = true;
    const MeshInfo* known = nullptr;
    if (mesh) {
        if (s.meshNumber == s.meshCache.size()) s.meshCache.emplace_back();
        MeshInfo& info = s.meshCache[s.meshNumber++];
        const bool current =
            same && info.generation + 1 == s.meshGeneration && info.offset == offset && info.count == count;
        if (!current) {
            uint16_t indices[MeshInfo::kMaxVertices];
            info.build(src, count, indices, d.setup->u.nm[0][3] == 0.f);
            info.offset = offset;
            info.count = count;
            if (info.worth_indexing()) {
                std::memcpy(dst + bytes, indices, 2 * count);
                changed = true;
            }
        }
        info.generation = s.meshGeneration;
        info.mesh = d.map->id;
        info.prim = d.ev.prim;
        stats_.meshInput += count;
        visible = !hidden(d, info);
        known = &info;
        if (!visible) {
            ++stats_.meshRejected;
            stats_.meshHidden += count;
        } else if (info.worth_indexing()) {
            d.indexed = true;
            ++stats_.meshIndexed;
            stats_.meshRepeated += count - info.unique;
        }
    }
    if (visible) add_marks(d, known);
    s.mapUsed += total;
    if (changed) s.dirtyMapEnd = s.mapUsed;
    s.mapValid = std::max(s.mapValid, s.mapUsed);
    return visible;
}

// ---- Textures

bool Renderer::TextureRun::matches(const Event& ev) const {
    if (serial == 0 || used != ev.used_tex) return false;
    for (int m = 0; m < 8; m++) {
        if (!(used & (1u << m))) continue;
        if (ev.efb_tex[m] >= 0 || !ev.snap[m] || ev.snap[m]->uid != uid[m]) return false;
    }
    return true;
}

// Mip levels to build for a texture. The count follows the game's max LOD;
// tiny textures keep one level.
static uint32_t mip_levels_for(const GxTextureDesc& tex) {
    if (tex.mip_mode == 0 || tex.max_lod < 16 || tex.width < 16 || tex.height < 16) return 1;
    const uint32_t wanted = std::min(11u, 1u + tex.max_lod / 16u);
    uint32_t levels = 1;
    for (uint32_t size = std::max(tex.width, tex.height); levels < wanted && size > 1; size /= 2) levels++;
    return levels;
}

// A movie is drawn as one quad with its Y, U and V planes as I8 textures.
bool Renderer::is_movie_plane(const DrawCall& d, int map) const {
    if (map > 2 || d.ev.used_tex != 7 || (d.traits.stages != 5 && d.traits.stages != 6) || d.st.textures[map].format != kGxI8) return false;
    const TexSnap* picture = d.ev.snap[map];
    if (!picture) return false;
    const TexSnap* luma = d.ev.snap[0];
    const uint32_t part = map ? 2 : 1;  // colour has half the resolution
    return luma && luma->tiled_i8 && picture->w * part == luma->w && picture->h * part == luma->h;
}

// Handle and scale of one texture map. Returns false when they must not be
// used for the next draw: EFB copies and failed uploads change without a new state.
bool Renderer::choose_texture(DrawCall& d, int map) {
    const Event& ev = d.ev;
    const GxTextureDesc& tex = d.st.textures[map];
    float* scale = d.ownScale[map];
    if (ev.efb_tex[map] >= 0) {
        const uint32_t slot = (uint32_t)ev.efb_tex[map] % kCopySlots;
        const CopyImage& copy = copyImages_[slot];
        if (copy.id != ev.efb_tex[map]) copyClobbers_++;
        const bool linear = (tex.mag_linear | tex.min_linear) != 0;
        d.handles[map] = dkMakeTextureHandle(kDescCopyBase + slot, sampler_id(tex.wrap_s, tex.wrap_t, linear));
        // The copy sits at the top-left of the copy image. The shader wraps
        // in copy space and clamps to this rectangle.
        const bool full = slot < kFullCopies;
        scale[0] = (float)copy.w / (float)(full ? copyImgW_ : smallCopyW_);
        scale[1] = (float)copy.h / (float)(full ? copyImgH_ : smallCopyH_);
        scale[2] = full ? 1.0f : 2.0f;  // the shaders only ask whether it is zero
        scale[3] = (float)((uint32_t)(tex.wrap_s & 3u) | ((uint32_t)(tex.wrap_t & 3u) << 2));
        return false;
    }
    // Small UI pictures always use the sampler the menu asks for (1: no
    // filter); 3D and large pictures keep the game's.
    const bool uiSprite = false;  // the game's own filter
    const bool area = d.areaFilter && !d.traits.shadow && (d.traits.usedMaps & (1u << map)) && tex.width && tex.height;
    bool linear;
    if (d.sharp) linear = !d.portrait && (area || (d.text ? menu_state().text : menu_state().ui).load() == 2);
    else if (uiSprite) linear = menu_state().ui.load() != 1;
    else linear = (tex.mag_linear | tex.min_linear) != 0;
    if (area) {
        static unsigned reports[2]{};
        if (reports[tex.format == kGxC8]++ < 4)
            log_printf("area-ui active fmt=%u %ux%u shader=%u\n", unsigned(tex.format), tex.width, tex.height,
                       d.traits.shaderKind);
    }

    const bool movie = is_movie_plane(d, map);
    if (movie && map == 0) d.movie = true, scene_.film = ev.snap[0]->uid;
    const bool mipmaps = !d.sharp && !uiSprite && !movie;
    const uint32_t levels = mipmaps ? mip_levels_for(tex) : 1;
    const uint32_t image = gpu_texture(ev.snap[map], movie ? map : -1, levels, tex.wrap_s == 0, tex.wrap_t == 0);
    uint32_t sampler = sampler_id(d.mirrorS ? 2 : tex.wrap_s, tex.wrap_t, linear);
    if (descLevels_[image] & kReplaced) {  // of any size, so the game's filter does not fit
        const uint32_t anisotropy = d.flat() ? 0 : uint32_t(menu_state().aniso.load(std::memory_order_relaxed));
        sampler = sampler_id(d.mirrorS ? 2 : tex.wrap_s, tex.wrap_t, true, (descLevels_[image] & 15u) > 1 ? 2 : 0, anisotropy);
    } else if (levels > 1 && descLevels_[image] > 1) {
        const int anisotropy = menu_state().aniso.load(std::memory_order_relaxed);
        sampler = sampler_id(tex.wrap_s, tex.wrap_t, linear, tex.mip_mode, uint32_t(anisotropy));
        stats_.mipDraws++;
    }
    d.handles[map] = dkMakeTextureHandle(image, sampler);
    scale[0] = tex.uv_s;
    scale[1] = tex.uv_t;
    // The area filter needs the size. z is negative for it: positive means an EFB copy.
    scale[2] = area ? -float(tex.width) : 0.0f;
    scale[3] = area ? float(tex.height) : 0.0f;
    return image != kDescWhite;
}

void Renderer::choose_textures(DrawCall& d) {
    const Event& ev = d.ev;
    // Runs of map draws share state and textures: use the last result again.
    d.texturesReused = d.map && texRun_.serial == d.st.serial && texRun_.matches(ev);
    if (d.texturesReused) {
        std::memcpy(d.handles, texRun_.handles, sizeof d.handles);
        d.texScale = texRun_.scale;
        stats_.mipDraws += texRun_.mips;
    } else {
        const uint64_t mipsBefore = stats_.mipDraws;
        bool reusable = d.map != nullptr;
        for (int m = 0; m < 8; ++m) {
            if (ev.used_tex & (1u << m)) {
                if (!choose_texture(d, m)) reusable = false;
            } else {
                d.handles[m] = dkMakeTextureHandle(kDescWhite, 0);
                d.ownScale[m][0] = d.ownScale[m][1] = 1.0f;
                d.ownScale[m][2] = d.ownScale[m][3] = 0.0f;
            }
        }
        texRun_.serial = 0;
        if (reusable && !d.movie) {
            texRun_.serial = d.st.serial;
            texRun_.mips = (uint32_t)(stats_.mipDraws - mipsBefore);
            texRun_.used = ev.used_tex;
            for (int m = 0; m < 8; m++) texRun_.uid[m] = ev.snap[m] ? ev.snap[m]->uid : 0;
            std::memcpy(texRun_.handles, d.handles, sizeof d.handles);
            std::memcpy(texRun_.scale, d.ownScale, sizeof d.ownScale);
        }
    }
    // The one-stage shaders read texture 0 and one coordinate set.
    const GxTevStage& first = d.st.tev[0];
    if (d.traits.stages == 1 && first.tex_enable && !d.st.ind) {
        d.handles[0] = d.handles[first.texmap & 7];
        d.uvPick = first.texcoord & 7;
    }
}

void Renderer::bind_textures(Slot& s, const DrawCall& d) {
    unsigned first = 0, end = 8;
    if (s.hasTex) {
        while (first < end && s.texHandles[first] == d.handles[first]) ++first;
        while (first < end && s.texHandles[end - 1] == d.handles[end - 1]) --end;
    }
    if (first == end) return;
    dkCmdBufBindTextures(s.cb, DkStage_Fragment, first, d.handles + first, end - first);
    std::memcpy(s.texHandles + first, d.handles + first, (end - first) * sizeof d.handles[0]);
    s.hasTex = true;
}

// ---- Viewport of movies and outlines

namespace {

// Extent of a draw in guest pixels, and of its first texture coordinates.
struct DrawSpan {
    float left = 1e9f, right = -1e9f, top = 1e9f, bottom = -1e9f;
    float uFirst = 1e9f, uLast = -1e9f;
    bool measure(const std::vector<GxVertex>& vertices, const float* viewport, bool withTexture) {
        for (const GxVertex& v : vertices) {
            const float w = v.pos[3];
            if (!(w > 0.00001f)) return false;
            const float x = viewport[0] + (0.5f + 0.5f * v.pos[0] / w) * viewport[2];
            const float y = viewport[1] + (0.5f - 0.5f * v.pos[1] / w) * viewport[3];
            if (!std::isfinite(x) || !std::isfinite(y)) return false;
            left = std::min(left, x);
            right = std::max(right, x);
            top = std::min(top, y);
            bottom = std::max(bottom, y);
            if (!withTexture) continue;
            const float q = v.uv[0][2];
            if (!(q > 0.00001f)) return false;
            uFirst = std::min(uFirst, v.uv[0][0] / q);
            uLast = std::max(uLast, v.uv[0][0] / q);
        }
        return true;
    }
    float width() const { return right - left; }
};

}  // namespace

// Movies are 4:3. The wide picture would stretch them, and in their own shape they leave black bars at the
// sides: enlarge them evenly to the full width, which cuts an eighth of the picture at the top and the bottom.
void Renderer::correct_viewport(DrawCall& d) {
    if (!d.movie) return;
    scene_.movie = true;
    if (!wide_) return;
    constexpr float kEdge = 1.012f;  // hides the dark rim some of them have
    constexpr float kMore = kEdge * kGuestWidth / kNarrowWidth;
    std::memcpy(d.correctedViewport, d.st.viewport, sizeof d.correctedViewport);
    d.correctedViewport[0] = kGuestCentre + (d.st.viewport[0] - kGuestCentre) * kEdge;
    d.correctedViewport[2] = d.st.viewport[2] * kEdge;
    d.correctedViewport[1] = .5f * kGuestHeight + (d.st.viewport[1] - .5f * kGuestHeight) * kMore;
    d.correctedViewport[3] = d.st.viewport[3] * kMore;
    d.viewport = d.correctedViewport;
}

// ---- Uniform blocks

static VertUbo vertex_block(const DrawCall& d) {
    VertUbo block{};
    std::memcpy(block.viewport, d.viewport, sizeof block.viewport);
    // Clip space of the GX viewport to that of the EFB; guest pixels map across its width and 264 * 2 lines.
    constexpr float kHalfWidth = 0.5f * float(fepor::rt::kEfbW), kHalfHeight = 264.f;
    const float* const vp = block.viewport;
    block.efb[0] = .5f * vp[2] / kHalfWidth;
    block.efb[1] = (vp[0] + .5f * vp[2]) / kHalfWidth - 1.f;
    block.efb[2] = .5f * vp[3] / kHalfHeight;
    block.efb[3] = 1.f - (vp[1] + .5f * vp[3]) / kHalfHeight;
    block.pick[0] = float(d.uvPick);
    if (!d.fogged()) return block;
    const fepor::rt::GxFog& fog = d.st.fog;
    for (int k = 0; k < 3; k++) {
        block.fogA[k] = fog.a[k];
        block.fogColor[k] = fog.b[k];
    }
    block.fogA[3] = fog.c[3];
    block.fogColor[3] = fog.a[3];
    block.fogRange[0] = fog.c[0];
    block.fogRange[1] = std::sqrt(std::max(fog.b[3], 0.f));
    return block;
}

void Renderer::upload_vertex_ubo(Slot& s, DrawCall& d) {
    d.common = vertex_block(d);
    if (d.map) {
        const auto& u = d.setup->u;
        const bool same = s.prevMapUbo && !std::memcmp(s.prevMapUbo, &d.common, sizeof d.common) &&
                          (s.prevSetup == d.setup->id || !std::memcmp(s.prevMapUbo + sizeof d.common, &u, sizeof u));
        if (!same) {
            uint8_t* dst = alloc_ubo(sizeof(MapUbo), s.prevMapAddr);
            std::memcpy(dst, &d.common, sizeof d.common);
            std::memcpy(dst + sizeof d.common, &u, sizeof u);
            s.prevMapUbo = dst;
        }
        s.prevSetup = d.setup->id;
        d.vertexUbo = s.prevMapAddr;
        return;
    }
    if (!s.hasVertexUbo || std::memcmp(&s.vertexUbo, &d.common, sizeof d.common)) {
        std::memcpy(alloc_ubo(sizeof d.common, s.vertexUboAddr), &d.common, sizeof d.common);
        s.hasVertexUbo = true;
        s.vertexUbo = d.common;
    }
    d.vertexUbo = s.vertexUboAddr;
}

namespace {

// Selectors of the KONST inputs: 0 to 7 are the constants 1 to 1/8, 12 to 15
// a whole register, 16 to 31 one component of a register.
float konst_fraction(int selector) { return 1.0f - 0.125f * (float)selector; }
bool is_konst_component(int selector) { return selector >= 16 && selector <= 31; }
float konst_component(const GxRenderState& st, int selector) {
    return (float)st.konst[selector & 3][(selector - 16) >> 2] / 255.0f;
}

float konst_alpha(const GxRenderState& st, uint32_t stage) {
    const int selector = st.tev[stage].konst_alpha;
    if (selector <= 7) return konst_fraction(selector);
    return is_konst_component(selector) ? konst_component(st, selector) : 1.0f;
}

void konst_color(const GxRenderState& st, uint32_t stage, float rgb[3]) {
    const int selector = st.tev[stage].konst_color;
    if (selector >= 12 && selector <= 15) {
        for (int k = 0; k < 3; k++) rgb[k] = (float)st.konst[selector - 12][k] / 255.0f;
        return;
    }
    float value = 1.0f;
    if (selector <= 7) value = konst_fraction(selector);
    else if (is_konst_component(selector)) value = konst_component(st, selector);
    rgb[0] = rgb[1] = rgb[2] = value;
}

// Whether a direct shader fits: a known formula whose stages sample maps 0,
// 1, 2... in order, all of them game textures.
bool can_draw_direct(const DrawCall& d) {
    const DrawTraits& t = d.traits;
    if (!t.tevKind || d.fog_curve() || d.areaFilter || d.flat()) return false;
    const uint32_t maps = (1u << t.stages) - 1u;
    if (t.usedMaps != maps || (d.ev.used_tex & maps) != maps) return false;
    return std::all_of(d.ev.efb_tex, d.ev.efb_tex + t.stages, [](int32_t copy) { return copy < 0; });
}

}  // namespace

void Renderer::upload_direct_block(Slot& s, DrawCall& d) {
    ++stats_.directDraws;
    const uint32_t stages = d.traits.stages;
    DirectBlock block{};
    for (uint32_t i = 0; i < stages; ++i) {
        block.scale[i][0] = d.texScale[i][0];
        block.scale[i][1] = d.texScale[i][1];
    }
    if (stages == 3) block.factors[0] = konst_alpha(d.st, d.traits.tevKind == kTev3b ? 1 : 0);
    if (stages >= 3) block.factors[1] = konst_alpha(d.st, 2);
    if (stages <= 3) block.factors[2] = float(d.st.alpha_compare & 255);
    DirectEntry& saved = s.directCache[stages - 2];
    if (saved.valid && std::memcmp(&saved.data, &block, sizeof block) == 0) {
        ++stats_.directHits;
    } else {
        std::memcpy(alloc_ubo(sizeof block, saved.addr), &block, sizeof block);
        saved.data = block;
        saved.valid = true;
    }
    d.stateUbo = saved.addr;
}

void Renderer::fill_state_block(const DrawCall& d, FeporStateBlock& block) const {
    const GxRenderState& st = d.st;
    const uint32_t stages = d.traits.stages;
    for (int r = 0; r < 4; r++)
        for (int k = 0; k < 4; k++) {
            block.regs[r][k] = (float)st.tev_regs[r][k] / 255.0f;
            block.konst[r][k] = (float)st.konst[r][k] / 255.0f;
            block.swaps[r][k] = (int32_t)(st.swaps[r][k] & 3);
        }
    const uint32_t alphaTest = st.alpha_compare;
    block.meta[0] = (int32_t)stages;
    block.meta[1] = (int32_t)((alphaTest >> 16) & 7);  // first comparison
    block.meta[2] = (int32_t)((alphaTest >> 19) & 7);  // second
    block.meta[3] = (int32_t)((alphaTest >> 22) & 3);  // how they combine
    block.aref[0] = (int32_t)(alphaTest & 0xFF);
    block.aref[1] = (int32_t)((alphaTest >> 8) & 0xFF);
    for (uint32_t n = 0; n < stages; n++) {
        const GxTevStage& stage = st.tev[n];
        block.cenv[n][0] = (int32_t)stage.color_env;
        block.aenv[n][0] = (int32_t)stage.alpha_env;
        block.stg[n][0] = (int32_t)((stage.tex_enable ? 1u : 0u) | ((uint32_t)(stage.texmap & 7) << 1) |
                                    ((uint32_t)(stage.texcoord & 7) << 4) | ((uint32_t)(stage.chan & 3) << 7));
        block.stg[n][1] = (int32_t)stage.konst_color;
        block.stg[n][2] = (int32_t)stage.konst_alpha;
        block.stg[n][3] = (int32_t)(n == 0 ? d.traits.fastMode : 0);
        konst_color(st, n, block.kcol[n]);
        block.kcol[n][3] = 1.0f;
        block.kalpha[n][0] = konst_alpha(st, n);
    }
    std::memcpy(block.texscale, d.texScale, sizeof block.texscale);
    // The one-stage shaders read texture 0 (see choose_textures).
    if (stages == 1 && st.tev[0].tex_enable && !st.ind)
        std::memcpy(block.texscale[0], d.texScale[st.tev[0].texmap & 7], sizeof block.texscale[0]);
    bool small = false;
    for (int m = 0; m < 8; m++) small = small || ((d.traits.usedMaps & (1u << m)) && d.texScale[m][2] == 2.0f);
    block.canvas[0] = 1.0f / (float)(small ? smallCopyW_ : copyImgW_);
    block.canvas[1] = 1.0f / (float)(small ? smallCopyH_ : copyImgH_);
}

void Renderer::upload_state_block(Slot& s, DrawCall& d) {
    const DrawTraits& t = d.traits;
    if (d.texturesReused && s.hasStateKey && s.stateSerial == d.st.serial) {
        d.stateUbo = s.stateAddr;
        return;
    }
    // Maps that no stage reads may differ.
    bool same = s.hasStateKey && s.stateKey.w[0] == t.stages && t.key.same_prefix(s.stateKey, t.keyWords);
    for (int m = 0; m < 8 && same; m++)
        if (t.usedMaps & (1u << m)) same = std::memcmp(d.texScale[m], s.stateTex[m], sizeof s.stateTex[m]) == 0;
    if (!same) {
        FeporStateBlock block{};
        fill_state_block(d, block);
        std::memcpy(alloc_ubo(sizeof block, s.stateAddr), &block, sizeof block);
        std::memcpy(s.stateKey.w, t.key.w, t.keyWords * sizeof(uint32_t));
        std::memcpy(s.stateTex, d.texScale, sizeof s.stateTex);
        s.hasStateKey = true;
    }
    d.stateUbo = s.stateAddr;
    // Only for a map draw does the serial also decide the textures (see texRun_).
    s.stateSerial = d.map ? texRun_.serial : 0;
}

void Renderer::bind_uniforms(Slot& s, const DrawCall& d) {
    if (!s.vertexUboBound || s.boundVertexUbo != d.vertexUbo) {
        dkCmdBufBindUniformBuffer(s.cb, DkStage_Vertex, 0, d.vertexUbo, d.map ? sizeof(MapUbo) : sizeof(VertUbo));
        s.vertexUboBound = true;
        s.boundVertexUbo = d.vertexUbo;
    }
    if (!s.stateUboBound || s.boundStateUbo != d.stateUbo) {
        const uint32_t size = d.direct ? sizeof(DirectBlock) : sizeof(FeporStateBlock);
        dkCmdBufBindUniformBuffer(s.cb, DkStage_Fragment, 0, d.stateUbo, size);
        s.stateUboBound = true;
        s.boundStateUbo = d.stateUbo;
    }
    if (d.st.ind) {  // few draws have one: no search for an equal block
        DkGpuAddr at;
        std::memcpy(alloc_ubo(sizeof(fepor::rt::GxIndirect), at), d.st.ind.get(), sizeof(fepor::rt::GxIndirect));
        dkCmdBufBindUniformBuffer(s.cb, DkStage_Fragment, 2, at, sizeof(fepor::rt::GxIndirect));
    }
    if (!d.fogged()) return;
    // The fog changes a few times per frame, not per draw.
    FogUbo fog;
    std::memcpy(fog.a, d.common.fogA, sizeof fog.a);
    std::memcpy(fog.color, d.common.fogColor, sizeof fog.color);
    std::memcpy(fog.range, d.common.fogRange, sizeof fog.range);
    if (!s.hasFog || std::memcmp(&s.fog, &fog, sizeof fog) != 0) {
        std::memcpy(alloc_ubo(sizeof fog, s.fogAddr), &fog, sizeof fog);
        s.fog = fog;
        s.hasFog = true;
        s.fogBound = false;
    }
    if (!s.fogBound) dkCmdBufBindUniformBuffer(s.cb, DkStage_Fragment, 1, s.fogAddr, sizeof(FogUbo));
    s.fogBound = true;
}

// ---- Fixed-function state, from the raw GX registers

void Renderer::bind_scissor(Slot& s, const DrawCall& d) {
    const DkScissor scissor{(uint32_t)d.pixelLeft, (uint32_t)d.pixelTop, (uint32_t)(d.pixelRight - d.pixelLeft + 1),
                            (uint32_t)(d.pixelBottom - d.pixelTop + 1)};
    if (s.hasScissor && std::memcmp(&s.scissor, &scissor, sizeof scissor) == 0) return;
    dkCmdBufSetScissors(s.cb, 0, &scissor, 1);
    s.hasScissor = true;
    s.scissor = scissor;
}

void Renderer::bind_cull(Slot& s, uint32_t cull) {
    if (s.boundCull == cull) return;
    DkRasterizerState state{};
    dkRasterizerStateDefaults(&state);
    state.depthClampEnable = 1;  // vertex depths can lie outside the range, see map.vert
    state.cullMode = cull == 1 ? DkFace_Back : cull == 2 ? DkFace_Front : DkFace_None;
    state.frontFace = DkFrontFace_CW;  // GX front faces are clockwise with the Y-down EFB origin
    state.provokingVertex = DkProvokingVertex_Last;
    dkCmdBufBindRasterizerState(s.cb, &state);
    s.boundCull = cull;
}

namespace {

// BP register 0x41
constexpr uint32_t kBlendEnable = 0x001, kBlendSubtract = 0x800;
constexpr uint32_t kBlendFactors = 0x7e0, kBlendOneOne = 0x120;
uint32_t blend_dst(uint32_t mode) { return (mode >> 5) & 7; }
uint32_t blend_src(uint32_t mode) { return (mode >> 8) & 7; }

// Source and destination factors only differ in whose colour 2 and 3 mean.
DkBlendFactor blend_factor(uint32_t gx, DkBlendFactor color, DkBlendFactor inverseColor) {
    switch (gx) {
        case 0: return DkBlendFactor_Zero;
        case 1: return DkBlendFactor_One;
        case 2: return color;
        case 3: return inverseColor;
        case 4: return DkBlendFactor_SrcAlpha;
        case 5: return DkBlendFactor_InvSrcAlpha;
        case 6: return DkBlendFactor_DstAlpha;
        default: return DkBlendFactor_InvDstAlpha;
    }
}

}  // namespace

void Renderer::bind_blend(Slot& s, const GxRenderState& st) {
    uint32_t mode = st.blend_mode;
    // Subtract is destination minus source on the hardware: it wins over the
    // enable bit and ignores the factors. With them the menus lost their
    // moving light, whose source alpha is 0.
    if (mode & kBlendSubtract) mode = (mode & ~kBlendFactors) | kBlendOneOne | kBlendEnable;
    if (s.boundBlend == mode) return;
    DkColorState color{};
    dkColorStateDefaults(&color);
    color.blendEnableMask = mode & kBlendEnable;
    dkCmdBufBindColorState(s.cb, &color);
    DkBlendState blend{};
    dkBlendStateDefaults(&blend);
    if (mode & kBlendEnable) {
        const DkBlendOp op = mode & kBlendSubtract ? DkBlendOp_RevSub : DkBlendOp_Add;
        const DkBlendFactor src = blend_factor(blend_src(mode), DkBlendFactor_DstColor, DkBlendFactor_InvDstColor);
        const DkBlendFactor dst = blend_factor(blend_dst(mode), DkBlendFactor_SrcColor, DkBlendFactor_InvSrcColor);
        dkBlendStateSetOps(&blend, op, op);
        dkBlendStateSetFactors(&blend, src, dst, src, dst);
    }
    dkCmdBufBindBlendState(s.cb, 0, &blend);
    // The register's bits 3 and 4 enable colour and alpha writes, so they are
    // part of the comparison above.
    DkColorWriteState colorWrite{};
    dkColorWriteStateDefaults(&colorWrite);
    dkColorWriteStateSetMask(&colorWrite, 0,
                             (st.color_update ? DkColorMask_RGB : 0u) | (st.alpha_update ? DkColorMask_A : 0u));
    dkCmdBufBindColorWriteState(s.cb, &colorWrite);
    s.boundBlend = mode;
}

void Renderer::bind_depth(Slot& s, uint32_t zMode) {
    if (s.boundDepth == zMode) return;
    const bool test = zMode & 1, write = (zMode >> 4) & 1;
    DkDepthStencilState depth{};
    dkDepthStencilStateDefaults(&depth);
    depth.stencilTestEnable = false;
    depth.depthWriteEnable = write;
    // Without the test GX still writes. deko3d only writes with it enabled.
    depth.depthTestEnable = test || write;
    depth.depthCompareOp = test ? (DkCompareOp)(((zMode >> 1) & 7) + 1) : DkCompareOp_Always;
    dkCmdBufBindDepthStencilState(s.cb, &depth);
    s.boundDepth = zMode;
}

static DkVtxAttribState attribute(uint32_t offset, DkVtxAttribSize size, DkVtxAttribType type, bool constant = false) {
    DkVtxAttribState a{};
    a.isFixed = constant;
    a.offset = offset;
    a.size = size;
    a.type = type;
    return a;
}

// Packed map vertices are six groups of four bytes, or nine and some padding. The others have a
// position, two colours and the coordinate sets the draw uses.
void Renderer::bind_vertex_layout(Slot& s, const DrawCall& d) {
    const uint32_t nuv = d.traits.nuv;
    // A fogged one-stage draw runs fepor.vert, where the coordinate set
    // the stage samples takes the place of the first one.
    const bool pickUv = !d.map && d.fogged() && d.one_stage_kind() && d.uvPick < nuv;
    const uint32_t firstUv = pickUv ? d.uvPick : 0;
    const uint32_t layout = d.map ? (d.map->twice ? 0x101u : 0x100u) : nuv | firstUv << 4;
    if (s.hasLayout && s.boundLayout == layout && s.boundStride == d.stride) return;
    constexpr int kAttributes = 11;
    DkVtxAttribState attributes[kAttributes];
    for (auto& a : attributes) a = attribute(0, DkVtxAttribSize_3x32, DkVtxAttribType_Float, true);
    if (d.map) {
        for (int i = 0; i < 6; i++)
            attributes[i] =
                attribute(4 * i, DkVtxAttribSize_4x8, i == 3 ? DkVtxAttribType_Unorm : DkVtxAttribType_Uint);
        for (int i = 6; i < 9; i++)
            attributes[i] = attribute(d.map->twice ? 4 * i : 0, DkVtxAttribSize_4x8, DkVtxAttribType_Uint, !d.map->twice);
    } else {
        attributes[0] = attribute(0, DkVtxAttribSize_4x32, DkVtxAttribType_Float);
        attributes[1] = attribute(16, DkVtxAttribSize_4x8, DkVtxAttribType_Unorm);
        attributes[2] = attribute(20, DkVtxAttribSize_4x8, DkVtxAttribType_Unorm);
        for (uint32_t k = 0; k < nuv; k++)
            attributes[3 + k] =
                attribute(24 + 12 * (k == 0 ? firstUv : k), DkVtxAttribSize_3x32, DkVtxAttribType_Float);
    }
    const DkVtxBufferState buffer{d.stride, 0};
    dkCmdBufBindVtxAttribState(s.cb, attributes, kAttributes);
    dkCmdBufBindVtxBufferState(s.cb, &buffer, 1);
    s.hasLayout = true;
    s.boundLayout = layout;
    s.boundStride = d.stride;
}

// Layers that have faded out are still drawn, some over the whole screen. With a
// vertex alpha of zero they add nothing: skip those that write neither depth nor alpha.
static bool fully_transparent(const DrawCall& d) {
    constexpr uint32_t kWriteAlpha = 0x010, kLogic = 0x002, kSourceAlpha = 4, kOne = 1, kInverseSourceAlpha = 5;
    constexpr uint32_t kAlphaRas = 0x08ffd0, kAlphaTexRas = 0x08f2f0;
    const auto& st = d.st;
    const size_t n = d.map ? 0 : d.input_vertices();
    if (!n || (n > 16 && d.ev.prim != GxPrim::Lines) || d.traits.stages != 1) return false;
    const uint32_t blend = st.blend_mode;
    if (!(blend & kBlendEnable) || (blend & (kBlendSubtract | kWriteAlpha | kLogic)) || (st.z_mode & 0x11) == 0x11)
        return false;
    if (blend_src(blend) != kSourceAlpha || (blend_dst(blend) != kOne && blend_dst(blend) != kInverseSourceAlpha))
        return false;
    const uint32_t alpha = st.tev[0].alpha_env & 0xffff0;
    if ((alpha != kAlphaRas && alpha != kAlphaTexRas) || st.tev[0].chan != 0) return false;
    for (size_t i = 0; i < n; i++)
        if (d.ev.verts[i].col[0][3] >= 0.5f / 255.0f) return false;
    return true;
}

// ---- The draw

bool Renderer::on_draw(const Event& ev) {
    if (!ev.state) return true;
    DrawCall d(ev, traits(*ev.state));
    if (fully_transparent(d)) return true;
    if (ends_scene(d)) smooth_scene();
    if (!set_topology(d) || !clip_scissor(d)) return true;
    return emit(d);
}

bool Renderer::emit(DrawCall& d) {
    const Event& ev = d.ev;
    const uint32_t stages = d.traits.stages;
    if (d.traits.shadow) scene_.outline = true;
    if (d.limited && d.limit.left > d.limit.right) return true;
    d.stride = d.map ? (d.map->twice ? 2 * kPacket : kPacket) : 24u + 12u * d.traits.nuv;
    if (d.vertexCount * d.stride > kVtxSize - 16) return true;
    if (!reserve(d.map ? 3072 : 2304, align16(d.vertex_bytes()))) {
        skippedDraws_++;
        return true;
    }
    Slot& s = slots_[curSlot_];
    d.vertexAddr = s.gpu + kVtxOff + s.vtxUsed;
    bool visible = true;
    if (d.map) visible = upload_map_vertices(s, d);
    else {
        upload_sprite_vertices(s, d);
        add_marks(d, nullptr);
    }
    // Hidden draws count too: these numbers tell what kind of scene it is.
    if (d.map) ++scene_.mapDraws;
    if (stages >= 3) {
        ++scene_.multiStageDraws;
        ++stats_.multiStageDraws;
    }
    if (!visible || !apply_limit(d)) return true;
    if (join(d)) return true;
    finish_run();

    ++stats_.shaderDraws[d.traits.shaderKind];
    g_render_last_stages.store(stages, std::memory_order_relaxed);
    g_render_last_shader.store(d.traits.shaderKind, std::memory_order_relaxed);
    choose_textures(d);
    correct_viewport(d);
    record_barriers(s.cb);
    upload_vertex_ubo(s, d);
    d.direct = can_draw_direct(d);
    if (d.direct) upload_direct_block(s, d);
    else upload_state_block(s, d);
    bind_uniforms(s, d);
    bind_shaders(s, d);
    bind_textures(s, d);
    bind_scissor(s, d);
    bind_cull(s, d.st.cull);
    bind_blend(s, d.st);
    bind_depth(s, d.st.z_mode);
    bind_vertex_layout(s, d);
    start_run(d);
    if (run_.open) return true;
    dkCmdBufBindVtxBuffer(s.cb, 0, d.vertexAddr, d.vertex_bytes());
    if (d.indexed) {
        dkCmdBufBindIdxBuffer(s.cb, DkIdxFormat_Uint16, d.vertexAddr + d.vertex_bytes());
        dkCmdBufDrawIndexed(s.cb, d.prim, uint32_t(d.vertexCount), 1, 0, 0, 0);
    } else {
        dkCmdBufDraw(s.cb, d.prim, uint32_t(d.vertexCount), 1, 0, 0);
    }
    if (++chunkDraws_ >= kChunkDraws) submit_chunk();
    stats_.draws++;
    return true;
}

}  // namespace fepor_nx
