// SPDX-License-Identifier: GPL-2.0-or-later
// Disc image reader (ISO/GCM by disc offset; disc.rs IsoDisc, .rvz in rvz.cpp) and the boot
// environment (boot.rs, dol.rs): DOL sections, low-memory globals, FST/BI2 at
// the top of MEM1.
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <mutex>

#include "fepor/disc_copy.h"
#include "fepor/port_hooks.h"
#include "fepor/rt.h"
#include "fepor/rvz.h"

bool fepor::wide_screen = false;

namespace fepor::rt {
namespace {

uint32_t be32(const uint8_t* p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }

constexpr uint64_t kBootBinSize = 0x440;
constexpr uint64_t kBi2Offset = 0x440;
constexpr size_t kBi2Size = 0x2000;
constexpr uint64_t kApploaderOffset = 0x2440;
constexpr size_t kApploaderHeader = 0x20;
constexpr size_t kDolHeaderSize = 0x100;
constexpr int kDolSections = 18;  // 7 text + 11 data
constexpr uint32_t kGcmMagic = 0xC2339F3Du;

// boot.rs: TV format in 0x800000CC (0 NTSC, 1 PAL).
uint32_t video_mode(const std::string& game_id) {
    if (game_id.size() > 3) {
        const char c = game_id[3];
        if (c == 'P' || c == 'D' || c == 'F' || c == 'S' || c == 'I' || c == 'H' || c == 'U') return 1;
    }
    return 0;
}

bool fail(std::string* err, const std::string& msg) {
    if (err) *err = msg;
    return false;
}

}  // namespace

Disc::Disc() = default;

Disc::~Disc() {
    if (fd_ >= 0) ::close(fd_);
    if (japan_fd_ >= 0) ::close(japan_fd_);
}

bool Disc::open(const std::string& iso_path, std::string* err) {
    if (fd_ >= 0) {
        ::close(fd_);
        fd_ = -1;
    }
    fd_ = ::open(iso_path.c_str(), O_RDONLY);
    if (fd_ < 0) return fail(err, "cannot open disc image " + iso_path);
    struct stat st{};
    if (fstat(fd_, &st) != 0) return fail(err, "cannot stat disc image " + iso_path);
    size_ = (uint64_t)st.st_size;
    path_ = iso_path;
    copy_ = std::make_unique<DiscCopy>();
    rvz_.reset();
    uint8_t magic[4] = {};
    if (read_file(fd_, 0, magic, sizeof magic) && Rvz::is_rvz(magic)) {
        rvz_ = std::make_unique<Rvz>();
        const auto file = [this, end = size_](uint64_t offset, uint8_t* buf, size_t len) {
            return offset <= end && len <= end - offset &&
                   ((copy_ && copy_->read(offset, buf, len)) || read_file(fd_, offset, buf, len));
        };
        if (!rvz_->open(file, err)) return false;
        size_ = rvz_->size();
    }
    disc_size_ = size_;
    boot_.assign(kBootBinSize, 0);
    if (!read_at(0, boot_.data(), boot_.size())) return fail(err, "disc image too small");
    if (be32(boot_.data() + 0x1C) != kGcmMagic) return fail(err, "GCM magic not found: not a GameCube disc image");
    game_id_.assign((const char*)boot_.data(), 6);
    bi2_.assign(kBi2Size, 0);
    if (!read_at(kBi2Offset, bi2_.data(), bi2_.size())) return fail(err, "cannot read bi2.bin");
    dol_off_ = be32(boot_.data() + 0x420);
    fst_off_ = be32(boot_.data() + 0x424);
    fst_size_ = be32(boot_.data() + 0x428);
    if (fst_off_ == 0 || fst_size_ == 0 || (uint64_t)fst_off_ + fst_size_ > size_)
        return fail(err, "bad FST location in the disc header");
    return true;
}

bool Disc::read_file(int fd, uint64_t offset, uint8_t* buf, size_t len) {
    size_t got = 0;
#ifdef __SWITCH__
    // newlib has no pread: seek and read under a lock (threads share the file).
    static std::mutex mu;
    std::lock_guard<std::mutex> lk(mu);
    while (got < len) {
        if (::lseek(fd, (off_t)(offset + got), SEEK_SET) < 0) return false;
        const ssize_t n = ::read(fd, buf + got, len - got);
        if (n <= 0) return false;
        got += (size_t)n;
    }
#else
    while (got < len) {
        const ssize_t n = ::pread(fd, buf + got, len - got, (off_t)(offset + got));
        if (n <= 0) return false;
        got += (size_t)n;
    }
#endif
    return true;
}

bool Disc::read_disc(uint64_t offset, uint8_t* buf, size_t len) const {
    if (offset + len > disc_size_) {  // the pieces after the end; nothing lies between them
        const size_t on_disc = offset < disc_size_ ? size_t(disc_size_ - offset) : 0;
        std::memset(buf + on_disc, 0, len - on_disc);
        len = on_disc;
    }
    if (len == 0) return true;
    if (rvz_) return rvz_->read_at(offset, buf, len);
    return (copy_ && copy_->read(offset, buf, len)) || read_file(fd_, offset, buf, len);
}

void Disc::start_copy() {
    std::vector<uint8_t> fst;
    if (!sys_file("fst.bin", fst, nullptr) || fst.size() < 12) return;
    const size_t n = be32(fst.data() + 8);
    if (n > fst.size() / 12) return;
    std::vector<std::pair<uint64_t, uint64_t>> ranges;
    for (size_t i = 1; i < n; i++) {
        const uint8_t* const e = fst.data() + i * 12;
        const size_t name = n * 12 + (be32(e) & 0xFFFFFFu);
        if (e[0] != 0 || name >= fst.size()) continue;
        const uint8_t* const text = fst.data() + name;
        const uint8_t* const stop = std::find(text, static_cast<const uint8_t*>(fst.data()) + fst.size(), uint8_t{0});
        if (stop - text > 4 && (!std::memcmp(stop - 4, ".thp", 4) || !std::memcmp(stop - 4, ".stm", 4))) continue;
        const uint64_t at = be32(e + 4), size = be32(e + 8);
        if (!size || at + size > disc_size_) continue;
        if (rvz_) rvz_->where(at, size, ranges);
        else ranges.emplace_back(at, at + size);
    }
    // Neighbours become one part, with the small gaps between them.
    constexpr uint64_t kGap = 256u << 10;
    std::sort(ranges.begin(), ranges.end());
    std::vector<DiscCopy::Part> parts;
    for (const auto& [from, to] : ranges) {
        if (!parts.empty() && from <= parts.back().to + kGap) parts.back().to = std::max(parts.back().to, to);
        else parts.push_back({from, to});
    }
    copy_->start(path_, std::move(parts), [] { return machine().hw.disc_loading(); });
}

void Disc::stop_copy() {
    if (copy_) copy_->stop();
}

bool Disc::lay_japan(uint64_t offset, uint8_t* buf, size_t len) const {
    const uint64_t end = offset + len;
    auto first = std::upper_bound(japan_.begin(), japan_.end(), offset,
                                  [](uint64_t at, const Piece& p) { return at < (uint64_t)p.at + p.len; });
    auto last = first;
    while (last != japan_.end() && last->at < end) ++last;
    if (first == last) return true;
    // Neighbours on the disc are neighbours in the file: one read for all of them.
    const uint32_t from = first->from;
    std::vector<uint8_t> data(std::prev(last)->from + std::prev(last)->len - from);
    if (!read_file(japan_fd_, from, data.data(), data.size())) return false;
    for (; first != last; ++first) {
        const uint64_t a = std::max<uint64_t>(offset, first->at), b = std::min<uint64_t>(end, (uint64_t)first->at + first->len);
        std::memcpy(buf + (a - offset), data.data() + (first->from - from) + (a - first->at), size_t(b - a));
    }
    return true;
}

bool Disc::add_japan(const std::string& path, std::string* err) {
    constexpr size_t kHead = 24, kEntry = 12;
    constexpr uint32_t kManiac = 1, kVoices = 2;
    struct stat st{};
    japan_fd_ = ::open(path.c_str(), O_RDONLY);
    uint8_t head[kHead];
    if (japan_fd_ < 0 || fstat(japan_fd_, &st) != 0 || (uint64_t)st.st_size < kHead ||
        !read_file(japan_fd_, 0, head, sizeof head) || std::memcmp(head, "FEPORJP1", 8) != 0)
        return fail(err, "not made by this version's installer");
    const uint32_t flags = be32(head + 8), count = be32(head + 12);
    if (be32(head + 20) != (uint64_t)st.st_size || count > (st.st_size - kHead) / kEntry)
        return fail(err, "it is cut off; copy it again");
    std::vector<uint8_t> fst, table(count * kEntry);
    if (!sys_file("fst.bin", fst, err) || !read_file(japan_fd_, kHead, table.data(), table.size()))
        return fail(err, "cannot read it");
    uint32_t hash = 0x811c9dc5u;  // FNV-1a
    for (const uint8_t b : fst) hash = (hash ^ b) * 0x01000193u;
    if (hash != be32(head + 16)) return fail(err, "it was made with another USA disc");
    std::vector<Piece> pieces(count);
    uint64_t end = 0, from = kHead + table.size();
    for (uint32_t i = 0; i < count; i++) {
        const uint8_t* const e = table.data() + i * kEntry;
        const Piece p = pieces[i] = {be32(e), be32(e + 4), be32(e + 8)};
        if (p.at < end || p.from != from || p.len > (uint64_t)st.st_size - from) return fail(err, "it is damaged");
        end = (uint64_t)p.at + p.len;
        from += p.len;
    }
    japan_ = std::move(pieces);
    size_ = std::max<uint64_t>(size_, (end + 0xFFFF) & ~0xFFFFull);  // the game reads whole sectors, di.cpp whole blocks
    log_printf("boot: japan.dat: %s%s%s\n", flags & kManiac ? "Maniac" : "", flags == (kManiac | kVoices) ? " and " : "",
               flags & kVoices ? "Japanese voices" : "");
    return true;
}

bool Disc::read_at(uint64_t offset, uint8_t* buf, size_t len) const {
    if (fd_ < 0) return false;
    if (offset + len > size_) return false;
    if (!read_disc(offset, buf, len) || !lay_japan(offset, buf, len)) return false;
    if (sword_fix_ && offset < sword_fix_ + 3 && offset + len > sword_fix_) {
        static constexpr uint8_t kReturn[3] = {0x19, 0x00, 0x39};  // push 0, return
        for (uint64_t i = 0; i < 3; i++)
            if (sword_fix_ + i >= offset && sword_fix_ + i < offset + len) buf[sword_fix_ + i - offset] = kReturn[i];
    }
    return true;
}

// Ike's extra Iron Swords. The US release left an event in chapter 1's
// script (function 28 of Scripts/C02.cmb) that hands him three more on turn 1,
// besides the one he gets after the prologue. Its body returns at once instead.
void Disc::find_sword_event(const std::vector<uint8_t>& fst) {
    sword_fix_ = 0;
    if (fst.size() < 12) return;
    const size_t n = be32(fst.data() + 8);
    if (n > fst.size() / 12) return;
    static constexpr uint8_t kEvent[43] = {0x07, 0x00, 0x1d, 0x05, 0x0b, 0x38, 0x08, 0x63, 0x01, 0x21, 0x01,
                                           0x00, 0x1d, 0x0b, 0x09, 0x38, 0x0b, 0x17, 0x02, 0x20, 0x01, 0x00,
                                           0x1d, 0x0b, 0x09, 0x38, 0x0b, 0x17, 0x02, 0x20, 0x01, 0x00, 0x1d,
                                           0x0b, 0x09, 0x38, 0x0b, 0x17, 0x02, 0x20, 0x19, 0x00, 0x39};
    for (size_t i = 1; i < n; i++) {
        const uint8_t* e = fst.data() + i * 12;
        const size_t name = n * 12 + (be32(e) & 0xFFFFFFu);
        if (e[0] != 0 || name + 8 > fst.size() || std::memcmp(fst.data() + name, "C02.cmb", 8) != 0) continue;
        const uint64_t at = (uint64_t)be32(e + 4) + 0x1fe4;
        uint8_t code[sizeof kEvent];
        if (read_at(at, code, sizeof code) && std::memcmp(code, kEvent, sizeof code) == 0) {
            sword_fix_ = at;
            log_printf("boot: chapter 1 no longer gives Ike three extra Iron Swords\n");
        }
        return;
    }
}

bool Disc::sys_file(const char* name, std::vector<uint8_t>& out, std::string* err) const {
    out.clear();
    if (std::strcmp(name, "boot.bin") == 0) {
        out = boot_;
        return true;
    }
    if (std::strcmp(name, "bi2.bin") == 0) {
        out = bi2_;
        return true;
    }
    if (std::strcmp(name, "fst.bin") == 0) {
        out.resize(fst_size_);
        if (!read_at(fst_off_, out.data(), out.size())) return fail(err, "cannot read fst.bin");
        return true;
    }
    if (std::strcmp(name, "apploader.img") == 0) {
        uint8_t hdr[kApploaderHeader];
        if (!read_at(kApploaderOffset, hdr, sizeof hdr)) return fail(err, "cannot read the apploader header");
        const size_t len = kApploaderHeader + be32(hdr + 0x14) + be32(hdr + 0x18);
        out.resize(len);
        if (!read_at(kApploaderOffset, out.data(), len)) return fail(err, "cannot read apploader.img");
        return true;
    }
    if (std::strcmp(name, "main.dol") == 0) {
        uint8_t hdr[kDolHeaderSize];
        if (!read_at(dol_off_, hdr, sizeof hdr)) return fail(err, "cannot read the DOL header");
        uint32_t size = kDolHeaderSize;
        for (int i = 0; i < kDolSections; i++) {
            const uint32_t off = be32(hdr + i * 4);
            const uint32_t len = be32(hdr + 0x90 + i * 4);
            if (len != 0) {
                const uint64_t end = (uint64_t)off + len;
                if (end > size) size = (uint32_t)end;
            }
        }
        out.resize(size);
        if (!read_at(dol_off_, out.data(), size)) return fail(err, "cannot read main.dol");
        return true;
    }
    return fail(err, std::string("unknown system file ") + name);
}

std::atomic<bool> g_wide_wanted{false};


bool boot_machine(Machine& m, Disc& disc, uint32_t* entry, std::string* err) {
    std::vector<uint8_t> dol, boot, bi2, fst;
    if (!disc.sys_file("main.dol", dol, err)) return false;
    if (!disc.sys_file("boot.bin", boot, err)) return false;
    if (!disc.sys_file("bi2.bin", bi2, err)) return false;
    if (!disc.sys_file("fst.bin", fst, err)) return false;
    if (dol.size() < kDolHeaderSize) return fail(err, "DOL is shorter than its header");
    const uint8_t* h = dol.data();

    // Copy the section bytes into MEM1 (big-endian on the guest side, raw in memory).
    for (int i = 0; i < kDolSections; i++) {
        const uint32_t off = be32(h + i * 4);
        const uint32_t addr = be32(h + (i < 7 ? 0x48 : 0x64) + (i < 7 ? i : i - 7) * 4);
        const uint32_t size = be32(h + 0x90 + i * 4);
        if (size == 0) continue;
        if ((uint64_t)off + size > dol.size()) return fail(err, "DOL section outside the file");
        m.write_bytes(addr, dol.data() + off, size);
    }
    if (disc.game_id() != "GTDE52") return fail(err, "this build needs the USA disc, GTDE52");
    wide_apply(0);
    wide_find_files(fst);
    // BSS (h+0xD8/h+0xDC) is already zero: MEM1 starts zeroed and was never used
    // (reboot_machine() clears it).

    const uint32_t top = 0x80000000u + kMem1Size;
    const uint32_t fst_size = ((uint32_t)fst.size() + 31u) & ~31u;
    const uint32_t fst_addr = top - fst_size;
    const uint32_t bi2_addr = fst_addr - (uint32_t)kBi2Size;

    m.write_bytes(0x80000000, boot.data(), 0x20);  // disc header head: ID, maker, disc number, version, magic
    m.write_bytes(0x80003180, boot.data(), 4);     // disc info block mirror
    m.write_bytes(fst_addr, fst.data(), fst.size());
    m.write_bytes(bi2_addr, bi2.data(), bi2.size() < kBi2Size ? bi2.size() : kBi2Size);

    const uint32_t mode = video_mode(disc.game_id());
    m.write_u32(0x80000020, 0x0D15EA5Eu);  // boot kind: normal
    m.write_u32(0x80000024, 1);            // version
    m.write_u32(0x80000028, kMem1Size);     // physical memory size
    m.write_u32(0x8000002C, 1);            // console type: retail
    m.write_u32(0x80000030, 0);            // arena low (OSInit sets it)
    m.write_u32(0x80000034, bi2_addr);     // arena high
    m.write_u32(0x80000038, fst_addr);
    m.write_u32(0x8000003C, fst_size);
    m.write_u32(0x800000CC, mode);
    m.hw.set_video_mode(mode == 1);
    m.write_u32(0x800000D0, (uint32_t)kAramSize);  // ARAM size
    m.write_u32(0x800000EC, top);                  // top of RAM
    m.write_u32(0x800000F0, kMem1Size);             // simulated memory size
    m.write_u32(0x800000F4, bi2_addr);
    m.write_u32(0x800000F8, 162000000u);  // bus clock
    m.write_u32(0x800000FC, 486000000u);  // CPU clock

    *entry = be32(h + 0xE0);
    m.hw.attach_disc(&disc);
    return true;
}

// Start again from power-on state, as the console does after a reset.
bool reboot_machine(Machine& m, Disc& disc, uint32_t* entry, std::string* err) {
    m.hw.reset();
    std::fill(m.ram.begin(), m.ram.end(), 0);
    fepor::memory_written(0, kRamSize);
    std::fill(std::begin(m.cpu_sprs), std::end(m.cpu_sprs), 0);
    m.dec_armed = false;
    return boot_machine(m, disc, entry, err);
}

void skip_logos(Machine&) {}

}  // namespace fepor::rt
