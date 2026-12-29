// SPDX-License-Identifier: GPL-2.0-or-later
#include "input.h"
#include "pc_profile.h"

#include <switch.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <thread>
#include <utility>

#include "fepor/rt.h"
#include "menu.h"

namespace fepor_nx {
namespace {

// GameCube controller button bits (switch/runtime/src/si.cpp).
constexpr uint16_t kGcLeft = 0x0001;
constexpr uint16_t kGcRight = 0x0002;
constexpr uint16_t kGcDown = 0x0004;
constexpr uint16_t kGcUp = 0x0008;
constexpr uint16_t kGcZ = 0x0010;
constexpr uint16_t kGcR = 0x0020;
constexpr uint16_t kGcL = 0x0040;
constexpr uint16_t kGcA = 0x0100;
constexpr uint16_t kGcB = 0x0200;
constexpr uint16_t kGcX = 0x0400;
constexpr uint16_t kGcY = 0x0800;
constexpr uint16_t kGcStart = 0x1000;

// Switch buttons to GameCube buttons, for the menus: A accepts and B goes back. The D-pad
// maps to the GameCube D-pad; the sticks map to the main stick and C stick.
constexpr struct { u64 from; uint16_t to; } kButtons[] = {
    {HidNpadButton_A, kGcA}, {HidNpadButton_B, kGcB}, {HidNpadButton_X, kGcX}, {HidNpadButton_Y, kGcY},
    {HidNpadButton_L, kGcL}, {HidNpadButton_R, kGcR}, {HidNpadButton_Plus, kGcStart},
    {HidNpadButton_Left, kGcLeft}, {HidNpadButton_Right, kGcRight}, {HidNpadButton_Down, kGcDown}, {HidNpadButton_Up, kGcUp}};
uint16_t map_buttons(u64 b) {
    uint16_t g = 0;
    for (const auto& k : kButtons)
        if (b & k.from) g |= k.to;
    return g;
}

// The buttons of the PlayStation 2 (thug.cpp): the faces while playing, L1, R1, L2 and R2 everywhere.
uint32_t play_buttons(u64 b) {
    using namespace fepor::rt;
    constexpr struct { u64 from; uint32_t to; } kPlay[] = {
        {HidNpadButton_B, kPlayCross}, {HidNpadButton_Y, kPlaySquare}, {HidNpadButton_A, kPlayCircle}, {HidNpadButton_X, kPlayTriangle},
        {HidNpadButton_L, kPlayL1}, {HidNpadButton_R, kPlayR1}, {HidNpadButton_ZL, kPlayL2}, {HidNpadButton_ZR, kPlayR2}};
    uint32_t p = 0;
    for (const auto& k : kPlay)
        if (b & k.from) p |= k.to;
    return p;
}

// HID stick coordinates are -32767..32767 with +Y up. GameCube values are
// 0..255 with 128 at rest and +Y up. The mapping is linear, no dead zone:
// the game applies its own thresholds.
uint8_t axis(int32_t v) {
    const int32_t out = 128 + v * 127 / 32767;
    return (uint8_t)std::clamp(out, 0, 255);
}

uint64_t pack(const fepor::rt::PadState& p) {
    return (uint64_t)p.buttons | ((uint64_t)p.sx << 16) | ((uint64_t)p.sy << 24) | ((uint64_t)p.cx << 32) |
           ((uint64_t)p.cy << 40) | ((uint64_t)p.lt << 48) | ((uint64_t)p.rt << 56);
}

// The motors of a player's controller, whichever kind it is now. The GameCube has one motor, on or off.
class Rumble {
public:
    explicit Rumble(int player) : player_(player) {}

