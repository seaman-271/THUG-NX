// SPDX-License-Identifier: GPL-2.0-or-later
// Settings menu state and the small software-drawn overlay used by the renderer.
#pragma once

#include <atomic>
#include <cstdint>

namespace fepor_nx {

void menu_action(int move, int change, bool accept);
void menu_tab(int step);  // L and R
struct MenuState {
    std::atomic<int> text{0}, ui{0}, counter{0}, row{0};
    std::atomic<int> custom{1};    // show the textures of the pack
    std::atomic<int> precache{1};  // read all of them into memory at the start
    std::atomic<int> mips{1};  // settings.ini "mips" (1 GX mipmaps, 0 base level only)
    std::atomic<int> efbcomp{
        1};  // settings.ini "efbcomp" (1 compressed EFB colour, 0 uncompressed; no measured difference)
    std::atomic<int> chunk{1};      // settings.ini "chunk" (1 chunked submission, 0 end of frame)
    std::atomic<int> spec{1};       // settings.ini "spec" (1 specialised TEV shaders, 0 generic)
    std::atomic<int> docked{0};     // 1080p picture on the handheld screen
    std::atomic<int> films{1};      // skipped at the start: 0 none, 1 the logos, 2 the logos and the intro
    std::atomic<int> autosave{1};   // the story saves itself
    std::atomic<int> unlock{0};     // levels, skaters, films and cheats count as unlocked
    std::atomic<int> turnX{0}, turnY{0};  // the right stick the other way round
    std::atomic<int> film{0};       // remove the movies' interlacing lines (movie_film.h)
    std::atomic<int> menuhold{1};   // Minus opens the menu 0 when pressed, 1 when held
    std::atomic<int> smaa{0};       // smooth the edges of the 3D scene (render_effects.cpp)
    std::atomic<int> aniso{2};      // anisotropic filtering: 0 off, then 2, 4, 8 and 16 samples
    std::atomic<bool> confirm{false}, save{false};
    std::atomic<bool> quit{false};  // "Exit game": leave the main loop
    std::atomic<unsigned> loaded{0};

    std::atomic<unsigned> fps{0};       // presented frames, independent of SaltyNX
    std::atomic<bool> open{false};      // true while the settings menu is shown
    std::atomic<uint32_t> revision{1};  // changes whenever the menu picture changes
};

MenuState& menu_state();
int menu_rows();

// Read/write sdmc:/switch/thug-nx/settings.ini.
void menu_load();
void menu_save();

const char* resolution_label(int index);  // "480P", "720P", "1080P"

// Draw the settings window (open) or the small FPS badge into a tightly packed
// RGBA8 image and return its size. One image pixel is one screen pixel; big
// selects the 1080p sizes. docked greys out the options for handheld mode.
struct MenuImage {
    int w, h;
};
constexpr int kMenuMaxW = 1380;
constexpr int kMenuMaxH = 930;
MenuImage menu_render(uint8_t* pixels, bool open, bool big, bool docked);

}  // namespace fepor_nx
