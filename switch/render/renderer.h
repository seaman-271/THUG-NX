// SPDX-License-Identifier: GPL-2.0-or-later
// The deko3d renderer's class. Its parts:
//   render_dk.cpp        main loop, frame slots, submitting commands
//   render_setup.cpp     device, memory, images, swapchain
//   render_shaders.cpp   loading shaders and choosing one for a draw
//   render_textures.cpp  uploading game textures
//   render_draw.cpp      one GX draw
//   render_sprites.cpp   2D draws: sharp pixels, and the 16:9 layout of the UI
//   render_present.cpp   EFB copies, showing a frame, overlays
//   render_effects.cpp   SMAA
//   render_stats.cpp     GPU timing and the log lines every two seconds
#pragma once

#include <switch.h>
#include <deko3d.h>

#include <atomic>
#include <cstring>
#include <cstdint>
#include <memory>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "fepor/rt.h"
#include "frame_queue.h"
#include "glow_run.h"
#include "image_pool.h"
#include "menu.h"
#include "mesh_info.h"
#include "mesh_store.h"
#include "movie_film.h"
#include "sprite_layout.h"
#include "swap_drain.h"
#include "tev_spec.h"
#include "texture_pack.h"

namespace fepor_nx {

using fepor::rt::Event;
using fepor::rt::EventGroup;
using fepor::rt::EventKind;
using fepor::rt::FrameQueue;
using fepor::rt::GxPrim;
using fepor::rt::GxRenderState;
using fepor::rt::GxTevStage;
using fepor::rt::GxTextureDesc;
using fepor::rt::GxVertex;
using fepor::rt::TexSnap;

// One more than usual: the spare image absorbs a slow frame. With three, every
// present waited for the display even when finished frames were queued up.
constexpr uint32_t kSwapImages = 4;

// ---- Frame slots: a command list and the memory its commands read
constexpr uint32_t kFrames = 2;
constexpr uint32_t kCmdMemSize = 4u << 20;
// Regions of a slot's data memory.
constexpr uint32_t kUboOff = 0;
constexpr uint32_t kUboSize = 6u << 20;  // 2048 bytes per draw (vertex 256 + state 1792)
constexpr uint32_t kVtxOff = kUboOff + kUboSize;
constexpr uint32_t kVtxSize = 8u << 20;
constexpr uint32_t kStagingOff = kVtxOff + kVtxSize;
constexpr uint32_t kStagingSize = 16u << 20;  // a battle loads several 4 MB textures in one frame
constexpr uint32_t kMapOff = kStagingOff + kStagingSize;
constexpr uint32_t kMapSize = 4u << 20;
constexpr uint32_t kDataSize = kMapOff + kMapSize;
// GPU timestamp reports of a slot, 16 bytes each (value, timestamp). They have a
// block of their own without CPU cache: deko3d cannot invalidate that.
constexpr uint32_t kTimerSlotBytes = 4096u;
constexpr uint32_t kTimerMemSize = kFrames * kTimerSlotBytes;
constexpr uint32_t kTimerChunks = 16;      // first report of the chunk boundaries
constexpr uint32_t kMaxChunkStamps = 120;  // pairs of reports

constexpr uint32_t kImgMemSize = 512u << 20;  // decoded game textures
constexpr uint32_t kMiscSize = 1u << 20;
constexpr uint32_t kCodeMemSize = 24u << 20;  // every shader twice: without and with fog

// ---- Image and sampler descriptors, in the misc block
constexpr uint32_t kMaxImageDescs = 4096;
constexpr uint32_t kSamplersPerMipMode = 18;  // wrap and filter combinations
constexpr uint32_t kAnisotropyModes = 5;  // 1, 2, 4, 8 and 16 samples, for textures with mip levels
constexpr uint32_t kNumSamplers = (1 + 2 * kAnisotropyModes) * kSamplersPerMipMode;
using fepor::rt::kFullCopies;
using fepor::rt::kKeptCopies;
using fepor::rt::kSmallCopyH;
using fepor::rt::kSmallCopyW;
constexpr uint32_t kCopySlots = uint32_t(kKeptCopies);
constexpr uint32_t kDescWhite = 0;
constexpr uint32_t kDescEfb = 1;
constexpr uint32_t kDescCopyBase = 2;
constexpr uint32_t kDescOverlay = kDescCopyBase + kCopySlots;
constexpr uint32_t kDescEffects = kDescOverlay + 1;
constexpr uint32_t kEffectImages = 5;
constexpr uint32_t kDescTexBase = kDescEffects + kEffectImages;
constexpr uint32_t kMiscImageSet = 0;          // 4096 * 32 bytes
constexpr uint32_t kMiscSamplerSet = 0x20000;  // 256 * 32 bytes
constexpr uint32_t kMiscWhite = 0x21c00;       // 4 bytes of white pixels
constexpr uint32_t kDescSize = sizeof(DkImageDescriptor);
static_assert(kMiscSamplerSet + kNumSamplers * kDescSize <= kMiscWhite, "samplers fit their block");
static_assert(sizeof(DkImageDescriptor) == 32 && sizeof(DkSamplerDescriptor) == 32, "descriptor size");

// ---- Uniform blocks. The layouts match the shaders (std140).
// fepor.frag
struct FeporStateBlock {
    float regs[4][4];
    float konst[4][4];
    int32_t meta[4];
    int32_t aref[4];
    int32_t cenv[16][4];
    int32_t aenv[16][4];
    int32_t stg[16][4];
    int32_t swaps[4][4];
    float texscale[8][4];
    float kcol[16][4];    // stage n: resolved KONST colour argument
    float kalpha[16][4];  // stage n: resolved KONST alpha argument (.x)
    float canvas[4];      // .xy = 1 / copy canvas size in pixels
};
static_assert(sizeof(FeporStateBlock) == 1648, "fepor.frag uniform block size");
static_assert(offsetof(FeporStateBlock, meta) == 128 && offsetof(FeporStateBlock, texscale) == 992 &&
                  offsetof(FeporStateBlock, canvas) == 1632,
              "fepor.frag uniform block offsets");

// The shaders for one exact TEV formula (direct_*.frag, affine*.frag) read only this.
struct DirectBlock {
    float scale[5][4];
    float factors[4];
};
static_assert(sizeof(DirectBlock) == 96);

struct VertUbo {
    float viewport[4];
    float efb[4];   // .x = half width of the guest EFB in guest pixels
    float pick[4];  // .x = texture coordinate set for the 1-stage shader
    // GxFog for the vertex shader: A, B, C, 1 if orthographic; colour and
    // curve; centre column and sqrt of the range adjustment. All 0: no fog.
    float fogA[4], fogColor[4], fogRange[4];
};
// The same three fog vectors for the fragment shader (binding 1).
struct FogUbo {
    float a[4], color[4], range[4];
};
// map.vert, rigid5.vert
struct MapUbo {
    VertUbo common;
    fepor::rt::MapUniform u;
};
static_assert(sizeof(MapUbo) == 912);

// The GX state the fragment block is built from, in compact form. Only the
// stages in use are stored, so a one-stage draw compares 30 words and not 90.
struct StateKey {
    uint32_t w[91];
    bool same_prefix(const StateKey& other, uint32_t words) const {
        return std::memcmp(w, other.w, words * sizeof(uint32_t)) == 0;
    }
};

// Fragment shaders by TEV formula (see tev_spec.h).
enum ShaderKind : uint32_t {
    kGeneric = 0,
    kOneStage = 1,
    kFast = 2,    // one stage with a common formula
    kShadow = 3,  // the two-stage outline made from an EFB copy
    kTev5 = 4,    // the formulas of models and scenery, by number of stages
    kTev4 = 5,
    kTev3 = 6,
    kTev2 = 7,
    kTev3b = 8,  // only has a direct shader
    kIndirect = 9,  // any formula with indirect textures (GxIndirect)
    kShaderKinds = 10,
};

// Everything about a draw that depends only on the render state.
struct DrawTraits {
    StateKey key{};
    uint32_t keyWords = 0, serial = 0;
    uint32_t stages = 0;    // TEV stages
    uint32_t nuv = 0;       // texture coordinate sets
    uint32_t usedMaps = 0;  // bit m: a stage samples texture map m
    uint32_t fastMode = 0;  // formula of a kFast draw
    uint32_t tevKind = 0;   // ShaderKind of a multi-stage formula, or 0
    uint32_t shaderKind = 0;
    uint32_t specEfb = ~0u;  // EFB copy maps that `spec` was chosen for
    DkShader const* spec = nullptr;
    bool shadow = false, valid = false;
};

// One GX draw on its way through on_draw(), and its 2D quads (draw_call.h).
struct DrawCall;
struct SpriteBatch;

// Sampler descriptor id. The wrap modes are GX numbers; mip: 0 none, 1 nearest level, 2 linear;
// anisotropy: 0 to 4, only with mip.
uint32_t sampler_id(uint8_t wrapS, uint8_t wrapT, bool linear, uint32_t mip = 0, uint32_t anisotropy = 0);

class Renderer {
public:
    explicit Renderer(std::shared_ptr<FrameQueue> queue) : queue_(std::move(queue)) {}
    ~Renderer() { destroy(); }

