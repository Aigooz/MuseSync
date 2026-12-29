#include "ms3_inproc_audio_producer.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <thread>

namespace ap {
namespace ms3 {
namespace {

constexpr std::uint32_t kRenderBlockFrames = 1024;
constexpr std::uint32_t kRefillWaitMs = 2;
constexpr std::uint32_t kMappingRetryMs = 100;
constexpr std::uint32_t kMaxWaitMs = 50;

} // namespace

AudioProducer::AudioProducer ()
    : m_wakeEvent (::CreateEventW (nullptr, FALSE, FALSE, nullptr))
{
}

AudioProducer::~AudioProducer ()
{
    stop ();
}

bool AudioProducer::start (ProducerPlayer* player)
{
    if (!player || m_thread.joinable ()) return false;
    m_player = player;
    m_stop.store (false, std::memory_order_release);
    m_resetRequested.store (true, std::memory_order_release);
    m_hasEvent.store (true, std::memory_order_release);
    m_mapped.store (producerAudioBridgeAvailable (),
                    std::memory_order_release);
    m_writtenFrames.store (0, std::memory_order_relaxed);
    m_underflows.store (0, std::memory_order_relaxed);
    m_requests.store (0, std::memory_order_relaxed);
    m_thread = std::thread ([this] { run (); });
    return true;
}

void AudioProducer::stop ()
{
    if (!m_thread.joinable ()) return;
    {
        std::lock_guard<std::mutex> lock (m_waitMutex);
        m_stop.store (true, std::memory_order_release);
    }
    // Break WaitForSingleObject immediately so shutdown does not wait for the
    // mapping/refill retry interval.
    if (m_wakeEvent) ::SetEvent (m_wakeEvent);
    m_waitCv.notify_all ();
    m_thread.join ();
    producerAudioBridgeSetSourceAvailable (false, true);
    producerAudioBridgeClose ();
    if (m_wakeEvent)
    {
        ::CloseHandle (m_wakeEvent);
        m_wakeEvent = nullptr;
    }
    m_player = nullptr;
}

void AudioProducer::sourceChanged ()
{
    m_resetRequested.store (true, std::memory_order_release);
    m_hasEvent.store (true, std::memory_order_release);
    producerAudioBridgeRequestReset ();
    wake ();
}

bool AudioProducer::mapped () const
{
    return m_mapped.load (std::memory_order_acquire) &&
        producerAudioBridgeAvailable ();
}

bool AudioProducer::running () const
{
    return m_thread.joinable ();
}

std::uint64_t AudioProducer::writtenFrames () const
{
    return m_writtenFrames.load (std::memory_order_relaxed);
}

std::uint64_t AudioProducer::underflows () const
{
    return m_underflows.load (std::memory_order_relaxed);
}

std::uint64_t AudioProducer::requests () const
{
    return m_requests.load (std::memory_order_relaxed);
}

void AudioProducer::wake ()
{
    m_hasEvent.store (true, std::memory_order_release);
    if (m_wakeEvent) ::SetEvent (m_wakeEvent);
    m_waitCv.notify_one ();
}

bool AudioProducer::waitForWork (std::uint32_t waitMs)
{
    if (m_hasEvent.load (std::memory_order_acquire))
    {
        if (!m_wakeEvent) {
            std::this_thread::sleep_for (std::chrono::milliseconds (waitMs));
            return m_stop.load (std::memory_order_acquire);
        }
        const std::uint32_t bounded = std::min<std::uint32_t> (
            waitMs, kMaxWaitMs);
        // The event is an early-wakeup signal, not a stop signal. A source
        // change can wake the pump while the host is still running; treating
        // that wakeup as a stop would silently kill the producer thread.
        ::WaitForSingleObject (m_wakeEvent, bounded);
        return m_stop.load (std::memory_order_acquire);
    }
    std::unique_lock<std::mutex> lock (m_waitMutex);
    return m_waitCv.wait_for (lock, std::chrono::milliseconds (waitMs),
                              [this] {
                                  return m_stop.load (
                                      std::memory_order_acquire);
                              });
}

std::uint32_t AudioProducer::renderStereo (float* interleaved,
                                           std::uint32_t frames,
                                           double sampleRate)
{
    if (!m_player || !interleaved || !frames || sampleRate <= 0.0) return 0;
    const size_t samples = static_cast<size_t> (frames) * 2;
    if (m_left.size () < frames)
    {
        m_left.resize (frames);
        m_right.resize (frames);
    }
    m_left.resize (frames);
    m_right.resize (frames);
    std::fill (m_left.begin (), m_left.end (), 0.0f);
    std::fill (m_right.begin (), m_right.end (), 0.0f);
    if (!m_player->render (m_left.data (), m_right.data (), frames, sampleRate))
        return 0;
    if (m_interleaved.size () < samples) m_interleaved.resize (samples);
    for (std::uint32_t frame = 0; frame < frames; ++frame)
    {
        m_interleaved[static_cast<size_t> (frame) * 2] = m_left[frame];
        m_interleaved[static_cast<size_t> (frame) * 2 + 1] = m_right[frame];
    }
    // fill() passes the producer's own interleaved scratch buffer. Avoid a
    // pointless self-copy on every realtime-fed block; callers with a distinct
    // destination still receive the rendered PCM.
    if (interleaved != m_interleaved.data ())
        std::copy_n (m_interleaved.data (), samples, interleaved);
    return frames;
}

bool AudioProducer::processRequest (const AudioProducerRequest& request,
                                    std::uint64_t& activeRequest,
                                    bool& activePlaying)
{
    if (!m_player || !request.id) return false;
    activeRequest = request.id;

    // A source can be temporarily unavailable while a load, pitch render or
    // video handoff is being published. When one is present, seek it before
    // priming so the next play starts at the right coordinate.
    const bool sourceAvailable = m_player->sourceAvailable ();
    if (sourceAvailable && m_player->seekScoreTime (request.scoreSeconds))
    {
        // The adapter may have cleared a previous end-of-source marker while
        // seeking backwards, so compute this after the seek.
    }
    else if (sourceAvailable && !m_player->sourceEnded ())
    {
        // A transient Player snapshot failure must remain retryable. In
        // particular, a replacement source must not leave the new request
        // marked as processed while no PCM was ever published.
        activeRequest = 0;
        activePlaying = false;
        producerAudioBridgeSetSourceAvailable (
            m_player->sourceAvailable (), m_player->sourceEnded ());
        return false;
    }

    const bool canPrime = m_player->sourceAvailable () &&
        !m_player->sourceEnded ();
    activePlaying = request.playing && canPrime;
    m_player->setPlaying (canPrime);
    if (!producerAudioBridgeBegin (request.id, request.sampleRate))
    {
        activeRequest = 0;
        activePlaying = false;
        m_player->setPlaying (false);
        return false;
    }
    if (!canPrime)
    {
        // A paused transport can acknowledge immediately: its pre-roll will be
        // rebuilt from the requested coordinate once a source is available.
        // A playing transport must not be marked serviced while its source is
        // temporarily absent. Otherwise a load/pitch swap can let the producer
        // resume from its old read position without ever seeking to this
        // request's score coordinate.
        if (request.playing)
        {
            activeRequest = 0;
            activePlaying = false;
            m_player->setPlaying (false);
            producerAudioBridgeSetSourceAvailable (false, false);
            return false;
        }

        // Publish an open, silent status so a pause request receives an ACK
        // instead of leaving the host waiting forever.
        producerAudioBridgeSetSourceAvailable (
            false, false);
        return true;
    }

    const std::uint32_t target =
        producerAudioBridgeTargetFrames (
            request.sampleRate, request.blockFrames);
    if (!target || !fill (request, request.id, target))
    {
        // A transient render/ring failure must be retried. Keeping activeRequest
        // here makes the next loop believe this id has already been serviced and
        // leaves the host waiting forever for an ACK.
        activeRequest = 0;
        activePlaying = false;
        m_player->setPlaying (false);
        producerAudioBridgeSetSourceAvailable (true, m_player->sourceEnded ());
        return false;
    }
    if (!request.playing)
    {
        // Paused transport uses the same generation as a silent pre-roll. Keep
        // the PCM at the stopped coordinate so Play can consume it immediately
        // instead of spending its first callback refilling a jitter buffer.
        m_player->setPlaying (false);
    }
    if (!producerAudioBridgeCommit (request.id))
    {
        activeRequest = 0;
        activePlaying = false;
        m_player->setPlaying (false);
        return false;
    }
    activePlaying = request.playing && !m_player->sourceEnded ();
    producerAudioBridgeSetSourceAvailable (
        m_player->sourceAvailable (), m_player->sourceEnded ());
    ++m_requests;
    return true;
}

bool AudioProducer::fill (const AudioProducerRequest& request,
                          std::uint64_t requestId, std::uint32_t target)
{
    if (!m_player || !requestId || !request.sampleRate || !target) return false;
    AudioProducerRequest current;
    if (!producerAudioBridgeReadRequest (current) ||
        current.id != requestId || current.playing != request.playing)
    {
        // The host moved on while this generation was being primed. Never
        // splice samples for an obsolete coordinate into the ring.
        return false;
    }

    if (m_interleaved.size () <
        static_cast<size_t> (kRenderBlockFrames) * 2)
        m_interleaved.resize (
            static_cast<size_t> (kRenderBlockFrames) * 2);

    std::uint64_t buffered = producerAudioBridgeBufferedFrames ();
    std::uint64_t idlePolls = 0;
    while (buffered < target)
    {
        if (m_stop.load (std::memory_order_acquire) || !m_player->playing ())
            return false;
        if (!producerAudioBridgeReadRequest (current) ||
            current.id != requestId)
            return false;

        const std::uint32_t want = static_cast<std::uint32_t> (
            std::min<std::uint64_t> (kRenderBlockFrames, target - buffered));
        if (m_interleaved.size () < static_cast<size_t> (want) * 2)
            m_interleaved.resize (static_cast<size_t> (want) * 2);
        const std::uint32_t rendered = renderStereo (
            m_interleaved.data (), want, request.sampleRate);
        if (!rendered) return false;
        const std::uint32_t written = producerAudioBridgeWrite (
            m_interleaved.data (), rendered, requestId);
        m_writtenFrames.fetch_add (written, std::memory_order_relaxed);
        if (!written)
        {
            // A stale producer must not busy-spin while the host drains the
            // ring. Long sleeps are avoided because the target is only 100 ms.
            if (++idlePolls > 100) return false;
            if (waitForWork (kRefillWaitMs)) return false;
            buffered = producerAudioBridgeBufferedFrames ();
            continue;
        }
        idlePolls = 0;
        buffered = producerAudioBridgeBufferedFrames ();
        if (m_player->sourceEnded ()) break;
        producerAudioBridgeHeartbeat ();
    }
    return true;
}

void AudioProducer::run ()
{
    // This thread feeds a realtime host callback. Above-normal priority keeps
    // it ahead of editor repaints without asking for realtime priority.
    ::SetThreadPriority (::GetCurrentThread (), THREAD_PRIORITY_ABOVE_NORMAL);
    std::uint64_t activeRequest = 0;
    bool activePlaying = false;
    std::uint64_t activeHostSession = 0;
    std::uint64_t lastHeartbeatMs = 0;
    std::uint32_t mappingRetryMs = 0;

    while (!m_stop.load (std::memory_order_acquire))
    {
        if (!m_player) break;
        const bool hostMapped = producerAudioBridgeOpen ();
        if (!hostMapped)
        {
            m_mapped.store (false, std::memory_order_release);
            activeRequest = 0;
            activePlaying = false;
            activeHostSession = 0;
            m_player->setPlaying (false);
        }
        else
        {
            m_mapped.store (true, std::memory_order_release);
            mappingRetryMs = 0;
        }
        if (!hostMapped)
        {
            mappingRetryMs = mappingRetryMs
                ? std::min<std::uint32_t> (kMappingRetryMs,
                                           mappingRetryMs * 2)
                : 2;
            if (waitForWork (mappingRetryMs)) break;
            continue;
        }

        const std::uint64_t hostSession =
            producerAudioBridgeHostSession ();
        if (hostSession != activeHostSession)
        {
            // Request ids restart at 1 in every host process. A new session is
            // therefore a generation boundary even when the first id happens
            // to equal the last id handled by the previous host.
            activeRequest = 0;
            activePlaying = false;
            m_player->setPlaying (false);
            activeHostSession = hostSession;
        }

        const std::uint64_t nowMs = static_cast<std::uint64_t> (
            std::chrono::duration_cast<std::chrono::milliseconds> (
                std::chrono::steady_clock::now ().time_since_epoch ())
                .count ());
        if (!lastHeartbeatMs || nowMs >= lastHeartbeatMs + 50)
        {
            producerAudioBridgeHeartbeat ();
            lastHeartbeatMs = nowMs;
        }

        m_resetRequested.exchange (false, std::memory_order_acq_rel);
        if (m_player->sourceEnded ())
        {
            activePlaying = false;
            m_player->setPlaying (false);
            producerAudioBridgeSetSourceAvailable (
                m_player->sourceAvailable (), true);
        }

        AudioProducerRequest request;
        if (!producerAudioBridgeReadRequest (request))
        {
            if (waitForWork (kRefillWaitMs)) break;
            continue;
        }

        if (request.id != activeRequest)
        {
            if (!processRequest (request, activeRequest, activePlaying))
            {
                if (waitForWork (kRefillWaitMs)) break;
                continue;
            }
        }
        else if (request.playing != activePlaying)
        {
            const bool canRun = m_player->sourceAvailable () &&
                !m_player->sourceEnded ();
            activePlaying = request.playing && canRun;
            m_player->setPlaying (activePlaying);
        }

        if (!request.playing || !activePlaying ||
            !m_player->sourceAvailable ())
        {
            producerAudioBridgeSetSourceAvailable (
                m_player->sourceAvailable (), m_player->sourceEnded ());
            if (waitForWork (kRefillWaitMs)) break;
            continue;
        }
        if (m_player->sourceEnded ())
        {
            producerAudioBridgeSetSourceAvailable (
                m_player->sourceAvailable (), true);
            if (waitForWork (kRefillWaitMs)) break;
            continue;
        }
        const std::uint32_t target =
            producerAudioBridgeTargetFrames (
                request.sampleRate, request.blockFrames);
        const std::uint64_t buffered = producerAudioBridgeBufferedFrames ();
        if (buffered < target)
        {
            if (!fill (request, request.id, target))
            {
                ++m_underflows;
                // Keep the active generation alive. A transient render failure
                // must retry at the producer's current position; clearing the
                // request would seek back to its original host coordinate.
            }
            continue;
        }
        // The host consumes at device speed. Polling at a small interval is
        // enough to stay ahead without a second audio callback or threshold.
        if (waitForWork (kRefillWaitMs)) break;
    }

    if (m_player) m_player->setPlaying (false);
    m_mapped.store (false, std::memory_order_release);
    producerAudioBridgeSetSourceAvailable (false, true);
}

} // namespace ms3
} // namespace ap
