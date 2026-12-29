// SPDX-License-Identifier: GPL-2.0-or-later
// Serial Interface (0xCC006400): GameCube controllers on ports 1 and 2 (si.rs). Port 1 always has one.
// The SDK probes the port, then enables automatic polling; here polling happens once per retrace.
// Input comes from PadState (set by the front end), FEPOR_PAD=<button>@<frame>+<frames>[,...]
// scripts presses by retrace count, with P2 among the buttons for the second controller (FEPOR_PAD_CLOCK=frames uses presented game frames
// instead, for slow renderers), FEPOR_PAD_REPLAY=<file> plays a recording back.
#include <algorithm>
#include <atomic>
#include <cinttypes>
#include <cstdint>
#include <cstdio>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "fepor/rt.h"

namespace fepor::rt {
namespace {

constexpr uint32_t C0_IN_H = 0x04, CHANNEL = 0x0C;  // the registers of a port
constexpr uint32_t SIPOLL = 0x30;
constexpr uint32_t SICOMCSR = 0x34;
constexpr uint32_t SISR = 0x38;
constexpr uint32_t SIBUF = 0x80;

constexpr uint32_t CSR_TSTART = 1;
constexpr uint32_t CSR_RDSTINTMSK = 1u << 27;
constexpr uint32_t CSR_RDSTINT = 1u << 28;
constexpr uint32_t CSR_COMERR = 1u << 29;
constexpr uint32_t CSR_TCINTMSK = 1u << 30;
constexpr uint32_t CSR_TCINT = 1u << 31;

constexpr uint32_t SR_WR = 1u << 31;
// Per-channel status bits in SISR (channel 0 in the top byte).
constexpr uint32_t SR_RDST0 = 1u << 29;
constexpr uint32_t SR_NOREP0 = 1u << 27;

constexpr uint32_t POLL_EN0 = 1 << 7;

// Button bits as in the SDK's PAD_BUTTON_*.
namespace button {
constexpr uint16_t LEFT = 0x0001;
constexpr uint16_t RIGHT = 0x0002;
constexpr uint16_t DOWN = 0x0004;
constexpr uint16_t UP = 0x0008;
constexpr uint16_t Z = 0x0010;
constexpr uint16_t R = 0x0020;
constexpr uint16_t L = 0x0040;
constexpr uint16_t A = 0x0100;
constexpr uint16_t B = 0x0200;
constexpr uint16_t X = 0x0400;
constexpr uint16_t Y = 0x0800;
constexpr uint16_t START = 0x1000;
}  // namespace button

enum class Motor : uint8_t { Stop = 0, Rumble = 1, Hard = 2 };

const char* motor_name(Motor m) {
    switch (m) {
        case Motor::Rumble: return "rumble";
        case Motor::Hard: return "hard stop";
        default: return "stop";
    }
}

// The motor command of a pad command (0x40), false for any other command.
bool decode_motor(uint8_t cmd, uint8_t motor, Motor& out) {
    if (cmd != 0x40) return false;
    switch (motor & 3) {
        case 1: out = Motor::Rumble; break;
        case 2: out = Motor::Hard; break;
        default: out = Motor::Stop; break;
    }
    return true;
}

// The two status words the hardware reads from a polled controller.
void pad_words(const PadState& p, uint32_t& hi, uint32_t& lo) {
    const uint16_t b = p.buttons;
    hi = ((uint32_t)(b >> 8) << 24) | ((0x80u | (uint32_t)(b & 0x7F)) << 16) | ((uint32_t)p.sx << 8) | (uint32_t)p.sy;
    lo = ((uint32_t)p.cx << 24) | ((uint32_t)p.cy << 16) | ((uint32_t)p.lt << 8) | (uint32_t)p.rt;
}

void put_be32(uint8_t* b, uint32_t v) {
    b[0] = (uint8_t)(v >> 24);
    b[1] = (uint8_t)(v >> 16);
    b[2] = (uint8_t)(v >> 8);
    b[3] = (uint8_t)v;
}

uint32_t get_be32(const uint8_t* b) {
    return ((uint32_t)b[0] << 24) | ((uint32_t)b[1] << 16) | ((uint32_t)b[2] << 8) | (uint32_t)b[3];
}

bool same_pad(const PadState& a, const PadState& b) {
    return a.buttons == b.buttons && a.sx == b.sx && a.sy == b.sy && a.cx == b.cx && a.cy == b.cy && a.lt == b.lt &&
           a.rt == b.rt;
}

bool env_has(const char* key) {
    const char* env = std::getenv("FEPOR_TRACE");
    if (!env) return false;
    const std::string v(env);
    size_t pos = 0;
    while (pos <= v.size()) {
        const size_t comma = v.find(',', pos);
        std::string item = v.substr(pos, comma == std::string::npos ? std::string::npos : comma - pos);
        while (!item.empty() && item.front() == ' ') item.erase(item.begin());
        if (item == key || item == "all") return true;
        if (comma == std::string::npos) break;
        pos = comma + 1;
    }
    return false;
}

uint64_t parse_u64(const std::string& s, uint64_t def) {
    if (s.empty()) return def;
    char* end = nullptr;
    unsigned long long v = std::strtoull(s.c_str(), &end, 10);
    if (end == s.c_str() || *end != '\0') return def;
    return (uint64_t)v;
}

std::string trim(std::string s) {
    size_t a = 0;
    while (a < s.size() && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n')) a++;
    size_t b = s.size();
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r' || s[b - 1] == '\n')) b--;
    return s.substr(a, b - a);
}

struct Press {
    uint16_t buttons = 0;
    uint64_t from = 0;
    uint64_t frames = 6;
    uint8_t sx = 128, sy = 128;  // control stick
    uint8_t cx = 128, cy = 128;  // the right one
    uint32_t play = 0;  // L2 and R2, which the GameCube does not have
    int port = 0;
};

std::vector<Press> parse_script(const std::string& spec) {
    std::vector<Press> out;
    size_t pos = 0;
    while (pos <= spec.size()) {
        const size_t comma = spec.find(',', pos);
        std::string item = spec.substr(pos, comma == std::string::npos ? std::string::npos : comma - pos);
        pos = comma == std::string::npos ? spec.size() + 1 : comma + 1;
        if (item.empty()) continue;
        std::string names = item;
        std::string when = "0+6";
        const size_t at = item.find('@');
        if (at != std::string::npos) {
            names = item.substr(0, at);
            when = item.substr(at + 1);
        }
        std::string from_s = when;
        std::string frames_s = "6";
        const size_t plus = when.find('+');
        if (plus != std::string::npos) {
            from_s = when.substr(0, plus);
            frames_s = when.substr(plus + 1);
        } else {
            from_s = when;
        }
        uint16_t buttons = 0;
        uint8_t sx = 128, sy = 128, cx = 128, cy = 128;
        uint32_t play = 0;
        int port = 0;
        size_t npos = 0;
        while (npos <= names.size()) {
            const size_t bar = names.find('|', npos);
            std::string n = trim(names.substr(npos, bar == std::string::npos ? std::string::npos : bar - npos));
            for (char& ch : n) ch = (char)std::toupper((unsigned char)ch);
            if (n == "A") buttons |= button::A;
            else if (n == "B") buttons |= button::B;
            else if (n == "X") buttons |= button::X;
            else if (n == "Y") buttons |= button::Y;
            else if (n == "START") buttons |= button::START;
            else if (n == "Z") buttons |= button::Z;
            else if (n == "L") buttons |= button::L;
            else if (n == "R") buttons |= button::R;
            else if (n == "P2") port = 1;
            else if (n == "ZL") play |= kPlayL2;
            else if (n == "ZR") play |= kPlayR2;
            else if (n == "UP") buttons |= button::UP;
            else if (n == "DOWN") buttons |= button::DOWN;
            else if (n == "LEFT") buttons |= button::LEFT;
            else if (n == "RIGHT") buttons |= button::RIGHT;
            else if (n == "SU") sy = 218;  // stick up, down, left, right
            else if (n == "SD") sy = 38;
            else if (n == "SL") sx = 38;
            else if (n == "SR") sx = 218;
            else if (n == "CU") cy = 218;  // the right stick
            else if (n == "CD") cy = 38;
            else if (n == "CL") cx = 38;
            else if (n == "CR") cx = 218;
            else log_printf("fepor: FEPOR_PAD: unknown button \"%s\"\n", n.c_str());
            if (bar == std::string::npos) break;
            npos = bar + 1;
        }
        Press p;
        p.buttons = buttons;
        p.sx = sx;
        p.sy = sy;
        p.cx = cx;
        p.cy = cy;
        p.play = play;
        p.port = port;
        p.from = parse_u64(from_s, 0);
        p.frames = parse_u64(frames_s, 6);
        out.push_back(p);
    }
    return out;
}

std::vector<std::pair<uint64_t, PadState>> parse_recording(const std::string& path) {
    std::vector<std::pair<uint64_t, PadState>> out;
    std::ifstream in(path);
    if (!in) {
        log_printf("fepor: FEPOR_PAD_REPLAY: cannot read %s\n", path.c_str());
        return out;
    }
    std::string line;
    while (std::getline(in, line)) {
        std::vector<unsigned long long> n;
        const char* p = line.c_str();
        while (*p) {
            while (*p && std::isspace((unsigned char)*p)) p++;
            if (!*p) break;
            char* end = nullptr;
            const unsigned long long v = std::strtoull(p, &end, 10);
            if (end == p) {
                // skip a non-numeric word
                while (*p && !std::isspace((unsigned char)*p)) p++;
                n.clear();
                break;
            }
            n.push_back(v);
            p = end;
        }
        if (n.size() == 8) {
            PadState s;
            s.buttons = (uint16_t)n[1];
            s.sx = (uint8_t)n[2];
            s.sy = (uint8_t)n[3];
            s.cx = (uint8_t)n[4];
            s.cy = (uint8_t)n[5];
            s.lt = (uint8_t)n[6];
            s.rt = (uint8_t)n[7];
            out.emplace_back((uint64_t)n[0], s);
        }
    }
    std::stable_sort(out.begin(), out.end(),
                     [](const std::pair<uint64_t, PadState>& a, const std::pair<uint64_t, PadState>& b) {
                         return a.first < b.first;
                     });
    return out;
}

}  // namespace

std::atomic<uint64_t> level_start{0};
std::atomic<bool> pad_motor[kPads]{};

struct Si::Impl {
    uint32_t regs[0x20] = {};
    uint8_t buf[128] = {};
    uint32_t poll = 0;
    uint32_t csr = 0;
    uint32_t sr = 0;
    static constexpr uint16_t horizontal = button::LEFT | button::RIGHT;
    static constexpr uint16_t vertical = button::UP | button::DOWN;
    static constexpr uint16_t dirs = horizontal | vertical;
    struct Port {
        bool connected = false;
        PadState pad;
        PadState live_pad;
        Motor motor = Motor::Stop;
        // At most one pending tap per axis, protected by pad_mu. New direction
        // wins on reversal. Held buttons still use the game's repeat timing.
        uint16_t tap = 0, last_dirs = 0;
        void update_live(const PadState& next) {
            const uint16_t down = next.buttons & ~live_pad.buttons & dirs;
            if (down & horizontal) tap &= ~horizontal;
            if (down & vertical) tap &= ~vertical;
            tap |= down;
            live_pad = next;
        }
        void sample_live() {
            pad = live_pad;
            // A release and re-press between two SI reads needs one neutral
            // sample before the new edge. Never repeat a continuously held key.
            const uint16_t gap = tap & last_dirs;
            pad.buttons = (pad.buttons | tap) & ~gap;
            last_dirs = pad.buttons & dirs;
            tap = gap;
        }
    } ports[kPads];
    bool live_connected[kPads] = {true};
    mutable std::mutex pad_mu;  // live_*: written by the front end thread, read at retrace
    std::vector<Press> script;
    FILE* record = nullptr;
    bool has_last = false;
    PadState last_pad;
    std::vector<std::pair<uint64_t, PadState>> replay;
    size_t replay_next = 0;
    uint64_t frame = 0;
    uint64_t second_from = 0, second_to = ~0ull;  // FEPOR_PAD2=from-to: when a script's second controller is there
    bool pad_frame_clock = false;
    bool trace_rumble = false;