    bool create();
    void destroy();
    bool resize();
    static bool docked() { return appletGetOperationMode() == AppletOperationMode_Console; }
    // 2: 1080p, 1: 720p. In handheld a 1080p image is scaled to the panel by the display hardware.
    static int display_target() { return docked() || menu_state().docked.load(std::memory_order_relaxed) ? 2 : 1; }
    int current_resolution() const { return resIndex_; }
    // An old picture is left out only when the display is what everyone waits
    // for. With a busy GPU, leaving it out would save nothing: it is already drawn.
    bool drops(const Event& ev) const { return ev.omit_swap && displayBehind_; }
    bool set_resolution(int index);
    void update_menu();
    bool handle(const Event& ev);
    void poll_stats(bool force);
    /// Draws that wait for more of their kind point to events: those must stay.
    bool holds_events() const { return run_.open || !glow_.empty(); }
    bool let_go() {
        finish_run();
        return draw_glow();
    }
    void note_busy(uint64_t ticks) { stats_.busyTicks += ticks; }
    void note_present(uint64_t ticks) { stats_.presentTicks += ticks; }

private:
    static constexpr uint32_t kUnbound = 0xFFFFFFFFu;

    struct DirectEntry {
        DirectBlock data{};
        DkGpuAddr addr{};
        bool valid = false;
    };
    struct Slot {
        DkCmdBuf cb = nullptr;
        DkMemBlock cmdMem = nullptr;
        DkMemBlock dataMem = nullptr;
        DkFence fence{};
        uint8_t* cpu = nullptr;
        DkGpuAddr gpu = 0;

