#pragma once
#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>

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
inline float safeOutput(float sample) noexcept {
    if (!std::isfinite(sample)) return 0.f;
    return std::clamp(sample, -1.f, 1.f);
}
} // namespace live