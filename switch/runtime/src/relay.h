// The second half of the graphics decoder on another core: finding textures and building the renderer's events.
// The decoder puts its results into a ring, one helper thread hands them to the sink in the same order.
#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <thread>

#include "fepor/rt.h"

namespace fepor::rt {

class Relay final : public GxSink {
public:
    // Helper thread: the game may know now that everything before this was drawn (a token, or draw done).
    using Signal = void (*)(void* user, bool finish, uint16_t token);
    // Helper thread: nothing is left for the moment.
    using Drained = void (*)(void* user);

    Relay(GxSink* to, void* user, Signal signal, Drained drained)
        : to_(to), user_(user), signal_(signal), drained_(drained), items_(std::make_unique<Item[]>(kSize)) {
        thread_ = std::thread([this] { run(); });
    }
    ~Relay() override {
        {
            std::lock_guard<std::mutex> lk(mu_);
            stop_ = true;
        }
        cv_.notify_all();
        thread_.join();  // hands over what is left
    }

    // Decoder thread, or any other after the decoder has said that it is done.
    bool idle() const { return done_.load(std::memory_order_acquire) == sent_.load(std::memory_order_acquire); }
    uint32_t sent() const { return sent_.load(std::memory_order_acquire); }
    bool passed(uint32_t place) const { return int32_t(done_.load(std::memory_order_acquire) - place) >= 0; }

    // Decoder thread: more may take a while, so do not leave the helper asleep.
    void kick() {
        unseen_ = 0;
        std::atomic_thread_fence(std::memory_order_seq_cst);  // against the last look of the helper in run()
        if (!asleep_.load(std::memory_order_relaxed)) return;
        { std::lock_guard<std::mutex> lk(mu_); }
        cv_.notify_one();
    }

    void on_draw(GxDrawCall& d, const uint8_t* ram, const GxTluts&) override {
        Item& i = next(Kind::Draw, ram);
        i.draw.map = std::move(d.map);
        i.draw.setup = std::move(d.setup);
        i.draw.prim = d.prim;
        i.draw.vertices.swap(d.vertices);
        d.vertices.clear();
        i.draw.state = d.state;
        i.draw.tlut_serial = d.tlut_serial;
        send();
        if (++unseen_ == 32) kick();
        if (__builtin_expect(sent_.load(std::memory_order_relaxed) - known_done_ >= kBehind, 0)) catch_up();
    }
    void on_copy(const GxCopyEfb& c, const uint8_t* ram, const GxTluts&) override {
        next(Kind::Copy, ram).more = std::make_unique<More>(More{c, {}, {}});
        send();
    }
    void on_poke(const GxPoke& p) override {
        next(Kind::Poke, nullptr).more = std::make_unique<More>(More{{}, p, {}});
        send();
    }
    void on_tlut(uint32_t place, const std::vector<uint8_t>& colours) override {
        Item& i = next(Kind::Tlut, nullptr);
        i.number = place;
        i.more = std::make_unique<More>(More{{}, {}, colours});
        send();
    }
    void on_finish() override { next(Kind::Finish, nullptr), send(); }
    void on_token(uint16_t token) override { next(Kind::Token, nullptr).number = token, send(); }
    void on_idle() override { next(Kind::Idle, nullptr), send(); }
    bool peek_efb(uint32_t x, uint32_t y, bool depth, uint32_t& out) override { return to_->peek_efb(x, y, depth, out); }

private:
    enum class Kind : uint8_t { Draw, Copy, Poke, Tlut, Finish, Token, Idle };
    struct More {
        GxCopyEfb copy;
        GxPoke poke;
        std::vector<uint8_t> colours;
    };
    struct alignas(64) Item {
        Kind kind = Kind::Idle;
        uint32_t number = 0;
        const uint8_t* ram = nullptr;
        GxDrawCall draw;
        std::unique_ptr<More> more;
    };
    static constexpr uint32_t kSize = 2048, kBehind = 512;

    Item& next(Kind kind, const uint8_t* ram) {
        const uint32_t at = sent_.load(std::memory_order_relaxed);
        if (__builtin_expect(at - known_done_ == kSize, 0)) {
            kick();
            const uint64_t begin = profile_ns();
            while (at - (known_done_ = done_.load(std::memory_order_acquire)) == kSize) {
                if (take()) work(kBehind), give();
                else std::this_thread::sleep_for(std::chrono::microseconds(20));
            }
            waited_.fetch_add(profile_ns() - begin, std::memory_order_relaxed);
        }
        Item& i = items_[at % kSize];
        i.kind = kind;
        i.ram = ram;
        return i;
    }
    void send() { sent_.store(sent_.load(std::memory_order_relaxed) + 1, std::memory_order_release); }

