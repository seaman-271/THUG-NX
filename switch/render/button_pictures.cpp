// SPDX-License-Identifier: GPL-2.0-or-later
#include "button_pictures.h"

#include <algorithm>
#include <cstring>

#include "button_font.h"
#include "frame_queue.h"
#include "png_image.h"

namespace fepor_nx {
namespace {

constexpr uint32_t kCell = 128;  // of button_font.h
enum Cell { kA, kB, kX, kY, kL, kR, kZL, kZR, kPlus, kStickL, kStickR };  // its first pictures
constexpr uint32_t kScale = 4;   // of the new pictures
constexpr uint8_t kGxC8 = 9;
constexpr uint64_t kFontHash = 0x6431c18f65d358fcull;

struct Canvas {
    std::unique_ptr<uint8_t[]> rgba;
    uint32_t width, height;

    // A cell as a square around a point.
    void draw(const uint8_t* cells, int cell, float x, float y, float size) {
        const uint8_t* from = cells + size_t(cell) * kCell * kCell * 4;
        const float step = kCell / size, left = x - size / 2, top = y - size / 2;
        for (int py = std::max(int(top), 0); py < std::min(int(top + size + 1), int(height)); py++) {
            for (int px = std::max(int(left), 0); px < std::min(int(left + size + 1), int(width)); px++) {
                const float u = std::clamp((px + .5f - left) * step - .5f, 0.f, kCell - 1.001f);
                const float v = std::clamp((py + .5f - top) * step - .5f, 0.f, kCell - 1.001f);
                const int iu = int(u), iv = int(v);
                const float fu = u - iu, fv = v - iv;
                const float weight[4] = {(1 - fu) * (1 - fv), fu * (1 - fv), (1 - fu) * fv, fu * fv};
                float sum[3] = {}, alpha = 0;
                for (int k = 0; k < 4; k++) {
                    const uint8_t* p = from + (size_t(iv + (k >> 1)) * kCell + iu + (k & 1)) * 4;
                    const float a = weight[k] * p[3];
                    alpha += a;
                    for (int c = 0; c < 3; c++) sum[c] += a * p[c];
                }
                if (alpha < .5f) continue;
                // Over what is there.
                uint8_t* to = rgba.get() + (size_t(py) * width + px) * 4;
                const float under = to[3] * (1 - alpha / 255), all = alpha + under;
                for (int c = 0; c < 3; c++) to[c] = uint8_t((sum[c] + to[c] * under) / all + .5f);
                to[3] = uint8_t(std::min(all + .5f, 255.f));
            }
        }
    }
    // The font, larger. Colours of transparent pixels do not count.
    void enlarge(const uint8_t* from, uint32_t w, uint32_t h) {
        for (uint32_t y = 0; y < height; y++) {
            for (uint32_t x = 0; x < width; x++) {
                const float u = std::clamp((x + .5f) / kScale - .5f, 0.f, w - 1.001f);
                const float v = std::clamp((y + .5f) / kScale - .5f, 0.f, h - 1.001f);
                const int iu = int(u), iv = int(v);
                const float fu = u - iu, fv = v - iv;
                const float weight[4] = {(1 - fu) * (1 - fv), fu * (1 - fv), (1 - fu) * fv, fu * fv};
                float sum[3] = {}, alpha = 0;
                for (int k = 0; k < 4; k++) {
                    const uint8_t* p = from + (size_t(iv + (k >> 1)) * w + iu + (k & 1)) * 4;
                    const float a = weight[k] * p[3];
                    alpha += a;
                    for (int c = 0; c < 3; c++) sum[c] += a * p[c];
                }
                uint8_t* to = rgba.get() + (size_t(y) * width + x) * 4;
                if (alpha < .5f) continue;
                for (int c = 0; c < 3; c++) to[c] = uint8_t(sum[c] / alpha + .5f);
                to[3] = uint8_t(alpha + .5f);
            }
        }
    }
    void fill(float x0, float y0, float x1, float y1, uint32_t colour) {
        for (int y = int(y0 * kScale); y < int(y1 * kScale); y++)
            for (int x = int(x0 * kScale); x < int(x1 * kScale); x++)
                std::memcpy(rgba.get() + (size_t(y) * width + x) * 4, &colour, 4);
    }
};

}  // namespace

bool ButtonPictures::is_font(uint8_t format, uint32_t width, uint32_t height, const uint8_t* data, size_t size) {
    return format == kGxC8 && width == kWidth && height == kHeight && texture_hash(data, size) == kFontHash;
}

std::shared_ptr<const PackImage> ButtonPictures::image(const uint8_t* original) {
    if (!cells_) {
        PngImage png;
        if (png_read(kButtonPng, sizeof kButtonPng, 8192, 0, png)) return nullptr;
        cells_ = std::move(png.rgba);
    }
    Canvas canvas;
    canvas.width = kWidth * kScale;
    canvas.height = kHeight * kScale;
    canvas.rgba.reset(new uint8_t[size_t(canvas.width) * canvas.height * 4 + PackImage::smaller_bytes(canvas.width, canvas.height)]());
    canvas.enlarge(original, kWidth, kHeight);
    canvas.fill(0, 0, 100, 33, 0);    // Y, B, X, A
    canvas.fill(190, 0, 242, 33, 0);  // Start, Z
    canvas.fill(80, 33, 206, 58, 0);  // L, R, L + R
    const auto put = [&](Cell cell, float x, float y, float size) {
        canvas.draw(cells_.get(), cell, x * kScale, y * kScale, size * kScale);
    };
    put(kY, 17, 12, 20.5f);  // where round_buttons() in thug.cpp looks for them
    put(kB, 45, 12, 20.5f);
    put(kX, 67.5f, 12, 20.5f);
    put(kA, 89.5f, 12, 20);
    put(kPlus, 201.5f, 12, 20);
    put(kStickL, 226.5f, 12, 20.5f);
    put(kL, 93.5f, 44, 22.5f);
    put(kR, 118.5f, 44, 22.5f);
    put(kL, 158.5f, 44, 21);
    put(kR, 191.5f, 44, 21);
    canvas.fill(204, 32.5f, 256, 58, 0);  // ZL and ZR, which the GameCube does not have
    canvas.draw(cells_.get(), kZL, 218 * kScale, 44 * kScale, 20.5f * kScale);
    canvas.draw(cells_.get(), kZR, 243 * kScale, 44 * kScale, 20.5f * kScale);
    constexpr uint32_t kEdge = 0xFF1E1818, kLight = 0xFFF2EEEE;
    canvas.fill(170.5f, 42, 179.5f, 46, kEdge);
    canvas.fill(173, 39.5f, 177, 48.5f, kEdge);
    canvas.fill(171.5f, 43, 178.5f, 45, kLight);
    canvas.fill(174, 40.5f, 176, 47.5f, kLight);
    auto made = std::make_shared<PackImage>();
    made->make_levels(std::move(canvas.rgba), canvas.width, canvas.height);
    return made;
}

ButtonPictures& button_pictures() {
    static ButtonPictures pictures;
    return pictures;
}

}  // namespace fepor_nx

bool fepor::rt::is_button_font(uint8_t format, uint32_t width, uint32_t height, const uint8_t* data, size_t size) noexcept {
    return fepor_nx::ButtonPictures::is_font(format, width, height, data, size);
}
