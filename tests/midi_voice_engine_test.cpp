#include "midi_voice_engine.hpp"

#include <cmath>
#include <iostream>
#include <string>
#include <utility>
#include <vector>

using harmonizer::MidiNoteEvent;
using harmonizer::MidiVoiceEngine;
using harmonizer::NotePriority;

static constexpr double kPi = 3.14159265358979323846;
static constexpr double kRate = 44100.0;
static int failures = 0;

static void check(bool condition, const std::string& message) {
    if (condition) return;
    std::cerr << "FAIL " << message << "\n";
    ++failures;
}

static double hz(double note) { return 440.0 * std::exp2((note - 69.0) / 12.0); }

struct Synth {
    double phase = 0.0;
    float next(double frequency, bool sub) {
        phase += frequency / kRate;
        double sample = 0.0;
        const int harmonics = std::max(1, std::min(30, static_cast<int>(8000.0 / frequency)));
        for (int k = 1; k <= harmonics; ++k)
            sample += std::sin(2.0 * kPi * k * phase) / k * std::exp(-k * frequency / 3000.0);
        if (sub) sample += 0.7 * std::sin(kPi * phase);
        return static_cast<float>(0.3 * sample);
    }
};

struct Take {
    MidiVoiceEngine engine{kRate};
    Synth synth;
    std::vector<float> output;

    void event(uint64_t due, int note, bool on, bool playsInput, bool gatesVoice,
               uint64_t heldFor = 0) {
        MidiNoteEvent e;
        e.due = due;
        e.soundsAt = due + heldFor;
        e.note = static_cast<uint8_t>(note);
        e.on = on;
        e.playsInput = playsInput;
        e.gatesVoice = gatesVoice;
        check(engine.push(e), "event queue accepts notes");
    }
    void run(size_t samples, double note, float level, bool sub = false,
             NotePriority priority = NotePriority::Last) {
        for (size_t i = 0; i < samples; ++i) {
            const float input = level * synth.next(hz(note), sub);
            float left = 0.0f, right = 0.0f;
            engine.advance(output.size(), priority);
            engine.process(input, input, 0.001f,
                           [](int held) { return static_cast<float>(held); }, left, right);
            output.push_back(left + right);
        }
    }
    // Everything that is not a harmonic of the note, relative to the total.
    double impurityDb(size_t start, size_t count, double frequency) const {
        std::vector<double> rest(count), window(count);
        double total = 0.0, windowSum = 0.0;
        for (size_t i = 0; i < count; ++i) {
            window[i] = 0.5 - 0.5 * std::cos(2.0 * kPi * i / count);
            rest[i] = output[start + i];
            total += rest[i] * rest[i] * window[i];
            windowSum += window[i];
        }
        for (int k = 1; k * frequency < 16000.0; ++k) {
            const double step = 2.0 * kPi * k * frequency / kRate;
            double c = 0.0, s = 0.0;
            for (size_t i = 0; i < count; ++i) {
                c += rest[i] * window[i] * std::cos(step * i);
                s += rest[i] * window[i] * std::sin(step * i);
            }
            c *= 2.0 / windowSum;
            s *= 2.0 / windowSum;
            for (size_t i = 0; i < count; ++i)
                rest[i] -= c * std::cos(step * i) + s * std::sin(step * i);
        }
        double left = 0.0;
        for (size_t i = 0; i < count; ++i) left += rest[i] * rest[i] * window[i];
        return 10.0 * std::log10((left + 1e-15) / (total + 1e-15));
    }
    double peak(size_t start, size_t count) const {
        double value = 0.0;
        for (size_t i = start; i < start + count; ++i)
            value = std::max(value, std::fabs(static_cast<double>(output[i])));
        return value;
    }
};

