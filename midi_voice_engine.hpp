#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <vector>

namespace harmonizer {

// Turns a monophonic synth into a polyphonic one. The synth's own MIDI notes
// say which pitch the input has, so nothing is detected: the note the synth is
// playing passes straight through, and the other held notes are resampled from
// it. Resampling runs out of (or piles up) input, which is corrected by
// jumping a whole number of waveform cycles; the cycle length is known from
// the note. That keeps the delay below about one cycle.
//
// A quantized note is heard later than it was played. Its sound is held back
// with it: input is divided into stretches, one per played note, and every
// stretch has its own delay.

enum class NotePriority : int { Last = 0, Low = 1, High = 2 };

struct MidiNoteEvent {
    uint64_t due = 0;       // engine sample at which the audio changes
    uint64_t soundsAt = 0;  // when it should be heard; later when quantized
    uint8_t note = 0;
    bool on = false;
    bool playsInput = false; // sent by the synth on the input
    bool gatesVoice = true;  // false while a sustain pedal holds the voice
};

class MidiVoiceEngine {
public:
    static constexpr int kVoices = 16;

    explicit MidiVoiceEngine(double sampleRate)
        : sampleRate_(sampleRate), ring_(kRingSize, 0.0f), sinc_(buildSincTable()) {}

    // One producer at a time (callers hold the engine's MIDI mutex).
    bool push(const MidiNoteEvent& event) {
        const uint32_t write = queueWrite_.load(std::memory_order_relaxed);
        if (write - queueRead_.load(std::memory_order_acquire) >= kQueueSize) return false;
        queue_[write % kQueueSize] = event;
        queueWrite_.store(write + 1, std::memory_order_release);
        return true;
    }

    // Audio thread only from here on.
    void reset() {
        for (Voice& voice : voices_) voice = Voice{};
        heldCount_ = 0;
        pendingCount_ = 0;
        queuedCount_ = 0;
        playing_ = Stretch{};
        dropQueue();
        tailQuietSamples_ = 0;
        inputLevel_ = 0.0f;
    }

    int sourceNote() const { return playing_.source; }
    // Changes whenever the synth starts a note, whether or not it is heard yet.
    uint32_t keyDowns() const { return keyDowns_; }
    bool sounding() const {
        return std::any_of(voices_.begin(), voices_.end(),
                           [](const Voice& voice) { return voice.active(); });
    }

    // Fixed part of the delay; shifted notes add up to about one cycle.
    static constexpr int fixedDelaySamples() { return kHalfTaps; }

    // Applies every event that is due.
    void advance(uint64_t clock, NotePriority priority) {
        drainQueue();
        if (pendingCount_ > 0) {
            // Requests can arrive out of order, so go by time.
            while (Pending* event = earliest(clock, false)) {
                event->keyDone = true;
                applyKey(event->event, clock, priority);
            }
            bool starts = false;
            for (int i = 0; i < pendingCount_; ++i)
                starts = starts || (pending_[i].event.soundsAt <= clock &&
                    pending_[i].event.on && pending_[i].event.gatesVoice);
            if (starts) dropTail();
            commitStretches();
            while (Pending* event = earliest(clock, true)) {
                const MidiNoteEvent due = event->event;
                *event = pending_[--pendingCount_];
                if (!due.gatesVoice) continue;
                if (due.on) startVoice(due.note);
                else releaseVoice(due.note);
            }
        } else {
            commitStretches();
        }
    }

