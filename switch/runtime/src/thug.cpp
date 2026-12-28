// SPDX-License-Identifier: GPL-2.0-or-later
// What is special to Tony Hawk's Underground (GTDE52).
//
// All code of the game is in main.dol: no modules to link. It has its own widescreen
// option (Options, Display), which sets the aspect that everything is drawn with.
//
// HOOK(address, name): name runs in place of that function of the game and may call the
// original, f_<address>_exact (tools/patch_units.py gives it that name).
#include <chrono>
#include <algorithm>
#include <atomic>
#include <bit>
#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "fepor/port_hooks.h"
#include "fepor/rt.h"
#include "port_scripts.h"

namespace fepor::rt {
bool wide_picture() {
    float aspect;
    const uint32_t bits = machine().read_u32(0x80406B98u);  // SetScreenAspect: 4/3 or 16/9
    std::memcpy(&aspect, &bits, 4);
    return aspect > 1.5f;
}
void wide_apply(uint32_t) {}
void wide_find_files(const std::vector<uint8_t>&) {}
void wide_disc_read(uint64_t, uint8_t*, size_t) {}
void wide_disc_data(uint64_t, uint8_t*, size_t) {}
}  // namespace fepor::rt

/// DCInvalidateRange, DCFlushRange, DCStoreRange: the graphics may use this memory now.
extern "C" void fepor_hle_DCRange(fepor::Context* c) { fepor::memory_written(c->r[3], c->r[4]); }

#define HOOK(address, name)                              \
    void f_##address##_exact(fepor::Context& __restrict); \
    namespace { void name(fepor::Context&); }            \
    void f_##address(fepor::Context& __restrict c) { name(c); }

HOOK(8017cdf4, skater_pad)
HOOK(800bff04, skater_input)
HOOK(8007426c, measure_text)
HOOK(80074508, draw_text)
HOOK(80045ca0, menu_glyph)
HOOK(80079cb0, draw_sprite)
HOOK(8001c8b4, place_corner)
HOOK(8001a0e0, wait_for_others)
HOOK(8005a5a0, start_screen)
HOOK(80115b78, play_film)
HOOK(80137948, launch_level)
HOOK(800f71ac, load_script)
HOOK(800acc10, find_trigger)
HOOK(800ad410, is_held)
HOOK(801947d8, air_transfer)
HOOK(8018b8ec, lip_physics)
HOOK(800c9a74, walk_transfer)
HOOK(800c9b78, walk_transfer_2)
HOOK(800f0774, add_text)
HOOK(800ef35c, component_pool)
HOOK(800ef3c4, struct_pool)
HOOK(800ef42c, vector_pool)
HOOK(800ef4fc, array_pool)
HOOK(801e0988, park_node_pool)
HOOK(801d305c, rail_pools)
HOOK(8000fa48, make_region)
HOOK(801d41b0, park_limit)
HOOK(801d95e0, make_park_map)
HOOK(801df950, write_park)
HOOK(801dfe40, read_park)
HOOK(801dcd2c, can_place)
HOOK(801e4644, place_at_cursor)
HOOK(8012fbb0, save_to_card)
HOOK(801301e0, load_from_card)
HOOK(80130100, sections_to_load)
HOOK(8011f320, port_command)
HOOK(800e6e94, pause_music)
HOOK(800e6f38, pause_streams)
HOOK(8000bfd4, shake_pad)
HOOK(801e473c, erase_at_cursor)
HOOK(801db708, erase_pieces)
HOOK(80014c28, find_console)
HOOK(8004c604, show_loading)
HOOK(8004c69c, hide_loading)
void f_800096d4(fepor::Context& __restrict);
void f_80009704(fepor::Context& __restrict);
void f_8000a324(fepor::Context& __restrict);
void f_801dcc40(fepor::Context& __restrict);
void f_801dcc94(fepor::Context& __restrict);
void f_801db150(fepor::Context& __restrict);
void f_801db240(fepor::Context& __restrict);
void f_801d79dc(fepor::Context& __restrict);
void f_801dba68(fepor::Context& __restrict);
void f_801da4c4(fepor::Context& __restrict);
void f_8000faf8(fepor::Context& __restrict);
void f_800f1cfc(fepor::Context& __restrict);
void f_801c4594(fepor::Context& __restrict);
void f_8010a518(fepor::Context& __restrict);
void f_8007d5c0(fepor::Context& __restrict);
void f_800bdb2c(fepor::Context& __restrict);
void f_800ee598(fepor::Context& __restrict);
void f_800f1354(fepor::Context& __restrict);
void f_800f18a8(fepor::Context& __restrict);
void f_800f1ba8(fepor::Context& __restrict);

namespace fepor::rt {
std::atomic<uint32_t> play_pad[kPads]{kPlayPadFromGame, kPlayPadFromGame};
std::atomic<bool> camera_button[kPads]{};
std::atomic<int> skip_films{1};
void (*picture_drawn)(uint32_t*) = nullptr;
std::atomic<bool> pro_controller{false};
std::atomic<bool> loading{true};  // from the start to the first menu
std::atomic<int> autosave{1};
std::atomic<uint16_t> pad_shake[kPads]{};
bool (*keyboard_ask)(const KeyboardAsk&) = nullptr;
std::atomic<bool> keyboard_open{false};
std::atomic<uint32_t> script_shoulders[kPads]{};
}  // namespace fepor::rt

