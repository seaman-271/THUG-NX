// SPDX-License-Identifier: GPL-2.0-or-later
// pack_use IMAGE FOLDER OUT: which files of a texture pack fit a picture on the disc.
// OUT gets "KIND files path": tpl = a picture of a .tpl, colours = same picture with other colours,
// raw = the bytes are on the disc outside a .tpl, none = not on the disc.
#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <map>
#include <set>
#include <thread>
#include <atomic>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>
#include "fepor/rt.h"
#include "fepor/rvz.h"
#define private public
#include "texture_pack.h"
#undef private
namespace fepor::rt {
void log_printf(const char* f, ...) { va_list a; va_start(a, f); std::vfprintf(stderr, f, a); va_end(a); }
uint64_t profile_ns() { return 0; }
void pin_thread(const char*, int, int) {}
bool four_cores() { return false; }
}
using Bytes = std::vector<uint8_t>;
static uint32_t be(const uint8_t* p) { return uint32_t(p[0]) << 24 | p[1] << 16 | p[2] << 8 | p[3]; }
static uint32_t be2(const uint8_t* p) { return uint32_t(p[0]) << 8 | p[1]; }
static size_t level_size(uint32_t f, uint32_t w, uint32_t h) {
    static const int bw[15] = {8, 8, 8, 4, 4, 4, 4, 0, 8, 8, 4, 0, 0, 0, 8}, bh[15] = {8, 4, 4, 4, 4, 4, 4, 0, 8, 4, 4, 0, 0, 0, 8};
    if (f > 14 || !bw[f]) return 0;
    return size_t((w + bw[f] - 1) / bw[f]) * ((h + bh[f] - 1) / bh[f]) * (f == 6 ? 64 : 32);
}
int main(int n, char** v) {
    if (n < 4) return 2;
    FILE* f = std::fopen(v[1], "rb"); fepor::rt::Rvz disc; std::string err;
    if (!f || !disc.open([f](uint64_t at, uint8_t* to, size_t len) { return !fseeko(f, (off_t)at, SEEK_SET) && std::fread(to, 1, len, f) == len; }, &err)) return std::puts(err.c_str()), 1;
    auto& pack = fepor_nx::texture_pack();
    pack.open(v[2]);
    pack.stop();
    uint8_t h[0x440]; disc.read_at(0, h, sizeof h);
    Bytes t(be(h + 0x428)); disc.read_at(be(h + 0x424), t.data(), t.size());
    const uint32_t count = be(t.data() + 8);
    std::vector<std::pair<std::string, Bytes>> files;
    std::vector<std::pair<uint32_t, std::string>> dirs{{count, ""}};
    for (uint32_t i = 1; i < count; i++) {
        while (i >= dirs.back().first) dirs.pop_back();
        const uint8_t* e = t.data() + i * 12;
        const std::string name = dirs.back().second + (const char*)(t.data() + count * 12 + (be(e) & 0xFFFFFF));
        if (e[0]) { dirs.emplace_back(be(e + 8), name + "/"); continue; }
        if (name.starts_with("sound/") || name.ends_with(".thp")) continue;
        Bytes d(be(e + 8)); disc.read_at(be(e + 4), d.data(), d.size()); files.emplace_back(name, std::move(d));
    }
    { Bytes dol(4 << 20); const uint32_t at = be(h + 0x420); if (disc.read_at(at, dol.data(), dol.size())) files.emplace_back("main.dol", std::move(dol)); }
    const size_t N = pack.entries_.size();
    std::vector<std::set<std::string>> tpl(N), colours(N), raw(N);
    size_t pictures = 0, archives = 0; std::set<std::string> all; std::multimap<uint64_t, int> byTexture;
    for (auto& [shape, names] : pack.names_) for (auto& x : names) byTexture.emplace(x.texture, x.entry);
    std::map<int, std::vector<uint64_t>> dummy;
    for (auto& [name, d] : files)
        for (size_t at = 0; at + 32 < d.size(); at += 4) {
            if (be(&d[at]) != 0x0020AF30) continue;
            const uint8_t* b = &d[at]; const size_t left = d.size() - at; const uint32_t k = be(b + 4), table = be(b + 8);
            if (k > 20000 || table > left || left - table < size_t(k) * 8) continue;
            archives++;
            for (uint32_t i = 0; i < k; i++) {
                const uint32_t im = be(b + table + 8 * i), pl = be(b + table + 8 * i + 4);
                if (!im || im + 36 > left) continue;
                const uint32_t hh = be2(b + im), w = be2(b + im + 2), fm = be(b + im + 4), a = be(b + im + 8);
                const size_t size = level_size(fm, w, hh);
                if (!size || a > left || left - a < size) continue;
                const uint8_t* pal = nullptr; size_t ps = 0;
                if (pl && pl + 12 <= left) { ps = be2(b + pl) * 2; const uint32_t pa = be(b + pl + 8); if (pa <= left && left - pa >= ps) pal = b + pa; else ps = 0; }
                pictures++;
                const int hit = pack.find(uint8_t(fm), w, hh, b + a, size, pal, ps);
                if (hit >= 0) tpl[hit].insert(name);
                const auto it = pack.names_.find(fepor_nx::TexturePack::shape(fm, w, hh));
                if (it == pack.names_.end()) continue;
                const uint64_t x = fepor_nx::texture_hash(b + a, size);
                for (auto& q : it->second) if (q.texture == x && q.entry != hit) colours[q.entry].insert(name);
            }
        }
    std::printf("%zu files, %zu .tpl, %zu pictures\n", files.size(), archives, pictures);
    // The others anywhere in the files, by size of their data.
    std::map<size_t, std::unordered_multimap<uint64_t, int>> open;
    for (auto& [shape, names] : pack.names_)
        for (auto& x : names)
            if (tpl[x.entry].empty() && colours[x.entry].empty()) open[level_size(uint32_t(shape >> 32), uint32_t(shape >> 16 & 0xFFFF), uint32_t(shape & 0xFFFF))].emplace(x.texture, x.entry);
    std::vector<std::pair<size_t, size_t>> jobs;
    std::vector<size_t> sizes; size_t left = 0;
    for (auto& [s, m] : open) sizes.push_back(s), left += m.size();
    std::printf("%zu not in a .tpl, %zu sizes\n", left, sizes.size()); std::fflush(stdout);
    if (n > 4) {
        for (size_t s = 0; s < sizes.size(); s++) for (size_t i = 0; i < files.size(); i++) jobs.emplace_back(s, i);
        std::atomic<size_t> next{0}; std::mutex lock; std::vector<std::thread> th;
        for (int k = 0; k < 6; k++) th.emplace_back([&] {
            for (size_t j; (j = next++) < jobs.size();) {
                const size_t s = sizes[jobs[j].first]; const auto& [name, d] = files[jobs[j].second]; const auto& m = open[s];
                for (size_t at = 0; at + s <= d.size(); at += 32) {
                    const auto r = m.equal_range(fepor_nx::texture_hash(&d[at], s));
                    for (auto i = r.first; i != r.second; ++i) { std::lock_guard g(lock); raw[i->second].insert(name); }
                }
            }
        });
        for (auto& x : th) x.join();
    }
    FILE* o = std::fopen(v[3], "w"); std::map<std::string, int> sum;
    for (size_t i = 0; i < N; i++) {
        const char* kind = !tpl[i].empty() ? "tpl" : !colours[i].empty() ? "colours" : !raw[i].empty() ? "raw" : "none";
        const auto& s = !tpl[i].empty() ? tpl[i] : !colours[i].empty() ? colours[i] : raw[i]; sum[kind]++;
        std::string where; for (auto& x : s) if (where.size() < 200) where += (where.empty() ? "" : ",") + x;
        std::fprintf(o, "%s\t%s\t%s\n", kind, where.empty() ? "-" : where.c_str(), pack.entries_[i].path.c_str());
    }
    std::fclose(o);
    for (auto& [k, c] : sum) std::printf("%s %d\n", k.c_str(), c);
}