    // targetMidi(note) returns the pitch a held note should have right now.
    template <typename TargetMidi>
    void process(float input, float level, float tailGate, TargetMidi targetMidi,
                 float& left, float& right) {
        ring_[write_ & kRingMask] = input;
        ++write_;
        closeQuietTail(level, tailGate);

        if (controlCountdown_-- <= 0) {
            controlCountdown_ = kControlInterval - 1;
            int gated = 0;
            for (Voice& voice : voices_) {
                if (!voice.active()) continue;
                if (voice.open()) ++gated;
                voice.targetMidi = targetMidi(voice.note);
                if (voice.current.valid && !ended(voice.current) && !voice.pending)
                    voice.current.ratio = ratioFor(voice.targetMidi, voice.current.source);
            }
            if (gated > 0) voiceGainTarget_ = 1.0f / std::sqrt(static_cast<float>(gated));
        }
        voiceGain_ += (voiceGainTarget_ - voiceGain_) * coefficient(0.005);

        left = right = 0.0f;
        for (Voice& voice : voices_) {
            if (!voice.active()) continue;
            const float sample = renderVoice(voice) * voiceGain_;
            left += sample * voice.panLeft;
            right += sample * voice.panRight;
        }
    }

private:
    static constexpr size_t kRingSize = 131072;
    static constexpr size_t kRingMask = kRingSize - 1;
    static constexpr uint32_t kQueueSize = 256;
    static constexpr int kPendingSize = 128;
    static constexpr int kTaps = 24;
    static constexpr int kHalfTaps = kTaps / 2;
    static constexpr int kPhases = 256;
    static constexpr int kCutoffs = 25;   // one per semitone, up to two octaves
    static constexpr int kControlInterval = 16;
    static constexpr uint32_t kHistory = 1024;
    // After a note change, held notes ignore this much input. MIDI that is
    // early by less than this is therefore harmless.
    static constexpr double kEarlySeconds = 0.006;
    static constexpr double kMaxLag = 4096.0;
    static constexpr uint64_t kNoLimit = std::numeric_limits<uint64_t>::max();

    // Input during which the synth played one note.
    struct Stretch {
        uint64_t begin = 0;
        uint64_t end = std::numeric_limits<uint64_t>::max();
        uint64_t delay = 0;
        int source = -1;
    };

    struct Pending {
        MidiNoteEvent event;
        uint32_t order = 0;
        bool keyDone = false;
    };

    // A read position in the input history.
    struct Head {
        bool valid = false;
        double position = 0.0;
        double ratio = 1.0;
        int source = -1;          // note the input played in this stretch
        uint64_t begin = 0;       // the stretch starts here
        uint64_t limit = kNoLimit; // and ends here once the synth changed note
        uint64_t delay = 0;       // how far this head stays behind the input
    };

    struct Voice {
        int note = -1;
        bool gate = false;
        bool tail = false;     // rings with the synth's own release
        bool frozen = false;   // fading out on input from before a note change
        bool pending = false;  // waits for enough input after a note change
        uint64_t releasedAt = 0;
        uint64_t stamp = 0;
        float envelope = 0.0f;
        float release = 0.080f;
        float targetMidi = 0.0f;
        float panLeft = 0.707f;
        float panRight = 0.707f;
        Head current;
        Head next;
        int fadePosition = 0;
        int fadeLength = 0;
        bool fadeCorrelated = true;
        std::array<float, kHistory> history{}; // recent output before the envelope
        uint32_t historyWrite = 0;

        bool open() const { return gate || tail; }
        bool active() const { return note >= 0 && (open() || envelope > 0.0f); }
    };

    double sampleRate_;
    std::vector<float> ring_;
    std::vector<float> sinc_;
    uint64_t write_ = 0;
    std::array<Voice, kVoices> voices_{};
    std::array<MidiNoteEvent, kQueueSize> queue_{};
    std::atomic<uint32_t> queueWrite_{0};
    std::atomic<uint32_t> queueRead_{0};
    std::array<Pending, kPendingSize> pending_{};
    uint32_t pendingOrder_ = 0;
    int pendingCount_ = 0;
    std::array<int, 128> held_{};
    int heldCount_ = 0;
    uint32_t keyDowns_ = 0;
    Stretch playing_;
    std::array<Stretch, 32> queued_{}; // played but not heard yet
    int queuedCount_ = 0;
    uint64_t stampCounter_ = 0;
    int controlCountdown_ = 0;
    float voiceGain_ = 1.0f;
    float voiceGainTarget_ = 1.0f;
    float inputLevel_ = 0.0f;
    size_t tailQuietSamples_ = 0;
    // The true cycle relative to the note's: tuning, and 2 or 4 when a sub
    // oscillator or octave switch makes the waveform repeat less often.
    double tuning_ = 1.0;
    int cycles_ = 1;