    ~Impl() {
        if (record) std::fclose(record);
    }

    // The guest's motor command changed or repeated: publish it.
    void set_motor(uint32_t port, Motor m) {
        if (port >= kPads) return;
        const Motor old = std::exchange(ports[port].motor, m);
        pad_motor[port].store(m == Motor::Rumble, std::memory_order_relaxed);
        if (trace_rumble && old != m) {
            log_printf("rumble: retrace %llu port %u SI motor %s -> %s\n", (unsigned long long)frame, port + 1, motor_name(old),
                       motor_name(m));
        }
    }

    void refresh_csr() {
        if ((sr & (SR_RDST0 | (SR_RDST0 >> 8) | (SR_RDST0 >> 16) | (SR_RDST0 >> 24))) != 0) {
            csr |= CSR_RDSTINT;
        } else {
            csr &= ~CSR_RDSTINT;
        }
    }

    // One retrace: apply scripted input and refresh the ports that are polled.
    void retrace(uint64_t frame_no) {
        frame = frame_no;
        {
            std::lock_guard<std::mutex> lk(pad_mu);
            for (int i = 0; i < kPads; i++) {
                ports[i].sample_live();
                ports[i].connected = live_connected[i];
            }
        }
        if (!script.empty()) {
            const uint64_t clock = pad_frame_clock ? g_stats.game_frames : frame;
            const uint64_t start = level_start.load(std::memory_order_relaxed);
            uint32_t play[kPads] = {};
            for (const Press& p : script) {
                ports[p.port].connected = p.port == 0 || (clock >= second_from && clock < second_to);
                // From 100000 on: frames after a level started (thug.cpp).
                const bool level = p.from >= 100000;
                if (level && !start) continue;
                const uint64_t when = level ? clock - start + 100000 : clock;
                if (when < p.from || when >= p.from + p.frames) continue;
                PadState& pad = ports[p.port].pad;
                pad.buttons |= p.buttons;
                play[p.port] |= p.play;
                if (p.buttons & button::L) pad.lt = 255;
                if (p.buttons & button::R) pad.rt = 255;
                if (p.sx != 128) pad.sx = p.sx;
                if (p.sy != 128) pad.sy = p.sy;
                if (p.cx != 128) pad.cx = p.cx;
                if (p.cy != 128) pad.cy = p.cy;
            }
            for (int i = 0; i < kPads; i++) script_shoulders[i].store(play[i], std::memory_order_relaxed);
        }
        PadState& pad = ports[0].pad;  // recordings: the first controller
        if (!replay.empty()) {
            while (replay_next < replay.size() && replay[replay_next].first <= frame) replay_next++;
            pad = replay_next == 0 ? PadState{} : replay[replay_next - 1].second;
        }
        if (record) {
            if (!has_last || !same_pad(last_pad, pad)) {
                std::fprintf(record, "%llu %u %u %u %u %u %u %u\n", (unsigned long long)frame, (unsigned)pad.buttons,
                             (unsigned)pad.sx, (unsigned)pad.sy, (unsigned)pad.cx, (unsigned)pad.cy, (unsigned)pad.lt,
                             (unsigned)pad.rt);
                std::fflush(record);
                last_pad = pad;
                has_last = true;
            }
        }
        for (uint32_t i = 0; i < kPads; i++) {
            if ((poll & (POLL_EN0 >> i)) == 0) continue;
            if (!ports[i].connected) {  // pulled out: the game notices, and looks for it again
                sr |= SR_NOREP0 >> (8 * i);
                set_motor(i, Motor::Stop);
                continue;
            }
            uint32_t hi = 0, lo = 0;
            pad_words(ports[i].pad, hi, lo);
            right_stick[i].store(uint16_t(ports[i].pad.cx | ports[i].pad.cy << 8), std::memory_order_relaxed);
            const uint32_t at = (C0_IN_H + i * CHANNEL) / 4;
            regs[at] = hi;
            regs[at + 1] = lo;
            sr |= SR_RDST0 >> (8 * i);
        }
    }