namespace {
using namespace fepor;
using rt::play_pad;

uint8_t* at(Context& c, uint32_t ea) { return c.ram + (ea & 0x1FFFFFFu); }
uint32_t get(Context& c, uint32_t ea) {
    uint32_t v;
    std::memcpy(&v, at(c, ea), 4);
    return __builtin_bswap32(v);
}
void put(Context& c, uint32_t ea, uint32_t v) {
    v = __builtin_bswap32(v);
    std::memcpy(at(c, ea), &v, 4);
}
float getf(Context& c, uint32_t ea) { return std::bit_cast<float>(get(c, ea)); }
void putf(Context& c, uint32_t ea, float v) { put(c, ea, std::bit_cast<uint32_t>(v)); }

/// The checksum that stands for a name in scripts (lower case).
constexpr uint32_t name_of(const char* text) {
    uint32_t crc = ~0u;
    for (; *text; text++) {
        crc ^= uint8_t(*text);
        for (int k = 0; k < 8; k++) crc = crc >> 1 ^ (crc & 1 ? 0xEDB88320u : 0);
    }
    return crc;
}

/// The arguments of a function, for a hook that calls others before the original.
struct Arguments {
    Context& c;
    uint32_t r[8];
    explicit Arguments(Context& ctx) : c(ctx) { std::copy_n(&c.r[3], 8, r); }
    void restore() const { std::copy_n(r, 8, &c.r[3]); }
};

/// Room for the arguments of a function, below the stack of its caller.
struct Scratch {
    Context& c;
    const uint32_t old, at;
    Scratch(Context& ctx, uint32_t bytes) : c(ctx), old(ctx.r[1]), at(((old - bytes) & ~31u)) { c.r[1] = at - 32; }
    ~Scratch() { c.r[1] = old; }
};

// ---- Buttons while skating, walking and driving -------------------------------------------
//
// The game keeps the buttons as a PlayStation 2 pad. Its menus read them elsewhere, so what is
// changed here never reaches a menu: there A stays "accept" and B "back".

// The game's thread of the lowest priority asks the graphics chip whether it hangs, without a pause.
// It runs whenever all others wait: rest instead.
void wait_for_others(Context& c) {
    constexpr uint32_t kGraphicsStatus = 0xCC000000u;
    for (;;) {
        rt::machine().hw.read(kGraphicsStatus, 2);
        rest(c);
        fepor_poll(&c);
    }
}

// What the pause menu does for "Camera angle" (0x80126018). Its script would look for its own line there.
void next_camera(Context& c, uint32_t player) {
    c.r[3] = get(c, 0x804058C4u);
    c.r[4] = player;
    f_801c4594(c);
    const uint32_t skater = c.r[3] ? get(c, c.r[3] + 0x18) : 0;
    if (!skater) return;
    c.r[3] = skater;
    f_8010a518(c);  // the camera
    if (!c.r[3]) return;
    c.r[4] = 0x5E43A604u;
    f_8007d5c0(c);  // its part that follows a skater
    if (c.r[3]) f_800bdb2c(c);
}

/// The controller (0 or 1) that the buttons at `ea` are from. The game has a "server" for each, with its
/// buttons at 1c and its device at 20; the device knows its port. The game can swap them.
int port_of(Context& c, uint32_t ea) {
    const uint32_t manager = get(c, c.r[13] - 0x77F0u);
    if ((manager >> 28) != 8) return 0;
    for (uint32_t i = 0; i < 4; i++) {
        const uint32_t server = get(c, manager + 0x28 + i * 4);
        if ((server >> 28) != 8 || get(c, server + 0x1C) != ea) continue;
        const uint32_t device = get(c, server + 0x20);
        const uint32_t port = (device >> 28) == 8 ? get(c, device + 0x10) : 0;
        return port < uint32_t(rt::kPads) ? int(port) : 0;
    }
    return 0;
}

/// The buttons of a controller (36 bytes) in the PS2 layout, at `to`.
void play_layout(Context& c, uint32_t from, uint32_t to) {
    const int port = port_of(c, from);
    const uint32_t pad = play_pad[port].load(std::memory_order_relaxed);
#ifndef __SWITCH__
    static const bool log = std::getenv("FEPOR_PORT_LOG");
    if (static uint32_t last[rt::kPads]; log && std::exchange(last[port], get(c, from + 0x1C)) != get(c, from + 0x1C))
        rt::log_printf("play: port %d buttons %08x\n", port + 1, get(c, from + 0x1C));
#endif
    constexpr uint32_t kMine = rt::kPlayFaces | rt::kPlayL1 | rt::kPlayR1 | rt::kPlayL2 | rt::kPlayR2 | rt::kPlayZ | rt::kPlaySelect;
    const uint32_t old = get(c, from + 0x1C);
    uint32_t now = pad & kMine;
    if (pad & rt::kPlayPadFromGame) {  // no Switch buttons known: from A, B, X and Y of the GameCube
        now = old & (kMine & ~rt::kPlayFaces);
        if (old & rt::kPlaySquare) now |= rt::kPlayCross;
        if (old & rt::kPlayTriangle) now |= rt::kPlaySquare;
        if (old & rt::kPlayCross) now |= rt::kPlayCircle;
        if (old & rt::kPlayCircle) now |= rt::kPlayTriangle;
    }
    now |= rt::script_shoulders[port].load(std::memory_order_relaxed);  // tests
    std::memcpy(at(c, to), at(c, from), 0x24);
    put(c, to + 0x1C, (old & ~kMine) | now);
    // How hard each is pressed.
    constexpr struct { uint32_t bit; uint8_t place; } kPressure[] = {
        {rt::kPlayTriangle, 9}, {rt::kPlayCircle, 10}, {rt::kPlayCross, 11}, {rt::kPlaySquare, 12}, {rt::kPlayL1, 13}, {rt::kPlayR1, 14},
        {rt::kPlayL2, 15}, {rt::kPlayR2, 16}, {rt::kPlayZ, 25}};
    for (const auto& p : kPressure) *at(c, to + p.place) = now & p.bit ? 255 : 0;
}

/// The cursors of the editors for goals and rails: tools, with the buttons of the menus.
bool is_editor(Context& c, uint32_t object) {
    constexpr uint32_t kGoalEditor = 0x81F01058u, kRailEditor = 0x5B509AD3u;  // names
    const uint32_t name = (object >> 28) == 8 ? get(c, object + 0x18) : 0;
    return name == kGoalEditor || name == kRailEditor;
}

bool level_loading = false;  // tests
bool in_layout = false;  // skater_input() already changed the buttons

// Everything an object gets from a controller. First come the events that start tricks, then its pad:
// both have to see the same buttons. r3: the component, r4: the buttons (36 bytes).
void skater_input(Context& c) {
    if (std::exchange(level_loading, false)) rt::level_start = rt::g_stats.game_frames;
#ifndef __SWITCH__
    static const bool log = std::getenv("FEPOR_PAD_LOG");
    if (static uint8_t last[0x24]; log && std::memcmp(last, at(c, c.r[4]), 0x24)) {
        std::memcpy(last, at(c, c.r[4]), 0x24);
        char line[128];
        for (int i = 0; i < 0x24; i++) std::snprintf(line + i * 2, 3, "%02x", last[i]);
        rt::log_printf("raw pad: %s\n", line);
    }
#endif
    if (is_editor(c, get(c, c.r[3] + 0xC))) return f_800bff04_exact(c);
    Scratch s(c, 64);
    play_layout(c, c.r[4], s.at);
    c.r[4] = s.at;
    in_layout = true;
    f_800bff04_exact(c);
    in_layout = false;
}

// The pad of an object. r3: the pad, r4: the buttons.
#ifndef __SWITCH__
// Tests: with FEPOR_PARK_FILL, the memory left while playing.
void log_room(Context& c) {
    static const bool on = std::getenv("FEPOR_PARK_FILL");
    static int calls = 0;
    if (!on || ++calls % 60) return;
    const Context before = c;
    const uint32_t manager = get(c, c.r[13] - 0x7F74);
    c.r[3] = get(c, get(c, manager + 0xD8) + 0x34);
    f_8000faf8(c);
    std::fprintf(stderr, "play: free main %u KB, frame %llu\n", c.r[3] / 1024, (unsigned long long)rt::g_stats.game_frames);
    c = before;
}
#endif
void skater_pad(Context& c) {
#ifndef __SWITCH__
    log_room(c);
#endif
#ifndef __SWITCH__
    static const int camera = std::getenv("FEPOR_CAMERA") ? std::atoi(std::getenv("FEPOR_CAMERA")) : 0;
    if (static int calls = 0; camera && ++calls % camera == 0) rt::camera_button[0] = true;
#endif
    for (int player = 0; player < rt::kPads; player++) {
        if (!rt::camera_button[player].exchange(false, std::memory_order_relaxed)) continue;
        static Context saved;
        saved = c;
        next_camera(c, uint32_t(player));
        c = saved;
    }
    if (in_layout || is_editor(c, get(c, c.r[3] - 0x18))) return f_8017cdf4_exact(c);
    Scratch s(c, 64);
    play_layout(c, c.r[4], s.at);
    c.r[4] = s.at;
    f_8017cdf4_exact(c);
}

// ---- L2 and R2 -----------------------------------------------------------------------------
//
// The GameCube has no L2 and R2. Its version asks for L1 or R1 alone where the PlayStation 2 wants L2 or
// R2 (revert, switch, nollie, pressure, spins in manuals), and for both at once for spine transfers, acid drops and
// hops along a lip. The triggers for the PlayStation 2 are still in the scripts.

constexpr uint32_t kNameL1 = 0x26B0C991u, kNameL2 = 0xBFB9982Bu, kNameZ = 0x9D2D8850u;


// r3, r4: a trick. Gives the buttons that start it: an array such as [Press, R2, 200].
void find_trigger(Context& c) {
    constexpr uint32_t kPlatform = 0x80405084u, kGameCube = 5, kPlayStation2 = 1;
    const uint32_t trick = c.r[3], params = c.r[4];
    f_800acc10_exact(c);
    if (get(c, kPlatform) != kGameCube) return;
    // Off the board stays on Z: input.cpp makes it from L + R.
    const uint32_t found = c.r[3];
    if (found && get(c, found + 0xC) > 1 && get(c, get(c, found + 4) + 4) == kNameZ) return;
    put(c, kPlatform, kPlayStation2);
    c.r[3] = trick, c.r[4] = params;
    f_800acc10_exact(c);
    put(c, kPlatform, kGameCube);
}

// r4: the name of a button. Scripts ask for L1 only where the PlayStation 2 has L2: the pressure stance.
void is_held(Context& c) {
    if (c.r[4] == kNameL1) c.r[4] = kNameL2;
    f_800ad410_exact(c);
}

/// Runs code that wants L1 and R1 together: L2 or R2 does it, as the manual of the PlayStation 2 says. `input`: the component with the pad.
template <class Run>
void with_either(Context& c, uint32_t input, Run run) {
    constexpr uint32_t kL1 = 0xBC, kR1 = 0x128, kL2 = 0xE0, kR2 = 0x14C;  // is it down?
    const uint32_t l1 = get(c, input + kL1), r1 = get(c, input + kR1);
    const uint32_t either = get(c, input + kL2) || get(c, input + kR2);
    put(c, input + kL1, either);
    put(c, input + kR1, either);
    run(c);
    put(c, input + kL1, l1);
    put(c, input + kR1, r1);
}
void air_transfer(Context& c) {
#ifndef __SWITCH__
    static const bool log = std::getenv("FEPOR_TRANSFER_LOG");
    const uint32_t physics = c.r[3], pad = get(c, physics + 0x4F0);
    const bool down[4] = {get(c, pad + 0xBC) != 0, get(c, pad + 0x128) != 0, get(c, pad + 0xE0) != 0, get(c, pad + 0x14C) != 0};
    std::vector<uint8_t> was;
    if (log) was.assign(at(c, physics), at(c, physics) + 0x4F0);
#endif
    with_either(c, get(c, c.r[3] + 0x4F0), f_801947d8_exact);
#ifndef __SWITCH__
    if (log) {
        int changed = 0;
        for (int i = 0; i < 0x4F0; i++) changed += was[i] != *at(c, physics + i);
        rt::log_printf("transfer: L1 %d R1 %d L2 %d R2 %d, %d bytes changed\n", down[0], down[1], down[2], down[3], changed);
    }
#endif
}
void lip_physics(Context& c) { with_either(c, get(c, c.r[3] + 0x4F0), f_8018b8ec_exact); }
void walk_transfer(Context& c) { with_either(c, get(c, c.r[3] + 0x7B0), f_800c9a74_exact); }
void walk_transfer_2(Context& c) { with_either(c, get(c, c.r[3] + 0x7B0), f_800c9b78_exact); }

// ---- Scripts: always 16:9, and the words for this console ---------------------------------------------------------------------------

/// The token after the one at p of a script file. Null at the end.
uint8_t* next_token(uint8_t* p) {
    const auto word = [&](int at) { return uint32_t(p[at] | p[at + 1] << 8 | p[at + 2] << 16 | p[at + 3] << 24); };
    switch (*p) {
        case 0x00: return nullptr;
        case 0x02: case 0x16: case 0x17: case 0x18: case 0x19: case 0x1A: case 0x2E: return p + 5;
        case 0x1B: case 0x1C: return p + 5 + word(1);                          // text
        case 0x1E: return p + 13;                                              // three numbers
        case 0x1F: return p + 9;                                               // two
        case 0x2B: return p + 5 + std::strlen((const char*)p + 5) + 1;         // a name
        case 0x2F: case 0x37: case 0x40: case 0x41: return p + 5 + 6 * word(1);  // random
        default: return p + 1;
    }
}

/// A text in a script: n bytes with the zero at the end. The new words are never longer; zeros fill the rest.
void this_console(char* text, uint32_t n) {
    constexpr const char* kWords[][2] = {{"nintendo gamecube", "Nintendo Switch"}, {"memory card", "microSD"}, {" in slot a", ""}};
    const char* const end = std::find((const char*)text, (const char*)text + n, '\0');
    std::string t((const char*)text, end), low = t;
    for (char& l : low) l = char(std::tolower((unsigned char)l));
    for (const auto& [was, now] : kWords)
        for (size_t i; (i = low.find(was)) != std::string::npos;) {
            t.replace(i, std::strlen(was), now);
            low.replace(i, std::strlen(was), now);
        }
    // "Saving data. Do not touch the ..., or the POWER Button.": the title says it already.
    if (const size_t i = low.find(" do not touch the"); i != std::string::npos && low.find("power button.", i) != std::string::npos)
        t.resize(t.find('%') < i ? i : 0);
    if (t.size() < size_t(end - text)) {
        std::memset(text, 0, n);
        std::memcpy(text, t.data(), t.size());
    }
}

/// Messages about saves stay for 20 frames and then until 3 seconds are over, on every screen. Here they go as
/// soon as the work is done: save_to_card() waits for it. p: a whole number in a script.
void shorter_wait(uint8_t* p, uint32_t script) {
    constexpr struct { uint32_t script; int32_t was, now; } kWaits[] = {
        {name_of("mem_card_message_pause"), 3, 0}, {name_of("create_dialog_box_with_wait"), 20, 6}};
    int32_t n;
    std::memcpy(&n, p + 1, 4);
    for (const auto& w : kWaits)
        if (w.script == script && w.was == n) std::memcpy(p + 1, &w.now, 4);
}

// ---- Parameters of script commands: r3 is a structure of them ----

uint32_t param_number(Context& c, uint32_t params, uint32_t name, uint32_t otherwise, void (*read)(Context&) = f_800f1354) {
    Scratch s(c, 32);
    put(c, s.at, otherwise);
    c.r[3] = params, c.r[4] = name, c.r[5] = s.at, c.r[6] = 0;
    read(c);
    return get(c, s.at);
}
std::string param_text(Context& c, uint32_t params, uint32_t name) {
    const uint32_t text = param_number(c, params, name, 0, f_800f1cfc);
    return text ? (const char*)at(c, text) : "";
}
bool param_flag(Context& c, uint32_t params, uint32_t name) {
    Scratch s(c, 32);
    c.r[3] = params, c.r[4] = name;
    f_800f1ba8(c);
    return c.r[3] != 0;
}
void put_text(Context& c, uint32_t params, uint32_t name, const std::string& text) {
    Scratch s(c, uint32_t(text.size()) + 32);
    std::memcpy(at(c, s.at), text.c_str(), text.size() + 1);
    c.r[3] = params, c.r[4] = name, c.r[5] = s.at;
    f_800f0774_exact(c);
}

// ---- Saves: the file that the story belongs to ----

constexpr uint32_t kStory = name_of("optionsandpros");
struct {
    std::string file;               // the name in the game's list; empty: none yet
    bool all = true;                // loading takes everything from a file, not only its skater
    bool next = false, now = false;  // the next list of files is skipped; it was
    bool automatic = false;         // the autosave is running
} g_story;

// SaveToMemoryCard of the scripts. True only when the file is really on the microSD card; the autosave does
// not wait, its script asks later.
void save_to_card(Context& c) {
    const Arguments all(c);
    const uint32_t params = c.r[3], type = param_number(c, params, name_of("type"), 0, f_800f18a8);
    const std::string file = param_text(c, params, name_of("name"));
    const auto start = std::chrono::steady_clock::now();
    all.restore();
    f_8012fbb0_exact(c);
    const auto done = std::chrono::steady_clock::now();
    const bool good = c.r[3] && (g_story.automatic || rt::card_flush());
    if (good && type == kStory) g_story.file = file;
    const auto ms = [](auto d) { return std::chrono::duration<double, std::milli>(d).count(); };
    rt::log_printf("save: %s%s, %.0f ms in the game, %.0f ms to the file\n", g_story.automatic ? "auto, " : "", good ? "good" : "failed",
                   ms(done - start), ms(std::chrono::steady_clock::now() - done));
    c.r[3] = good;
}
void load_from_card(Context& c) {
    const Arguments all(c);
    const uint32_t params = c.r[3], type = param_number(c, params, name_of("type"), 0, f_800f18a8);
    const std::string file = param_text(c, params, name_of("name"));
    all.restore();
    f_801301e0_exact(c);
    if (c.r[3] && type == kStory && g_story.all) g_story.file = file;
}
void sections_to_load(Context& c) {
    const Arguments all(c);
    const uint32_t params = c.r[3];
    g_story.all = param_flag(c, params, name_of("all"));
    all.restore();
    f_80130100_exact(c);
}
// Music and voices go on during an autosave.
void pause_music(Context& c) {
    if (!g_story.automatic) f_800e6e94_exact(c);
}
void pause_streams(Context& c) {
    if (!g_story.automatic) f_800e6f38_exact(c);
}

// ---- The keyboard of the console ----

struct {
    std::mutex mutex;
    bool accepted = false;
    std::string text;
} g_typed;

// A command for the port's scripts (scripts/port.qs). r3: its parameters, r4: the script that runs it, with
// its own parameters at +18.
void port_command(Context& c) {
    const uint32_t params = c.r[3], script = get(c, c.r[4] + 0x18);
    const auto is = [&](const char* name) { return param_flag(c, params, name_of(name)); };
    bool yes = true;
    if (is("quick_next")) {
        g_story.next = !g_story.file.empty(), g_story.now = false;
    } else if (is("quick_now")) {
        yes = g_story.now = std::exchange(g_story.next, false) && param_number(c, params, name_of("filetype"), 0, f_800f18a8) == kStory;
        if (yes) put_text(c, script, name_of("quick_name"), g_story.file);
    } else if (is("quick_off")) {
        g_story.next = g_story.now = false;
    } else if (is("quick_done")) {
        yes = std::exchange(g_story.now, false);
    } else if (is("has_file")) {
        yes = !g_story.file.empty();
        if (yes) put_text(c, script, name_of("quick_name"), g_story.file);
    } else if (is("forget")) {
        g_story.file.clear();
    } else if (is("autosave_on")) {
        yes = rt::autosave.load(std::memory_order_relaxed) != 0;
    } else if (is("autosave_begin") || is("autosave_end")) {
        g_story.automatic = is("autosave_begin");
    } else if (is("card_busy")) {
        yes = rt::card_state() == rt::CardState::Busy;
    } else if (is("card_failed")) {
        yes = rt::card_state() == rt::CardState::Failed;
    } else if (is("keyboard_open")) {
        rt::KeyboardAsk ask;
        ask.title = param_text(c, params, name_of("title"));
        ask.text = param_text(c, params, name_of("text"));
        ask.min = int(param_number(c, params, name_of("min_length"), 0));
        ask.max = int(param_number(c, params, name_of("max_length"), 20));
        ask.plain = is("plain");
        rt::keyboard_open = true;
        yes = rt::keyboard_ask && rt::keyboard_ask(ask);
        if (!yes) rt::keyboard_open = false;
    } else if (is("keyboard_closed")) {
        yes = !rt::keyboard_open.load();
    } else if (is("keyboard_text") || is("keyboard_cancelled")) {
        const std::lock_guard<std::mutex> lock(g_typed.mutex);
        yes = g_typed.accepted == is("keyboard_text");
        if (yes && g_typed.accepted) put_text(c, script, name_of("typed"), g_typed.text);
    }
    c.r[3] = yes;
}

// ---- Rumble ----

// r3: a controller, r4: 0 the small motor or 1 the large one, r5: percent. The GameCube only had on and off.
void shake_pad(Context& c) {
    const uint32_t port = get(c, c.r[3] + 0x10), motor = c.r[4], percent = std::min(c.r[5], 100u);
    if (port < uint32_t(rt::kPads) && motor < 2) {
        const uint16_t old = rt::pad_shake[port].load(std::memory_order_relaxed);
        rt::pad_shake[port].store(motor ? uint16_t((old & 0xFF) | percent << 8) : uint16_t((old & 0xFF00) | percent),
                                  std::memory_order_relaxed);
    }
    f_8000bfd4_exact(c);
}

/// Scripts that the port's own ones stand in for (scripts/port.qs): "x" of the game becomes "port_x".
void rename_script(uint8_t* p) {
    constexpr struct { uint32_t from, to; } kNames[] = {
#define RENAME(name) {name_of(#name), name_of("port_" #name)}
        RENAME(launch_pause_menu_save_game_sequence), RENAME(launch_options_menu_save_game_sequence),
        RENAME(launch_beat_goal_save_game_sequence), RENAME(retry_launch_pause_menu_save_game_sequence),
        RENAME(retry_launch_options_menu_save_game_sequence), RENAME(retry_launch_beat_goal_save_game_sequence),
        RENAME(launch_files_menu), RENAME(mcmess_overwritesuccessful), RENAME(make_sprite_menu_item), RENAME(reset_career),
        RENAME(goal_cam_anim_post_success), RENAME(change_level), RENAME(goal_want_to_save), RENAME(create_onscreen_keyboard)};
#undef RENAME
    uint32_t name;
    std::memcpy(&name, p + 1, 4);
    for (const auto& k : kNames)
        if (k.from == name) std::memcpy(p + 1, &k.to, 4);
}

// r3: the name of a script file, r4: its tokens. The scripts for 4:3 and for black bars become the one for
// 16:9 wherever something runs them, and the line "Screen Mode" of the options is taken out.
void load_script(Context& c) {
    constexpr uint32_t kStandard = 0x25CB2ECCu, kLetterbox = 0x18F43940u, kWide = 0x724B374Du;
    static const bool wide = [] {
        const char* e = std::getenv("FEPOR_WIDE");  // tests: 0 leaves the choice
        return !e || *e != '0';
    }();
    if ((c.r[4] >> 28) == 8) {
        uint8_t before = 0;
        uint32_t script = 0;  // the one that the token is in
        uint8_t* line = at(c, c.r[4]);
        bool drop = false;
        for (uint8_t *p = line, *next; (next = next_token(p)); before = *p, p = next) {
            if (before == 0x23 && *p == 0x16) {
                std::memcpy(&script, p + 1, 4);
                rename_script(p);
            }
            if (*p == 0x17) shorter_wait(p, script);
            if (*p == 0x01 || *p == 0x02) {  // the end of a line
                // It runs an empty script. An "else" without anything in it would hang the game.
                constexpr uint32_t kNothing = name_of("nullscript");
                if (std::exchange(drop, false) && *line == 0x16) std::memcpy(line + 1, &kNothing, 4);
                line = next;
            } else if (*p == 0x1B || *p == 0x1C) {
                drop |= wide && !std::strcmp((const char*)p + 5, "Screen Mode");
                this_console((char*)p + 5, uint32_t(next - p - 5));
            } else if (wide && *p == 0x16 && before != 0x23) {  // a name, but not the script itself
                uint32_t name;
                std::memcpy(&name, p + 1, 4);
                if (name == kStandard || name == kLetterbox) std::memcpy(p + 1, &kWide, 4);
            }
        }
    }
    const uint32_t file = c.r[3], check = c.r[5], names = c.r[6];
    const bool saves = (file >> 28) == 8 && std::strstr((const char*)at(c, file), "memcard.qb");
    f_800f71ac_exact(c);
    if (!saves) return;
    g_story = {};  // the game starts
    Scratch s(c, sizeof kPortScripts + 64);
    constexpr char kFile[] = "scripts\\port.qb";
    std::memcpy(at(c, s.at), kFile, sizeof kFile);
    std::memcpy(at(c, s.at + 32), kPortScripts, sizeof kPortScripts);
    c.r[3] = s.at, c.r[4] = s.at + 32, c.r[5] = check, c.r[6] = names;
    f_800f71ac_exact(c);
}

// ---- Sizes of saves -------------------------------------------------------------------------

// AddString(r3: parameters, r4: name, r5: text). FormatText makes its text at kFormatted: there "13 blocks"
// becomes "104 KB". A block of the card is 8 KB, and a save always fills whole blocks.
void add_text(Context& c) {
    constexpr uint32_t kFormatted = 0x8036D680u;
    if (c.r[5] == kFormatted) {
        char* const text = (char*)at(c, kFormatted);
        for (char* p = text; (p = std::strstr(p, " block"));) {
            char* from = p;
            while (from > text && std::isdigit((unsigned char)from[-1])) from--;
            char* const end = p + (p[6] == 's' ? 7 : 6);
            if (from == p) {
                p = end;
                continue;
            }
            const unsigned kb = unsigned(std::atoi(from)) * 8;
            char size[24];
            if (kb < 1000) std::snprintf(size, sizeof size, "%u KB", kb);
            else std::snprintf(size, sizeof size, "%.1f MB", kb / 1024.);
            const size_t n = std::strlen(size);  // never longer than what it replaces
            if (n > size_t(end - from)) break;
            std::memmove(from + n, end, std::strlen(end) + 1);
            std::memcpy(from, size, n);
            p = from + n;
        }
    }
    f_800f0774_exact(c);
}

// ---- Create-a-Park ---------------------------------------------------------------------------
//
// The bar at the bottom is the fullest of several stores. All of them are larger here, with the memory the
// console did not have. A piece may stand on others and on uneven ground.

constexpr uint32_t kMoreComponents = 76000, kMoreVectors = 18000, kMoreStructs = 17200, kMoreArrays = 7500;
constexpr uint32_t kParkNodes = 24000;      // one for each square a piece covers; the game: 16000
constexpr uint32_t kParkImage = 15000;      // the park in a save file
constexpr uint32_t kParkBuffer = 40960;     // the same while it is written with 8 bytes for each piece
constexpr uint32_t kParkPieces = 0xD80;     // where the pieces begin in it: after the names and the ground
constexpr uint32_t kMostPieces = 2480;      // with 4 bytes each, and all 32 gaps
constexpr uint16_t kPacked = 0x5034;        // at +0xA, which the game leaves 0

void component_pool(Context& c) {
    if (c.r[3] == 84000) c.r[3] += kMoreComponents;
    f_800ef35c_exact(c);
}
void struct_pool(Context& c) {
    if (c.r[3] == 18800) c.r[3] += kMoreStructs;
    f_800ef3c4_exact(c);
}
void vector_pool(Context& c) {
    if (c.r[3] == 9600) c.r[3] += kMoreVectors;
    f_800ef42c_exact(c);
}
void array_pool(Context& c) {
    if (c.r[3] == 7500) c.r[3] += kMoreArrays;
    f_800ef4fc_exact(c);
}
void park_node_pool(Context& c) {
    if (c.r[3] == 16000) c.r[3] = kParkNodes;
    f_801e0988_exact(c);
}
void rail_pools(Context& c) {  // r4: points, r5: rails, r6: those of the pieces themselves, which are fixed
    if (!c.r[6]) c.r[4] *= 3, c.r[5] *= 3;
    f_801d305c_exact(c);
}
void make_region(Context& c) {
    if (c.r[4] == 0xAAE60) c.r[4] = 0xF0000;  // "Park Editor"
    if (c.r[4] == 0xAFC80) c.r[4] += 2 * (4000 * 32 + 2000 * 28);  // "FrontEnd": rail_pools() for a test play
    if (c.r[4] == 0x27C170) c.r[4] += 16 * (kMoreComponents + kMoreVectors + kMoreStructs + kMoreArrays);  // "Script": the pools
    f_8000fa48_exact(c);
}

uint32_t half(Context& c, uint32_t ea) { return uint32_t(*at(c, ea) << 8 | *at(c, ea + 1)); }
void put_half(Context& c, uint32_t ea, uint32_t v) { *at(c, ea) = uint8_t(v >> 8), *at(c, ea + 1) = uint8_t(v); }

/// f(piece) for the pieces the player placed, oldest first. Flags: 4 placed, 8 ground, 0x100 fence.
template <class F> void park_pieces(Context& c, uint32_t map, F f) {
    for (uint32_t n = get(c, map + 0x80); n; n = get(c, n + 0xC))
        if (const uint32_t piece = get(c, n + 8); (get(c, piece + 8) & 0x10C) == 4) f(piece);
}

struct ParkUse {
    uint32_t pieces = 0, nodes = 0;
};
ParkUse park_use(Context& c, uint32_t map) {
    ParkUse u;
    for (uint32_t n = get(c, map + 0x80); n; n = get(c, n + 0xC)) {
        const uint32_t piece = get(c, n + 8);
        u.pieces += (get(c, piece + 8) & 0x10C) == 4;
        u.nodes += 1 + *at(c, piece + 3) * *at(c, piece + 5);
    }
    return u;
}

#ifndef __SWITCH__
void can_place(Context& c);
// Tests: FEPOR_PARK_FILL=n puts n pieces of all kinds into the park, everywhere and on top of each other, as
// the button does it. The log then tells how full everything is.
void fill_park(Context& c, uint32_t map, float full) {
    static int left = [] { const char* e = std::getenv("FEPOR_PARK_FILL"); return e ? std::atoi(e) : 0; }();
    static int calls = 0, refused = 0;
    static uint32_t seed = 1;
    if (!std::getenv("FEPOR_PARK_FILL")) return;
    const Context before = c;
    calls++;
    const auto random = [](uint32_t n) { return (seed = seed * 1103515245u + 12345u) / 65536u % n; };
    const uint32_t sets = get(c, map + 0x6A5C);
    const uint32_t bar = get(c, c.r[13] - 0x770C);
    if (bar) putf(c, bar + 0xAC, std::max(getf(c, bar + 0xAC), full));  // the game is about to do this itself
    const int each = std::getenv("FEPOR_PARK_SMALL") ? 400 : bar && getf(c, bar + 0xAC) > .8f ? 1 : 40;  // the bar is measured once per frame
    for (int i = 0; calls > 300 && left > 0 && i < each; i++) {
        left--;
        const uint32_t set = map + 0x353C + (4 + random(sets - 5)) * 0x154, count = get(c, set + 0x148);
        if (!count) continue;
        Scratch s(c, 64);
        c.r[3] = map, c.r[4] = get(c, set + 8 + random(count) * 8), c.r[5] = 0;
        f_801db150(c);
        const uint32_t kind = c.r[3];
        if (!kind) continue;
        const uint8_t *const all = at(c, map + 0x352C), w = *at(c, kind + 3), l = *at(c, kind + 5);
        uint8_t* const cell = at(c, s.at);
        cell[0] = uint8_t(all[0] + random(all[3])), cell[1] = uint8_t(random(3)), cell[2] = uint8_t(all[2] + random(all[5]));
        cell[3] = w, cell[4] = *at(c, kind + 4), cell[5] = l;
        if (std::getenv("FEPOR_PARK_SMALL") && w * l > 1) continue;
        if (cell[0] + w > all[0] + all[3] || cell[2] + l > all[2] + all[5]) continue;
        if (std::getenv("FEPOR_PARK_LOG") && get(c, kind + 8) & 0x2000) std::fprintf(stderr, "skipped by loading: set %u (%08x) kind %08x flags %x\n", (set - map - 0x353C) / 0x154, get(c, set), get(c, kind + 0x34), get(c, kind + 8));
        c.r[3] = map, c.r[4] = s.at, c.r[5] = 0;
        can_place(c);
        if (!c.r[3]) {
            refused++;
            continue;
        }
        const auto now = [] { return std::chrono::steady_clock::now(); };
        const auto t0 = now();
        c.r[3] = map, c.r[4] = kind, c.r[5] = 0;
        f_801db240(c);
        const uint32_t piece = c.r[3];
        c.r[3] = map, c.r[4] = s.at, c.r[5] = piece;
        f_801dba68(c);
        const auto t1 = now();
        if (i == each - 1 || !left) c.r[3] = map, c.r[4] = 0, f_801da4c4(c);
        const std::chrono::duration<float, std::milli> put_in = t1 - t0, built = now() - t1;
        if (std::getenv("FEPOR_PARK_LOG") && built.count() > 0.01f) std::fprintf(stderr, "time: put %.1f ms, build %.1f ms\n", put_in.count(), built.count());
    }
    if (calls % 60 == 0 || (std::getenv("FEPOR_PARK_LOG") && calls > 300)) {
        const uint32_t manager = get(c, c.r[13] - 0x7F74), editor = get(c, c.r[13] - 0x770C);
        const auto room = [&](uint32_t heap) {
            c.r[3] = get(c, heap + 0x34);
            f_8000faf8(c);
            return c.r[3] / 1024;
        };
        const ParkUse u = park_use(c, map);
        uint32_t sum = 0;  // of what the player placed: the same after saving and loading
        park_pieces(c, map, [&](uint32_t p) { sum += (get(c, p + 0x34) ^ get(c, p + 0xC) << 5) * (at(c, p)[0] * 64u + at(c, p)[2] + at(c, p)[1] * 4096u + 1); });
        const uint32_t gen = get(c, map), parts = get(c, gen + 0x478), points = get(c, gen + 0x470), rails = get(c, gen + 0x474);
        std::fprintf(stderr, "park: components %.3f vectors %.3f points %u rails %u\n", (parts * 7 + points * 9 + rails - 1180.) / (43770 + kMoreComponents - 1180),
                     (2. * (parts + points) - 1156) / (7721 + kMoreVectors - 1156), points, rails);
        std::fprintf(stderr, "park: %u pieces (%08x), %u nodes, %d refused, bar %.3f, free: main %u KB, park %u KB, frame %llu\n", u.pieces, sum, u.nodes, refused,
                     editor ? getf(c, editor + 0xAC) : -1, room(get(c, manager + 0xD8)), room(get(c, get(c, map) + 0x24)), (unsigned long long)rt::g_stats.game_frames);
    }
    c = before;
}
#endif

// Generator::GetResourceSize(r3: generator, r4: name)
void park_limit(Context& c) {
    const std::string_view name = (const char*)at(c, c.r[4]);
    const Context before = c;
    f_801d41b0_exact(c);
    if (name == "max_components") c.r[3] += kMoreComponents;
    if (name == "max_vectors") c.r[3] += kMoreVectors;
    if (name == "max_dma_pieces") {
        // The console's list of things to draw has no such end here. What does end stands in for it: the
        // room for pieces in a save, and the nodes. +0x94 of the map is what the caller divides by this.
        const Context after = c;
        c = before;
        f_801dcc40(c);
        const uint32_t map = c.r[3];
        // Playing needs memory for the rails, measured as 41 bytes for each point and 1.4% of its square; and
        // 700 KB for the rest. The console only kept 1 MB, enough for the few points it could have.
        c.r[3] = get(c, get(c, get(c, c.r[13] - 0x7F74) + 0xD8) + 0x34);
        f_8000faf8(c);
        const float room = float(c.r[3]), points = float(get(c, get(c, map) + 0x470));
        c = after;
        const float needed = 700e3f + 1.1f * (42 * points + .0144f * points * points);
        constexpr float kEmptyPark = 9.5e6f;
        const float memory = (kEmptyPark - room) / (kEmptyPark - needed);
        const ParkUse u = park_use(c, map);
        const float full = std::max({float(u.pieces) / kMostPieces, float(u.nodes) / (kParkNodes - 2000), memory});
#ifndef __SWITCH__
        fill_park(c, map, full);
#endif
        c.r[3] = uint32_t(std::min(float(get(c, map + 0x94)) / std::max(full, .001f), 1e6f));
    }
}

void make_park_map(Context& c) {
    f_801d95e0_exact(c);
    const Context after = c;
    const uint32_t map = c.r[3], small = get(c, map + 0x6A60);
    c.r[3] = kParkBuffer;
    f_800096d4(c);
    const uint32_t large = c.r[3];
    std::memset(at(c, large), 0, kParkBuffer);
    std::memcpy(at(c, large), at(c, small), kParkImage);
    put(c, map + 0x6A60, large);
    c.r[3] = small;
    f_80009704(c);
    c = after;
}

/// The checksum at the front of a park.
void sign_park(Context& c, uint32_t image) {
    const Context before = c;
    c.r[3] = image + 4;
    c.r[4] = kParkImage - 4;
    f_8000a324(c);
    const uint32_t sum = c.r[3];
    c = before;
    put(c, image, sum);
}

// A piece: number 0-9, x 10-17, z 18-25; then turn 0-1, height + 16 2-6. Packed: number 0-9, x 10-15,
// z 16-21, turn 22-23, height 24-28.
void pack_park(Context& c, uint32_t image) {
    const uint32_t n = half(c, image + 0x10), from = image + kParkPieces, gaps = half(c, image + 4) - kParkPieces - n * 8;
    for (uint32_t i = 0; i < n; i++) {
        const uint32_t a = get(c, from + i * 8), b = get(c, from + i * 8 + 4);
        put(c, from + i * 4, (a & 0x3FF) | (a >> 10 & 63) << 10 | (a >> 18 & 63) << 16 | (b & 3) << 22 | (b >> 2 & 31) << 24);
    }
    std::memmove(at(c, from + n * 4), at(c, from + n * 8), gaps);
    const uint32_t size = kParkPieces + n * 4 + gaps;
    std::memset(at(c, image + size), 0, kParkBuffer - size);
    put_half(c, image + 4, size);
    put_half(c, image + 0xA, kPacked);
    sign_park(c, image);
}
void unpack_park(Context& c, uint32_t image) {
    const uint32_t n = std::min(half(c, image + 0x10), kParkImage / 4), from = image + kParkPieces;
    const uint32_t gaps = half(c, image + 4) - kParkPieces - n * 4;
    if (gaps > kParkImage || kParkPieces + n * 8 + gaps > kParkBuffer) return;
    std::memmove(at(c, from + n * 8), at(c, from + n * 4), gaps);
    for (uint32_t i = n; i--;) {
        const uint32_t v = get(c, from + i * 4);
        put(c, from + i * 8, (v & 0x3FF) | (v >> 10 & 63) << 10 | (v >> 16 & 63) << 18);
        put(c, from + i * 8 + 4, (v >> 22 & 3) | (v >> 24 & 31) << 2);
    }
    put_half(c, image + 4, kParkPieces + n * 8 + gaps);
    put_half(c, image + 0xA, 0);
}

// The park as it goes into a save. The game never looks whether it fits. One that does stays as it was.
void write_park(Context& c) {
    const uint32_t map = c.r[3], image = get(c, map + 0x6A60);
    const bool write = !(get(c, map + 0x6A64) & 4);
    if (write) std::memset(at(c, image + kParkImage), 0, kParkBuffer - kParkImage);
    f_801df950_exact(c);
#ifndef __SWITCH__
    if (write && std::getenv("FEPOR_PARK_FILL")) {
        std::fprintf(stderr, "write_park: %u in the park, %u in the save\n", park_use(c, map).pieces, half(c, image + 0x10));
        park_pieces(c, map, [&](uint32_t q) { std::fprintf(stderr, "WR %d %d %d %u %08x\n", at(c, q)[0], int8_t(at(c, q)[1]), at(c, q)[2], get(c, q + 0xC), get(c, q + 0x34)); });
    }
#endif
    if (write && half(c, image + 4) > kParkImage) pack_park(c, image);
}
void read_park(Context& c) {
    const uint32_t image = get(c, c.r[3] + 0x6A60);
    const bool packed = half(c, image + 0xA) == kPacked && half(c, image + 6) == 20004;
    if (packed) unpack_park(c, image);
#ifndef __SWITCH__
    const uint32_t map = c.r[3];
#endif
    f_801dfe40_exact(c);
#ifndef __SWITCH__
    if (std::getenv("FEPOR_PARK_FILL")) {
        std::fprintf(stderr, "read_park: %u in the save, %u in the park\n", half(c, image + 0x10), park_use(c, map).pieces);
        park_pieces(c, map, [&](uint32_t q) { std::fprintf(stderr, "RD %d %d %d %u %08x\n", at(c, q)[0], int8_t(at(c, q)[1]), at(c, q)[2], get(c, q + 0xC), get(c, q + 0x34)); });
    }
#endif
    if (packed) pack_park(c, image);
}

// CanPlacePiecesIn(r3: map, r4: squares, r5: whatever the ground is like). Not in the game: pieces in the
// way and ground that is not level do not matter. Outside the park and a full park still do.
void can_place(Context& c) {
    const uint32_t map = c.r[3], editor = get(c, c.r[13] - 0x770C);
    if ((editor && getf(c, editor + 0xAC) >= 1) || park_use(c, map).pieces >= kMostPieces) {
        c.r[3] = 0;
        return;
    }
    f_801dcc94(c);  // is it outside?
    c.r[3] = !c.r[3];
}

// CCursor::AttemptStamp(r3: cursor). The same piece once more in the same place would only hide in the first.
void place_at_cursor(Context& c) {
    const uint32_t cursor = c.r[3], map = get(c, cursor + 8), kind = get(c, cursor + 0x50);
    bool twice = false;
    if (kind)
        park_pieces(c, map, [&](uint32_t piece) {
            twice |= !std::memcmp(at(c, piece), at(c, cursor + 0x10), 3) && get(c, piece + 0x34) == get(c, kind + 0x34) &&
                     !((get(c, piece + 0xC) ^ get(c, cursor + 0x44)) & 3);
        });
    if (twice) c.r[3] = 0;  // the game makes its buzz
    else f_801e4644_exact(c);
}

// The button to delete takes the newest of the pieces at the cursor, not all of them.
bool erasing = false;
void erase_at_cursor(Context& c) {
    erasing = true;
    f_801e473c_exact(c);
    erasing = false;
}
void erase_pieces(Context& c) {  // r3: map, r4: squares
    constexpr uint32_t kStays = 0x200;
    std::vector<uint32_t> others;
    if (std::exchange(erasing, false)) {
        const uint8_t* const s = at(c, c.r[4]);
        park_pieces(c, c.r[3], [&](uint32_t piece) {
            const uint8_t* const p = at(c, piece);
            if (p[0] < s[0] + s[3] && s[0] < p[0] + p[3] && p[2] < s[2] + s[5] && s[2] < p[2] + p[5] && !(get(c, piece + 8) & kStays))
                others.push_back(piece);
        });
        if (!others.empty()) others.pop_back();
    }
    for (const uint32_t piece : others) put(c, piece + 8, get(c, piece + 8) | kStays);
    f_801db708_exact(c);
    for (const uint32_t piece : others) put(c, piece + 8, get(c, piece + 8) & ~kStays);
}

// ---- Start ---------------------------------------------------------------------------------

bool logo_seen[3];  // atvi, nslogo, intro: since the game started

// Makes the screen. The flag asks for 16:9.
void start_screen(Context& c) {
    // Tests: FEPOR_WIDE=0 starts in 4:3.
    const char* wide = std::getenv("FEPOR_WIDE");
    put(c, 0x8034E474u, !wide || *wide != '0');
    // Messages of the program itself: errors of the disc, names of the cards.
    for (const auto [from, to] : {std::pair{0x802D9C00u, 0x802DA000u}, std::pair{0x802E2C98u, 0x802E2D00u}})
        for (uint32_t ea = from; ea < to;) {
            const uint32_t n = uint32_t(strlen((const char*)at(c, ea))) + 1;
            if (n > 8 && ea + n <= to) this_console((char*)at(c, ea), n);
            ea += n;
        }
    std::fill(std::begin(logo_seen), std::end(logo_seen), false);
    f_8005a5a0_exact(c);
}

// The game takes a console with more than 24 MB for one of its developers, and shows their menus and unlocks all
// levels. This one has 32, for the parks.
void find_console(Context& c) {
    f_80014c28_exact(c);
#ifndef __SWITCH__
    static const bool developer = std::getenv("FEPOR_DEVELOPER") != nullptr;  // for the tests
    if (developer) return;
#endif
    put(c, 0x8040508Cu, 1);
}

// The console runs its processor faster while a loading picture is up (runtime_main.cpp).
std::chrono::steady_clock::time_point loading_since = std::chrono::steady_clock::now();
void show_loading(Context& c) {
    if (!rt::loading.load(std::memory_order_relaxed)) loading_since = std::chrono::steady_clock::now();
    rt::loading.store(true, std::memory_order_relaxed);
    f_8004c604_exact(c);
}
void hide_loading(Context& c) {
    f_8004c69c_exact(c);
    if (rt::loading.load(std::memory_order_relaxed))
        rt::log_printf("loading: %.2f s\n", std::chrono::duration<double>(std::chrono::steady_clock::now() - loading_since).count());
    rt::loading.store(false, std::memory_order_relaxed);
}

// PlayMovie of the scripts. Those of the start are skipped once each: the menu can still show them.
void play_film(Context& c) {
#ifndef __SWITCH__
    static const char* const test = std::getenv("FEPOR_SKIP");
    if (test) rt::skip_films = std::atoi(test);
#endif
    const Context before = c;
#ifndef __SWITCH__
    // Tests: FEPOR_FILMS=muska,koston plays these first.
    if (static const char* list = std::getenv("FEPOR_FILMS"); list) {
        std::string all = std::exchange(list, nullptr);
        for (size_t i = 0; i < all.size();) {
            const std::string one = all.substr(i, all.find(',', i) - i);
            i += one.size() + 1;
            Scratch s(c, 64);
            std::strcpy((char*)at(c, s.at), one.c_str());
            std::fprintf(stderr, "film test: %s from frame %llu\n", one.c_str(), (unsigned long long)rt::g_stats.game_frames);
            c.r[3] = s.at;
            f_800ee598(c);
            c = before;
        }
        std::fprintf(stderr, "film test: end at frame %llu\n", (unsigned long long)rt::g_stats.game_frames);
    }
#endif
    std::string name;
    {
        Scratch s(c, 64);
        c.r[4] = 0;
        c.r[5] = s.at;
        c.r[6] = 0;
        f_800f1cfc(c);
        const uint32_t text = c.r[3] ? get(c, s.at) : 0;
        if (text) name = (const char*)at(c, text);
        c = before;
    }
    for (char& l : name) l = char(std::tolower((unsigned char)l));
    constexpr const char* kFirst[] = {"atvi", "nslogo", "intro"};
    const int skip = rt::skip_films.load(std::memory_order_relaxed);  // 0 none, 1 the logos, 2 all
    for (int i = 0; i < 3; i++) {
        if (name.find(kFirst[i]) == std::string::npos) continue;
        const bool first = !std::exchange(logo_seen[i], true);
        if (!first || skip < (i == 2 ? 2 : 1)) break;
        rt::log_printf("film: %s skipped\n", name.c_str());
        c.r[3] = 1;
        return;
    }
    rt::log_printf("film: %s\n", name.c_str());
    const bool was_loading = rt::loading.exchange(false, std::memory_order_relaxed);
    f_80115b78_exact(c);
    if (was_loading) rt::loading.store(true, std::memory_order_relaxed);
}

// r3: the manager (its next level is at 3ac), r4: the name of the level, a checksum.
void launch_level(Context& c) {
    // Tests: FEPOR_LEVEL=ny replaces New Jersey, where free skate starts, and the bedroom of the story.
    if (const char* level = std::getenv("FEPOR_LEVEL"); level && (c.r[4] == 0xF6C822D4u || c.r[4] == 0xA368B4F1u)) {
        uint32_t crc = ~0u;
        for (const char l : "load_" + std::string(level)) {
            crc ^= uint8_t(l);
            for (int i = 0; i < 8; i++) crc = crc >> 1 ^ (crc & 1 ? 0xEDB88320u : 0);
        }
        put(c, c.r[3] + 0x3AC, c.r[4] = crc);
    }
    rt::log_printf("level: %08x\n", c.r[4]);
    level_loading = c.r[4] != 0x9F2BAFB7u;  // the shop behind the menus
    f_80137948_exact(c);
}

// ---- Text ---------------------------------------------------------------------------------
//
// In 16:9 the game stretches its 640 wide menus over the whole picture. Text is made narrower
// here where it is measured and where it is drawn, so that menus lay themselves out with it.
//
// Pictures of buttons are characters: \\b3 the button A, \\m0 the button that means "accept".
// The first kind names buttons to skate with (but for the tools with a line of help), so it
// follows the layout above; the second one only is in menus.

constexpr uint32_t kMostText = 1024;
bool raw_meta = false;

// The characters menu_glyph() gives to the buttons 0 to 3 and 9.
constexpr char kMenuGlyph[] = "wxyz";
constexpr char kMenuZ = 'v';

void menu_glyph(Context& c) {
    const char what = (char)*at(c, c.r[3]);
    f_80045ca0_exact(c);
    // Spine transfer and its like: L + R on the GameCube, R2 on the PlayStation 2.
    if (what == 'l') c.r[3] = 'h';
    if (raw_meta) return;
    if (c.r[3] >= '0' && c.r[3] <= '3') c.r[3] = kMenuGlyph[c.r[3] - '0'];
    else if (c.r[3] == '9') c.r[3] = kMenuZ;
}

/// A line of help of a tool, with buttons that are read like those of a menu.
bool tool_help(const char* text) {
    const char* p = std::strrchr(text, '=');
    if (!p) return false;
    while (*++p == ' ') {}
    for (const char* word : {"Toggle", "Delete", "Snap", "Grab", "Undo", "Zoom", "End", "Back", "Quit", "Raise", "Lower",
                             "Rotate", "Expand", "Contract", "Adjust"})
        if (!std::strncmp(p, word, std::strlen(word))) return true;
    return false;
}

/// Copies text with other buttons to r1 of the scratch. False when there is nothing to change.
bool other_buttons(Context& c, uint32_t text, char* out) {
    if (!text) return false;
    const char* in = (const char*)at(c, text);
    const char* first = std::strchr(in, '\\');
    if (!first || std::strlen(in) > kMostText / 2) return false;
    const bool play = !tool_help(in);
    char* const end = out + kMostText - 16;
    bool changed = false;
    while (*in && out < end) {
        if (*in != '\\' || (in[1] != 'b' && in[1] != 'B') || !in[2]) {
            *out++ = *in++;
            continue;
        }
        const char is = in[2];
        *out++ = '\\';
        *out++ = 'b';
        in += 3;
        if (is >= 'v' && is <= 'z') {
            *out++ = is == kMenuZ ? '9' : char('0' + is - 'w');
            changed = true;
        } else if (play && is >= '0' && is <= '3') {
            *out++ = "2031"[is - '0'];  // triangle X, square Y, circle A, cross B
            changed = true;
        } else if (play && is == '9') {  // off the board
            *out++ = 'i';  // L + R
            changed = true;
        } else *out++ = is;
    }
    *out = 0;
    return changed;
}

// The buttons X and Y are kidneys on the GameCube. Those of the Switch have the size of the others.
void round_buttons(Context& c) {
    const uint32_t font = get(c, 0x804054B0u);
    if (!font) return;
    const uint32_t table = get(c, font + 8);
    if (get(c, table + 0x10) != 0x00200016u) return;  // done, or another font
    const auto set = [&](uint32_t glyph, float x, float y, uint32_t above = 0x16) {
        constexpr float kSize = 21;
        putf(c, table + glyph * 24, x / 256);
        putf(c, table + glyph * 24 + 4, y / 64);
        putf(c, table + glyph * 24 + 8, (x + kSize) / 256);
        putf(c, table + glyph * 24 + 12, (y + kSize) / 64);
        put(c, table + glyph * 24 + 16, 0x00150015u);
        put(c, table + glyph * 24 + 20, above << 16);
    };
    set(0, 6.5f, 1.5f);
    set(2, 57, 1.5f);
    set(16, 207.5f, 33.5f, 0x13);  // no picture of these on the GameCube: button_pictures.cpp draws ZL and ZR there
    set(17, 232.5f, 33.5f, 0x13);
}

// r3: the font, r4: the text, r5 and r6: its size.
void measure_text(Context& c) {
    round_buttons(c);
    Scratch s(c, kMostText);
    if (other_buttons(c, c.r[4], (char*)at(c, s.at))) c.r[4] = s.at;
    raw_meta = true;
    f_8007426c_exact(c);
    raw_meta = false;
}


// ---- The flat pictures in 16:9. The game lays them out on 640 units and stretches those over the whole
// width. Text and sprites are drawn 3/4 as wide instead, towards one point: the middle for menus, which
// gives the game's own 4:3 layout, and the edge of the screen for the parts of the display that sit there.
// Rows of tiles and pictures as wide as the screen stay as they are.

struct Place {
    float towards = 320;
    bool keep = false;
    bool over = false;  // not drawn any more
    bool own = false;  // sprites: towards their own middle, for marks on something as wide as the screen
    uint32_t element = 0;
};
std::unordered_map<uint32_t, Place> places;  // by address of the text or sprite
bool narrow = false;
float narrow_towards = 0;

/// "Saving...": two seconds. Cutscenes stop the script that takes it away.
bool corner_over(uint32_t element) {
    static uint32_t shown = 0;
    static uint64_t since = 0, last = 0;
    const uint64_t now = rt::g_stats.game_frames;
    if (element != shown || now - last > 5) shown = element, since = now;
    last = now;
    return now - since > 120;
}

/// Goes through the screen elements: next sibling at 60, first child at 54, name at 18, place at 8C, width at 150.
void find_places(Context& c, uint32_t first, Place place, int depth, float left, int& most) {
    const auto ok = [](uint32_t p) { return p >= 0x80400000u && p < 0x82000000u && !(p & 3); };
    for (uint32_t e = first; ok(e) && --most > 0; e = get(c, e + 0x60)) {
        Place here = place;
        float edge = left;
        here.element = e;
        switch (const uint32_t name = get(c, e + 0x18)) {
        case name_of("player1_panel_container"):
        case name_of("player2_panel_container"):
            edge = getf(c, e + 0x8C);
            here.towards = edge + .5f * getf(c, e + 0x150);
            break;
        case name_of("the_score"):
        case name_of("the_score") + 1:
        case name_of("minigame_timer"): here.towards = left; break;
        case name_of("current_goal"):
        case name_of("current_goal_key_combo_text"):
        case name_of("cash_goal_sprite"):
        case name_of("cash_text"):
        case name_of("goal_points_text"): here.towards = 640; break;
        case name_of("port_corner"): here.over = corner_over(e); break;
        case name_of("level_select_map_anchor"):  // the map of the world, with a mark on the city
        case name_of("black_bg"):
        case name_of("blue_bg"):
        case name_of("piece_slider_container"):
        case name_of("cloud_anchor"):
        case name_of("mm_building"):
        case name_of("top_block_anchor"):
        case name_of("bottom_block_anchor"):
        case name_of("top_bar_anchor"):
        case name_of("grunge_anchor"): here.keep = true; break;
        case name_of("selected_level_star"):
        case name_of("selected_level_star2"):
            here.keep = false;
            here.own = true;
            break;
        case name_of("piece_menu_container"):  // create-a-park: the models of the pieces are not flat and stay where they are
            here.towards = 418;
            here.own = true;
            break;
        case name_of("set_menu_container"): here.towards = 230; break;
        case name_of("helper_text_anchor"):
            here.towards = 320;
            here.own = false;
            break;
        default: (void)name;
        }
        if (const uint32_t p = get(c, e + 0x168); ok(p))
            if (const uint32_t sprite = get(c, p + 0x40); ok(sprite) && get(c, sprite + 0xC) == 0x80253EE8u) places[sprite] = here;
        if (const uint32_t list = get(c, e + 0x170); ok(list))
            for (uint32_t i = 0, n = std::min(get(c, e + 0x178), 64u); i < n; i++)
                if (const uint32_t p = get(c, list + 4 * i); ok(p) && get(c, p + 0x58) == 0x80253BC8u) places[p + 0x4C] = here;
        if (depth < 24) find_places(c, get(c, e + 0x54), here, depth + 1, edge, most);
    }
}

Place place_of(Context& c, uint32_t it) {
    static uint64_t frame = ~0ull;
    if (frame != rt::g_stats.game_frames) {
        frame = rt::g_stats.game_frames;
        places.clear();
        int most = 4000;
        if (const uint32_t manager = get(c, 0x80405328u); manager >= 0x80400000u && manager < 0x82000000u) find_places(c, get(c, manager + 0x4C), {}, 0, 0, most);
    }
    const auto found = places.find(it);
    return found != places.end() ? found->second : Place{};
}

/// What the game hides beside the screen must stay there: it only shrinks towards that edge.
float hidden_side(float left, float right, float towards) { return right <= 0 ? 0 : left >= 640 ? 640 : towards; }

/// GXPosition3f of the flat pictures and a few others: f1 is x.
void place_corner(Context& c) {
    if (narrow) c.f[1].x = c.f[1].y = float(narrow_towards + (c.f[1].x - narrow_towards) * .75);
    f_8001c8b4_exact(c);
}

// r3: what to draw. Its text is at 14.
void draw_text(Context& c) {
    const uint32_t it = c.r[3], text = get(c, it + 0x14);
    {
        Scratch s(c, kMostText);
        if (other_buttons(c, text, (char*)at(c, s.at))) put(c, it + 0x14, s.at);
#ifndef __SWITCH__
        static const bool log = std::getenv("FEPOR_TEXT_LOG") != nullptr;  // text with buttons, as it was and as drawn
        static const bool every = log && !std::strcmp(std::getenv("FEPOR_TEXT_LOG"), "all");
        if (static std::string last; every && text && last.find("\n" + std::string((const char*)at(c, text)) + "\n") == std::string::npos) {
            last = "\n" + std::string((const char*)at(c, text)) + last.substr(0, 400);
            if (last.back() != '\n') last += '\n';
            std::fprintf(stderr, "says: %s\n", (const char*)at(c, text));
        }
        if (log && get(c, it + 0x14) != text) std::fprintf(stderr, "text: %s -> %s\n", (const char*)at(c, text), (const char*)at(c, s.at));
#endif
#ifndef __SWITCH__
        void log_2d(Context&, const char*, uint32_t, float, float, float, float, const char*);
        if (text) log_2d(c, "text", it, getf(c, it + 0x18), getf(c, it + 0x1C), 0, 0, (const char*)at(c, text));
#endif
        if (rt::wide_picture() && text && *at(c, text)) {
            const Place place = place_of(c, it);
            if (place.over) {
                put(c, it + 0x14, text);
                return;
            }
            narrow = !place.keep;
            narrow_towards = hidden_side(getf(c, it + 0x18), getf(c, it + 0x18) + 40, place.towards);
        }
        f_80074508_exact(c);
        narrow = false;
    }
    put(c, it + 0x14, text);
}

#ifndef __SWITCH__
// Tests: FEPOR_2D_LOG=n lists the 2D things of every nth frame, with the names of their elements (tools/names2d.py).
void log_2d(Context& c, const char* kind, uint32_t it, float x, float y, float w, float h, const char* text) {
    static const uint64_t every = std::getenv("FEPOR_2D_LOG") ? std::strtoull(std::getenv("FEPOR_2D_LOG"), nullptr, 10) : 0;
    if (!every || rt::g_stats.game_frames % every) return;
    const auto ok = [](uint32_t p) { return p >= 0x80400000u && p < 0x82000000u && !(p & 3); };
    std::string chain;
    const Place place = place_of(c, it);
    char b[40];
    std::snprintf(b, sizeof b, " to %.0f%s", place.towards, place.keep ? " keep" : "");
    chain = b;
    for (uint32_t up = place.element; up; up = get(c, up + 0x48)) std::snprintf(b, sizeof b, " %08x", get(c, up + 0x18)), chain += b;
    if (static bool once = false; std::getenv("FEPOR_2D_RAM") && !std::strncmp(text, "0", 2) && !std::exchange(once, true)) {
        std::fprintf(stderr, "2dram: %08x\n", it);
        if (FILE* f = std::fopen("ram.bin", "wb")) std::fwrite(c.ram, 1, kRamSize, f), std::fclose(f);
    }
    std::fprintf(stderr, "2d: %llu %s x %.1f..%.1f y %.1f..%.1f %s| %s\n", (unsigned long long)rt::g_stats.game_frames, kind, x, x + w, y, y + h, text, chain.c_str());
}
#endif

// r3: the sprite. Texture at 10, or its size at 1C; place at 14, scale at 20, centre at 28, turned by 30, colour at 34.
void draw_sprite(Context& c) {
    const uint32_t s = c.r[3], t = get(c, s + 0x10), size = get(c, t ? t + 4 : s + 0x1C);
    if (!*at(c, s + 0x37)) return;
    const float sx = std::abs(getf(c, s + 0x20)), w = float(size >> 16) * sx, x = getf(c, s + 0x14) - getf(c, s + 0x28) * sx;
#ifndef __SWITCH__
    {
        const float sy = std::abs(getf(c, s + 0x24));
        char b[64];
        std::snprintf(b, sizeof b, "%ux%u rot %.2f rgba %08x ", size >> 16, size & 0xFFFF, getf(c, s + 0x30), get(c, s + 0x34));
        log_2d(c, "sprite", s, x, getf(c, s + 0x18) - getf(c, s + 0x2C) * sy, w, float(size & 0xFFFF) * sy, b);
    }
#endif
    if (rt::wide_picture() && (x > 1 || x + w < 639)) {
        const Place place = place_of(c, s);
        narrow = !place.keep;
        narrow_towards = hidden_side(x, x + w, place.own ? x + .5f * w : place.towards);
        if (w >= 128 && std::abs(x) < 1) narrow_towards = 0;  // a backdrop at the edge
        if (w >= 128 && std::abs(x + w - 640) < 1) narrow_towards = 640;
    }
    f_80079cb0_exact(c);
    narrow = false;
}
}  // namespace

void fepor::rt::keyboard_answer(bool accepted, std::string text) {
    {
        const std::lock_guard<std::mutex> lock(g_typed.mutex);
        g_typed.accepted = accepted, g_typed.text = std::move(text);
    }
    keyboard_open = false;
}