    float coefficient(double seconds) const {
        return static_cast<float>(1.0 - std::exp(-1.0 / (seconds * sampleRate_)));
    }

    static double ratioFor(float targetMidi, int source) {
        return std::clamp(std::exp2((static_cast<double>(targetMidi) - source) / 12.0),
                          0.25, 4.0);
    }

    double noteCycle(int note) const {
        return sampleRate_ / (440.0 * std::exp2((note - 69) / 12.0));
    }

    static std::vector<float> buildSincTable() {
        constexpr double pi = 3.14159265358979323846;
        std::vector<float> table(kCutoffs * (kPhases + 1) * kTaps);
        for (int c = 0; c < kCutoffs; ++c) {
            const double cutoff = std::exp2(-c / 12.0);
            for (int phase = 0; phase <= kPhases; ++phase) {
                double sum = 0.0;
                float* row = &table[(c * (kPhases + 1) + phase) * kTaps];
                for (int tap = 0; tap < kTaps; ++tap) {
                    const double x = tap - (kHalfTaps - 1) -
                        static_cast<double>(phase) / kPhases;
                    const double angle = pi * x * cutoff;
                    const double sinc = std::fabs(x) < 1e-9 ? 1.0 : std::sin(angle) / angle;
                    const double w = x / kHalfTaps;
                    const double window = std::fabs(w) >= 1.0 ? 0.0
                        : 0.42 + 0.5 * std::cos(pi * w) + 0.08 * std::cos(2.0 * pi * w);
                    row[tap] = static_cast<float>(sinc * window);
                    sum += row[tap];
                }
                for (int tap = 0; tap < kTaps; ++tap)
                    row[tap] = static_cast<float>(row[tap] / sum);
            }
        }
        return table;
    }

    float at(uint64_t index) const { return ring_[index & kRingMask]; }

    float read(const Head& head) const {
        const uint64_t base = static_cast<uint64_t>(head.position);
        const double scaled = (head.position - static_cast<double>(base)) * kPhases;
        const int phase = static_cast<int>(scaled);
        const float blend = static_cast<float>(scaled - phase);
        const int cutoff = head.ratio <= 1.0 ? 0
            : std::min(kCutoffs - 1, static_cast<int>(std::ceil(12.0 * std::log2(head.ratio) - 0.01)));
        const float* a = &sinc_[(cutoff * (kPhases + 1) + phase) * kTaps];
        const float* b = a + kTaps;
        const uint64_t first = base - (kHalfTaps - 1);
        float sum = 0.0f;
        for (int tap = 0; tap < kTaps; ++tap)
            sum += at(first + tap) * (a[tap] + blend * (b[tap] - a[tap]));
        return sum;
    }

    void drainQueue() {
        uint32_t read = queueRead_.load(std::memory_order_relaxed);
        const uint32_t write = queueWrite_.load(std::memory_order_acquire);
        while (read != write && pendingCount_ < kPendingSize)
            pending_[pendingCount_++] = {queue_[read++ % kQueueSize], pendingOrder_++, false};
        queueRead_.store(read, std::memory_order_release);
    }

    void dropQueue() {
        queueRead_.store(queueWrite_.load(std::memory_order_acquire), std::memory_order_release);
    }

    Pending* earliest(uint64_t clock, bool sounding) {
        const auto time = [sounding](const Pending& pending) {
            return sounding ? pending.event.soundsAt : pending.event.due;
        };
        Pending* found = nullptr;
        for (int i = 0; i < pendingCount_; ++i) {
            Pending& pending = pending_[i];
            if (time(pending) > clock || pending.keyDone != sounding) continue;
            if (!found || time(pending) < time(*found) ||
                (time(pending) == time(*found) &&
                 static_cast<int32_t>(pending.order - found->order) < 0)) found = &pending;
        }
        return found;
    }

