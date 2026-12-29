//==============================================================================
// ms3_inproc_audio_producer.h - decoded PCM pump for the patched MS3 host
//
// This sits between ap::Player and ms3_inproc_audio's producer ABI. The host
// owns the only audio device; this class only keeps the fixed shared-memory
// ring filled for Seq::process(). It never opens WASAPI.
//==============================================================================
#pragma once

#include "ms3_inproc_audio.h"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>
#include <windows.h>

namespace ap {
namespace ms3 {

/// Minimum producer contract used by AudioProducer. Ms3Backend implements this
/// for either a decoded file or WebView video PCM. A plain fake is sufficient
/// in tests, so the pump itself needs no device, decoder, or host process.
class ProducerPlayer
{
public:
    virtual ~ProducerPlayer () = default;
    /// Position is the score coordinate, not raw audio time. The owner applies
    /// the user's start offset and source-specific seek policy.
    virtual bool seekScoreTime (double scoreSeconds) = 0;
    virtual void setPlaying (bool playing) = 0;
    virtual bool playing () const = 0;
    virtual bool sourceAvailable () const = 0;
    virtual std::uint32_t render (float* left, float* right,
                                  std::uint32_t frames,
                                  double sampleRate) = 0;
    /// True when the decoded source reached its natural end. The host keeps
    /// the score transport running but must not restart the accompaniment.
    virtual bool sourceEnded () const = 0;
};

/// Dedicated non-realtime producer thread. It applies only the latest host
/// request, primes a jitter generation before Commit, and never advances a
/// paused producer. Once MuseScore's own Seq callback drains the ring, the
/// score and accompaniment are locked to one device sample clock.
class AudioProducer
{
public:
    AudioProducer ();
    ~AudioProducer ();
    AudioProducer (const AudioProducer&) = delete;
    AudioProducer& operator= (const AudioProducer&) = delete;

    /// Starts the pump. `player` must outlive this object. Returns false only
    /// for an invalid argument; the host mapping is retried while running.
    bool start (ProducerPlayer* player);
    void stop ();

    /// Must be called after a file/pitch/offset/source change. It invalidates
    /// the old ring so samples from two sources can never be spliced together.
    void sourceChanged ();

    bool mapped () const;
    bool running () const;
    std::uint64_t writtenFrames () const;
    std::uint64_t underflows () const;
    std::uint64_t requests () const;

private:
    void run ();
    bool waitForWork (std::uint32_t waitMs);
    bool processRequest (const AudioProducerRequest& request,
                         std::uint64_t& activeRequest,
                         bool& activePlaying);
    bool fill (const AudioProducerRequest& request,
               std::uint64_t requestId, std::uint32_t target);
    std::uint32_t renderStereo (float* interleaved, std::uint32_t frames,
                                double sampleRate);
    void wake ();

    ProducerPlayer* m_player = nullptr;
    std::atomic<bool> m_stop {false};
    std::atomic<bool> m_resetRequested {false};
    std::atomic<bool> m_mapped {false};
    std::atomic<std::uint64_t> m_writtenFrames {0};
    std::atomic<std::uint64_t> m_underflows {0};
    std::atomic<std::uint64_t> m_requests {0};
    std::atomic<bool> m_hasEvent {false};
    HANDLE m_wakeEvent = nullptr;
    std::mutex m_waitMutex;
    std::condition_variable m_waitCv;
    std::thread m_thread;
    std::vector<float> m_left;
    std::vector<float> m_right;
    std::vector<float> m_interleaved;
};

} // namespace ms3
} // namespace ap