    // A one-shot transfer on the channel in `csr`.
    void transfer(uint32_t csr_val) {
        const uint32_t channel = (csr_val >> 1) & 3;
        const uint32_t in_raw = (csr_val >> 8) & 0x7F;
        const size_t in_len = in_raw == 0 ? 128 : (size_t)in_raw;
        if (channel >= kPads || !ports[channel].connected) {
            sr |= SR_NOREP0 >> (8 * channel);
            csr |= CSR_COMERR;
        } else {
            const uint8_t cmd = buf[0];
            Motor m = Motor::Stop;
            if (decode_motor(cmd, buf[2], m)) set_motor(channel, m);
            uint8_t reply[8] = {};
            size_t n = 0;
            if (cmd == 0x00 || cmd == 0xFF) {
                put_be32(reply, 0x09000000u);
                n = 4;
            } else if (cmd == 0x40 || cmd == 0x42) {
                uint32_t hi = 0, lo = 0;
                pad_words(ports[channel].pad, hi, lo);
                put_be32(reply, hi);
                put_be32(reply + 4, lo);
                n = 8;
            } else if (cmd == 0x41) {
                uint32_t hi = 0, lo = 0;
                pad_words(PadState{}, hi, lo);
                put_be32(reply, hi & 0x00FFFFFFu);
                put_be32(reply + 4, lo);
                n = 8;
            }
            if (n > in_len) n = in_len;
            std::memcpy(buf, reply, n);
        }
        csr |= CSR_TCINT;
    }

