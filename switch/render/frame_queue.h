// SPDX-License-Identifier: GPL-2.0-or-later
// Portable hand-off between the guest thread (GX sink) and the Switch renderer
// thread. No deko3d code here: the sink decodes textures into immutable
// snapshots on the guest thread (the game may rewrite texture RAM right after a
// draw) and the renderer turns the items into GPU work and presents them.
#pragma once

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <new>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

#include "fepor/rt.h"

namespace fepor::rt {

constexpr int kEfbW = 640;
constexpr int kEfbH = 528;

// Allocator for decoded texture pixels: resize() leaves the bytes uninitialised
// instead of zero-filling them, because decode_texture_to() overwrites every
// pixel. A 608x448 frame (1.6 MB) skipped a full zero-fill write per plane set.
template <class T>
struct NoInitAlloc {
    using value_type = T;
    NoInitAlloc() = default;
    template <class U>
    constexpr NoInitAlloc(const NoInitAlloc<U>&) noexcept {}
    T* allocate(size_t n) { return static_cast<T*>(::operator new(n * sizeof(T))); }
    void deallocate(T* p, size_t) noexcept { ::operator delete(p); }
    template <class U>
    struct rebind {
        using other = NoInitAlloc<U>;
    };
    using is_always_equal = std::true_type;
    template <class U>
    void construct(U* p) noexcept {
        ::new ((void*)p) U;  // default-initialise: no zero fill for trivial types
    }
    template <class U, class... Args>
    void construct(U* p, Args&&... args) {
        ::new ((void*)p) U(std::forward<Args>(args)...);
    }
    template <class U>
    void destroy(U* p) noexcept {
        p->~U();
    }
    bool operator==(const NoInitAlloc&) const noexcept { return true; }
    bool operator!=(const NoInitAlloc&) const noexcept { return false; }
};

// The player's texture for one in the game's memory, or -1 (texture_pack.cpp).
int find_replacement(uint8_t format, uint32_t width, uint32_t height, const uint8_t* data, size_t size,
                     const std::vector<uint8_t>* palette) noexcept;

// The font with the pictures of the GameCube buttons (button_pictures.cpp).
bool is_button_font(uint8_t format, uint32_t width, uint32_t height, const uint8_t* data, size_t size) noexcept;

// Immutable RGBA8 snapshot, or a compact tiled I8 movie plane.
struct TexSnap : std::enable_shared_from_this<TexSnap> {
    uint32_t w = 0, h = 0;
    bool tiled_i8 = false;
    std::vector<uint8_t, NoInitAlloc<uint8_t>> rgba;  // Tiled source bytes when tiled_i8 is set.
    // Unique id (never reused, also across TexSnap objects): the GPU texture
    // cache is keyed by it, so a freed snapshot's address cannot alias a new one.
    uint64_t uid = 0;
    int replacement = -1;  // in the texture_pack()
    bool buttons = false;  // is_button_font()
    TexSnap() {
        static std::atomic<uint64_t> next{1};
        uid = next.fetch_add(1, std::memory_order_relaxed);
    }
};

// The renderer keeps the pictures the game copies from the EFB in this many images. The first ones have the
// size of the EFB, the rest are for small copies: a crowd is 40 pictures of about 114x78, made in one frame.
constexpr int64_t kFullCopies = 32, kKeptCopies = 128;
constexpr uint32_t kSmallCopyW = 160, kSmallCopyH = 128;  // of the game's pixels

enum class EventKind : uint8_t { Draw, Copy, Clear, Present, Finish };

// What an event points to belongs to its EventGroup or to the sink. It stays until the group is recycled.
struct Event {
    EventKind kind = EventKind::Finish;

    // Draw
    GxPrim prim = GxPrim::Triangles;
    uint32_t used_tex = 0;  // bit m: texture map m is sampled by a TEV stage
    const MapMesh* map = nullptr;     // vertices the GPU transforms,
    const MapSetup* setup = nullptr;  // and with what
    const GxRenderState* state = nullptr;  // one per state change
    std::vector<GxVertex> verts;
    const TexSnap* snap[8] = {};
    int32_t efb_tex[8] = {-1, -1, -1, -1, -1, -1, -1, -1};  // >= 0: EFB copy id to sample

    // Copy (EFB -> texture). id is also used by later Draw items.
    int64_t copy_id = 0;
    bool wide = true;           // Present: the game lays its pictures out for 16:9
    bool omit_swap = false;  // still execute all rendering and copy commands
    // Copy, Clear and Present rectangle
    uint32_t x = 0, y = 0, w = 0, h = 0;
    uint8_t format = 0;       // Copy: GX copy format
    uint32_t pe_control = 0;  // Copy: BP 0x43 (EFB pixel format in bits 0-2)
    // Clear
    // The part x, y, w, h of the EFB; w = 0: all of it
    bool clear_color = false, clear_depth = false;
    uint8_t rgba[4] = {0, 0, 0, 0};
    uint32_t z = 0;
};

// Events on their way to the renderer and back. The renderer reads them where the GX worker wrote them. Only the
// worker touches the owners: when both threads counted references, every draw moved half a dozen
// cache lines from one core to the other and back, a tenth of the time of both.
struct EventGroup {
    static constexpr size_t kSize = 64;
    Event events[kSize];
    size_t count = 0;
    bool present = false;  // the last event is one