    void applyKey(const MidiNoteEvent& event, uint64_t clock, NotePriority priority) {
        if (!event.playsInput) return;
        int kept = 0;
        for (int i = 0; i < heldCount_; ++i)
            if (held_[i] != event.note) held_[kept++] = held_[i];
        heldCount_ = kept;
        if (event.on) {
            held_[heldCount_++] = event.note;
            ++keyDowns_;
        }
        // With every key up, the synth's release keeps the last note.
        if (heldCount_ == 0) return;
        int source = held_[heldCount_ - 1];
        if (priority == NotePriority::Low)
            source = *std::min_element(held_.begin(), held_.begin() + heldCount_);
        if (priority == NotePriority::High)
            source = *std::max_element(held_.begin(), held_.begin() + heldCount_);

        Stretch& latest = queuedCount_ > 0 ? queued_[queuedCount_ - 1] : playing_;
        // Going back to a held key keeps the timing of the key that came up.
        const uint64_t delay = !event.on ? latest.delay
            : event.soundsAt > clock ? event.soundsAt - clock : 0;
        const bool retimed = event.on && source == event.note && delay != latest.delay;
        if (source == latest.source && !retimed) return;

        latest.end = write_;
        for (Voice& voice : voices_) {
            if (voice.current.limit == kNoLimit) voice.current.limit = write_;
            if (voice.next.limit == kNoLimit) voice.next.limit = write_;
        }
        if (queuedCount_ == static_cast<int>(queued_.size())) {
            for (int i = 1; i < queuedCount_; ++i) queued_[i - 1] = queued_[i];
            --queuedCount_;
        }
        Stretch next;
        next.begin = write_;
        next.delay = std::min<uint64_t>(delay, kRingSize / 2);
        next.source = source;
        queued_[queuedCount_++] = next;
    }

    // Moves on to the newest stretch whose time has come.
    void commitStretches() {
        int newest = -1;
        for (int i = 0; i < queuedCount_; ++i)
            if (queued_[i].begin + queued_[i].delay <= write_) newest = i;
        if (newest < 0) return;
        playing_ = queued_[newest];
        for (int i = newest + 1; i < queuedCount_; ++i) queued_[i - newest - 1] = queued_[i];
        queuedCount_ -= newest + 1;
        for (Voice& voice : voices_)
            if (voice.active() && !voice.frozen) voice.pending = true;
    }

    void startVoice(int note) {
        Voice* chosen = nullptr;
        for (Voice& voice : voices_)
            if (voice.active() && voice.note == note && !voice.frozen) chosen = &voice;
        if (chosen) {
            chosen->gate = true;
            chosen->stamp = ++stampCounter_;
            return;
        }
        for (Voice& voice : voices_)
            if (!voice.active()) { chosen = &voice; break; }
        if (!chosen) {
            chosen = &*std::min_element(voices_.begin(), voices_.end(),
                [](const Voice& a, const Voice& b) {
                    if (a.open() != b.open()) return !a.open();
                    return a.open() ? a.stamp < b.stamp : a.envelope < b.envelope;
                });
        }
        *chosen = Voice{};
        chosen->note = note;
        chosen->gate = true;
        chosen->pending = true;
        chosen->stamp = ++stampCounter_;
        chosen->targetMidi = static_cast<float>(note);
        const float spread = std::clamp((note - 48) / 24.0f, 0.0f, 1.0f);
        const float theta = ((note % 2 == 0 ? -spread : spread) + 1.0f) * 0.785398163f;
        chosen->panLeft = std::cos(theta);
        chosen->panRight = std::sin(theta);
        controlCountdown_ = 0;
    }

