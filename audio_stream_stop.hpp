#pragma once

#include <atomic>
#include <chrono>
#include <thread>

#include <portaudio.h>

// Stopping a CoreAudio stream from a control thread can deadlock. PortAudio's
// AudioOutputUnitStop holds the audio unit lock while waiting for the I/O
// thread, and the I/O thread can be inside PortAudio's IsRunning listener
// waiting for that same lock. On macOS the callback therefore ends its own
// stream by returning paComplete, and the control thread closes the stream only
// after PortAudio reports that it has finished. Other hosts stop normally.
struct StreamStopSignal {
    std::atomic<bool> requested{false};
    std::atomic<bool> finished{false};
};

inline int streamCallbackResult(const StreamStopSignal& signal) {
    return signal.requested.load(std::memory_order_acquire) ? paComplete : paContinue;
}

// `Context` is the stream's callback user data and must derive from
// StreamStopSignal. Call between Pa_OpenStream and Pa_StartStream.
template <typename Context>
PaError watchStreamFinished(PaStream* stream) {
    return Pa_SetStreamFinishedCallback(stream, [](void* userData) {
        static_cast<Context*>(userData)->finished.store(true, std::memory_order_release);
    });
}

// Stops and closes a stream. The signal must stay alive until this returns.
inline void stopAndCloseStream(PaStream* stream, StreamStopSignal& signal) {
    if (!stream) return;
    if (Pa_IsStreamActive(stream) == 1) {
#if defined(__APPLE__)
        signal.requested.store(true, std::memory_order_release);
        // Bounded, because a disconnected device may never call back again.
        const auto deadline =
            std::chrono::steady_clock::now() + std::chrono::milliseconds(500);
        while (!signal.finished.load(std::memory_order_acquire) &&
               std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
#else
        (void)signal;
        Pa_StopStream(stream);
#endif
    }
    Pa_CloseStream(stream);
}