    std::shared_ptr<const MapMesh> maps[kSize];
    std::shared_ptr<const MapSetup> setups[kSize];
    std::shared_ptr<const GxRenderState> states[kSize];
    size_t mapCount = 0, setupCount = 0, stateCount = 0;
    std::vector<std::shared_ptr<const void>> retired;  // no longer needed by the sink, but by events up to here
    void release();
};

// One queue per run. The GX worker pushes; the renderer (one thread) takes groups and gives them back in order.
class FrameQueue {
public:
    // Add an event and show it to the renderer, blocking while too many are pending.
    void push(Event&& ev);
    // GX worker: draws go to the renderer in groups. A lock for every single one made
    // the two threads wait for each other whenever the renderer kept pace, and each
    // of these waits is a system call: scenes with 1800 draws took three times as long.
    Event& next_draw() {
        if (!open_) open_group();
        EventGroup& group = *open_;
        // The renderer had these last: ask for the slot after the next one.
        if (group.count + 2 < EventGroup::kSize) {
            const char* const later = reinterpret_cast<const char*>(&group.events[group.count + 2]);
            for (size_t i = 0; i < sizeof(Event); i += 64) __builtin_prefetch(later + i, 1);
        }
        Event& ev = group.events[group.count];
        if (ev.kind != EventKind::Draw) ev = Event{};
        return ev;
    }
    // The owners of what next_draw() is given.
    void own(std::shared_ptr<const MapMesh>&& map, std::shared_ptr<const MapSetup>&& setup, const std::shared_ptr<const GxRenderState>& state) {
        EventGroup& g = *open_;
        if (map) g.maps[g.mapCount++] = std::move(map);
        if (setup && (!g.setupCount || g.setups[g.setupCount - 1] != setup)) g.setups[g.setupCount++] = std::move(setup);
        if (!g.stateCount || g.states[g.stateCount - 1] != state) g.states[g.stateCount++] = state;
    }
    // Keep this until the renderer is done with all events so far, and the open group.
    void retire(std::shared_ptr<const void> what) {
        if (!open_) open_group();
        open_->retired.push_back(std::move(what));
    }
    // Add next_draw(), with its decoded vertices, to the group; `verts` receives a
    // used buffer (empty) for the next decode.
    void push_draw(std::vector<GxVertex>& verts);
    // Hand over what has been collected. push() does this too.
    void flush();
    // Renderer thread: append the next groups, up to two. False when there is none.
    bool take(std::vector<EventGroup*>& out);
    // Renderer thread: done with these.
    void recycle(std::vector<EventGroup*>& groups);
    // Renderer thread: wait until an event is pending or `timeout_ms` passes (for input polling).
    void wait(int timeout_ms);
    // Stop all producers and wake the renderer.
    void stop();
    bool stopped() const { return stopped_.load(std::memory_order_acquire); }
    void miss_copy() { late_copies_++; }  // the decoder made one after the stop
    // Copies that nobody had taken when the queue stopped. For the test, after the decoder has ended.
    uint64_t late_copies() const {
        uint64_t n = late_copies_;
        const auto count = [&](const EventGroup& g) {
            for (size_t i = 0; i < g.count; i++) n += g.events[i].kind == EventKind::Copy;
        };
        if (open_) count(*open_);
        for (const EventGroup* group : ready_) count(*group);
        return n;
    }
    size_t pending() const;
    // Draws of an unfinished group; only when the producer stands still (the PC test).
    size_t collected() const { return open_ ? open_->count : 0; }
    // Bumped when the renderer recreates EFB copies (resolution change). The
    // sink then drops its EFB-copy cache so old copy ids are not sampled.
    uint32_t efb_epoch() const { return efb_epoch_.load(std::memory_order_acquire); }
    void bump_efb_epoch() { efb_epoch_.fetch_add(1, std::memory_order_release); }

private:
    void open_group();
    void publish(bool present);

    // The GX worker's own.
    EventGroup* open_ = nullptr;
    std::vector<EventGroup*> free_, back_;  // the last one used first: it is still in the cache
    std::vector<std::unique_ptr<EventGroup>> all_;

    alignas(64) mutable std::mutex mu_;  // guards what follows
    std::deque<EventGroup*> ready_;
    std::vector<EventGroup*> returned_;
    size_t queued_ = 0;   // events in ready_
    size_t pending_ = 0;  // and those the renderer has
    size_t queued_presents_ = 0;
    unsigned consecutive_omitted_ = 0;
    bool sleeping_ = false;  // the renderer
    bool full_ = false;      // the GX worker waits for space
    std::condition_variable cv_;
    std::condition_variable space_cv_;
    // More than two battle frames of ~1600 draws. While the renderer waits for a
    // display image (up to one vsync) the GX worker keeps filling the queue; if it
    // got full, the game would stall at its draw sync.
    static constexpr size_t kMaxPending = 4096;
    uint64_t late_copies_ = 0;
    std::atomic<bool> stopped_{false};
    std::atomic<uint32_t> efb_epoch_{0};
};

// The GX sink for the Switch renderer: converts draws and EFB copies to events
// (texture decode + snapshot cache, EFB-copy lookup and RAM fingerprint checks,
// same rules as the software renderer in render.cpp). Lives as long as the
// process: the renderer stops consuming at exit, the sink then drops events.
std::unique_ptr<GxSink> make_frame_sink(std::shared_ptr<FrameQueue> queue);

// Guest thread: total time (ns) spent blocked in FrameQueue::push since the last call.
uint64_t frame_queue_wait_ns_and_reset();
// Guest thread: EFB copies dropped because the RAM at the copy destination
// changed after the copy; the renderer reads and resets the count.
uint64_t frame_queue_copy_fp_misses_and_reset();
// Bytes of textures not looked at again, bytes looked at, textures that changed unannounced.
void frame_queue_hash_stats_and_reset(uint64_t (&out)[3]);

}  // namespace fepor::rt