    void releaseVoice(int note) {
        bool others = false;
        for (const Voice& voice : voices_)
            if (voice.gate && voice.note != note) others = true;
        for (Voice& voice : voices_) {
            if (!voice.gate || voice.note != note) continue;
            voice.gate = false;
            voice.release = 0.080f;
            voice.releasedAt = write_;
        }
        if (others) return;
        // Last key up: let the whole chord ring with the synth's release, even
        // if its keys did not come up at exactly the same moment.
        const uint64_t together = static_cast<uint64_t>(0.050 * sampleRate_);
        for (Voice& voice : voices_)
            if (voice.active() && !voice.frozen && !voice.gate &&
                write_ - voice.releasedAt <= together) voice.tail = true;
        tailQuietSamples_ = 0;
    }

    // A new note stops the old chord; it must not follow the new note's attack.
    void dropTail() {
        for (Voice& voice : voices_) {
            if (!voice.tail) continue;
            voice.tail = false;
            voice.frozen = true;
            voice.pending = false;
            voice.release = 0.008f;
            for (Head* head : {&voice.current, &voice.next})
                head->limit = std::min(head->limit, write_ - head->delay);
        }
    }

    void closeQuietTail(float level, float tailGate) {
        inputLevel_ = std::max(std::fabs(level), inputLevel_ * (1.0f - coefficient(0.050)));
        if (inputLevel_ >= tailGate) { tailQuietSamples_ = 0; return; }
        if (++tailQuietSamples_ < static_cast<size_t>(0.150 * sampleRate_) + playing_.delay) return;
        for (Voice& voice : voices_) {
            if (!voice.tail) continue;
            voice.tail = false;
            voice.release = 0.120f;
        }
    }

    double cycleOf(const Head& head) const {
        return noteCycle(head.source) * tuning_ * cycles_;
    }

    static int spliceLength(double lag, double drift, double sampleRate) {
        double length = std::min(lag, 0.008 * sampleRate);
        if (drift > 1e-6) length = std::min(length, 0.6 * lag / drift);
        return std::max(16, static_cast<int>(length));
    }

    // Mean squared difference between the stretches ending at two positions.
    double mismatch(double from, double to, int window, int stride) const {
        const uint64_t a = static_cast<uint64_t>(std::llround(from));
        const uint64_t b = static_cast<uint64_t>(std::llround(to));
        double difference = 0.0, energy = 1e-12;
        for (int i = 0; i < window; i += stride) {
            const double x = at(a - i), y = at(b - i);
            difference += (x - y) * (x - y);
            energy += x * x + y * y;
        }
        return difference / energy;
    }

    // Lines the splice up with the waveform. The cycle length comes from the
    // note; this only trims it for analogue tuning. It cannot change a pitch.
    double alignedLag(const Head& head, double direction) {
        const double nominal = noteCycle(head.source);
        double best = nominal * tuning_ * cycles_;
        double bestError = std::numeric_limits<double>::max();
        int bestCycles = cycles_;
        const double available = head.position - static_cast<double>(head.begin);
        for (int cycles = 1; cycles <= 4; cycles *= 2) {
            const double center = nominal * cycles;
            if (center * 1.04 > kMaxLag) break;
            const double room = direction < 0 ? available - center * 1.04 : available;
            const int window = static_cast<int>(std::min({center, 1024.0, room}));
            if (window < center * 0.25) break;
            if (direction > 0 && head.position + center * 1.04 + 2 > static_cast<double>(end(head))) {
                // The waveform may only repeat over more cycles than have
                // arrived. Skipping ahead can wait until they have.
                if (bestError > 0.05) {
                    cycles_ = cycles;
                    return 0.0;
                }
                break;
            }
            const int stride = std::max(1, window / 128);
            const double step = std::max(1.0, center / 200.0);
            double lag = center, error = std::numeric_limits<double>::max();
            for (double candidate = center * 0.96; candidate <= center * 1.04; candidate += step) {
                const double e = mismatch(head.position, head.position + direction * candidate,
                                          window, stride);
                if (e < error) { error = e; lag = candidate; }
            }
            lag = refine(head.position, direction, lag, step, window, stride, error);
            // Prefer the shortest repeat; a longer one must be clearly better.
            if (error < bestError * 0.4) {
                bestError = error;
                best = lag;
                bestCycles = cycles;
            }
            if (bestError < 0.002) break;
        }
        if (bestError < std::numeric_limits<double>::max()) cycles_ = bestCycles;
        if (bestError < 0.05) {
            tuning_ += 0.3 * (best / (nominal * bestCycles) - tuning_);
        }
        return best;
    }