        // Bytes used in each region this frame, and how many of them have left
        // the CPU cache (lists are submitted in chunks).
        uint32_t uboUsed = 0, vtxUsed = 0, stagingUsed = 0;
        std::vector<DkMemBlock> largeUploads;  // textures that did not fit into the staging memory
        DkMemBlock spill = nullptr;            // the last of them that still takes texels
        uint32_t spillUsed = 0, spillSize = 0;
        uint32_t uboFlushed = 0, vtxFlushed = 0, stagingFlushed = 0, mapFlushed = 0;
        // Map vertices stay from the frame before: the same bytes are not written again.
        uint32_t mapUsed = 0, mapValid = 0, dirtyMapEnd = 0;
        std::vector<MeshInfo> meshCache;
        size_t meshNumber = 0;
        uint64_t meshGeneration = 0;

        // Uniform blocks that the next draw may use again.
        const uint8_t* prevMapUbo = nullptr;
        DkGpuAddr prevMapAddr = 0;
        uint64_t prevSetup = 0;  // MapSetup::id of what is there
        bool hasVertexUbo = false;
        DkGpuAddr vertexUboAddr = 0;
        VertUbo vertexUbo{};
        bool hasStateKey = false;
        StateKey stateKey{};
        uint32_t stateSerial = 0;  // render state the block was last matched to, 0 = unknown
        float stateTex[8][4] = {};
        DkGpuAddr stateAddr = 0;
        DirectEntry directCache[4]{};
        bool hasFog = false;
        FogUbo fog{};
        DkGpuAddr fogAddr = 0;

