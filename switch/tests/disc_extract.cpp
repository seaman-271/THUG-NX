// SPDX-License-Identifier: GPL-2.0-or-later
// disc_extract IMAGE            lists the files of a disc (.iso or .rvz)
// disc_extract IMAGE PATH OUT   writes one of them
#include <cstdio>
#include <cstdarg>
#include <cstring>
#include <string>
#include <vector>
#include "fepor/rvz.h"
namespace fepor::rt { void log_printf(const char* f, ...) { va_list a; va_start(a, f); std::vfprintf(stderr, f, a); va_end(a); } }
int main(int n, char** v) {
    FILE* f = std::fopen(v[1], "rb"); fepor::rt::Rvz disc; std::string err;
    if (!f || !disc.open([f](uint64_t at, uint8_t* to, size_t len) { return !fseeko(f, (off_t)at, SEEK_SET) && std::fread(to, 1, len, f) == len; }, &err)) return std::puts(err.c_str()), 1;
    const auto be = [](const uint8_t* p) { return uint32_t(p[0]) << 24 | p[1] << 16 | p[2] << 8 | p[3]; };
    uint8_t h[0x440]; disc.read_at(0, h, sizeof h);
    std::vector<uint8_t> t(be(h + 0x428)); disc.read_at(be(h + 0x424), t.data(), t.size());
    const uint32_t count = be(t.data() + 8); std::vector<std::pair<uint32_t, std::string>> dirs{{count, ""}};
    for (uint32_t i = 1; i < count; i++) {
        while (i >= dirs.back().first) dirs.pop_back();
        const uint8_t* e = t.data() + i * 12;
        const std::string name = dirs.back().second + (const char*)(t.data() + count * 12 + (be(e) & 0xFFFFFF));
        if (e[0]) { dirs.emplace_back(be(e + 8), name + "/"); continue; }
        if (n < 4) std::printf("%u %s\n", be(e + 8), name.c_str());
        else if (name == v[2]) { std::vector<uint8_t> d(be(e + 8)); disc.read_at(be(e + 4), d.data(), d.size()); FILE* o = std::fopen(v[3], "wb"); std::fwrite(d.data(), 1, d.size(), o); std::fclose(o); return 0; }
    }
    return n < 4 ? 0 : 1;
}