int main() {
    // The played note passes through; other notes are clean and at pitch,
    // with and without a sub oscillator, and with the synth slightly sharp.
    for (bool sub : {false, true}) {
        for (int interval : {-12, -5, 0, 4, 7, 12}) {
            Take take;
            take.event(100, 55, true, true, false);
            take.event(100, 55 + interval, true, false, true);
            take.run(24000, 55.1, 1.0f, sub);
            const double frequency = hz(55.1 + interval) * (sub ? 0.5 : 1.0);
            const double impurity = take.impurityDb(10000, 12000, frequency);
            check(impurity < -36.0, "interval " + std::to_string(interval) +
                  (sub ? " with sub" : "") + " is clean: " + std::to_string(impurity));
        }
    }

    // A held note keeps its pitch while the synth moves to another key, when
    // MIDI is on time or a few milliseconds early.
    for (int early : {0, 180}) {
        Take take;
        take.event(100, 60, true, true, true);
        take.event(20000 - early, 67, true, true, false);
        take.run(20000, 60, 1.0f);
        take.run(16000, 67, 1.0f);
        double worst = -200.0;
        for (size_t start = 19700; start < 25000; start += 512)
            worst = std::max(worst, take.impurityDb(start, 2048, hz(60)));
        check(worst < -20.0, "key change is smooth: " + std::to_string(worst));
    }

    // The played note starts at once.
    {
        Take take;
        take.event(1000, 60, true, true, true);
        take.run(1000, 60, 0.0f);
        take.run(2000, 60, 1.0f);
        size_t onset = 1000;
        while (onset < take.output.size() && std::fabs(take.output[onset]) < 0.02) ++onset;
        check(onset - 1000 < 60, "played note starts within 1.4 ms");
    }

    // The chord rings with the synth's release and then closes.
    {
        Take take;
        take.event(100, 60, true, true, true);
        take.event(100, 64, true, true, true);
        take.event(20000, 64, false, true, true);
        take.event(20800, 60, false, true, true);
        take.run(32000, 60, 1.0f);
        check(take.peak(30000, 2000) > 0.1, "chord rings after the keys are up");
        take.run(80000, 60, 0.0f);
        check(take.peak(109000, 2000) < 1e-4 && !take.engine.sounding(), "chord closes");
    }

    // Note priority decides which held key is the played one.
    for (auto [priority, expected] : {std::pair{NotePriority::Last, 62},
                                      std::pair{NotePriority::Low, 60},
                                      std::pair{NotePriority::High, 67}}) {
        Take take;
        take.event(10, 60, true, true, true);
        take.event(20, 67, true, true, true);
        take.event(30, 62, true, true, true);
        take.run(100, 60, 1.0f, false, priority);
        check(take.engine.sourceNote() == expected, "note priority");
        take.event(110, 62, false, true, true);
        take.run(100, 60, 1.0f, false, priority);
        if (priority == NotePriority::Last)
            check(take.engine.sourceNote() == 67, "returns to the previous held key");
    }

    // Quantized: a chord rolled before the grid line starts on it, together, and
    // with the start of the synth's sound rather than the middle of it.
    {
        Take take;
        take.event(2000, 48, true, true, true, 4000);
        take.event(3000, 55, true, true, true, 3000);
        take.event(4500, 52, true, true, true, 1500);
        take.run(2000, 48, 0.0f);
        take.run(1000, 48, 1.0f);
        take.run(1500, 55, 1.0f);
        take.run(600, 52, 4.0f); // the last note's attack
        take.run(12000, 52, 1.0f);
        check(take.peak(0, 5990) < 1e-6, "nothing sounds before the grid line");
        check(take.peak(6000, 60) > 0.05, "chord starts on the grid line");
        check(take.peak(6100, 400) > 2.0 * take.peak(9000, 2000), "starts with the synth's attack");
        check(take.peak(9000, 2000) > 0.1, "chord keeps sounding");
        check(take.engine.sourceNote() == 52, "last played key is the source");
    }
    // A held note stays in tune while a quantized key waits and then sounds.
    for (int wait : {300, 2500, 5000}) {
        Take take;
        take.event(100, 60, true, true, true);
        take.event(20000, 67, true, true, false, wait);
        take.run(20000, 60, 1.0f);
        take.run(22000, 67, 1.0f);
        double worst = -200.0;
        for (size_t start = 19700; start < 30000; start += 512)
            worst = std::max(worst, take.impurityDb(start, 2048, hz(60)));
        check(worst < -20.0, "held note through a quantized key: " + std::to_string(worst));
    }
    // The delay ends when a later note is on time again.
    {
        Take take;
        take.event(100, 60, true, true, true, 5000);
        take.event(9000, 60, false, true, true, 5000);
        take.event(20000, 60, true, true, true);
        take.run(10000, 60, 1.0f);
        take.run(10000, 60, 0.0f);
        take.run(3000, 60, 1.0f);
        check(take.peak(20000, 80) > 0.05, "unquantized note after a quantized one is immediate");
    }

    // Requests can arrive out of order; the due time decides.
    {
        Take take;
        take.event(200, 60, false, true, true);
        take.event(100, 60, true, true, true);
        take.run(150, 60, 1.0f);
        check(take.engine.sounding(), "note is on before its later release");
    }

    // Random playing never produces NaN or runaway levels.
    {
        Take take;
        uint32_t seed = 7;
        const auto random = [&](uint32_t n) { seed = seed * 1664525u + 1013904223u; return (seed >> 8) % n; };
        for (int i = 0; i < 400; ++i) {
            take.event(take.output.size() + random(200), 36 + random(48), random(5) > 1,
                       random(4) > 0, true, random(3) ? 0 : random(6000));
            take.run(random(700), 36 + random(48), random(10) ? 1.0f : 0.0f, random(2));
        }
        bool finite = true;
        for (float sample : take.output) finite = finite && std::isfinite(sample) && std::fabs(sample) < 8.0f;
        check(finite, "random playing stays finite");
    }

    if (failures == 0) std::cout << "midi voice engine: all checks passed\n";
    return failures == 0 ? 0 : 1;
}
