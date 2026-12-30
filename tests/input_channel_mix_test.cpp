#include "input_channel_mix.hpp"

#include <cmath>
#include <iostream>
#include <vector>

static int failures = 0;

static void check(bool condition, const char* message) {
    if (condition) return;
    std::cerr << "FAIL " << message << "\n";
    ++failures;
}

int main() {
    constexpr size_t kFrames = 64;
    std::vector<float> stereo(kFrames * 2);
    for (size_t i = 0; i < kFrames; ++i) {
        stereo[2 * i] = 0.25f;
        stereo[2 * i + 1] = -0.5f;
    }
    std::vector<float> mono(kFrames);
    const auto steady = [&](uint32_t mask, float expected) {
        InputChannelGains gains = inputChannelGains(mask);
        mixInputChannels(stereo.data(), 2, kFrames, mask, gains, mono.data());
        for (float sample : mono)
            if (sample != expected) return false;
        return true;
    };
    check(steady(1, 0.25f), "input 1 only");
    check(steady(2, -0.5f), "input 2 only");
    check(steady(3, -0.25f), "inputs 1+2 are summed");

    InputChannelGains gains = inputChannelGains(1);
    mixInputChannels(stereo.data(), 2, kFrames, 2, gains, mono.data());
    float largestStep = std::fabs(mono[0] - 0.25f);
    for (size_t i = 1; i < kFrames; ++i)
        largestStep = std::max(largestStep, std::fabs(mono[i] - mono[i - 1]));
    check(largestStep < 0.02f, "switching inputs is gradual");
    check(mono.back() == -0.5f && gains == inputChannelGains(2), "switch completes");

    std::vector<float> single{0.1f, -0.2f, 0.3f};
    gains = inputChannelGains(1);
    mixInputChannels(single.data(), 1, 3, 1, gains, mono.data());
    check(mono[0] == 0.1f && mono[1] == -0.2f && mono[2] == 0.3f, "mono is unchanged");

    check(validInputChannelMask(2, 1) == 1, "missing input falls back to the first");
    check(validInputChannelMask(0, 2) == 1, "empty selection falls back to the first");
    check(validInputChannelMask(3, 2) == 3, "both inputs are kept");
    check(validInputChannelMask(0xffffffffu, 32) == 0xffu, "channel count is limited");

    if (failures == 0) std::cout << "input channel mix: all checks passed\n";
    return failures == 0 ? 0 : 1;
}