    double refine(double position, double direction, double lag, double step,
                  int window, int stride, double& error) const {
        const double anchor = std::round(position);
        double rounded = std::round(lag);
        error = mismatch(anchor, anchor + direction * rounded, window, stride);
        for (double candidate = rounded - std::ceil(step);
             candidate <= rounded + std::ceil(step); candidate += 1.0) {
            const double e = mismatch(anchor, anchor + direction * candidate, window, stride);
            if (e < error) { error = e; lag = candidate; }
            else if (candidate == rounded && e <= error) lag = candidate;
        }
        const double before = mismatch(anchor, anchor + direction * (lag - 1), window, stride);
        const double after = mismatch(anchor, anchor + direction * (lag + 1), window, stride);
        const double curve = before - 2.0 * error + after;
        return curve > 1e-12
            ? lag + std::clamp(0.5 * (before - after) / curve, -0.5, 0.5) : lag;
    }

    uint64_t end(const Head& head) const { return std::min(write_ - head.delay, head.limit); }
    bool ended(const Head& head) const { return write_ - head.delay >= head.limit; }

    void beginFade(Voice& voice, const Head& next, int length, bool correlated) {
        voice.next = next;
        voice.fadePosition = 0;
        voice.fadeLength = length;
        voice.fadeCorrelated = correlated;
    }

    void openPending(Voice& voice) {
        if (!voice.pending || voice.fadeLength > 0 || playing_.source < 0) return;
        Head head;
        head.valid = true;
        head.source = playing_.source;
        head.begin = playing_.begin;
        head.limit = playing_.end;
        head.ratio = ratioFor(voice.targetMidi, playing_.source);
        double needed = kHalfTaps;
        if (head.ratio > 1.0) {
            const double cycle = cycleOf(head);
            // Enough that a whole cycle has arrived when the head catches up.
            needed += cycle * 1.05 * (head.ratio - 1.0) / head.ratio +
                spliceLength(cycle, head.ratio - 1.0, sampleRate_) * (head.ratio - 1.0);
        }
        needed = std::ceil(needed);
        if (!voice.current.valid) {
            if (!hasInput(head, needed)) return;
            head.position = static_cast<double>(end(head)) - needed;
            voice.pending = false;
            voice.current = head;
            return;
        }

        // The held note keeps looping its old input meanwhile, so there is time
        // to wait for enough new input to continue it in phase.
        head.begin += static_cast<uint64_t>(kEarlySeconds * sampleRate_);
        const double cycle = std::min(cycleOf(head), 0.020 * sampleRate_);
        const double window = cycle * 0.5;
        if (!hasInput(head, needed + cycle + window + 2.0)) return;
        const double newest = static_cast<double>(end(head)) - needed;
        float bestMatch = -2.0f;
        const auto consider = [&](double position) {
            const float match = continuity(voice, position, head.ratio, window);
            if (match > bestMatch) {
                bestMatch = match;
                head.position = position;
            }
        };
        for (int i = 0; i < 48; ++i) consider(newest - cycle * i / 48.0);
        const double coarse = head.position;
        for (int i = -4; i <= 4; ++i)
            if (coarse + cycle * i / 240.0 <= newest) consider(coarse + cycle * i / 240.0);
        voice.pending = false;
        beginFade(voice, head, static_cast<int>(0.004 * sampleRate_), bestMatch > 0.5f);
    }

