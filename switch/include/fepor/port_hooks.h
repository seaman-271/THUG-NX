// SPDX-License-Identifier: GPL-2.0-or-later
// What the generated game code and the runtime share with the port.
#pragma once

#include <vector>

#include "fepor/ppc.h"

namespace fepor {

// ---- Widescreen (boot.cpp)

/// Whether the game lays its pictures out for 16:9. Every line that the widescreen
/// patch changed asks this (tools/aspect_switch.py). Set when the game starts.
extern bool wide_screen;

// ---- Waiting (intr.cpp)

/// Called by the game's idle thread (800b50e4), which never stops: sleep a moment
/// when the whole game waits, instead of keeping the CPU busy.
void rest(const Context& c);

// ---- Changed memory (machine.cpp)

/// `n` bytes at guest address `ea` hold new data that the graphics may use. The game says so
/// itself: it must empty the processor's cache (DCFlushRange, DCStoreRange) after writing a
/// texture, or the GPU would not see it. The runtime says it for what it writes.
void memory_written(uint32_t ea, uint32_t n);

/// A number that changes whenever memory_written() named one of these bytes (offset into the
/// host's buffer). Take it before reading the bytes.
uint64_t memory_stamp(uint32_t at, uint32_t n);

/// The same for blocks of 64 KiB: quicker, but it also changes for neighbours. Take it before
/// memory_stamp().
uint64_t memory_stamp_blocks(uint32_t at, uint32_t n);
/// How many times memory_written() was called, and whether none of the calls since `then` was for these bytes.
uint32_t memory_writes();
bool memory_older(uint32_t at, uint32_t n, uint32_t then);

/// The game moved `n` bytes in its memory (offsets into the host's buffer), as it does when it
/// tidies up. Pictures taken from the screen are not in that memory, so the renderer has to move them itself.
struct MemoryMove {
    uint32_t to, from, n;
};
void memory_moved(uint32_t to, uint32_t from, uint32_t n);
/// How many moves there were; take_moves() gives those not taken yet, oldest first.
uint32_t memory_moves();
std::vector<MemoryMove> take_moves();
/// Follows the moves since `seen` in a list of copies {addr, ram_len}: how many moved, and how many were overwritten.
struct MovedCopies {
    unsigned moved = 0, gone = 0;
};
template <class T>
MovedCopies move_copies(std::vector<T>& copies, uint32_t& seen) {
    MovedCopies r;
    const uint32_t count = memory_moves();
    if (count == seen) return r;
    seen = count;
    for (const MemoryMove& v : take_moves()) {
        for (size_t i = copies.size(); i-- > 0;) {
            T& t = copies[i];
            const uint32_t a = t.addr & 0x01FFFFFFu;
            if (a >= v.from && a + t.ram_len <= (uint64_t)v.from + v.n) {
                t.addr += v.to - v.from;
                r.moved++;
            } else if (a < v.to + v.n && a + t.ram_len > v.to) {
                copies.erase(copies.begin() + (ptrdiff_t)i);
                r.gone++;
            }
        }
    }
    return r;
}

}  // namespace fepor
