#pragma once
#include <cstddef>
#include <vector>

namespace live {
class DelayLine {
public:
    void prepare(int frames) { samples.assign(static_cast<std::size_t>(frames),0.f); cursor=0; }
    void process(float* data,int frames) noexcept {
        if (samples.empty()) return;
        for (int i=0; i<frames; ++i) {
            auto& history = samples[cursor];
            const auto sample = data[i];
            data[i] = history;
            history = sample;
            if (++cursor==samples.size()) cursor=0;
        }
    }
private:
    std::vector<float> samples;
    std::size_t cursor{};
};
}
