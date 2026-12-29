// SPDX-License-Identifier: GPL-2.0-or-later
// The meshes the game draws again and again: written once, when they have been around for some pictures, and then left where they are, whatever else is drawn around
// them. Before, a mesh was only found again when it was drawn at the same place of the next picture, so everything was
// written anew as soon as the camera turned.
#pragma once

#include <cstdint>
#include <cstring>
#include <vector>

#include "mesh_info.h"

namespace fepor_nx {

struct StoredMesh {
    uint64_t id = 0;      // fepor::rt::MapMesh::id
    uint32_t offset = 0;  // in the store
    uint32_t count = 0;   // vertices there
    fepor::rt::GxPrim prim = fepor::rt::GxPrim::Triangles;
    bool measured = false;  // `info` is known
    bool indexed = false;   // indices follow the vertices
    MeshInfo info;
};

// Finds meshes and gives out places. The memory itself belongs to the renderer.
class MeshStore {
public:
    static constexpr uint32_t kSize = 16u << 20;
    static constexpr uint32_t kUnit = 48;  // a multiple of both vertex sizes, so that meshes can share a base

    MeshStore() : table_(kPlaces), waiting_(kWaiting) { meshes_.reserve(kMost); }

    void next_frame() { ++frame_; }
    StoredMesh* find(uint64_t id) {
        for (uint32_t at = first_place(id); table_[at]; at = (at + 1) & (kPlaces - 1))
            if (meshes_[table_[at] - 1].id == id) return &meshes_[table_[at] - 1];
        return nullptr;
    }
    // Whether to keep this one, which find() does not know. Moving characters have new meshes every picture or two:
    // only what stays longer is worth it. Of two in the same place the other waits for its turn.
    bool lasts(uint64_t id) {
        Waiting& w = waiting_[first_place(id) & (kWaiting - 1)];
        if (w.id != id) {
            if (w.id && frame_ - w.last <= 1) return false;
            w = {id, frame_, frame_};
            return false;
        }
        w.last = frame_;
        if (frame_ - w.since < 8) return false;
        w.id = 0;
        return true;
    }
    // After lasts(). Null when there are too many.
    StoredMesh* add(uint64_t id) {
        if (meshes_.size() == kMost) return nullptr;
        uint32_t at = first_place(id);
        while (table_[at]) at = (at + 1) & (kPlaces - 1);
        meshes_.emplace_back().id = id;
        table_[at] = uint32_t(meshes_.size());
        return &meshes_.back();
    }
    // False when it is full.
    bool place(uint32_t bytes, uint32_t& offset) {
        const uint32_t whole = (bytes + kUnit - 1) / kUnit * kUnit;
        if (whole > kSize - used_) return false;
        offset = used_;
        used_ += whole;
        return true;
    }
    // What has been written since the last time. The next mesh starts in a cache line of its own: the GPU may have
    // read the rest of the last one.
    bool written(uint32_t& from, uint32_t& bytes) {
        if (used_ == flushed_) return false;
        from = flushed_, bytes = used_ - flushed_;
        constexpr uint32_t kApart = 768;  // a multiple of kUnit and of 256
        used_ = used_ / kApart * kApart + (used_ % kApart ? kApart : 0);
        if (used_ > kSize) used_ = kSize;
        flushed_ = used_;
        return true;
    }
    bool nearly_full() const { return used_ > kSize - (2u << 20) || meshes_.size() > kMost - 4096; }
    // Forget everything. Nothing may still read it.
    void clear() {
        std::memset(table_.data(), 0, table_.size() * sizeof table_[0]);
        meshes_.clear();
        used_ = flushed_ = 0;
    }
    uint32_t used() const { return used_; }
    size_t meshes() const { return meshes_.size(); }

private:
    static constexpr uint32_t kPlaces = 65536, kMost = 32768, kWaiting = 8192;
    static uint32_t first_place(uint64_t id) { return uint32_t(id * 0x9E3779B97F4A7C15ull >> 40) & (kPlaces - 1); }
    struct Waiting {
        uint64_t id = 0;
        uint32_t since = 0, last = 0;
    };
    uint32_t frame_ = 0;
    std::vector<uint32_t> table_;  // place in meshes_ + 1
    std::vector<Waiting> waiting_;
    std::vector<StoredMesh> meshes_;
    uint32_t used_ = 0, flushed_ = 0;
};

}  // namespace fepor_nx
