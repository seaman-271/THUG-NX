// SPDX-License-Identifier: GPL-2.0-or-later
// Headless PC harness for the portable runtime (phase P2/P3): loads a GameCube ISO
// (out/game.iso), boots the recompiled game and runs it for a time limit.
// Mirrors the reference game binary's environment knobs where they apply:
//   --iso PATH        disc image (default: $FEPOR_ISO or out/game.iso)
//   --card PATH       memory card .raw for slot A (default: $FEPOR_MEMCARD_A; "none" = no card)
//   --seconds N       run time limit (default: $FEPOR_SECONDS or 20)
//   --frames N        stop after N game frames (default: $FEPOR_FRAMES, 0 = off)
//   FEPOR_TRACE=hw,calls,irq,vi,di,switch,gxstats
//   FEPOR_WATCHDOG=N  after N s print where the guest is and exit 124
//   FEPOR_PAD=...     pad script (handled inside Si, by retrace count;
//                     FEPOR_PAD_CLOCK=frames counts presented game frames)
//   FEPOR_RENDER=off  use the counting GX sink only (default: software renderer)
//   FEPOR_DUMP_FRAMES=dir, FEPOR_DUMP_EVERY=n  PPM frame dumps from the renderer
//   FEPOR_DUMP_TEV=dir  dump each TEV -> GLSL shader variant (frag_<key>.glsl,
//                     vert_<n_uv>.glsl) for tools/tev-check.sh; works with or
//                     without the software renderer (with FEPOR_RENDER=off the
//                     run is fast: draws are only counted and dumped)
#include <pthread.h>
#include <signal.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <cstring>
#include <filesystem>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "tev_dump_sink.h"

#include "fepor/dispatch.h"
#include "fepor/rt.h"

