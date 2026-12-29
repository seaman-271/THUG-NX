// SPDX-License-Identifier: GPL-2.0-or-later
// The keyboard of the console for the game's names (scripts/port.qs, port_command() in thug.cpp).
#include <switch.h>

#include <atomic>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>

#include "fepor/rt.h"
#include "keyboard.h"

namespace fepor_nx {
namespace {

std::string to_utf8(const std::string& latin) {
    std::string out;
    for (const char ch : latin) {
        const uint8_t u = uint8_t(ch);
        if (u < 0x80) out += ch;
        else out += char(0xC0 | u >> 6), out += char(0x80 | (u & 0x3F));
    }
    return out;
}

// Latin-1, with only what the game's fonts have. In its texts \ and % are special.
std::string from_utf8(const char* text, bool plain) {
    std::string out;
    for (const char* p = text; *p; p++) {
        uint8_t u = uint8_t(*p);
        if (u >= 0x80) {
            if ((u == 0xC2 || u == 0xC3) && (uint8_t(p[1]) & 0xC0) == 0x80) u = uint8_t(u << 6 | (uint8_t(*++p) & 0x3F));
            else continue;  // the rest of a longer character is skipped one by one
        }
        const bool letter = (u >= '0' && u <= '9') || (u >= 'A' && u <= 'Z') || (u >= 'a' && u <= 'z') || u == ' ';
        const bool sign = u && u < 0x80 && std::strchr(plain ? ".-&?" : ".,!?-'+/^#$*@&:<>_=()", u);
        const bool accent = !plain && u >= 0xC0 && std::strchr("\xDF\xC4\xDC\xD6\xE0\xE2\xEA\xE8\xE9\xEB\xEC\xEE\xEF\xF4\xF2\xF9\xFB\xE7\xFC\xE4\xF6\xE1\xF3\xFA\xED\xF1", u);
        if (letter || sign || accent) out += char(u);
    }
    return out;
}

bool ask(const fepor::rt::KeyboardAsk& a) {
    static std::thread thread;
    if (thread.joinable()) thread.join();  // the last one is closed: the game asks one at a time
    thread = std::thread([a] {
        SwkbdConfig config;
        char typed[512] = {};
        const uint64_t begin = armGetSystemTick();
        Result r = swkbdCreate(&config, 0);
        if (R_SUCCEEDED(r)) {
            swkbdConfigMakePresetDefault(&config);
            swkbdConfigSetHeaderText(&config, to_utf8(a.title).c_str());
            swkbdConfigSetInitialText(&config, to_utf8(a.text).c_str());
            swkbdConfigSetStringLenMin(&config, u32(a.min));
            swkbdConfigSetStringLenMax(&config, u32(a.max));
            swkbdConfigSetReturnButtonFlag(&config, 0);  // one line
            r = swkbdShow(&config, typed, sizeof typed);
            swkbdClose(&config);
        }
        std::string text = R_SUCCEEDED(r) ? from_utf8(typed, a.plain) : std::string();
        if (text.size() > size_t(a.max)) text.resize(size_t(a.max));
        const bool good = R_SUCCEEDED(r) && int(text.size()) >= a.min;
        fepor::rt::log_printf("keyboard: %s (%x)\n", good ? "accepted" : "closed", r);
        // Nobody closes it this fast: it never came up.
        const bool failed = R_FAILED(r) && armTicksToNs(armGetSystemTick() - begin) < 300000000ull;
        fepor::rt::keyboard_answer(good, std::move(text), failed);
    });
    return true;
}
}  // namespace

void keyboard_start() { fepor::rt::keyboard_ask = ask; }

}  // namespace fepor_nx