    // shake: rt::pad_shake
    // number: the controller's, when it is not the console itself
    void set(const PadState& pad, HidNpadIdType number, bool on, uint16_t shake) {
        if (on && !shake) shake = 70 << 8;
        if (!on) shake = 0;
        const HidNpadIdType id = padIsHandheld(&pad) ? HidNpadIdType_Handheld : number;
        const u32 styles = padGetStyleSet(&pad);
        u32 style = 0;
        if (id == HidNpadIdType_Handheld) style = HidNpadStyleTag_NpadHandheld;
        else
            for (const u32 s : {HidNpadStyleTag_NpadFullKey, HidNpadStyleTag_NpadJoyDual, HidNpadStyleTag_NpadJoyLeft, HidNpadStyleTag_NpadJoyRight})
                if (styles & s) {
                    style = s;
                    break;
                }
        if (style != style_ || id != used_) {  // another controller
            send(0);
            style_ = style, used_ = id, count_ = 0;
            const s32 motors = style == HidNpadStyleTag_NpadJoyLeft || style == HidNpadStyleTag_NpadJoyRight ? 1 : 2;
            if (style) {
                const Result r = hidInitializeVibrationDevices(motors_, motors, id, HidNpadStyleTag(style));
                if (R_SUCCEEDED(r)) count_ = motors;
                fepor::rt::log_printf("rumble: controller %d, kind %x, %d motors (%x)\n", player_, style, int(count_), r);
            }
        }
        if (shake != shake_) send(shake);
    }

private:
    // The small motor is the fine buzz of the high band, the large one the push of the low band.
    void send(uint16_t shake) {
        shake_ = shake;
        if (!count_) return;
        // Amplitude 0 stops; the frequencies are the resonances of the motors.
        const float small = float(shake & 0xFF) / 100, large = float(shake >> 8) / 100;
        const HidVibrationValue v{large * (.15f + .45f * large), 160.f - 40.f * large, std::min(small * .4f + large * .12f, .45f), 320.f};
        const HidVibrationValue both[2] = {v, v};
        const Result r = hidSendVibrationValues(motors_, both, count_);
        if (R_FAILED(r) && !std::exchange(told_, true)) fepor::rt::log_printf("rumble: not sent (%x)\n", r);
    }
    const int player_;
    HidNpadIdType used_{};
    u32 style_ = 0;
    HidVibrationDeviceHandle motors_[2]{};
    s32 count_ = 0;
    uint16_t shake_ = 0;
    bool told_ = false;
};

struct Player {
    explicit Player(int number) : rumble(number) {}

    Rumble rumble;
    uint64_t last_packed = ~0ull;
    u64 prev_buttons = 0, suppress = 0;
    uint16_t stable_buttons = 0;
    uint64_t release_at[16]{};
    uint64_t minus_at = 0;  // tick of the Minus press being held, 0 when none
    uint64_t select_until = 0;  // Minus was pressed shortly: Select, the Z of the GameCube in menus
    bool connected = false;

    void select(int port, u64 tick) {
        fepor::rt::camera_button[port] = true;
        select_until = tick + armNsToTicks(60000000ull);
    }

    // b: the Switch buttons that count. Press immediately. Debounce releases independently so a second
    // button cannot restart the first button's timer.
    fepor::rt::PadState game_pad(const PadState& pad, u64 b, u64 tick, bool neutral) {
        fepor::rt::PadState ps{};
        if (neutral) {
            stable_buttons = 0;
            std::fill_n(release_at, 16, uint64_t(0));
            return ps;
        }
        const uint16_t held = map_buttons(b);
        // SI latches D-pad edges. Don't stretch a release across a
        // second press or combine a reversal into two opposing bits.
        constexpr uint16_t dirs = kGcLeft | kGcRight | kGcUp | kGcDown;
        stable_buttons = (stable_buttons & ~dirs) | held;
        for (unsigned mask = stable_buttons & ~dirs; mask; mask &= mask - 1) {
            const unsigned i = __builtin_ctz(mask);
            const unsigned bit = 1u << i;
            if (held & bit) release_at[i] = 0;
            else if (!release_at[i]) release_at[i] = tick;
            else if (armTicksToNs(tick - release_at[i]) >= 8000000ull) {
                stable_buttons &= ~bit;
                release_at[i] = 0;
            }
        }
        const auto l = padGetStickPos(&pad, 0);
        const auto r = padGetStickPos(&pad, 1);
        ps.buttons = stable_buttons | (tick < select_until ? kGcZ : 0);
        ps.sx = axis(l.x);
        ps.sy = axis(l.y);
        ps.cx = axis(r.x);
        ps.cy = axis(r.y);
        if (stable_buttons & kGcL) ps.lt = 255;
        if (stable_buttons & kGcR) ps.rt = 255;
        return ps;
    }