        // What is bound now, to bind only what changes.
        bool vertexUboBound = false, stateUboBound = false, fogBound = false;
        DkGpuAddr boundVertexUbo = 0, boundStateUbo = 0;
        bool hasShaders = false;
        uint16_t boundShaders = 0;
        DkShader const* boundSpec = nullptr;
        bool hasLayout = false;
        uint32_t boundLayout = kUnbound, boundStride = 0;
        uint32_t boundCull = kUnbound, boundBlend = kUnbound, boundDepth = kUnbound;  // raw GX fields
        bool hasScissor = false;
        DkScissor scissor{};
        bool hasTex = false;
        DkResHandle texHandles[8]{};

        // GPU timing: this list opened a game frame / ended with a present.
        bool timedStart = false, timedPresent = false;
        uint32_t chunkStamps = 0;
    };

    // Texture handles and scales of the last map draw (serial 0 = none).
    struct TextureRun {
        uint32_t serial = 0, used = 0, mips = 0;
        uint64_t uid[8] = {};
        DkResHandle handles[8] = {};
        float scale[8][4] = {};
        bool matches(const Event& ev) const;
    };

    // render_setup.cpp
    bool create_device();
    bool create_memory();
    bool create_overlay_images();
    bool create_slots();
    void update_efb_dims();
    uint32_t efb_pool_size() const;
    uint32_t copy_pool_size() const;
    bool create_efb();
    bool create_copies();
    bool init_descriptors();
    bool create_swapchain();
    void destroy_swapchain();

    // render_shaders.cpp
    bool load_shader_bytes(const unsigned char* data, uint32_t size, DkShader& out);
    bool load_shader(const char* name, const unsigned char* data, uint32_t size, DkShader& out);
    bool load_map_shaders();
    bool load_shaders();
    void load_spec_shaders();
    const DrawTraits& traits(const GxRenderState& st);
    bool emit(DrawCall& d);
    // Neighbouring strips of one model become one draw (render_join.cpp).
    bool join(const DrawCall& d);
    void start_run(const DrawCall& d);
    void finish_run();
    uint32_t run_room() const { return uint32_t(run_.indexCount * 4 + 1024); }  // indices still to be written

    // ---- The alpha channel (alpha_area.cpp)
    struct Marks {
        bool known = false;
        int base = 0;  // alpha outside the box, 0..255
        GuestBox box;
        // A fill of the whole screen that nothing has needed yet
        bool waiting = false;
        int next = 0;
        Event fill;
    };
    Marks marks_;
    bool fills_alpha(const Event& ev, int& value) const;
    bool outline_area(const Event& ev, GuestBox& box) const;
    void settle_marks(const Event& ev);
    void settle_marks();
    void draw_fill(const GuestBox* box);
    bool use_marks(DrawCall& d);
    void add_marks(const DrawCall& d, const MeshInfo* mesh);
    StoredMesh* stored_mesh(const DrawCall& d);
    bool hidden(const DrawCall& d, const MeshInfo& mesh) const;
    bool apply_limit(DrawCall& d) const;

    GlowRun glow_;
    bool draw_glow();
    DkShader const* spec_shader(const Event& ev);
    void bind_shaders(Slot& s, const DrawCall& d);

    // render_dk.cpp
    bool begin_frame();
    bool reserve(uint32_t uboBytes, uint32_t vtxBytes);
    uint8_t* alloc_ubo(uint32_t bytes, DkGpuAddr& addr);
    void invalidate_draw_cache(Slot& s);
    void bind_efb_targets(DkCmdBuf cb);
    void restore_efb_state(DkCmdBuf cb);
    void bind_copy_states(DkCmdBuf cb);
    void flush_data(Slot& s);
    void record_barriers(DkCmdBuf cb);
    // Submit the commands recorded so far without ending the frame, so the GPU
    // starts while the game is still producing the rest.
    void submit_chunk();
    // Submit them and continue the same game frame in the other slot.
    void flush_list();
    bool on_clear(const Event& ev);

