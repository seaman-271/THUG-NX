// SPDX-License-Identifier: GPL-2.0-or-later
// PC test of texture_pack.cpp: texture_pack_test FOLDER prints every picture's levels.
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <thread>
#include "fepor/rt.h"
#include "texture_pack.h"
namespace fepor::rt {
void log_printf(const char* f, ...) { va_list a; va_start(a, f); std::vprintf(f, a); va_end(a); }
uint64_t profile_ns() { return 0; }
void pin_thread(const char*, int, int) {}
bool four_cores() { return false; }
}
int main(int, char** v) {
    auto& pack = fepor_nx::texture_pack();
    pack.open(v[1]);
    for (uint32_t i = 0; i < pack.files(); i++) {
        std::shared_ptr<const fepor_nx::PackImage> image;
        while (!(image = pack.image(int(i))) && !pack.failed(int(i))) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        if (!image) { std::printf("%u failed\n", i); continue; }
        std::printf("%u format %d:", i, int(image->format));
        for (const auto& l : image->levels) {
            const uint8_t* p = image->data.get() + l.offset;
            std::printf(" %ux%u(%02x%02x%02x%02x)", l.width, l.height, p[0], p[1], p[2], p[3]);
        }
        std::printf("\n");
    }
    pack.stop();
}