    void send(int port, const fepor::rt::PadState& ps, bool now_connected, uint32_t play) {
        fepor::rt::play_pad[port].store(play, std::memory_order_relaxed);
        const uint64_t packed = pack(ps);
        if (packed == last_packed && now_connected == connected) return;
        if (now_connected != connected) fepor::rt::log_printf("input: controller %d %s\n", port + 1, now_connected ? "connected" : "gone");
        fepor::rt::machine().hw.set_pad(port, ps, now_connected);
        last_packed = packed;
        connected = now_connected;
    }
};

}  // namespace

struct Input::Impl {
    std::atomic<bool> running{false};
    std::thread thread;

    void run() {
        fepor::rt::pin_thread("input", fepor::rt::help_core(2), 0x2B);
        padConfigureInput(fepor::rt::kPads, HidNpadStyleSet_NpadStandard);
        Player first(1), second(2);
        PadState either, console, one, two;
        padInitializeDefault(&either);  // No. 1 and the console itself
        padInitialize(&console, HidNpadIdType_Handheld);
        padInitialize(&one, HidNpadIdType_No1);
        padInitialize(&two, HidNpadIdType_No2);
        bool split = false;
        bool shown = false;  // the menu, one turn ago

        while (running.load(std::memory_order_relaxed)) {
            padUpdate(&either);
            padUpdate(&console);
            padUpdate(&one);
            padUpdate(&two);
            // With its own Joy-Cons on, the console calls the first other controller No. 1. That one is there for the
            // second player: the game can offer "2 Player". Alone, both of them move the only player.
            const bool beside = padIsHandheld(&console) && padIsConnected(&one) && !padIsConnected(&two);
            const bool apart = beside && (fepor::rt::two_players.load(std::memory_order_relaxed) || fepor::rt::second_picks.load(std::memory_order_relaxed));
            if (std::exchange(split, apart) != apart) first.suppress = second.suppress = ~0ull;  // until let go
            const PadState& pad1 = apart ? console : either;
            const PadState& pad2 = beside ? one : two;
            const HidNpadIdType number2 = beside ? HidNpadIdType_No1 : HidNpadIdType_No2;
            fepor::rt::pro_controller.store(!padIsHandheld(&pad1) && padGetStyleSet(&pad1) & HidNpadStyleTag_NpadFullKey, std::memory_order_relaxed);
            const u64 rawButtons = padGetButtons(&pad1);
            first.suppress &= rawButtons;
            u64 b = rawButtons & ~first.suppress;
            const u64 tick = armGetSystemTick();

            // L + R + Plus restarts the game. The three buttons then do
            // nothing until they are released.
            constexpr u64 kReset = HidNpadButton_L | HidNpadButton_R | HidNpadButton_Plus;
            if ((b & kReset) == kReset && !menu_state().open.load()) {
                fepor::rt::log_printf("input: soft reset\n");
                fepor::rt::request_soft_reset();
                first.suppress = rawButtons;
                b = 0;
                first.stable_buttons = 0;
            }

            const u64 pressed = b & ~first.prev_buttons;
            first.prev_buttons = b;

            MenuState& ms = menu_state();
            const bool was = ms.open.load();
            const bool closed = shown && !was;  // by itself: a state was loaded
            if (closed) first.suppress = rawButtons;
            shown = was;
            // Minus opens the menu when held for half a second, or at once ("Open menu"
            // in the settings); one press closes it.
            // Let go sooner it is the Select of the PlayStation: the next angle of the camera.
            uint64_t& minus_at = first.minus_at;
            if (minus_at && !was && !(b & HidNpadButton_Minus)) first.select(0, tick);
            if (was || !(b & HidNpadButton_Minus)) minus_at = 0;
            else if (pressed & HidNpadButton_Minus) minus_at = tick;
            const bool held = minus_at && (!ms.menuhold.load() || armTicksToNs(tick - minus_at) >= 500000000ull);
            if (held) minus_at = 0;
            if (held || (was && (pressed & (HidNpadButton_Minus | HidNpadButton_B)))) {
                if (was && ms.confirm.load() && (pressed & HidNpadButton_B)) ms.confirm = false;
                else {
                    ms.open = !was;
                    ms.confirm = false;
                    if (was) {
                        ms.save = true;
                        first.suppress = rawButtons;
                    }
                }
                ++ms.revision;
            } else if (was && pressed) {
                int dy = !!(pressed & HidNpadButton_Down) - !!(pressed & HidNpadButton_Up);
                int dx = !!(pressed & HidNpadButton_Right) - !!(pressed & HidNpadButton_Left);
                const int tab = !!(pressed & HidNpadButton_R) - !!(pressed & HidNpadButton_L);
                if (tab) menu_tab(tab);
                else menu_action(dy, dx, pressed & HidNpadButton_A);
                if (!ms.open.load()) first.suppress = rawButtons;  // the menu closed itself
            }
            const bool typing = fepor::rt::keyboard_open.load(std::memory_order_relaxed);
            if (typing) first.suppress = second.suppress = ~0ull;  // until let go
            const bool menu_open = was || closed || typing || ms.open.load();

            fepor::rt::autosave.store(ms.autosave.load(std::memory_order_relaxed), std::memory_order_relaxed);
            fepor::rt::turn_x.store(ms.turnX.load(std::memory_order_relaxed), std::memory_order_relaxed);
            fepor::rt::turn_y.store(ms.turnY.load(std::memory_order_relaxed), std::memory_order_relaxed);
            fepor::rt::unlock_all.store(ms.unlock.load(std::memory_order_relaxed), std::memory_order_relaxed);
            fepor::rt::skip_films.store(ms.films.load(std::memory_order_relaxed), std::memory_order_relaxed);
            first.send(0, first.game_pad(pad1, b, tick, menu_open), true, play_buttons(menu_open ? 0 : b));

            // The second controller: the same buttons, but the settings and the reset are the first one's.
            const bool there = padIsConnected(&pad2), own = there && (apart || !beside);
            second.suppress &= own ? padGetButtons(&pad2) : 0;
            const u64 b2 = own ? padGetButtons(&pad2) & ~second.suppress : 0;
            if (b2 & ~second.prev_buttons & HidNpadButton_Minus && !menu_open) second.select(1, tick);
            second.prev_buttons = b2;
            const bool still = menu_open || !own;
            second.send(1, second.game_pad(pad2, b2, tick, still), there, play_buttons(still ? 0 : b2));

            first.rumble.set(pad1, HidNpadIdType_No1, !menu_open && fepor::rt::pad_motor[0].load(std::memory_order_relaxed),
                             fepor::rt::pad_shake[0].load(std::memory_order_relaxed));
            second.rumble.set(pad2, number2, !menu_open && own && fepor::rt::pad_motor[1].load(std::memory_order_relaxed),
                              fepor::rt::pad_shake[1].load(std::memory_order_relaxed));
            svcSleepThread(4'000'000LL);  // 250 samples per second
        }
        first.rumble.set(either, HidNpadIdType_No1, false, 0);
        second.rumble.set(two, HidNpadIdType_No2, false, 0);
    }
};

Input::Input() : impl_(std::make_unique<Impl>()) {}
Input::~Input() { stop(); }

bool Input::start() {
    if (impl_->running.exchange(true)) return true;
    impl_->thread = std::thread([this] { impl_->run(); });
    pc_profile_start();
    return true;
}

void Input::stop() {
    pc_profile_stop();
    if (!impl_->running.exchange(false)) {
        if (impl_->thread.joinable()) impl_->thread.join();
        return;
    }
    if (impl_->thread.joinable()) impl_->thread.join();
}

}  // namespace fepor_nx
