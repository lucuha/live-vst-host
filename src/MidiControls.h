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

    void receiveProgram(int pc) noexcept {
        if (pc<0 || pc>127) return;
        auto token = capture.load();
        while (!capture.compare_exchange_weak(token, ((token & ~fieldMask)+generationStep)
                                                    | (std::uint64_t(pc+1)<<pcShift))) {}
    }

    int takeProgram() noexcept {
        auto token = capture.load();
        while ((token & pcMask)!=0)
            if (capture.compare_exchange_weak(token,token & ~fieldMask))
                return int((token & pcMask)>>pcShift)-1;
        return -1;
    }

    void discardFailedProgramControls() noexcept {
        auto token = capture.load();
        while ((token & fieldMask)==0 &&
               !capture.compare_exchange_weak(token,token+generationStep)) {}
    }

    int learnedKey() const noexcept {
        const auto token = capture.load(), phase = token & phaseMask;
        return (token & pcMask)==0 && phase>=3u ? int(phase-3u) : -1;
    }

    void receive(int channel, int cc, int value) noexcept {
        const auto token = capture.load();
        const int k = key(channel,cc);
        if (k<0 || value<0 || value>127) return;
        const auto phase = token & phaseMask;
        if (phase==2u) {
            auto expected = token;
            capture.compare_exchange_strong(expected, (token & ~phaseMask) | std::uint32_t(k+3));
        } else if (phase==0u) {
            const auto generation = token & ~fieldMask;
            auto& cell = cells[std::size_t(k)];
            auto old = cell.load();
            while ((old & ~fieldMask)<=generation &&
                   !cell.compare_exchange_weak(old,generation | std::uint32_t(value+1))) {}
        }
    }

    int take(int k) noexcept {
        if (k<0 || k>=keyCount) return -1;
        const auto token = capture.load();
        if ((token & fieldMask)!=0) return -1;
        auto& cell = cells[std::size_t(k)];
        auto sample = cell.load();
        if ((sample & ~fieldMask)!=token || !cell.compare_exchange_strong(sample,0)) return -1;
        return int(sample & phaseMask)-1;
    }
private:
    void setPhase(std::uint32_t phase) noexcept {
        auto token = capture.load();
        while (!capture.compare_exchange_weak(token, ((token & ~fieldMask)+generationStep)
                                                    | (token & pcMask) | phase)) {}
    }
    // 11 learn-key bits, 8 pending PC bits, 45 generation bits.
    static constexpr unsigned pcShift=11;
    static constexpr std::uint64_t phaseMask=(1ull<<pcShift)-1, pcMask=255ull<<pcShift;
    static constexpr std::uint64_t fieldMask=phaseMask|pcMask, generationStep=fieldMask+1;
    std::atomic<std::uint64_t> capture{0};
    std::array<std::atomic<std::uint64_t>,keyCount> cells{};
    static_assert(std::atomic<std::uint64_t>::is_always_lock_free);
};
} // namespace live