    // Whether a head can start. Held-back input has already arrived, so what a
    // head needs ahead of itself comes out of the delay instead of adding to it.
    bool hasInput(Head& head, double needed) const {
        const uint64_t used = static_cast<uint64_t>(std::ceil(needed)) +
                              (head.begin - playing_.begin);
        head.delay = playing_.delay - std::min(playing_.delay, used);
        return static_cast<double>(end(head)) >= static_cast<double>(head.begin) + needed;
    }

    // Correlation between what the voice just played and what a head at this
    // position would have played before it.
    float continuity(const Voice& voice, double position, double ratio, double window) const {
        const int count = std::min<int>(kHistory - 1, static_cast<int>(window / ratio));
        const int stride = std::max(1, count / 64);
        float product = 0.0f, a = 1e-9f, b = 1e-9f;
        for (int i = 1; i <= count; i += stride) {
            const double at_ = position - ratio * i;
            const uint64_t base = static_cast<uint64_t>(at_);
            const float t = static_cast<float>(at_ - static_cast<double>(base));
            const float x = voice.history[(voice.historyWrite - i) % kHistory];
            const float y = at(base) + t * (at(base + 1) - at(base));
            product += x * y;
            a += x * x;
            b += y * y;
        }
        return product / std::sqrt(a * b);
    }

    void spliceIfNeeded(Voice& voice) {
        Head& head = voice.current;
        const double ahead = static_cast<double>(end(head)) - head.position - kHalfTaps;
        const bool limited = ended(head);
        const double drift = limited ? head.ratio : head.ratio - 1.0;
        const double cycle = cycleOf(head);
        const int length = spliceLength(cycle, std::fabs(drift), sampleRate_);
        double direction = 0.0;
        if (drift > 0.0 && ahead <= length * drift + 1.0) direction = -1.0;
        else if (!limited && head.ratio <= 1.0 && ahead >= cycle * 1.05 + 4.0) direction = 1.0;
        if (direction == 0.0) return;
        const double lag = alignedLag(head, direction);
        if (lag <= 0.0) return;
        Head next = head;
        next.position += direction * lag;
        if (next.position < kTaps ||
            next.position + kHalfTaps > static_cast<double>(end(head)) + 1.0) return;
        int fade = length;
        if (direction < 0.0 && drift > 0.0)
            fade = std::clamp(static_cast<int>(ahead / drift), 24, length);
        beginFade(voice, next, fade, true);
    }

    float renderVoice(Voice& voice) {
        openPending(voice);
        if (!voice.current.valid) return 0.0f;
        if (voice.fadeLength == 0) spliceIfNeeded(voice);

        float sample = read(voice.current);
        voice.current.position += voice.current.ratio;
        if (voice.fadeLength > 0) {
            const float progress = static_cast<float>(voice.fadePosition + 1) /
                static_cast<float>(voice.fadeLength + 1);
            const float in = voice.fadeCorrelated ? progress
                : std::sin(progress * 1.57079633f);
            const float out = voice.fadeCorrelated ? 1.0f - progress
                : std::cos(progress * 1.57079633f);
            sample = sample * out + read(voice.next) * in;
            voice.next.position += voice.next.ratio;
            if (++voice.fadePosition >= voice.fadeLength) {
                voice.current = voice.next;
                voice.next = Head{};
                voice.fadeLength = 0;
            }
        }

        voice.history[voice.historyWrite++ % kHistory] = sample;

        const float target = voice.open() ? 1.0f : 0.0f;
        const float seconds = voice.open() ? 0.002f : voice.release;
        if (seconds != envelopeSeconds_) {
            envelopeSeconds_ = seconds;
            envelopeCoefficient_ = coefficient(seconds);
        }
        voice.envelope += (target - voice.envelope) * envelopeCoefficient_;
        if (!voice.open() && voice.envelope < 0.0002f) {
            voice = Voice{};
            return 0.0f;
        }
        return sample * voice.envelope;
    }

    float envelopeSeconds_ = 0.0f;
    float envelopeCoefficient_ = 0.0f;
};

} // namespace harmonizer
