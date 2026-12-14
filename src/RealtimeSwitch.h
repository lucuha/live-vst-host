#pragma once
#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>

namespace live {
// The control thread pins targets before publishing; ownership of a pin
// is transferred to the audio thread. The audio thread never deletes a node.
template<typename T>
class Mailbox {
    std::atomic<T*> value{nullptr};
    static_assert(std::atomic<T*>::is_always_lock_free);
public:
    void publish(T* p) noexcept {
        p->pins.fetch_add(1);
        if (auto* old = value.exchange(p)) old->pins.fetch_sub(1);
    }
    T* take() noexcept { return value.exchange(nullptr); }
};

// A restart or device error invalidates any enable request already in flight.
class OutputGate {
    static constexpr std::uint32_t onlineBit = 1, enabledBit = 2, epoch = 4;
    std::atomic<std::uint32_t> state{0};
    static_assert(std::atomic<std::uint32_t>::is_always_lock_free);

public:
    struct Transition { std::uint32_t before, after; };
private:
    Transition transition(bool available) noexcept {
        auto old = state.load();
        const auto bits = available ? onlineBit : 0u;
        for (;;) {
            const auto next = ((old & ~3u) + epoch) | bits;
            if (state.compare_exchange_weak(old, next)) return {old, next};
        }
    }
public:
    Transition started() noexcept { return transition(true); }
    Transition stopped() noexcept { return transition(false); }
    void cancelRecovery() noexcept { state.fetch_add(epoch); }
    std::uint32_t snapshot() const noexcept { return state.load(); }
    static bool isOnline(std::uint32_t s) noexcept { return (s & onlineBit) != 0; }
    static bool isEnabled(std::uint32_t s) noexcept { return (s & (onlineBit | enabledBit)) == (onlineBit | enabledBit); }
    void mute() noexcept {
        auto old = state.load();
        while (!state.compare_exchange_weak(old, ((old & ~3u) + epoch) | (old & onlineBit))) {}
    }
    bool enable(std::uint32_t expected) noexcept {
        return isOnline(expected) && state.compare_exchange_strong(expected, expected | enabledBit);
    }
};

// A short linear fade preserves unity for correlated signals. The current
// path stays audible until the reported latency of the incoming path elapses.
class SwitchEnvelope {
    int wait{}, length{1}, pos{};
public:
    void begin(int incomingLatency, double rate) noexcept {
        wait = std::max(0, incomingLatency);
        length = std::max(1, static_cast<int>(std::lround(rate * .012)));
        pos = 0;
    }
    float next() noexcept {
        if (wait > 0) { --wait; return 0.f; }
        if (pos < length) ++pos;
        return static_cast<float>(pos) / static_cast<float>(length);
    }
    bool finished() const noexcept { return wait == 0 && pos == length; }
};
inline float finiteOrZero(float sample) noexcept {
    return std::isfinite(sample) ? sample : 0.f;
}
inline float safeOutput(float sample) noexcept {
    return std::clamp(finiteOrZero(sample), -1.f, 1.f);
}
} // namespace live