namespace fepor_nx { void loading_art(uint32_t* argb); }
namespace {

fepor::rt::Disc g_disc;
std::atomic<bool> g_done{false};

// FEPOR_WAV=path: the game's sound as raw signed 16-bit stereo, and its loudness in the log.
struct RawSound : fepor::rt::AudioSink {
    std::FILE* f; uint64_t total = 0, loud = 0; double power = 0; uint32_t last_rate = 0;
    explicit RawSound(const char* path) : f(std::fopen(path, "wb")) {}
    void push(uint32_t rate, const int16_t* s, size_t count) override {  // count: WavSink units as given
        if (rate != last_rate) std::fprintf(stderr, "sound: %u Hz\n", last_rate = rate);
        if (f) std::fwrite(s, 2, count, f), std::fflush(f);
        for (size_t i = 0; i < count; i++) loud += s[i] > 300 || s[i] < -300;
        total += count;
    }
};

std::string env_or(const char* name, const char* fallback) {
    const char* v = std::getenv(name);
    return (v && *v) ? v : fallback;
}

[[noreturn]] void finish(int code, const char* why) {
    bool expected = false;
    if (!g_done.compare_exchange_strong(expected, true)) {
        // Another reporter is already printing; wait until it exits the process.
        for (;;) std::this_thread::sleep_for(std::chrono::seconds(10));
    }
    const fepor::rt::Machine& m = fepor::rt::machine();
    const fepor::rt::GxStats gx = m.hw.gx_stats();
    std::fprintf(
        stderr,
        "host: %s after %.2f s: retraces=%llu game_frames=%llu switches=%llu draws=%llu copies=%llu unknown=%llu\n",
        why, (double)fepor::rt::now_ns() / 1e9, (unsigned long long)fepor::rt::g_stats.retraces,
        (unsigned long long)fepor::rt::g_stats.game_frames, (unsigned long long)fepor::rt::g_stats.switches,
        (unsigned long long)gx.draws, (unsigned long long)gx.copies, (unsigned long long)gx.unknown);
    if (const char* dump = std::getenv("FEPOR_RAM_DUMP"); dump && *dump)  // main memory as it is now
        if (FILE* f = std::fopen(dump, "wb")) std::fwrite(m.ram.data(), 1, 24u << 20, f), std::fclose(f);
    std::fflush(nullptr);
    std::_Exit(code);
}

void write_first_seen() {
    const char* path = std::getenv("FEPOR_FIRST_SEEN");
    if (!path || !*path) return;
    if (FILE* f = std::fopen(path, "w")) {
        for (uint32_t a : fepor::rt::machine().trace.first_seen) std::fprintf(f, "%08x\n", a);
        std::fclose(f);
    }
}

// Every thread of the game with the return addresses on its stack (OSThread: context at +0, state +0x2C8,
// priority +0x2D0, queue +0x2DC, next +0x2FC).
void print_threads() {
    fepor::rt::Machine& m = fepor::rt::machine();
    const auto ok = [](uint32_t ea) { return ea >= 0x80000000u && ea < 0x81800000u && !(ea & 3); };
    const uint32_t running = m.read_u32(0x800000E4);
    for (uint32_t t = m.read_u32(0x800000DC), n = 0; ok(t) && n < 16; t = m.read_u32(t + 0x2FC), n++) {
        std::fprintf(stderr, "  thread %08x%s state %u prio %d queue %08x pc %08x lr %08x:", t, t == running ? "*" : "",
                     m.read_u32(t + 0x2C8) >> 16, (int)m.read_u32(t + 0x2D0), m.read_u32(t + 0x2DC),
                     m.read_u32(t + 0x198), m.read_u32(t + 0x84));
        for (uint32_t sp = m.read_u32(t + 4), k = 0; ok(sp) && k < 14; sp = m.read_u32(sp), k++)
            std::fprintf(stderr, " %08x", m.read_u32(sp + 4));
        std::fprintf(stderr, "\n");
    }
}

void print_guest_state(bool full) {
    fepor::rt::Machine& m = fepor::rt::machine();
    print_threads();
    if (fepor::Context* c = fepor::rt::abi_current()) {
        std::fprintf(stderr, "  r1=%08x lr=%08x ctr=%08x r3=%08x msr=%04x\n", c->r[1], c->lr, c->ctr, c->r[3], c->msr);
        std::fprintf(stderr, "  r2=%08x r13=%08x\n", c->r[2], c->r[13]);
    }
    const auto recent = m.trace.recent(32);
    if (!recent.empty()) {
        std::fprintf(stderr, "  recent calls (oldest first):");
        for (uint32_t a : recent) std::fprintf(stderr, " %08x", a);
        std::fprintf(stderr, "\n");
    }
    if (full && !m.trace.first_seen.empty()) {
        const size_t n = m.trace.first_seen.size();
        const size_t from = n > 120 ? n - 120 : 0;
        std::fprintf(stderr, "  newest functions (%zu of %zu):", n - from, n);
        for (size_t i = from; i < n; i++) std::fprintf(stderr, " %08x", m.trace.first_seen[i]);
        std::fprintf(stderr, "\n");
    }
}

void watchdog_thread(int secs) {
    std::this_thread::sleep_for(std::chrono::seconds(secs));
    if (g_done.load()) return;
    const char* recent_env = std::getenv("FEPOR_RECENT");
    std::fprintf(stderr, "fepor: watchdog: guest still running after %ds\n", secs);
    print_guest_state(true);
    if (recent_env && *recent_env) {
        const auto all = fepor::rt::machine().trace.recent(4096);
        std::fprintf(stderr, "  last %zu calls:", all.size());
        for (uint32_t a : all) std::fprintf(stderr, " %08x", a);
        std::fprintf(stderr, "\n");
    }
    write_first_seen();
    std::fflush(nullptr);
    std::_Exit(124);
}

uint32_t reboot() {
    uint32_t entry = 0;
    std::string err;
    return fepor::rt::reboot_machine(fepor::rt::machine(), g_disc, &entry, &err) ? entry : 0;
}

void* guest_thread(void* arg) {
    fepor::rt::guest_run(*(const uint32_t*)arg, reboot);
    finish(0, "entry returned");
}

}  // namespace

