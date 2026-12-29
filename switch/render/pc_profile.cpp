// SPDX-License-Identifier: GPL-2.0-or-later
// Where the threads of the game really spend their time: every 4 ms one of them is stopped for a few microseconds
// and its program counter read. The log gets the places of the last 20 seconds; tools/pclog.py names them.
#include <switch.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <thread>

#include "fepor/rt.h"
#include "pc_profile.h"

extern "C" char _start;

namespace fepor_nx {
namespace {
constexpr int kThreads = 4;
constexpr const char* kNames[kThreads] = {"guest", "gx worker", "renderer", "gx helper"};
constexpr uint32_t kMost = 2048;
uint32_t places[kThreads][kMost];
std::atomic<bool> running{false};
std::thread sampler;

void write_out(int t, uint32_t n) {
    uint32_t* const p = places[t];
    std::sort(p, p + n);
    struct Site {
        uint32_t at, hits;
    };
    static Site sites[kMost];
    uint32_t count = 0;
    for (uint32_t i = 0; i < n; ++i) {
        if (count && sites[count - 1].at == p[i]) ++sites[count - 1].hits;
        else sites[count++] = {p[i], 1};
    }
    std::sort(sites, sites + count, [](const Site& a, const Site& b) { return a.hits > b.hits; });
    char line[700];
    // The game thread is spread over far more places than the others.
    const uint32_t rows = t == 0 ? 24 : 6;
    for (uint32_t i = 0, row = 0; row < rows && i < count; ++row) {
        int at = std::snprintf(line, sizeof line, "pc %s %u:", kNames[t], n);
        for (uint32_t k = 0; k < 24 && i < count; ++k, ++i)
            at += std::snprintf(line + at, sizeof line - size_t(at), " %x/%u", sites[i].at, sites[i].hits);
        fepor::rt::log_printf("%s\n", line);
    }
}

void run() {
    fepor::rt::pin_thread("profiler", fepor::rt::help_core(1), 0x2b);
    uint32_t counts[kThreads]{};
    static ThreadContext context;
    for (uint32_t turn = 0; running.load(std::memory_order_relaxed); ++turn) {
        svcSleepThread(4'000'000);
        const int t = int(turn % kThreads);
        const uint32_t handle = fepor::rt::g_profiled_threads[t].load(std::memory_order_acquire);
        if (handle && R_SUCCEEDED(svcSetThreadActivity(handle, ThreadActivity_Paused))) {
            const Result rc = svcGetThreadContext3(&context, handle);
            svcSetThreadActivity(handle, ThreadActivity_Runnable);
            const uint64_t at = context.pc.x - uint64_t(&_start);
            // Outside the program (never expected) counts as place 0. 16-byte steps are fine enough.
            if (R_SUCCEEDED(rc) && counts[t] < kMost) places[t][counts[t]++] = at < (1u << 30) ? uint32_t(at) & ~15u : 0;
        }
        if (turn % 5000 == 4999)
            for (int k = 0; k < kThreads; ++k) {
                if (counts[k]) write_out(k, counts[k]);
                counts[k] = 0;
            }
    }
}
}  // namespace

void pc_profile_start() {
    if (running.exchange(true)) return;
    sampler = std::thread(run);
}
void pc_profile_stop() {
    if (!running.exchange(false)) return;
    if (sampler.joinable()) sampler.join();
}
}  // namespace fepor_nx