    // render_textures.cpp
    void reset_textures();
    uint32_t gpu_texture(const TexSnap* snap, int plane, uint32_t levels = 1, bool clampS = false,
                         bool clampT = false);
    uint32_t cached_texture(uint64_t uid);
    bool new_image(uint64_t size, uint64_t align, uint32_t& id, uint32_t& offset);  // memory and a descriptor
    void free_image(uint32_t id);
    void make_room(uint32_t unused);  // lets go of textures not drawn for so many frames
    uint32_t upload_replacement(const TexSnap& snap);
    uint32_t upload_picture(const PackImage& image);
    void show_replacements();
    void remember_texture(uint64_t uid, uint32_t desc);
    void write_texels(uint8_t* dst, const TexSnap* snap, int plane);
    void upload_mipmaps(DkCmdBuf cb, const DkCopyBuf& src, const DkImageView& view, uint32_t w, uint32_t h,
                        uint32_t levels);
    bool staging(Slot& s, size_t bytes, uint8_t*& to, DkGpuAddr& from);
    bool upload_clamped(Slot& s, const TexSnap& snap, const DkCopyBuf& full, const DkImageView& view, uint32_t levels,
                        bool clampS, bool clampT);
    std::vector<uint8_t> levelFrom_, levelTo_;

    // render_draw.cpp
    bool on_draw(const Event& ev);
    bool clip_scissor(DrawCall& d) const;
    bool upload_map_vertices(Slot& s, DrawCall& d);
    void choose_textures(DrawCall& d);
    bool choose_texture(DrawCall& d, int map);
    bool is_movie_plane(const DrawCall& d, int map) const;
    void correct_viewport(DrawCall& d);
    void upload_vertex_ubo(Slot& s, DrawCall& d);
    void upload_direct_block(Slot& s, DrawCall& d);
    void upload_state_block(Slot& s, DrawCall& d);
    void fill_state_block(const DrawCall& d, FeporStateBlock& block) const;
    void bind_uniforms(Slot& s, const DrawCall& d);
    void bind_textures(Slot& s, const DrawCall& d);
    void bind_scissor(Slot& s, const DrawCall& d);
    void bind_cull(Slot& s, uint32_t cull);
    void bind_blend(Slot& s, const GxRenderState& st);
    void bind_depth(Slot& s, uint32_t zMode);
    void bind_vertex_layout(Slot& s, const DrawCall& d);

    // render_sprites.cpp
    void upload_sprite_vertices(Slot& s, DrawCall& d);
    void write_vertex(const DrawCall& d, const SpriteBatch& batch, const GxVertex& v, uint8_t* out) const;

    // render_present.cpp
    struct PresentArea {
        uint32_t x, y, w, h;             // source in EFB pixels
        float left, top, width, height;  // on the screen
        uint32_t fullWidth;              // source width without the black sides
    };
    bool on_copy(const Event& ev);
    bool on_present(const Event& ev);
    bool show_frame(const Event& ev);
    bool finish_scene();
    PresentArea present_area(const Event& ev, bool blackSides) const;
    void draw_picture(Slot& s, const PresentArea& area);
    void draw_overlays(DkCmdBuf cb);
    void draw_menu(DkCmdBuf cb);
    struct Overlay;
    void draw_overlay(DkCmdBuf cb, const Overlay& overlay, bool& dirty);

    // render_effects.cpp
    bool create_effects();
    void upload_effect_tables(DkCmdBuf cb);
    void effect_pass(DkCmdBuf cb, const DkShader& fragment, const uint32_t* images, uint32_t count, const void* ubo,
                     uint32_t uboSize, uint32_t w, uint32_t h);
    bool ends_scene(const DrawCall& d) const;
    void smooth_scene();

