// SPDX-License-Identifier: GPL-2.0-or-later
// Game textures on the GPU. When their memory or the descriptors run low, those that were not
// drawn for a while make room (make_room). Only a new choice in the settings drops everything.
#include <algorithm>
#include <cstring>
#include <iterator>

#include "button_pictures.h"
#include "fepor/tex.h"
#include "render_dk.h"
#include "renderer.h"
#include "texture_pack.h"

namespace fepor_nx {

using fepor::rt::log_printf;

uint32_t sampler_id(uint8_t wrapS, uint8_t wrapT, bool linear, uint32_t mip, uint32_t anisotropy) {
    // GX: 0 clamp, 1 repeat, 2 mirror. Anything else clamps.
    const uint32_t s = wrapS <= 2 ? wrapS : 0, t = wrapT <= 2 ? wrapT : 0;
    const uint32_t kind = mip == 0 || mip > 2 ? 0 : mip + 2 * (anisotropy < kAnisotropyModes ? anisotropy : 0);
    return (s * 3 + t) * 2 + (linear ? 1 : 0) + kSamplersPerMipMode * kind;
}

void Renderer::reset_textures() {
    g_render_phase.store(5, std::memory_order_relaxed);
    for (Slot& s : slots_) dkFenceWait(&s.fence, -1);
    g_render_phase.store(0, std::memory_order_relaxed);
    texResets_++;
    texMap_.clear();
    std::memset(texUidKey_, 0, sizeof texUidKey_);
    std::memset(descLevels_, 0, sizeof descLevels_);
    std::memset(descEdges_, 0, sizeof descEdges_);
    for (auto& planes : planes_)
        for (MoviePlane& plane : planes) plane = {};
    nextDesc_ = kDescTexBase;
    std::fill(std::begin(owned_), std::end(owned_), OwnedImage{});
    freeRanges_.assign(1, FreeRange{0, imgPool_.size});
    freeBytes_ = imgPool_.size;
    freeDescs_.clear();
    nextRoomCheck_ = 0;
    needTexReset_ = false;
    texImages_ = 0;
    texRun_.serial = 0;
    waiting_.clear();
    moreWaiting_ = false;
    replacedBytes_ = 0;
    framesSinceReset_ = 0;
    frameActive_ = false;
}

static uint32_t uid_slot(uint64_t uid) { return (uint32_t)(uid * 2654435761u) & 255u; }

void Renderer::free_image(uint32_t id) {
    OwnedImage& image = owned_[id];
    if (!image.size) return;
    for (auto& planes : planes_)
        for (MoviePlane& plane : planes)
            if (plane.id == id) plane = {};
    const auto it = texMap_.find(image.uid);
    if (it != texMap_.end() && it->second.desc == id) texMap_.erase(it);
    const uint32_t slot = uid_slot(image.uid);
    if (texUidKey_[slot] == image.uid && texUidDesc_[slot] == id) texUidKey_[slot] = 0;
    if (descLevels_[id] & kReplaced) replacedBytes_ -= image.size;
    descLevels_[id] = descEdges_[id] = 0;
    freeBytes_ += image.size;
    auto next = std::lower_bound(freeRanges_.begin(), freeRanges_.end(), image.offset,
                                 [](const FreeRange& r, uint32_t offset) { return r.offset < offset; });
    if (next != freeRanges_.begin() && std::prev(next)->offset + std::prev(next)->size == image.offset) {
        --next;
        next->size += image.size;
    } else next = freeRanges_.insert(next, FreeRange{image.offset, image.size});
    if (const auto after = std::next(next); after != freeRanges_.end() && next->offset + next->size == after->offset) {
        next->size += after->size;
        freeRanges_.erase(after);
    }
    freeDescs_.push_back(id);
    image = OwnedImage{};
    texImages_--;
    evicted_++;
}

// unused must be more than the frames the GPU may still be busy with.
void Renderer::make_room(uint32_t unused) {
    constexpr uint32_t kLowDescs = 1000, kGoodDescs = 1800;
    constexpr uint64_t kLowBytes = 96u << 20, kGoodBytes = 176u << 20;
    const auto descs = [&] { return kMaxImageDescs - nextDesc_ + uint32_t(freeDescs_.size()); };
    const bool must = unused < 120;  // a texture found no place, in the middle of a frame
    if (!must && descs() >= kLowDescs && freeBytes_ >= kLowBytes) return;
    nextRoomCheck_ = framesSinceReset_ + 30;
    std::vector<uint32_t> old;
    for (uint32_t id = kDescTexBase; id < nextDesc_; id++)
        if (owned_[id].size && framesSinceReset_ > owned_[id].used + unused) old.push_back(id);
    std::sort(old.begin(), old.end(), [&](uint32_t a, uint32_t b) { return owned_[a].used < owned_[b].used; });
    uint32_t gone = 0;
    for (const uint32_t id : old) {
        if (descs() >= kGoodDescs && freeBytes_ >= kGoodBytes && (!must || gone >= 200)) break;
        free_image(id);
        gone++;
    }
}

bool Renderer::new_image(uint64_t size, uint64_t align, uint32_t& id, uint32_t& offset) {
    for (int attempt = 0; attempt < 2; attempt++) {
        if (nextDesc_ < kMaxImageDescs || !freeDescs_.empty()) {
            for (size_t i = 0; i < freeRanges_.size(); i++) {
                FreeRange& r = freeRanges_[i];
                const uint64_t start = (r.offset + align - 1) / align * align, lost = start - r.offset;
                if (lost + size > r.size) continue;
                // What the alignment skips goes with the image.
                offset = uint32_t(start);
                if (freeDescs_.empty()) id = nextDesc_++;
                else id = freeDescs_.back(), freeDescs_.pop_back();
                const uint32_t taken = uint32_t(lost + size);
                owned_[id] = OwnedImage{0, r.offset, taken, framesSinceReset_};
                freeBytes_ -= taken;
                r.offset += taken, r.size -= taken;
                if (!r.size) freeRanges_.erase(freeRanges_.begin() + ptrdiff_t(i));
                texImages_++;
                return true;
            }
        }
        if (!attempt) make_room(kFrames + 4);
    }
    if (framesSinceReset_ > 1200) needTexReset_ = true;
    if (!warnedImages_) {
        warnedImages_ = true;
        log_printf("render: no room for a texture of %u KB (%u images, %u KB free)\n", unsigned(size >> 10), unsigned(texImages_), unsigned(freeBytes_ >> 10));
    }
    return false;
}

void Renderer::remember_texture(uint64_t uid, uint32_t desc) {
    texUidKey_[uid_slot(uid)] = uid;
    texUidDesc_[uid_slot(uid)] = desc;
}

// Descriptor of a texture that is loaded already, or 0 (the white image).
uint32_t Renderer::cached_texture(uint64_t uid) {
    const uint32_t slot = uid_slot(uid);
    if (texUidKey_[slot] == uid) {
        owned_[texUidDesc_[slot]].used = framesSinceReset_;
        return texUidDesc_[slot];
    }
    const auto it = texMap_.find(uid);
    if (it == texMap_.end()) return 0;
    remember_texture(uid, it->second.desc);
    owned_[it->second.desc].used = framesSinceReset_;
    return it->second.desc;
}

// deko3d 0.5.0 tile height bug: the layout shrinks the tile height for an
// image shorter than the auto-picked tile (the 112x8 window fill got two
// GOBs), but the copy engine and the image descriptor use the unshrunk
// height, which showed as alternating transparent columns. Give the shrunk
// tile as a custom tile size. Returns true when that was needed.
static bool fix_tile_height(DkImageLayoutMaker& maker, uint32_t rows) {
    const uint32_t gobs = (rows + rows / 2 + 7) / 8;
    const uint32_t tile = gobs >= 16 ? 4 : gobs >= 8 ? 3 : gobs >= 4 ? 2 : gobs >= 2 ? 1 : 0;
    uint32_t shrunk = tile;
    while (shrunk && (8u << (shrunk - 1)) >= rows) shrunk--;
    if (shrunk == tile) return false;
    maker.flags |= DkImageFlags_CustomTileSize;
    maker.tileSize = (DkTileSize)shrunk;
    return true;
}

// The snapshot as w * h RGBA8, with the movie filter.
void Renderer::write_texels(uint8_t* dst, const TexSnap* snap, int plane) {
    const size_t pixels = (size_t)snap->w * snap->h;
    if (snap->tiled_i8) {
        const uint8_t* texels = snap->rgba.data();
        const bool luma = plane == 0 && snap->rgba.size() >= pixels;
        if (luma && menu_state().film.load(std::memory_order_relaxed)) {
            texels = film_.luma(snap->uid, texels, snap->w, snap->h, snap->shared_from_this());
            if (film_.stats.pictures == 300) {
                log_printf("movie film: of 300 pictures %u rejoined, %u smoothed\n", film_.stats.woven,
                           film_.stats.smoothed);
                film_.stats = {};
            }
        }
        fepor::rt::decode_texture_to(dst, kGxI8, snap->w, snap->h, texels, snap->rgba.size(), nullptr, 0);
        return;
    }
    std::memcpy(dst, snap->rgba.data(), pixels * 4);
}

// Build the smaller levels with the 2D engine (box-filtered halving), each
// blit reading the level the previous command wrote.
void Renderer::upload_mipmaps(DkCmdBuf cb, const DkCopyBuf& src, const DkImageView& view, uint32_t w, uint32_t h,
                              uint32_t levels) {
    const auto level_view = [&](uint32_t level) {
        DkImageView v = view;
        v.mipLevelOffset = (uint8_t)level;
        v.mipLevelCount = 1;
        return v;
    };
    const DkImageView first = level_view(0);
    const DkImageRect rect{0, 0, 0, w, h, 1};
    dkCmdBufCopyBufferToImage(cb, &src, &first, &rect, 0);
    for (uint32_t level = 1; level < levels; level++) {
        const uint32_t halfW = w > 1 ? w / 2 : 1, halfH = h > 1 ? h / 2 : 1;
        dkCmdBufBarrier(cb, DkBarrier_Full, DkInvalidateFlags_Image);
        const DkImageView from = level_view(level - 1), to = level_view(level);
        const DkImageRect fromRect{0, 0, 0, w, h, 1}, toRect{0, 0, 0, halfW, halfH, 1};
        dkCmdBufBlitImage(cb, &from, &fromRect, &to, &toRect, DkBlitFlag_FilterLinear, 0);
        w = halfW;
        h = halfH;
    }
    dkCmdBufBarrier(cb, DkBarrier_Full, DkInvalidateFlags_Image);
    stats_.mipTextures++;
}

// Room for texels until the frame is drawn. The first frame of a level can bring more than the staging memory
// takes: it goes on in blocks of its own, freed with the frame.
bool Renderer::staging(Slot& s, size_t bytes, uint8_t*& to, DkGpuAddr& from) {
    const uint32_t at = (s.stagingUsed + 63u) & ~63u;
    if (at + bytes <= kStagingSize) {
        to = s.cpu + kStagingOff + at;
        from = s.gpu + kStagingOff + at;
        s.stagingUsed = uint32_t(at + bytes);
        return true;
    }
    if (!s.spill || s.spillUsed + bytes > s.spillSize) {
        const uint32_t size = std::max(4u << 20, uint32_t(bytes + 0xFFFu) & ~0xFFFu);
        s.spill = create_block(device_, size, DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached);
        s.spillUsed = 0, s.spillSize = s.spill ? size : 0;
        if (!s.spill) return false;
        s.largeUploads.push_back(s.spill);
    }
    to = (uint8_t*)dkMemBlockGetCpuAddr(s.spill) + s.spillUsed;
    from = dkMemBlockGetGpuAddr(s.spill) + s.spillUsed;
    s.spillUsed += uint32_t(bytes + 63u) & ~63u;
    return true;
}

// A clamped texture repeats its outermost texels as far as a wall goes. Halving mixes in what lies next to them,
// such as the glass of a window, which then shows as pale areas on the wall. Its smaller levels are made here
// instead, where the texels at a clamped edge only take from that edge. Whole levels: copies of single rows
// into a small level damage their neighbours.
bool Renderer::upload_clamped(Slot& s, const TexSnap& snap, const DkCopyBuf& full, const DkImageView& view, uint32_t levels,
                              bool clampS, bool clampT) {
    uint32_t w = snap.w, h = snap.h;
    size_t room = 0;
    for (uint32_t level = 1; level < levels; level++) room += (size_t(std::max(1u, w >> level)) * std::max(1u, h >> level) * 4 + 63) & ~size_t(63);
    uint8_t* smaller;
    DkGpuAddr smallerGpu;
    if (!staging(s, room, smaller, smallerGpu)) return false;
    std::vector<uint8_t>&from = levelFrom_, &to = levelTo_;
    from.assign(snap.rgba.data(), snap.rgba.data() + size_t(w) * h * 4);
    DkImageView one = view;
    one.mipLevelCount = 1;
    const DkImageRect all{0, 0, 0, w, h, 1};
    dkCmdBufCopyBufferToImage(s.cb, &full, &one, &all, 0);
    for (uint32_t level = 1; level < levels; level++) {
        const uint32_t nw = std::max(1u, w / 2), nh = std::max(1u, h / 2);
        to.resize(size_t(nw) * nh * 4);
        const auto pair = [](uint32_t i, uint32_t count, uint32_t before, bool clamp, uint32_t& a, uint32_t& b) {
            a = std::min(2 * i, before - 1), b = std::min(2 * i + 1, before - 1);
            if (clamp && i == 0) b = a;
            else if (clamp && i + 1 == count) a = b;
        };
        for (uint32_t y = 0; y < nh; y++) {
            uint32_t y0, y1;
            pair(y, nh, h, clampT, y0, y1);
            const uint8_t *upper = &from[size_t(y0) * w * 4], *lower = &from[size_t(y1) * w * 4];
            uint8_t* out = &to[size_t(y) * nw * 4];
            for (uint32_t x = 0; x < nw; x++, out += 4) {
                uint32_t x0, x1;
                pair(x, nw, w, clampS, x0, x1);
                for (int c = 0; c < 4; c++) out[c] = uint8_t((upper[x0 * 4 + c] + upper[x1 * 4 + c] + lower[x0 * 4 + c] + lower[x1 * 4 + c] + 2) / 4);
            }
        }
        std::memcpy(smaller, to.data(), to.size());
        const DkCopyBuf src{smallerGpu, 0, 0};
        const size_t step = (to.size() + 63) & ~size_t(63);
        smaller += step, smallerGpu += step;
        const DkImageRect rect{0, 0, 0, nw, nh, 1};
        one.mipLevelOffset = uint8_t(level);
        dkCmdBufCopyBufferToImage(s.cb, &src, &one, &rect, 0);
        from.swap(to);
        w = nw, h = nh;
    }
    stats_.mipTextures++;
    return true;
}

constexpr uint32_t kReplacedPerFrame = 8u << 20;  // leaves half of the staging memory to the game's own textures

// The replacement of a texture, or 0 when the original has to do for now.
uint32_t Renderer::upload_replacement(const TexSnap& snap) {
    const std::shared_ptr<const PackImage> image = texture_pack().image(snap.replacement);
    if (!image) {
        if (!texture_pack().failed(snap.replacement)) waiting_.push_back({snap.uid, snap.replacement});
        return 0;
    }
    if (replacedInFrame_ && replacedInFrame_ + image->bytes > kReplacedPerFrame) {
        waiting_.push_back({snap.uid, snap.replacement});
        moreWaiting_ = true;
        return 0;
    }
    const uint32_t id = upload_picture(*image);
    if (!id) return 0;
    texture_pack().shown(snap.replacement);
    const PackImage::Level& base = image->levels[0];
    if (menu_state().loaded++ < 4)
        log_printf("textures: %ux%u shown as %ux%u, %u levels\n", snap.w, snap.h, base.width, base.height,
                   unsigned(image->levels.size()));
    return id;
}

uint32_t Renderer::upload_picture(const PackImage& picture) {
    const PackImage* image = &picture;
    uint32_t levels = uint32_t(image->levels.size());
    uint32_t bytes = 0;
    for (const PackImage::Level& level : image->levels) bytes += (uint32_t(level.bytes) + 63u) & ~63u;

    const PackImage::Level& base = image->levels[0];
    DkImageLayoutMaker maker;
    dkImageLayoutMakerDefaults(&maker, device_);
    switch (image->format) {
        case PackImage::Format::Rgba8: maker.format = DkImageFormat_RGBA8_Unorm; break;
        case PackImage::Format::Bc1: maker.format = DkImageFormat_RGBA_BC1; break;
        case PackImage::Format::Bc2: maker.format = DkImageFormat_RGBA_BC2; break;
        case PackImage::Format::Bc3: maker.format = DkImageFormat_RGBA_BC3; break;
        case PackImage::Format::Bc7: maker.format = DkImageFormat_RGBA_BC7_Unorm; break;
    }
    maker.dimensions[0] = base.width;
    maker.dimensions[1] = base.height;
    maker.dimensions[2] = 1;
    const uint32_t block = image->block_height();
    if (fix_tile_height(maker, (base.height + block - 1) / block)) levels = 1;
    maker.mipLevels = levels;
    DkImageLayout layout;
    dkImageLayoutInitialize(&layout, &maker);
    const uint64_t size = dkImageLayoutGetSize(&layout), align = dkImageLayoutGetAlignment(&layout);
    if (replacedBytes_ + size > replacedLimit_) {
        // Drop those of earlier scenes, but not again and again when one scene is too much.
        if (framesSinceReset_ > 1200 && size <= replacedLimit_) needTexReset_ = true;
        return 0;
    }

    Slot& s = slots_[curSlot_];
    uint8_t* to;
    DkGpuAddr from;
    const uint32_t staging = (s.stagingUsed + 63u) & ~63u;
    if (staging + bytes <= kStagingSize && bytes <= kReplacedPerFrame) {
        to = s.cpu + kStagingOff + staging;
        from = s.gpu + kStagingOff + staging;
        s.stagingUsed = staging + bytes;
    } else {
        DkMemBlock large = create_block(device_, (bytes + 0xFFFu) & ~0xFFFu, DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached);
        if (!large) return 0;
        s.largeUploads.push_back(large);
        to = (uint8_t*)dkMemBlockGetCpuAddr(large);
        from = dkMemBlockGetGpuAddr(large);
    }
    const uint64_t uploadStart = fepor::rt::profile_ns();
    uint32_t id, offset;
    if (!new_image(size, align, id, offset)) return 0;
    DkImage target;
    dkImageInitialize(&target, &layout, imgPool_.mem, offset);
    replacedBytes_ += owned_[id].size;
    replacedInFrame_ += bytes;
    DkImageView view;
    dkImageViewDefaults(&view, &target);
    DkImageDescriptor desc;
    dkImageDescriptorInitialize(&desc, &view, false, false);
    dkCmdBufPushData(s.cb, miscGpu_ + kMiscImageSet + id * kDescSize, &desc, kDescSize);
    descDirty_ = true;
    uint32_t at = 0;
    for (uint32_t i = 0; i < levels; i++) {
        const PackImage::Level& level = image->levels[i];
        std::memcpy(to + at, image->data.get() + level.offset, level.bytes);
        DkImageView one = view;
        one.mipLevelOffset = uint8_t(i);
        one.mipLevelCount = 1;
        const DkCopyBuf source{from + at, 0, 0};
        const DkImageRect rect{0, 0, 0, level.width, level.height, 1};
        dkCmdBufCopyBufferToImage(s.cb, &source, &one, &rect, 0);
        at += (uint32_t(level.bytes) + 63u) & ~63u;
    }
    texBarrier_ = true;
    chunkDraws_ += levels * kUploadDraws;
    stats_.texUploadNs += fepor::rt::profile_ns() - uploadStart;
    stats_.texUploadBytes += bytes;
    stats_.newTextures++;
    descLevels_[id] = uint8_t(std::min(levels, 15u) | kReplaced);
    return id;
}

// Forget the originals whose replacement has arrived: their next draw takes it.
void Renderer::show_replacements() {
    const uint32_t changes = texture_pack().changes();
    if (changes == replacementsSeen_ && !moreWaiting_) return;
    replacementsSeen_ = changes;
    moreWaiting_ = false;
    size_t bytes = 0, kept = 0;
    for (const Waiting& w : waiting_) {
        std::shared_ptr<const PackImage> image;
        if (bytes < (8u << 20)) image = texture_pack().image(w.replacement);
        else moreWaiting_ = true;
        if (image) {
            bytes += image->bytes;
            texMap_.erase(w.uid);
            if (texUidKey_[uid_slot(w.uid)] == w.uid) texUidKey_[uid_slot(w.uid)] = 0;
        } else if (!texture_pack().failed(w.replacement)) {
            waiting_[kept++] = w;
        }
    }
    waiting_.resize(kept);
    texRun_.serial = 0;
}

// Image descriptor of a texture, uploading it when it is new. plane: 0 to 2
// for the pictures of a movie, else -1.
uint32_t Renderer::gpu_texture(const TexSnap* snap, int plane, uint32_t levels, bool clampS, bool clampT) {
    if (!snap || snap->w == 0 || snap->h == 0) return kDescWhite;
    if (snap->w == 1 && snap->h == 1) return kDescWhite;
    const uint8_t sides = uint8_t(clampS | clampT << 1);
    uint8_t keep = sides;
    if (const uint32_t desc = cached_texture(snap->uid)) {
        // One wall may repeat a picture that another one clamps: that one needs the edges kept (upload_clamped).
        const uint8_t have = descEdges_[desc];
        if (!(sides & ~have) || (descLevels_[desc] & kReplaced) || descLevels_[desc] < 2) {
            stats_.texHits++;
            return desc;
        }
        keep = sides | have;
        texMap_.erase(snap->uid);
    }
    if (plane < 0 && snap->buttons && !(textureMode_ && snap->replacement >= 0)) {
        const std::shared_ptr<const PackImage> image = button_pictures().image(snap->rgba.data());
        if (const uint32_t desc = image ? upload_picture(*image) : 0) {
            texMap_.emplace(snap->uid, GpuTex{desc, snap->shared_from_this()});
            owned_[desc].uid = snap->uid;
            remember_texture(snap->uid, desc);
            return desc;
        }
    }
    if (textureMode_ && plane < 0 && snap->replacement >= 0) {
        if (const uint32_t desc = upload_replacement(*snap)) {
            texMap_.emplace(snap->uid, GpuTex{desc, snap->shared_from_this()});
            owned_[desc].uid = snap->uid;
            remember_texture(snap->uid, desc);
            return desc;
        }
    }
    Slot& s = slots_[curSlot_];
    // A second draw in this slot must not overwrite an earlier draw's picture.
    MoviePlane* stream = plane >= 0 && !(planeMask_ & (1u << plane)) ? &planes_[curSlot_][plane] : nullptr;
    // The movies come in two sizes; an image only takes a picture of its own.
    const bool reuse = stream && stream->id != 0 && stream->w == snap->w && stream->h == snap->h;
    const size_t bytes = (size_t)snap->w * snap->h * 4u;
    uint8_t* to;
    DkGpuAddr from;
    if (!staging(s, bytes, to, from)) {
        if (!warnedStaging_) {
            warnedStaging_ = true;
            log_printf("render: texture staging full in one frame (%u bytes); new textures skipped\n", (unsigned)bytes);
        }
        return kDescWhite;
    }

    DkImageLayoutMaker maker;
    dkImageLayoutMakerDefaults(&maker, device_);
    maker.format = DkImageFormat_RGBA8_Unorm;
    maker.dimensions[0] = snap->w;
    maker.dimensions[1] = snap->h;
    maker.dimensions[2] = 1;
    if (fix_tile_height(maker, snap->h) || stream || snap->tiled_i8 || !menu_state().mips.load()) levels = 1;
    if (levels > 1) {
        maker.mipLevels = levels;
        maker.flags |= DkImageFlags_Usage2DEngine;
    }
    DkImageLayout layout;
    dkImageLayoutInitialize(&layout, &maker);
    const uint32_t size = (uint32_t)dkImageLayoutGetSize(&layout);
    const uint32_t align = dkImageLayoutGetAlignment(&layout);
    uint32_t id = 0, offset = 0;
    if (reuse) {
        id = stream->id, offset = stream->off;
        owned_[id].used = framesSinceReset_;
    } else if (!new_image(size, align, id, offset)) return kDescWhite;

    const uint64_t uploadStart = fepor::rt::profile_ns();
    DkImage image;
    dkImageInitialize(&image, &layout, imgPool_.mem, offset);
    DkImageView view;
    dkImageViewDefaults(&view, &image);
    DkImageDescriptor desc;
    dkImageDescriptorInitialize(&desc, &view, false, false);
    dkCmdBufPushData(s.cb, miscGpu_ + kMiscImageSet + id * kDescSize, &desc, kDescSize);
    descDirty_ = true;

    write_texels(to, snap, plane);
    const DkCopyBuf src{from, 0, 0};
    if (levels > 1) {
        if (!keep || !upload_clamped(s, *snap, src, view, levels, keep & 1, keep & 2))
            upload_mipmaps(s.cb, src, view, snap->w, snap->h, levels);
    } else {
        const DkImageRect rect{0, 0, 0, snap->w, snap->h, 1};
        dkCmdBufCopyBufferToImage(s.cb, &src, &view, &rect, 0);
    }
    texBarrier_ = true;
    chunkDraws_ += levels * kUploadDraws;
    stats_.texUploadNs += fepor::rt::profile_ns() - uploadStart;
    stats_.texUploadBytes += bytes;
    stats_.newTextures++;
    if (stream) {
        // Never in the caches: the image changes with the next picture.
        planeMask_ |= 1u << plane;
        *stream = MoviePlane{offset, id, snap->w, snap->h};
        return id;
    }
    texMap_.emplace(snap->uid, GpuTex{id, snap->shared_from_this()});
    owned_[id].uid = snap->uid;
    descLevels_[id] = (uint8_t)levels;
    descEdges_[id] = keep;  // also when there was no room for it: no second attempt
    remember_texture(snap->uid, id);
    return id;
}

}  // namespace fepor_nx
