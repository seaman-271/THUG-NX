// SPDX-License-Identifier: GPL-2.0-or-later
// Two loading pictures of the game show a GameCube controller or its buttons. Ours go over them.
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <iterator>

#include "fepor/rt.h"
#include "loading_art.h"
#include "png_image.h"

namespace fepor_nx {
namespace {
constexpr uint32_t kW = 640, kH = 448;

uint64_t picture_hash(const uint32_t* argb) {
    uint64_t h = 0xcbf29ce484222325ull;
    for (uint32_t i = 0; i < kW * kH; i += 7) h = (h ^ (argb[i] & 0xFFFFFF)) * 0x100000001b3ull;
    return h;
}

void lay_over(uint32_t* argb, const uint8_t* file, size_t size) {
    PngImage png;
    if (png_read(file, size, kW, 0, png) || png.width != kW || png.height != kH) return;
    for (uint32_t i = 0; i < kW * kH; i++) {
        const uint8_t* p = &png.rgba[size_t(i) * 4];
        const uint32_t a = p[3];
        if (!a) continue;
        uint32_t out = 0xFF000000;
        for (int c = 0, shift = 16; c < 3; c++, shift -= 8) out |= (p[c] * a + (argb[i] >> shift & 255) * (255 - a) + 127) / 255 << shift;
        argb[i] = out;
    }
}

// What is left of the controller around "LOADING": the word itself is grey.
void grey(uint32_t* argb, uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1) {
    for (uint32_t y = y0; y < y1; y++)
        for (uint32_t x = x0; x < x1; x++) {
            uint32_t& p = argb[size_t(y) * kW + x];
            const uint32_t r = p >> 16 & 255, g = p >> 8 & 255, b = p & 255;
            const uint32_t least = std::min({r, g, b}), most = std::max({r, g, b});
            if (most - least < 24) continue;
            const uint32_t v = least / 2;
            p = 0xFF000000 | v << 16 | (v + 5) << 8 | (v + 9);
        }
}
// A blue light in the dark, between the two red lines. "LOADING" stays.
void background(uint32_t* argb) {
    // Signed numbers: the differences go below zero.
    const auto ramp = [](float v, float a, float b) { return std::clamp((v - a) / (b - a), 0.f, 1.f); };
    float across[kW];
    for (uint32_t x = 0; x < kW; x++) across[x] = std::exp(-std::pow((float(x) - 320) / 225, 2.f));
    uint32_t noise = 1;
    for (int y = 77; y < 393; y++) {
        const float down = std::exp(-std::pow((float(y) - 220) / 130, 2.f)), rows = ramp(y, 77, 80) * ramp(393 - y, 0, 6);
        for (int x = 0; x < int(kW); x++) {
            const float inside = ramp(x, 0, 52) * ramp(int(kW) - x, 0, 22) * rows * (1 - ramp(x, 201, 210) * ramp(456 - x, 0, 9) * ramp(y, 345, 351));
            const float light = across[x] * down;
            uint32_t& p = argb[size_t(y) * kW + x];
            uint32_t out = 0xFF000000;
            constexpr float kLow[] = {10, 18, 26}, kHigh[] = {14, 46, 66};
            noise = noise * 1664525 + 1013904223;
            const float grain = float(noise >> 24) / 128;  // hides the steps between the colours
            for (int c = 0, shift = 16; c < 3; c++, shift -= 8)
                out |= uint32_t((kLow[c] + kHigh[c] * light + grain) * inside + float(p >> shift & 255) * (1 - inside)) << shift;
            p = out;
        }
    }
}
}  // namespace

// Guest thread, for each complete picture that the game draws itself.
void loading_art(uint32_t* argb) {
    const uint64_t h = picture_hash(argb);
    if (h == 0xfc4b60d1cbc51f8aull) {
        grey(argb, 201, 340, 456, 392);
        background(argb);
        if (fepor::rt::pro_controller.load(std::memory_order_relaxed)) lay_over(argb, kEditorPro, std::size(kEditorPro));
        else lay_over(argb, kEditorJoyCon, std::size(kEditorJoyCon));
    } else if (h == 0xcd1dce9ba3997f59ull) {
        lay_over(argb, kTrick, std::size(kTrick));
    }
#ifndef __SWITCH__
    if (std::getenv("FEPOR_ART_LOG")) fepor::rt::log_printf("picture: %016llx\n", (unsigned long long)h);
#endif
}

}  // namespace fepor_nx