    // render_stats.cpp
    DkGpuAddr timer_addr(const Slot& s, uint32_t report) const {
        return timerGpu_ + kTimerSlotBytes * (uint32_t)(&s - slots_) + 16u * report;
    }
    void read_gpu_timing(Slot& s);
    void update_fps(double seconds);
    void log_timing(uint64_t ns);
    void log_guest_sites();
    void log_draw_paths();
    void log_gpu_timing();

    // ---- Device and memory
    std::shared_ptr<FrameQueue> queue_;
    DkDevice device_ = nullptr;
    DkQueue gpuQueue_ = nullptr;
    DkMemBlock codeMem_ = nullptr, miscMem_ = nullptr, swapMem_ = nullptr;
    uint32_t codeUsed_ = 0;
    DkGpuAddr miscGpu_ = 0;
    uint8_t* miscCpu_ = nullptr;
    ImagePool imgPool_, efbPool_, copyPool_, overlayPool_, effectPool_;
    DkMemBlock timerMem_ = nullptr;
    const uint8_t* timerCpu_ = nullptr;
    DkGpuAddr timerGpu_ = 0;

    Slot slots_[kFrames]{};
    MeshStore meshStore_;
    DkMemBlock storeMem_ = nullptr;
    uint8_t* storeCpu_ = nullptr;
    DkGpuAddr storeGpu_ = 0;
    bool storeAnew_ = false;  // it was emptied: the GPU must forget what it read there
    uint32_t curSlot_ = 0;
    bool frameActive_ = false;                     // the slot's command list is open
    bool gameFrameOpen_ = false;                   // the game's frame has begun
    bool descDirty_ = false, texBarrier_ = false;  // invalidations before the next draw
    bool chunkOn_ = true;                          // settings.ini chunk=0 submits only at the end of a frame
    uint32_t chunkDraws_ = 0;
    static constexpr uint32_t kChunkDraws = 128;
    // A submission has room for 512 pieces of commands, and every level of a texture takes some:
    // the first picture of a level, with hundreds of new textures, must not go out as one.
    static constexpr uint32_t kUploadDraws = 4;

    // ---- Shaders. Index [1] has fog.
    DkShader vsMap_[2]{}, vsMapRigid_[2]{}, vsFepor_[2]{}, vsOneStage_{}, vsQuad_{};
    DkShader fsByKind_[2][kShaderKinds]{};
    DkShader fsDirect_[2][4]{}, fsAffine_[2][4]{};  // 2 to 5 stages
    DkShader fsDirect3b_[2]{};
    DkShader fsCopy_{}, fsPresent_{}, fsOverlay_{};
    DkShader fsSmaaEdges_{}, fsSmaaWeights_{}, fsSmaaBlend_{};
    // Shaders built for one exact TEV configuration (shaders/spec_keys.txt).
    // settings.ini spec=0 keeps the generic ones.
    bool specOn_ = true;
    std::vector<DkShader> specShaders_[2];
    std::unordered_map<uint64_t, uint32_t> specIndex_;
    std::unordered_set<uint64_t> specMissSeen_;
    static constexpr uint32_t kKeptTraits = 512;
    std::vector<DrawTraits> traits_ = std::vector<DrawTraits>(kKeptTraits);  // by serial number

    // ---- The guest's framebuffer and copies of it
    int resIndex_ = 1;
    bool wide_ = true;  // how the game lays out the pictures that come now
    NativeGrid grid() const { return native_grid(resIndex_, wide_); }
    void set_wide(bool wide);
    uint32_t efbW_ = 640, efbH_ = 528;
    float efbWf_ = 640.0f, efbHf_ = 528.0f;
    DkImage efbColor_{}, efbDepth_{}, whiteImg_{};
    DkImageView efbColorView_{}, efbDepthView_{}, whiteView_{};
    struct CopyImage {
        DkImage image{};
        DkImageView view{};
        uint32_t w = 0, h = 0;         // used part in pixels
        float guestX = 0, guestY = 0, guestW = 0, guestH = 0;  // where it was copied from
        int64_t id = -1;
        GuestBox marks;  // the part where alpha is not the same all over, when known
        bool marksKnown = false;
    };
    CopyImage copyImages_[kCopySlots]{};
    uint32_t copyImgW_ = 0, copyImgH_ = 0;  // size of the first kFullCopies images
    uint32_t smallCopyW_ = 0, smallCopyH_ = 0;  // and of the others