    void write_reg(uint32_t off, uint32_t value, uint32_t size) {
        if (size != 4) return;  // the SDK only uses word accesses on SI
        if (off == SIPOLL) {
            poll = value;
        } else if (off == SICOMCSR) {
            const uint32_t keep = csr & (CSR_RDSTINT | CSR_COMERR | CSR_TCINT);
            const uint32_t cleared = keep & ~(value & (CSR_COMERR | CSR_TCINT));
            csr = (value & ~(CSR_RDSTINT | CSR_COMERR | CSR_TCINT | CSR_TSTART)) | cleared;
            if ((value & CSR_TSTART) != 0) transfer(value);
            refresh_csr();
        } else if (off == SISR) {
            // Error bits clear when written with 1; WR is consumed immediately.
            sr &= ~(value & 0x0F0F0F0Fu);
            sr &= ~(value & SR_WR);
        } else if (off >= SIBUF) {
            const size_t at = off - SIBUF;
            if (at + 4 <= sizeof buf) put_be32(buf + at, value);
        } else {
            regs[(off / 4) & 0x1F] = value;
            if (off % CHANNEL == 0 && off / CHANNEL < kPads) {
                // SICnOUTBUF: the command the SI polls the pad with.
                Motor m = Motor::Stop;
                if (decode_motor((uint8_t)(value >> 16), (uint8_t)value, m)) set_motor(off / CHANNEL, m);
            }
        }
    }