    void hand_over(Item& i) {
        switch (i.kind) {
            case Kind::Draw:
                to_->on_draw(i.draw, i.ram, tluts_);
                i.draw.map.reset();
                i.draw.setup.reset();
                break;
            case Kind::Copy: to_->on_copy(i.more->copy, i.ram, tluts_); break;
            case Kind::Poke: to_->on_poke(i.more->poke); break;
            case Kind::Tlut: tluts_[i.number] = std::move(i.more->colours); break;
            case Kind::Finish:
                to_->on_finish();
                signal_(user_, true, 0);
                break;
            case Kind::Token:
                to_->on_token((uint16_t)i.number);
                signal_(user_, false, (uint16_t)i.number);
                break;
            case Kind::Idle: to_->on_idle(); break;
        }
        i.more.reset();
    }

    // One thread at a time hands items over.
    bool take() { return !taken_.load(std::memory_order_relaxed) && !taken_.exchange(true, std::memory_order_acquire); }
    void give() { taken_.store(false, std::memory_order_release); }
    // With take(): up to `most` items.
    void work(uint32_t most) {
        uint32_t at = done_.load(std::memory_order_relaxed);
        const uint32_t left = sent_.load(std::memory_order_acquire) - at;
        for (uint32_t n = std::min(left, most); n; --n) {
            hand_over(items_[at % kSize]);
            done_.store(++at, std::memory_order_release);
        }
    }
    // Decoder thread: the helper is behind, because its core has other things to do. Do a part here.
    void catch_up() {
        known_done_ = done_.load(std::memory_order_acquire);
        if (sent_.load(std::memory_order_relaxed) - known_done_ < kBehind) return;
        kick();
        if (!take()) return;
        work(kBehind / 2);
        give();
        known_done_ = done_.load(std::memory_order_acquire);
        own_.fetch_add(1, std::memory_order_relaxed);
    }

    void run() {
        // Without a fourth core: in the pauses of the renderer, which goes before.
        pin_thread("gx helper", help_core(2), 0x3a);
        for (;;) {
            const auto more = [&] { return done_.load(std::memory_order_acquire) != sent_.load(std::memory_order_acquire); };
            bool found = more();
            for (int look = 0; !found && look < 64; look++) {
#ifdef __aarch64__
                __asm__ volatile("isb");  // a short rest
#endif
                found = more();
            }
            if (found) {
                if (!take()) {
                    std::this_thread::sleep_for(std::chrono::microseconds(50));
                    continue;
                }
                const uint64_t begin = profile_ns();
                work(16);  // not many: the decoder may want to take over
                give();
                const uint64_t now = profile_ns();
                busy_ += now - begin;
                if (now - said_ > 2000000000ull) {
                    if (said_)
                        log_printf("helper: busy %llu of %llu ms; the decoder took over %u times and waited %llu ms\n",
                                   (unsigned long long)(busy_ / 1000000), (unsigned long long)((now - said_) / 1000000),
                                   own_.exchange(0, std::memory_order_relaxed),
                                   (unsigned long long)(waited_.exchange(0, std::memory_order_relaxed) / 1000000));
                    said_ = now, busy_ = 0;
                }
                continue;
            }
            asleep_.store(true, std::memory_order_relaxed);
            std::atomic_thread_fence(std::memory_order_seq_cst);
            drained_(user_);
            std::unique_lock<std::mutex> lk(mu_);
            if (!more()) {
                if (stop_) return;
                cv_.wait_for(lk, std::chrono::milliseconds(2));
            }
            asleep_.store(false, std::memory_order_relaxed);
        }
    }

    GxSink* const to_;
    void* const user_;
    const Signal signal_;
    const Drained drained_;
    const std::unique_ptr<Item[]> items_;
    GxTluts tluts_;  // the palettes as of the item at hand; with take()
    alignas(64) std::atomic<uint32_t> sent_{0};
    uint32_t known_done_ = 0, unseen_ = 0;  // decoder only
    std::atomic<uint64_t> waited_{0};
    std::atomic<uint32_t> own_{0};
    alignas(64) std::atomic<bool> taken_{false};
    alignas(64) std::atomic<uint32_t> done_{0};
    alignas(64) std::atomic<bool> asleep_{false};
    uint64_t busy_ = 0, said_ = 0;  // helper only
    std::mutex mu_;
    std::condition_variable cv_;
    bool stop_ = false;
    std::thread thread_;
};

}  // namespace fepor::rt