    // Images of render_effects.cpp.
    enum EffectImage { kPicture, kEdges, kWeights, kArea, kEnds };
    struct {
        DkImage image{};
        DkImageView view{};
    } effects_[kEffectImages];

    // ---- Swapchain
    DkSwapchain swapchain_ = nullptr;
    DkImage swapImg_[kSwapImages]{};
    uint32_t swapInterval_ = 1;  // refreshes per picture
    int swapImage_ = 0;  // the one of this frame
    uint32_t width_ = 0, height_ = 0;
    SwapDrain swapDrain_;
    bool displayBehind_ = false;  // the last picture had to wait for the display
    unsigned drainedSwaps_ = 0, omittedSwaps_ = 0;

    // ---- Textures
    struct GpuTex {
        uint32_t desc = 0;
        std::shared_ptr<const TexSnap> keep;
    };
    std::unordered_map<uint64_t, GpuTex> texMap_;
    // Small direct-mapped cache in front of texMap_ (snapshot id -> descriptor).
    uint64_t texUidKey_[256] = {};
    uint32_t texUidDesc_[256] = {};
    uint8_t descEdges_[kMaxImageDescs] = {};   // whose smaller levels keep the edges: 1 left and right, 2 top and bottom
    uint8_t descLevels_[kMaxImageDescs] = {};  // mip levels of a texture, 0 or 1 = none
    static constexpr uint8_t kReplaced = 0x80;  // added to them: from the player's folder
    // Textures shown in their original form until their replacement is there.
    struct Waiting {
        uint64_t uid;
        int replacement;
    };
    std::vector<Waiting> waiting_;
    uint32_t replacementsSeen_ = 0;      // TexturePack::changes()
    bool moreWaiting_ = false;           // the last frame had no room for all of them
    uint32_t replacedInFrame_ = 0;       // bytes
    uint64_t replacedBytes_ = 0, replacedLimit_ = 0;
    uint32_t framesSinceReset_ = 0;
    uint32_t nextDesc_ = kDescTexBase;
    struct OwnedImage {
        uint64_t uid = 0;
        uint32_t offset = 0, size = 0;  // size 0: none
        uint32_t used = 0;              // framesSinceReset_ of the last draw
    };
    OwnedImage owned_[kMaxImageDescs];
    struct FreeRange { uint32_t offset, size; };
    std::vector<FreeRange> freeRanges_;  // of imgPool_, by offset
    std::vector<uint32_t> freeDescs_;
    uint64_t freeBytes_ = 0, evicted_ = 0;
    uint32_t nextRoomCheck_ = 0;
    uint32_t texImages_ = 0;
    bool needTexReset_ = false;
    int textureMode_ = 0;
    bool precache_ = false;
    TextureRun texRun_;
    // Movie pictures (Y, U, V) are overwritten in place, one set per frame slot.
    struct MoviePlane {
        uint32_t off = 0, id = 0, w = 0, h = 0;
    };
    MoviePlane planes_[kFrames][3] = {};
    uint32_t planeMask_ = 0;  // planes written in this frame
    MovieFilm film_;

    // ---- What the current game frame has drawn so far
    struct Scene {
        unsigned mapDraws = 0;         // draws with packed vertices: a 3D scene
        unsigned multiStageDraws = 0;  // three or more TEV stages
        bool outline = false;
        bool movie = false;
        uint64_t film = 0;  // the picture of the film
        bool smoothed = false;  // SMAA had its turn
    };
    Scene scene_;
    // How evenly the pictures of films follow each other: 30 per second are 33 ms, two refreshes.
    struct FilmPace {
        uint64_t picture = 0, tick = 0;
        uint32_t early = 0, good = 0, late = 0, gaps = 0;  // up to 25, 42 and 59 ms, and more
    };
    FilmPace filmPace_;

