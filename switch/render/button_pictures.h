// SPDX-License-Identifier: GPL-2.0-or-later
// Switch buttons in place of the GameCube ones in the game's text.
//
// The game has them all in one small font. thug.cpp picks the character, this the pictures.
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>

#include "texture_pack.h"

namespace fepor_nx {

class ButtonPictures {
public:
    static constexpr uint32_t kWidth = 256, kHeight = 64;  // of the font

    static bool is_font(uint8_t format, uint32_t width, uint32_t height, const uint8_t* data, size_t size);
    // The font. original: its RGBA pixels, for the arrows.
    std::shared_ptr<const PackImage> image(const uint8_t* original);

private:
    std::unique_ptr<uint8_t[]> cells_;
};

ButtonPictures& button_pictures();

}  // namespace fepor_nx