extern "C" { uint8_t* fepor_trap_ram = nullptr; }
int main(int argc, char** argv) {
    std::string iso = env_or("FEPOR_ISO", "out/game.iso");
    std::string card = env_or("FEPOR_MEMCARD_A", "");
    int seconds = std::atoi(env_or("FEPOR_SECONDS", "20").c_str());
    int max_frames = std::atoi(env_or("FEPOR_FRAMES", "0").c_str());
    for (int i = 1; i < argc; i++) {
        const std::string a = argv[i];
        auto next = [&]() -> std::string {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "host: %s needs a value\n", a.c_str());
                std::exit(2);
            }
            return argv[++i];
        };
        if (a == "--iso" || a == "--disc") {
            iso = next();
        } else if (a == "--card") {
            card = next();
        } else if (a == "--seconds") {
            seconds = std::atoi(next().c_str());
        } else if (a == "--frames") {
            max_frames = std::atoi(next().c_str());
        } else {
            std::fprintf(stderr, "usage: %s [--iso PATH] [--card PATH|none] [--seconds N] [--frames N]\n", argv[0]);
            return 2;
        }
    }

    fepor::rt::Machine& m = fepor::rt::machine();
    std::string err;
    if (!g_disc.open(iso, &err)) {
        std::fprintf(stderr, "host: %s\n", err.c_str());
        return 2;
    }
    std::fprintf(stderr, "host: disc %s, %llu bytes (%s)\n", g_disc.game_id().c_str(),
                 (unsigned long long)g_disc.size(), iso.c_str());

    if (std::filesystem::is_directory(card)) {  // .gci files, as on the Switch; written to
        fepor::rt::MemCard mc;
        if (!mc.open_folder(card, "GTDE", &err)) {
            std::fprintf(stderr, "host: memory card %s: %s\n", card.c_str(), err.c_str());
            return 2;
        }
        m.hw.insert_card(0, std::move(mc));
    } else if (!card.empty() && card != "none") {
        // Never write to the supplied card: work on a copy under out/ (git-ignored).
        const std::string work = "out/cards/work.raw";
        std::error_code ec;
        std::filesystem::create_directories("out/cards", ec);
        if (std::filesystem::exists(card)) {
            std::filesystem::copy_file(card, work, std::filesystem::copy_options::overwrite_existing, ec);
            if (ec) {
                std::fprintf(stderr, "host: cannot copy memory card %s to %s: %s\n", card.c_str(), work.c_str(),
                             ec.message().c_str());
                return 2;
            }
            std::fprintf(stderr, "host: memory card %s copied to %s (the source is not modified)\n", card.c_str(),
                         work.c_str());
        } else {
            std::error_code rm;
            std::filesystem::remove(work, rm);
            std::fprintf(stderr, "host: memory card %s not found; using a new blank card at %s\n", card.c_str(),
                         work.c_str());
        }
        fepor::rt::MemCard mc;
        if (!mc.open(work, 16, &err)) {
            std::fprintf(stderr, "host: memory card %s: %s\n", work.c_str(), err.c_str());
            return 2;
        }
        m.hw.insert_card(0, std::move(mc));
        std::fprintf(stderr, "host: memory card in slot A: %s\n", work.c_str());
    }

    const std::string render = env_or("FEPOR_RENDER", "on");
    std::unique_ptr<fepor::rt::GxSink> sink;
    if (render != "off" && render != "0" && render != "none") {
        sink = fepor::rt::make_software_renderer();
        std::fprintf(stderr, "host: GX software renderer on (EFB 640x528)\n");
    }
    if (const char* dump = std::getenv("FEPOR_DUMP_TEV"); dump && *dump) {
        std::error_code ec;
        std::filesystem::create_directories(dump, ec);
        if (ec) {
            std::fprintf(stderr, "host: cannot create TEV dump folder %s: %s\n", dump, ec.message().c_str());
            return 2;
        }
        sink = fepor::rt::make_tev_dump_sink(dump, std::move(sink));
        std::fprintf(stderr, "host: TEV shader dump to %s\n", dump);
    }
    if (const char* keys = std::getenv("FEPOR_SPEC_KEYS"); keys && *keys) sink = fepor::rt::make_key_sink(keys, std::move(sink));
    if (const char* use = std::getenv("FEPOR_TEX_USE"); use && *use) sink = fepor::rt::make_tex_use_sink(use, std::move(sink));
    if (const char* log = std::getenv("FEPOR_DRAW_LOG")) sink = fepor::rt::make_draw_log_sink(log, std::move(sink));
    if (sink) m.hw.set_sink(std::move(sink));

    if (const char* speed = std::getenv("FEPOR_SPEED"); speed && std::atoi(speed) > 0)
        fepor::rt::clock_set_milli(std::atoi(speed));  // 1000: as the console
    if (const char* wav = std::getenv("FEPOR_WAV"); wav && *wav) m.hw.set_audio_sink(new RawSound(wav));
    uint32_t entry = 0;
    if (std::getenv("FEPOR_DATE")) {  // the clock of the PC, as on the console
        std::time_t t = std::time(nullptr);
        t += std::localtime(&t)->tm_gmtoff;
        fepor::rt::machine().set_date(uint64_t(t - 946684800));
    }
    fepor::rt::picture_drawn = fepor_nx::loading_art;
    fepor::rt::pro_controller = std::getenv("FEPOR_PRO") != nullptr;
    if (std::getenv("FEPOR_KEYBOARD"))  // the text that the console's keyboard gives; empty: cancelled
        fepor::rt::keyboard_ask = [](const fepor::rt::KeyboardAsk& a) {
            fepor::rt::log_printf("keyboard: \"%s\", \"%s\", %d to %d%s\n", a.title.c_str(), a.text.c_str(), a.min, a.max, a.plain ? ", plain" : "");
            std::thread([] {
                std::this_thread::sleep_for(std::chrono::milliseconds(300));
                const std::string t = std::getenv("FEPOR_KEYBOARD");
                fepor::rt::keyboard_answer(!t.empty(), t);
            }).detach();
            return true;
        };
    if (!fepor::rt::boot_machine(m, g_disc, &entry, &err)) {
        std::fprintf(stderr, "host: boot: %s\n", err.c_str());
        return 2;
    }
    std::fprintf(stderr, "host: boot ok, entry %08x, code ready for %zu functions\n", entry, fepor_dispatch_count);

    if (const char* wd = std::getenv("FEPOR_WATCHDOG"); wd && std::atoi(wd) > 0)
        std::thread(watchdog_thread, std::atoi(wd)).detach();

    // Time and frame limits (reported from a small poller thread).
    const uint64_t t0 = fepor::rt::profile_ns();
    std::thread([seconds, max_frames, t0] {
        for (;;) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            // FEPOR_TRAP=frame: stop in gdb there, with the guest's memory in fepor_trap_ram.
            static const uint64_t trap = std::getenv("FEPOR_TRAP") ? std::strtoull(std::getenv("FEPOR_TRAP"), nullptr, 10) : 0;
            if (static bool done = false; trap && !done && fepor::rt::g_stats.game_frames >= trap) {
                done = true;
                fepor_trap_ram = fepor::rt::machine().ram_ptr();
                raise(SIGTRAP);
            }
            if (seconds > 0 && fepor::rt::profile_ns() - t0 >= (uint64_t)seconds * 1000000000ull) finish(0, "time limit");
            static const uint64_t reset = std::getenv("FEPOR_RESET") ? std::strtoull(std::getenv("FEPOR_RESET"), nullptr, 10) : 0;  // press reset at this frame
            if (static bool pressed = false; reset && !pressed && fepor::rt::g_stats.game_frames >= reset) pressed = true, fepor::rt::request_soft_reset();
            if (max_frames > 0 && fepor::rt::g_stats.game_frames >= (uint64_t)max_frames) finish(0, "frame limit");
        }
    }).detach();

    // The guest nests host frames deeply: give its thread a large stack (the reference uses 256 MiB).
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, (size_t)256 << 20);
    pthread_t th;
    if (pthread_create(&th, &attr, guest_thread, &entry) != 0) {
        std::fprintf(stderr, "host: cannot start the guest thread\n");
        return 2;
    }
    pthread_join(th, nullptr);
    std::fprintf(stderr, "host: guest thread ended\n");
    return 0;
}

// No texture packs and no other buttons on the PC.
namespace fepor::rt { bool is_button_font(uint8_t, uint32_t, uint32_t, const uint8_t*, size_t) noexcept; }
bool fepor::rt::is_button_font(uint8_t, uint32_t, uint32_t, const uint8_t*, size_t) noexcept { return false; }
namespace fepor::rt { int find_replacement(uint8_t, uint32_t, uint32_t, const uint8_t*, size_t, const std::vector<uint8_t>*) noexcept; }
int fepor::rt::find_replacement(uint8_t, uint32_t, uint32_t, const uint8_t*, size_t, const std::vector<uint8_t>*) noexcept { return -1; }