    // ---- Menu and FPS counter
    DkImage overlayImg_{};
    DkImageView overlayView_{};
    std::vector<uint8_t> overlayPixels_;
    uint32_t overlayRevision_ = 0;
    bool overlayDirty_ = false, overlaySmall_ = false, overlayVisible_ = false;
    bool overlayBig_ = false, overlayDocked_ = false;
    MenuImage overlaySize_{};

    // ---- Numbers for the log, since the last report
    // Draws in a row with the same state, matrices and textures. The first one has bound
    // everything; its vertices and those of the others lie behind each other in the slot.
    struct Run {
        static constexpr uint32_t kMostIndices = 48 * 1024;
        bool open = false;
        const GxRenderState* state = nullptr;
        const fepor::rt::MapSetup* setup = nullptr;
        const TexSnap* snap[8] = {};
        int32_t efbTex[8] = {};
        uint32_t usedTex = 0;
        DkGpuAddr base = 0;     // vertex 0
        const uint8_t* cpu = nullptr;
        uint32_t first = 0;     // vertex the first draw begins with
        uint32_t stride = 0;
        uint32_t bytes = 0;     // up to the end of the last vertex
        bool stored = false;    // in the mesh store
        uint32_t parts = 0;
        // The first draw, as it goes out when nothing joins it
        DkPrimitive prim = DkPrimitive_Triangles;
        uint32_t vertexCount = 0;
        bool indexed = false;
        uint32_t low = 0, high = 0;  // the vertices of all draws lie between these
        std::unique_ptr<uint32_t[]> indices{new uint32_t[kMostIndices]};  // triangles
        uint32_t indexCount = 0;
    };
    Run run_;

    struct Stats {
        uint64_t joined = 0, runs = 0, cutState = 0, cutSetup = 0, cutTexture = 0, cutOther = 0;
        uint64_t draws = 0, copies = 0, presents = 0;
        uint64_t shaderDraws[kShaderKinds] = {}, multiStageDraws = 0;
        uint64_t specDraws = 0, specMisses = 0;
        uint64_t directDraws = 0, directHits = 0, rigidDraws = 0, affineDraws = 0;
        uint64_t mapDraws = 0, mapReused = 0, mapStored = 0, mapPlaced = 0;
        uint64_t meshInput = 0, meshRepeated = 0, meshIndexed = 0, meshHidden = 0, meshRejected = 0;
        uint64_t texHits = 0, newTextures = 0, mipTextures = 0, mipDraws = 0;
        uint64_t texUploadNs = 0, texUploadBytes = 0;
        uint64_t photoDraws = 0, keptInPanel = 0, keptInRun = 0;
        uint64_t busyTicks = 0, presentTicks = 0;   // system ticks (19.2 MHz)
        uint64_t fenceTicks = 0, longestFence = 0;  // part of busyTicks spent in dkFenceWait
        uint64_t vsyncTicks = 0;                    // part of presentTicks in dkQueueAcquireImage
        uint64_t gpuBusyNs = 0, gpuPeakNs = 0, gpuPresentNs = 0;
        uint64_t gpuWorkNs = 0, gpuWorkPeakNs = 0;  // without the gaps between chunks
        uint32_t gpuFrames = 0, gpuSplit = 0;
    };
    Stats stats_;
    uint64_t statTick_ = 0, statSwitches_ = 0;
    uint64_t gpuLastEnd_ = 0;
    int64_t gpuTypicalNs_ = 0;  // work per picture, averaged over the last few
    bool smaaRests_ = false;    // see smooth_scene()
    unsigned smaaTurns_ = 0;
    uint64_t gpuDisplayWaitNs_ = 0;  // GPU wait for the swap image, last measured frame
    // Since the start.
    uint64_t skippedDraws_ = 0, copyClobbers_ = 0, texResets_ = 0;
    bool loggedFirst_ = false;
    bool warnedUbo_ = false, warnedStaging_ = false, warnedImages_ = false;
};

}  // namespace fepor_nx
