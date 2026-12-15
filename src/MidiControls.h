#pragma once
#include <array>
#include <atomic>
#include <cstdint>

namespace live {
// MIDI callbacks only publish integers. The UI thread consumes at most the
// latest value per channel/CC, without calling plug-in code on MIDI or audio threads.
class MidiControls {
public:
    static constexpr int channels=16, controllers=120, keyCount=channels*controllers;
    static int key(int channel, int cc) noexcept {
        return channel>=1 && channel<=channels && cc>=0 && cc<controllers
            ? (channel-1)*controllers+cc : -1;
    }
    static int channel(int key) noexcept { return key/controllers+1; }
    static int controller(int key) noexcept { return key%controllers; }

    // Message thread only. Changing patch or learning phase discards old values.
    void stop() noexcept { setPhase(0); }
    void waitForKnob() noexcept { setPhase(1); }
    void waitForCc() noexcept { setPhase(2); }

    int learnedKey() const noexcept {
        const auto low = capture.load() & mask;
        return low>=3u ? int(low-3u) : -1;
    }

    void receive(int channel, int cc, int value) noexcept {
        const auto token = capture.load();
        const int k = key(channel,cc);
        if (k<0 || value<0 || value>127) return;
        const auto phase = token & mask;
        if (phase==2u) {
            auto expected = token;
            capture.compare_exchange_strong(expected, (token & ~mask) | std::uint32_t(k+3));
        } else if (phase==0u) {
            cells[std::size_t(k)].store((token & ~mask) | std::uint32_t(value+1));
        }
    }

    int take(int k) noexcept {
        if (k<0 || k>=keyCount) return -1;
        const auto sample = cells[std::size_t(k)].exchange(0);
        const auto token = capture.load();
        return (token & mask)==0 && (sample & ~mask)==token
            ? int(sample & mask)-1 : -1;
    }
private:
    void setPhase(std::uint32_t phase) noexcept {
        capture.store(((capture.load() & ~mask) + (mask+1u)) | phase);
    }
    // 11 bits for the first captured key; 53 bits for the generation.
    static constexpr std::uint64_t mask=2047;
    std::atomic<std::uint64_t> capture{0};
    std::array<std::atomic<std::uint64_t>,keyCount> cells{};
    static_assert(std::atomic<std::uint64_t>::is_always_lock_free);
};
} // namespace live
