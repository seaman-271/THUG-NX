// SPDX-License-Identifier: GPL-2.0-or-later
// Replacement textures: .dds and .png files of any size, anywhere below the folder
// "textures", named as Dolphin names them:
//   tex1_<width>x<height>[_m]_<hash>[_<palette hash>]_<format>.dds
// Smaller levels may lie beside it in files of their own: the same name and _mip1, _mip2 and so on.
// The files are read by a thread of their own. Until one is there, the
// original texture is shown.
#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace fepor_nx {

struct PackImage {
    enum class Format : uint8_t { Rgba8, Bc1, Bc2, Bc3, Bc7 };
    struct Level {
        uint32_t width, height;
        size_t offset, bytes;
    };
    Format format = Format::Rgba8;
    std::vector<Level> levels;  // from large to small
    std::unique_ptr<uint8_t[]> data;
    size_t bytes = 0;

    uint32_t block_height() const { return format == Format::Rgba8 ? 1 : 4; }
    // Of the contents of a .dds file. Returns what is wrong with it, or null.
    const char* parse(std::unique_ptr<uint8_t[]> file, size_t size);
    // The same for a .png file. Makes the smaller levels too.
    const char* parse_png(const uint8_t* file, size_t size);
    // Bytes of all the smaller levels of a picture.
    static size_t smaller_bytes(uint32_t width, uint32_t height);
    // Takes a picture with that much room behind it, and fills the room.
    void make_levels(std::unique_ptr<uint8_t[]> rgba, uint32_t width, uint32_t height);
    // Puts the pictures of _mip files in place of the smaller levels, from level 1 on. Returns how many fit.
    uint32_t take_levels(const std::vector<PackImage>& mips);
    // BC7: gives fully transparent blocks the hidden colour of the solid block next to them. Returns how many.
    uint32_t colour_empty_blocks();

private:
    void halve(size_t level);  // makes this level from the one before
};

class TexturePack {
public:
    ~TexturePack() { stop(); }

    // Find the files. Call once, before the game and the renderer start.
    void open(const char* folder);
    void stop();
    uint32_t files() const { return uint32_t(entries_.size()); }

    // The replacement of a texture in the game's memory, or -1. palette: as the game loaded it.
    int find(uint8_t format, uint32_t width, uint32_t height, const uint8_t* data, size_t size, const uint8_t* palette,
             size_t paletteSize) const;

    // The picture when it is in memory. Otherwise it is read soon, and changes() counts up.
    std::shared_ptr<const PackImage> image(int index);
    bool failed(int index);
    // The renderer shows this one. Counted for the log.
    void shown(int index);
    uint32_t changes() const { return changes_.load(std::memory_order_acquire); }
    // Read everything that fits into memory now.
    void precache(bool on);

private:
    struct Entry {
        std::string path;
        std::string name;               // without ending, _arb and _mip
        std::vector<std::string> mips;  // files of levels 1, 2 and so on
        std::shared_ptr<const PackImage> image;
        uint64_t used = 0;
        size_t room = 0;  // about what it takes in memory
        bool wanted = false, failed = false, shown = false;
    };
    struct Name {
        uint64_t texture = 0, palette = 0;
        bool anyTexture = false, anyPalette = false, hasPalette = false;
        int entry = -1;
    };
    static uint64_t shape(uint32_t format, uint32_t width, uint32_t height) {
        return uint64_t(format) << 32 | uint64_t(width) << 16 | height;
    }
    void add_mips();
    void add_folder(const std::string& folder, int depth);
    bool add_file(const std::string& folder, const std::string& name);
    void run();
    void load(int index);
    // Returns what is wrong, or null.
    static const char* read_image(const std::string& path, PackImage& image);
    int next();          // to read, or -1. Called with the lock.
    void make_room();    // Called with the lock.
    void report(const char* when);  // Called with the lock.

    std::vector<Entry> entries_;
    std::unordered_map<uint64_t, std::vector<Name>> names_;  // by shape; not changed after open()
    std::unordered_map<std::string, std::vector<std::pair<int, std::string>>> mipFiles_;  // while looking for files
    std::vector<int> queue_;                                 // wanted by the renderer
    size_t held_ = 0, limit_ = 0;
    uint64_t clock_ = 0;
    std::vector<int> order_;  // for precaching: small ones first
    size_t precached_ = 0;    // of order_
    size_t sized_ = 0;        // entries whose size is known
    uint32_t shown_ = 0, nextReport_ = 100;
    bool precache_ = false, stop_ = false, reported_ = false;
    std::atomic<uint32_t> changes_{0};
    std::mutex mutex_;
    std::condition_variable wake_;
    std::thread thread_;
};

TexturePack& texture_pack();

// Dolphin's hash of a texture.
uint64_t texture_hash(const uint8_t* data, size_t size);

// Bytes that can still be allocated.
size_t free_memory();

}  // namespace fepor_nx
