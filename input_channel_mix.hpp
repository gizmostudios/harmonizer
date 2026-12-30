#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>

static constexpr int kMaxInputChannels = 8;

using InputChannelGains = std::array<float, kMaxInputChannels>;

// Bit 0 is the device's first input. Falls back to that input when the mask
// selects nothing the device has.
inline uint32_t validInputChannelMask(uint32_t mask, int channels) {
    const int available = std::clamp(channels, 1, kMaxInputChannels);
    mask &= (1u << available) - 1u;
    return mask ? mask : 1u;
}

inline InputChannelGains inputChannelGains(uint32_t mask) {
    InputChannelGains gains{};
    for (int channel = 0; channel < kMaxInputChannels; ++channel)
        gains[channel] = (mask >> channel) & 1u ? 1.0f : 0.0f;
    return gains;
}

// Sums the selected channels at full level. Gains move to a new selection over
// one block, so changing inputs while playing does not click.
inline void mixInputChannels(const float* interleaved, int channels, size_t frames,
                             uint32_t mask, InputChannelGains& gains, float* mono) {
    const InputChannelGains target = inputChannelGains(mask);
    for (size_t frame = 0; frame < frames; ++frame) {
        const float position = static_cast<float>(frame + 1) / static_cast<float>(frames);
        float sum = 0.0f;
        for (int channel = 0; channel < channels; ++channel) {
            const float gain = gains[channel] + (target[channel] - gains[channel]) * position;
            sum += gain * interleaved[frame * channels + channel];
        }
        mono[frame] = sum;
    }
    gains = target;
}
