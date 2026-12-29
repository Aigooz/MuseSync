// End-to-end offline test for the background PCM producer. A fake source
// stands in for the decoded/pitch-shifted Player; the real shared-memory ABI
// and real producer thread are exercised, but no host window or audio device is
// opened.
#include "win/ms3_inproc_audio.h"
#include "win/ms3_inproc_audio_producer.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace {

bool check (bool condition, const char* message)
{
    if (!condition) std::printf ("FAIL: %s\n", message);
    return condition;
}

template <typename Predicate>
bool waitUntil (Predicate predicate, int timeoutMs = 2000)
{
    const auto limit = std::chrono::steady_clock::now () +
        std::chrono::milliseconds (timeoutMs);
    while (std::chrono::steady_clock::now () < limit)
    {
        if (predicate ()) return true;
        std::this_thread::sleep_for (std::chrono::milliseconds (2));
    }
    return predicate ();
}

class FakePlayer final : public ap::ms3::ProducerPlayer
{
public:
    bool seekScoreTime (double scoreSeconds) override
    {
        m_seekAttempts.fetch_add (1);
        int failures = m_failNextSeeks.load (std::memory_order_acquire);
        while (failures > 0 &&
               !m_failNextSeeks.compare_exchange_weak (
                   failures, failures - 1,
                   std::memory_order_acq_rel,
                   std::memory_order_acquire))
        {
        }
        if (failures > 0) return false;

        std::lock_guard<std::mutex> lock (m_mutex);
        m_score = scoreSeconds;
        m_frame = std::llround (scoreSeconds * 16000.0);
        m_ended = false;
        m_seekCount.fetch_add (1);
        return true;
    }

    void setPlaying (bool playing) override
    {
        m_playing.store (playing, std::memory_order_release);
    }

    bool playing () const override
    {
        return m_playing.load (std::memory_order_acquire);
    }

    bool sourceAvailable () const override
    {
        return m_available.load (std::memory_order_acquire);
    }

    std::uint32_t render (float* left, float* right,
                          std::uint32_t frames, double sampleRate) override
    {
        if (!left || !right || !frames || !playing ()) return 0;
        if (consumeRenderFailure ()) return 0;
        std::lock_guard<std::mutex> lock (m_mutex);
        for (std::uint32_t frame = 0; frame < frames; ++frame)
        {
            const double value = 0.25 + 0.1 *
                std::sin (2.0 * 3.14159265358979323846 *
                          static_cast<double> (m_frame) / sampleRate);
            left[frame] = static_cast<float> (value);
            right[frame] = static_cast<float> (value * 0.5);
            ++m_frame;
        }
        return frames;
    }

    bool sourceEnded () const override
    {
        std::lock_guard<std::mutex> lock (m_mutex);
        return m_ended;
    }

    void setEnded ()
    {
        std::lock_guard<std::mutex> lock (m_mutex);
        m_ended = true;
        m_playing.store (false, std::memory_order_release);
    }

    double score () const
    {
        std::lock_guard<std::mutex> lock (m_mutex);
        return m_score;
    }

    std::uint64_t seekCount () const { return m_seekCount.load (); }
    std::uint64_t seekAttempts () const { return m_seekAttempts.load (); }

    void failNextSeeks (int count)
    {
        m_failNextSeeks.store (std::max (0, count), std::memory_order_release);
    }

    void failNextRenders (int count)
    {
        m_failNextRenders.store (std::max (0, count),
                                std::memory_order_release);
    }

    void setAvailable (bool available)
    {
        m_available.store (available, std::memory_order_release);
    }

private:
    bool consumeRenderFailure ()
    {
        int failures = m_failNextRenders.load (std::memory_order_acquire);
        while (failures > 0 &&
               !m_failNextRenders.compare_exchange_weak (
                   failures, failures - 1,
                   std::memory_order_acq_rel,
                   std::memory_order_acquire))
        {
        }
        return failures > 0;
    }

    mutable std::mutex m_mutex;
    double m_score = 0.0;
    std::int64_t m_frame = 0;
    bool m_ended = false;
    std::atomic<bool> m_playing {false};
    std::atomic<std::uint64_t> m_seekCount {0};
    std::atomic<std::uint64_t> m_seekAttempts {0};
    std::atomic<int> m_failNextSeeks {0};
    std::atomic<int> m_failNextRenders {0};
    std::atomic<bool> m_available {true};
};

void mix (std::vector<float>& output, const ap::ms3::AudioProducerRequest& request)
{
    std::fill (output.begin (), output.end (), 0.0f);
    ap::ms3::hostAudioBridgeMix (
        output.data (), static_cast<std::uint32_t> (output.size () / 2),
        request.sampleRate, request.scoreSeconds, request.playing, 7);
}

} // namespace

