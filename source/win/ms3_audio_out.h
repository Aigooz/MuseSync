//==============================================================================
// ms3_audio_out.h — WASAPI playback device for the MuseScore 3 companion
//
// The VST3 build never renders audio by itself: MuseScore 4 calls the plugin's
// process() from its own audio graph. MuseScore 3 cannot host plugins at all, so
// the companion has to own an output device. This wraps WASAPI shared-mode
// output in the smallest interface the player needs.
//==============================================================================
#pragma once

#include <cstdint>
#include <atomic>
#include <functional>
#include <memory>
#include <string>

namespace ap {

/// Callback that fills interleaved-free stereo float buffers. The seek revision
/// changes if a host jump arrives while the packet is being rendered; the
/// output loop then discards the stale packet before queuing it.
using AudioRenderFn = std::function<bool (
    float* left, float* right, uint32_t frames, uint64_t& seekRevision)>;

class WasapiOutput
{
public:
    WasapiOutput ();
    ~WasapiOutput ();
    WasapiOutput (const WasapiOutput&) = delete;
    WasapiOutput& operator= (const WasapiOutput&) = delete;

    /// Opens the default output device in shared mode.
    bool start (AudioRenderFn render, std::string& error);
    bool start (std::function<bool (float* left, float* right, uint32_t frames)> render,
                std::string& error);
    void stop ();

    /// Stop/reset the endpoint on pause; prime/start it on Play. Device calls
    /// stay on the event-driven render thread and the command wakes it now.
    void setAudible (bool audible);
    /// Discard audio queued before an explicit score/audio seek.
    void flush ();
    /// Discard queued audio and invalidate an in-flight render packet.
    void seeked ();

    bool running () const { return m_running.load (std::memory_order_acquire); }
    /// True once a start attempt has created render-thread resources. A false
    /// `running()` with `started()` means the endpoint failed or disappeared;
    /// the player can then reap it and retry the current default device.
    bool started () const { return m_started.load (std::memory_order_acquire); }
    /// Mix format sample rate, which the player uses for resampling.
    double sampleRate () const { return m_sampleRate; }
    /// Current queued packet target. Read on the UI thread only for transport
    /// lead compensation; the device thread remains the sole endpoint owner.
    uint32_t targetFrames () const;
    const std::string& lastError () const { return m_error; }

private:
    bool initializeDevice (std::string& error);
    void renderLoop ();
    void releaseDevice ();
    bool fillAndQueue ();
    struct Impl;
    std::unique_ptr<Impl> m_impl;
    AudioRenderFn m_render;
    std::atomic<bool> m_running {false};
    std::atomic<bool> m_started {false};
    double m_sampleRate = 48000.0;
    std::string m_error;
};

} // namespace ap