    uint32_t read_reg(uint32_t off, uint32_t size) {
        const uint32_t aligned = off & ~3u;
        uint32_t v = 0;
        if (aligned == SIPOLL) {
            v = poll;
        } else if (aligned == SICOMCSR) {
            v = csr;
        } else if (aligned == SISR) {
            v = sr;
        } else if (aligned >= SIBUF) {
            const size_t at = aligned - SIBUF;
            v = at + 4 <= sizeof buf ? get_be32(buf + at) : 0;
        } else {
            v = regs[(aligned / 4) & 0x1F];
        }
        for (uint32_t i = 0; i < kPads; i++) {
            if (aligned != C0_IN_H + i * CHANNEL) continue;
            // Reading the status word acknowledges the poll.
            sr &= ~(SR_RDST0 >> (8 * i));
            refresh_csr();
        }
        if (size == 4) return v;
        if (size == 2) return (v >> (16 - 8 * (off & 2))) & 0xFFFF;
        return (v >> (24 - 8 * (off & 3))) & 0xFF;
    }
};

Si::Si() : impl_(std::make_unique<Impl>()) {
    Impl& im = *impl_;
    if (const char* s = std::getenv("FEPOR_PAD")) im.script = parse_script(s);
    if (const char* p = std::getenv("FEPOR_PAD2")) std::sscanf(p, "%" SCNu64 "-%" SCNu64, &im.second_from, &im.second_to);
    if (const char* p = std::getenv("FEPOR_PAD_RECORD")) {
        im.record = std::fopen(p, "w");
        if (!im.record) log_printf("fepor: FEPOR_PAD_RECORD: cannot write %s\n", p);
    }
    if (const char* p = std::getenv("FEPOR_PAD_REPLAY")) im.replay = parse_recording(p);
    if (const char* c = std::getenv("FEPOR_PAD_CLOCK")) im.pad_frame_clock = std::strcmp(c, "frames") == 0;
    im.trace_rumble = env_has("rumble");
}
Si::~Si() = default;

void Si::set_pad(int port, const PadState& p, bool connected) {
    std::lock_guard<std::mutex> lk(impl_->pad_mu);
    impl_->live_connected[port] = connected;
    impl_->ports[port].update_live(p);
}

void Si::retrace(uint64_t frame) { impl_->retrace(frame); }

bool Si::interrupt_pending() const {
    const uint32_t csr = impl_->csr;
    return ((csr & CSR_TCINT) != 0 && (csr & CSR_TCINTMSK) != 0) ||
           ((csr & CSR_RDSTINT) != 0 && (csr & CSR_RDSTINTMSK) != 0);
}

uint32_t Si::read(uint32_t off, uint32_t size) { return impl_->read_reg(off, size); }

void Si::write(uint32_t off, uint32_t value, uint32_t size) { impl_->write_reg(off, value, size); }

}  // namespace fepor::rt