int main ()
{
    const std::wstring mapping =
        L"Local\\MuseSync.MS3.AudioProducerTest." +
        std::to_wstring (::GetCurrentProcessId ()) + L"." +
        std::to_wstring (::GetTickCount64 ());
    ::SetEnvironmentVariableW (L"MUSESYNC_MS3_AUDIO_BRIDGE_NAME",
                               mapping.c_str ());

    bool ok = true;
    ok &= check (ap::ms3::hostAudioBridgeOpen (),
                 "host creates the audio mapping");

    FakePlayer fake;
    ap::ms3::AudioProducer producer;
    constexpr std::uint32_t rate = 16000;
    constexpr std::uint32_t frames = 160;
    std::vector<float> output (frames * 2);

    // The first mix intentionally returns false: no producer is attached yet,
    // but the call publishes the request that wakes the background producer.
    ap::ms3::hostAudioBridgeMix (
        output.data (), frames, rate, 1.0, true, 1);
    ok &= check (producer.start (&fake), "producer thread starts");
    ok &= check (waitUntil ([&] {
        return producer.mapped () && fake.seekCount () > 0;
    }), "producer applies the first request");
    ap::ms3::AudioProducerRequest first;
    ok &= check (ap::ms3::producerAudioBridgeReadRequest (first) &&
                 first.id != 0, "producer opened the host request");

    ok &= check (waitUntil ([&] {
        mix (output, first);
        return std::any_of (output.begin (), output.end (),
                            [] (float value) {
                                return std::fabs (value) > 0.01f;
                            });
    }), "host receives the primed accompaniment");
    ok &= check (std::fabs (fake.score () - 1.0) < 1e-9,
                 "producer seeks to the requested score coordinate");

    // Every host process numbers requests from 1. A clean host restart must be
    // recognized by session id even when the next request id is exactly the
    // same value the producer already handled.
    const std::uint64_t restartSeeks = fake.seekCount ();
    const std::uint64_t restartRequests = producer.requests ();
    ap::ms3::hostAudioBridgeClose ();
    ok &= check (ap::ms3::hostAudioBridgeOpen (),
                 "test host restarts its audio session");
    ap::ms3::hostAudioBridgeMix (
        output.data (), frames, rate, 2.0, true, 1);
    ap::ms3::AudioProducerRequest restarted;
    // Reconnection is asynchronous. A patched host creates a fresh mapping
    // instead of clearing a record that the previous producer may still have
    // mapped. Wait for the pump to attach before reading through its view.
    const bool restartedRead = waitUntil ([&] {
        return ap::ms3::producerAudioBridgeReadRequest (restarted) &&
            restarted.id == first.id;
    });
    if (!restartedRead)
        std::printf ("    restart: first id=%llu, restarted id=%llu\n",
                     static_cast<unsigned long long> (first.id),
                     static_cast<unsigned long long> (restarted.id));
    ok &= check (restartedRead, "host restart reconnects the producer session");
    ok &= check (waitUntil ([&] {
        ap::ms3::hostAudioBridgeMix (
            output.data (), frames, rate, 2.0, true, 1);
        return fake.seekCount () > restartSeeks &&
            producer.requests () > restartRequests;
    }), "producer resets its active request for the new host session");
    ok &= check (std::fabs (fake.score () - 2.0) < 1e-9,
                 "new host session seeks to its own coordinate");

    // sourceChanged() is an early-wakeup notification. It must not be
    // interpreted by the producer loop as a request to stop the worker.
    const std::uint64_t wakeSeeks = fake.seekCount ();
    producer.sourceChanged ();
    mix (output, first);
    ok &= check (waitUntil ([&] {
        return fake.seekCount () > wakeSeeks;
    }), "source change wakes the producer without terminating it");

    // A Player snapshot can temporarily reject a seek while a source swap is
    // publishing. The same request id must be retried instead of being marked
    // as processed forever.
    const std::uint64_t retryAttempts = fake.seekAttempts ();
    const std::uint64_t retryRequests = producer.requests ();
    fake.failNextSeeks (1);
    ap::ms3::hostAudioBridgeMix (
        output.data (), frames, rate, 52.0, true, 9);
    ok &= check (waitUntil ([&] {
        ap::ms3::hostAudioBridgeMix (
            output.data (), frames, rate, 52.0, true, 9);
        return fake.seekAttempts () >= retryAttempts + 2 &&
            producer.requests () > retryRequests;
    }), "transient seek failure is retried and committed");
    ok &= check (std::fabs (fake.score () - 52.0) < 1e-9,
                 "retried seek reaches the latest target");

    // A later host request invalidates the generation before its samples are
    // primed. The producer must not concatenate old and new source positions.
    const std::uint64_t replacementRequests = producer.requests ();
    ap::ms3::hostAudioBridgeMix (
        output.data (), frames, rate, 42.0, true, 8);
    ok &= check (waitUntil ([&] {
        return std::fabs (fake.score () - 42.0) < 1e-9 &&
            producer.requests () > replacementRequests;
    }), "producer replaces rather than queues the old target");
    ap::ms3::AudioProducerRequest second;
    ok &= check (ap::ms3::producerAudioBridgeReadRequest (second) &&
                 second.id != first.id, "replacement request has a new id");

    // A temporary decoder/render failure must be retried for the same request.
    // Keeping activeRequest set after fill() fails would make the host wait
    // forever for an acknowledgement that can never arrive.
    const std::uint64_t recoveryRequests = producer.requests ();
    const std::uint64_t recoveryAttempts = fake.seekAttempts ();
    fake.failNextRenders (1);
    ap::ms3::hostAudioBridgeMix (
        output.data (), frames, rate, 44.0, true, 10);
    ok &= check (waitUntil ([&] {
        ap::ms3::AudioProducerRequest current;
        if (!ap::ms3::producerAudioBridgeReadRequest (current)) return false;
        ap::ms3::hostAudioBridgeMix (
            output.data (), frames, rate, current.scoreSeconds,
            current.playing, 10);
        return producer.requests () > recoveryRequests &&
            std::any_of (output.begin (), output.end (),
                         [] (float value) {
                             return std::fabs (value) > 0.01f;
                         });
    }), "transient render failure is retried and acknowledged");
    ok &= check (fake.seekAttempts () >= recoveryAttempts + 2,
                 "render retry repeats the same request after failure");
    ok &= check (std::fabs (fake.score () - 44.0) < 1e-9,
                 "render recovery keeps the latest score coordinate");

    // A play request can arrive while a decoded or pitch-shifted source is
    // being swapped. It must remain pending; once the source appears, the
    // producer has to seek to this request's coordinate before priming PCM.
    fake.setAvailable (false);
    const std::uint64_t unavailableSeeks = fake.seekCount ();
    ap::ms3::hostAudioBridgeMix (
        output.data (), frames, rate, 30.0, true, 11);
    std::this_thread::sleep_for (std::chrono::milliseconds (35));
    ok &= check (fake.seekCount () == unavailableSeeks,
                 "unavailable source does not consume its pending seek");
    fake.setAvailable (true);
    ok &= check (waitUntil ([&] {
        return fake.seekCount () > unavailableSeeks &&
            std::fabs (fake.score () - 30.0) < 1e-9;
    }), "available source seeks to the pending play coordinate");

    // A stop at a different score coordinate creates a new generation and
    // fills a silent pre-roll. It must ACK, then stop advancing until playback
    // resumes.
    const std::uint64_t before = producer.writtenFrames ();
    ap::ms3::hostAudioBridgeMix (
        output.data (), frames, rate, 42.0, false, 8);
    ok &= check (waitUntil ([&] {
        std::fill (output.begin (), output.end (), 0.0f);
        return ap::ms3::hostAudioBridgeMix (
            output.data (), frames, rate, 42.0, false, 8);
    }), "pause request receives an acknowledgement");
    ok &= check (producer.writtenFrames () > before,
                 "paused producer prepares a silent pre-roll");
    const std::uint64_t primed = producer.writtenFrames ();
    std::this_thread::sleep_for (std::chrono::milliseconds (30));
    ok &= check (producer.writtenFrames () == primed,
                 "paused producer stops after one bounded pre-roll");

    // Play reuses the paused generation and ring, avoiding a fresh jitter fill
    // (and therefore a delayed or re-seeked accompaniment attack).
    ap::ms3::AudioProducerRequest paused;
    ok &= check (ap::ms3::producerAudioBridgeReadRequest (paused) &&
                 !paused.playing, "paused request remains available");
    ap::ms3::hostAudioBridgeMix (
        output.data (), frames, rate, 42.0, true, 8);
    ok &= check (waitUntil ([&] {
        std::fill (output.begin (), output.end (), 0.0f);
        ap::ms3::hostAudioBridgeMix (
            output.data (), frames, rate, 42.0, true, 8);
        return std::any_of (output.begin (), output.end (),
                            [] (float value) {
                                return std::fabs (value) > 0.01f;
                            });
    }), "play consumes the pre-rolled generation immediately");
    ap::ms3::AudioProducerRequest resumed;
    ok &= check (ap::ms3::producerAudioBridgeReadRequest (resumed) &&
                 resumed.id == paused.id && resumed.playing,
                 "pause to play preserves the pre-rolled generation");

    // Source end is sticky inside the producer until a new host generation.
    // The host request itself remains a transport request, so checking it does
    // not prove end handling; the absence of additional writes does.
    fake.setEnded ();
    const std::uint64_t endedBefore = producer.writtenFrames ();
    std::this_thread::sleep_for (std::chrono::milliseconds (30));
    ok &= check (producer.writtenFrames () == endedBefore,
                 "ended source does not replay");

    producer.stop ();
    ok &= check (!producer.running (), "producer stops cleanly");
    ok &= check (!ap::ms3::producerAudioBridgeAvailable (),
                 "producer closes the mapping on shutdown");

    ap::ms3::hostAudioBridgeClose ();
    ::SetEnvironmentVariableW (L"MUSESYNC_MS3_AUDIO_BRIDGE_NAME", nullptr);
    std::printf ("ms3_inproc_audio_producer_test: %s\n", ok ? "PASS" : "FAIL");
    return ok ? 0 : 1;
}
