#include "ms3_inproc_audio.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <limits>
#include <mutex>
#include <new>
#include <shared_mutex>
#include <string>
#include <thread>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace ap {
namespace ms3 {
namespace {

constexpr std::uint32_t kAudioMagic = 0x4133534D; // "MS3A"
// Version 3 adds a host session id and heartbeat. Request ids restart at 1 for
// each host, so the producer must never identify a host by request id alone.
constexpr std::uint16_t kAudioVersion = 3;
constexpr std::uint32_t kAudioRingFrames = 32768; // ~683 ms at 48 kHz
constexpr std::uint32_t kAudioChannels = 2;
#if !defined(_WIN32)
constexpr std::uint32_t kAudioPayloadBytes = 256;
#else
constexpr std::uint32_t kAudioPayloadBytes =
    kAudioRingFrames * kAudioChannels * sizeof (float);
#endif
// This is look-ahead fill, not output latency: the host begins consuming at
// the requested score coordinate. A 50 ms floor absorbs ordinary Windows
// scheduler and storage jitter without delaying the first aligned block.
constexpr double kMinimumTargetBufferSeconds = 0.050;
constexpr double kUnknownBlockTargetBufferSeconds = 0.050;
constexpr std::uint64_t kProducerStaleUs = 500000;
constexpr std::uint64_t kHostStaleUs = 500000;
constexpr std::uint64_t kMappingHandoffWaitMs = 2000;
constexpr wchar_t kDefaultAudioMappingName[] =
    L"Local\\MuseSync.MuseScore3.Audio.v3";

enum AudioFlags : std::uint32_t
{
    AudioProducerOpen = 1u << 0,
    AudioSourceAvailable = 1u << 1,
    AudioSourceEnded = 1u << 2
};

enum RequestFlags : std::uint32_t
{
    RequestPlaying = 1u << 0
};

#pragma pack(push, 8)
struct AudioStorage
{
    std::uint32_t magic;
    std::uint16_t version;
    std::uint16_t reservedHeader;
    std::uint32_t abiSize;

    // Producer status (writer: companion, reader: host audio thread).
    volatile LONG statusSequence;
    std::uint32_t statusFlags;
    std::uint32_t sampleRate;
    std::uint32_t channels;
    std::uint32_t capacityFrames;
    std::uint64_t generation;
    std::uint64_t acknowledgedRequestId;
    std::uint64_t validFromFrame;
    volatile LONG64 producedFrame;
    volatile LONG64 consumedFrame;
    volatile LONG64 producerHeartbeatUs;
    volatile LONG64 underrunCount;
    volatile LONG64 producerResetEpoch;
    volatile LONG64 hostHeartbeatUs;
    std::uint64_t hostSessionId;

    // Latest-target request (writer: host, reader: companion).
    volatile LONG requestSequence;
    std::uint64_t requestId;
    std::uint64_t requestAtUs;
    double requestScoreSeconds;
    std::uint32_t requestedSampleRate;
    std::uint32_t requestedBlockFrames;
    std::uint32_t requestFlags;
    std::uint32_t reservedRequest;

    std::uint8_t padding[128];
    std::uint8_t samples[kAudioPayloadBytes];
};
#pragma pack(pop)

static_assert(sizeof(AudioStorage) >= 512,
              "audio ring storage is unexpectedly small");
static_assert(sizeof(AudioStorage) <= UINT32_MAX,
              "shared audio ring exceeds its ABI size field");
static_assert(alignof(AudioStorage) == 8, "audio bridge alignment changed");

#if defined(_WIN32)

std::mutex g_hostAudioMutex;
HANDLE g_hostAudioMapping = nullptr;
AudioStorage* g_hostAudioView = nullptr;

// The companion's producer thread and UI thread both probe, read and close the
// producer view. Keep the pointer/handle lifetime under a shared lock while
// allowing the common valid-view path to proceed concurrently. The host audio
// callback never touches this mutex.
std::shared_mutex g_producerViewMutex;
std::mutex g_producerGenerationMutex;
HANDLE g_producerAudioMapping = nullptr;
AudioStorage* g_producerAudioView = nullptr;
std::uint64_t g_producerLastOpenAttemptUs = 0;

struct ProducerGeneration
{
    bool active = false;
    std::uint64_t requestId = 0;
    std::uint64_t generation = 0;
    std::uint64_t startFrame = 0;
    std::uint32_t sampleRate = 0;
};

ProducerGeneration g_producerGeneration;

struct HostAudioState
{
    std::uint64_t nextRequestId = 1;
    std::uint64_t pendingRequestId = 0;
    std::uint64_t acknowledgedRequestId = 0;
    std::uint64_t generation = 0;
    std::uint64_t readFrame = 0;
    std::uint64_t underrunCount = 0;
    std::uint64_t lastSeekRevision = 0;
    std::uint64_t lastProducerResetEpoch = 0;
    std::uint64_t lastRequestUs = 0;
    double lastScoreSeconds = 0.0;
    double lastEndScoreSeconds = 0.0;
    std::uint32_t lastSampleRate = 0;
    std::uint32_t lastBlockFrames = 0;
    std::uint32_t fadeFramesRemaining = 0;
    bool haveLast = false;
    bool lastPlaying = false;
};

HostAudioState g_hostAudioState;

const std::wstring& audioMappingName ()
{
    // Resolve the environment and heap-allocate the name once during attach.
    // In particular, the host audio callback must never call the environment
    // APIs or perform a string allocation while publishing heartbeat/status.
    static const std::wstring name = [] {
        wchar_t value[256] {};
        const DWORD length = ::GetEnvironmentVariableW (
            L"MUSESYNC_MS3_AUDIO_BRIDGE_NAME", value,
            static_cast<DWORD> (sizeof (value) / sizeof (value[0])));
        if (length > 0 && length < sizeof (value) / sizeof (value[0]))
            return std::wstring (value, length);
        return std::wstring (kDefaultAudioMappingName);
    } ();
    return name;
}

std::uint64_t nowMicrosWin ()
{
    static LARGE_INTEGER frequency = [] {
        LARGE_INTEGER value {};
        ::QueryPerformanceFrequency (&value);
        return value;
    } ();
    LARGE_INTEGER counter {};
    ::QueryPerformanceCounter (&counter);
    if (frequency.QuadPart <= 0 || counter.QuadPart < 0) return 0;
    // Divide before multiplying: QPC on a machine that has been up for more
    // than ~10 days can exceed INT64_MAX / 1,000,000.
    const std::uint64_t ticks = static_cast<std::uint64_t> (counter.QuadPart);
    const std::uint64_t frequencyTicks =
        static_cast<std::uint64_t> (frequency.QuadPart);
    return (ticks / frequencyTicks) * 1000000ull +
        ((ticks % frequencyTicks) * 1000000ull) / frequencyTicks;
}

bool validAudioMagic (const AudioStorage* storage);

bool hostHeartbeatFresh (const AudioStorage* storage, std::uint64_t now)
{
    if (!validAudioMagic (storage) || !storage->hostSessionId) return false;
    const std::uint64_t heartbeat = static_cast<std::uint64_t> (
        ::InterlockedCompareExchange64 (
            const_cast<volatile LONG64*> (&storage->hostHeartbeatUs), 0, 0));
    return heartbeat && now >= heartbeat &&
        now - heartbeat <= kHostStaleUs;
}

bool createFreshAudioMapping (const std::wstring& name, HANDLE& mapping)
{
    const std::uint64_t deadline =
        static_cast<std::uint64_t> (::GetTickCount64 ()) +
        kMappingHandoffWaitMs;
    for (;;)
    {
        ::SetLastError (ERROR_SUCCESS);
        mapping = ::CreateFileMappingW (
            INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
            static_cast<DWORD> (sizeof (AudioStorage)), name.c_str ());
        if (!mapping) return false;
        if (::GetLastError () != ERROR_ALREADY_EXISTS) return true;

        // A restarted companion or the previous host can still own the old
        // named object. Never zero that object while another process has it
        // mapped; wait for its heartbeat-aware view to close, then create a
        // genuinely new session.
        ::CloseHandle (mapping);
        mapping = nullptr;
        if (static_cast<std::uint64_t> (::GetTickCount64 ()) >= deadline)
            return false;
        ::Sleep (5);
    }
}

LONG64 load64 (volatile LONG64* value)
{
    return ::InterlockedCompareExchange64 (value, 0, 0);
}

void store64 (volatile LONG64* value, LONG64 next)
{
    // The SDK declares InterlockedExchange64 with a LONG64 input. Passing an
    // untyped literal can bind to the pointer overload and write an address
    // into the shared counter; keep the explicit pointer and value types.
    ::InterlockedExchange64 (value, next);
}

bool validAudioMagic (const AudioStorage* storage)
{
    return storage && storage->magic == kAudioMagic &&
        storage->version == kAudioVersion &&
        storage->abiSize == sizeof (AudioStorage) &&
        storage->channels == kAudioChannels &&
        storage->capacityFrames == kAudioRingFrames;
}

void publishProducerStatus (std::uint32_t flags, std::uint32_t sampleRate,
                            std::uint64_t generation,
                            std::uint64_t acknowledgedRequestId,
                            std::uint64_t validFromFrame);

bool readProducerRequestView (AudioStorage* storage,
                              AudioProducerRequest& request)
{
    if (!validAudioMagic (storage)) return false;
    for (int attempt = 0; attempt < 3; ++attempt)
    {
        const LONG before = ::InterlockedCompareExchange (
            &storage->requestSequence, 0, 0);
        if ((before & 1) != 0) continue;
        const std::uint64_t id = storage->requestId;
        const std::uint64_t atUs = storage->requestAtUs;
        const double scoreSeconds = storage->requestScoreSeconds;
        const std::uint32_t rate = storage->requestedSampleRate;
        const std::uint32_t blockFrames = storage->requestedBlockFrames;
        const std::uint32_t flags = storage->requestFlags;
        ::MemoryBarrier ();
        const LONG after = ::InterlockedCompareExchange (
            &storage->requestSequence, 0, 0);
        if (before != after || (after & 1) != 0) continue;
        if (!id || rate < 8000 || rate > 384000 ||
            !std::isfinite (scoreSeconds) || scoreSeconds < 0.0)
            return false;
        request.id = id;
        request.observedAtUs = atUs;
        request.scoreSeconds = scoreSeconds;
        request.sampleRate = rate;
        request.blockFrames = blockFrames;
        request.playing = (flags & RequestPlaying) != 0;
        return true;
    }
    return false;
}

void closeProducerView ()
{
    if (g_producerAudioView)
    {
        publishProducerStatus (0, g_producerGeneration.sampleRate,
                               g_producerGeneration.generation,
                               g_producerGeneration.requestId,
                               g_producerGeneration.startFrame);
        ::UnmapViewOfFile (g_producerAudioView);
        g_producerAudioView = nullptr;
    }
    if (g_producerAudioMapping)
    {
        ::CloseHandle (g_producerAudioMapping);
        g_producerAudioMapping = nullptr;
    }
    g_producerGeneration = ProducerGeneration {};
}

float* audioSamples (AudioStorage* storage)
{
    return reinterpret_cast<float*> (storage->samples);
}

const float* audioSamples (const AudioStorage* storage)
{
    return reinterpret_cast<const float*> (storage->samples);
}

void publishProducerStatus (std::uint32_t flags, std::uint32_t sampleRate,
                            std::uint64_t generation,
                            std::uint64_t acknowledgedRequestId,
                            std::uint64_t validFromFrame)
{
    AudioStorage* storage = g_producerAudioView;
    if (!storage) return;
    ::InterlockedIncrement (&storage->statusSequence);
    storage->statusFlags = flags;
    storage->sampleRate = sampleRate;
    storage->channels = kAudioChannels;
    storage->capacityFrames = kAudioRingFrames;
    storage->generation = generation;
    storage->acknowledgedRequestId = acknowledgedRequestId;
    storage->validFromFrame = validFromFrame;
    ::MemoryBarrier ();
    ::InterlockedIncrement (&storage->statusSequence);
}

bool readProducerStatus (std::uint32_t& flags, std::uint32_t& sampleRate,
                         std::uint64_t& generation,
                         std::uint64_t& acknowledgedRequestId,
                         std::uint64_t& validFromFrame,
                         std::uint64_t& heartbeatUs,
                         std::uint64_t& underrunCount,
                         std::uint64_t& resetEpoch)
{
    AudioStorage* storage = g_hostAudioView;
    if (!validAudioMagic (storage)) return false;
    auto read = [&] () {
        flags = storage->statusFlags;
        sampleRate = storage->sampleRate;
        generation = storage->generation;
        acknowledgedRequestId = storage->acknowledgedRequestId;
        validFromFrame = storage->validFromFrame;
        ::MemoryBarrier ();
        heartbeatUs = static_cast<std::uint64_t> (
            load64 (&storage->producerHeartbeatUs));
        underrunCount = static_cast<std::uint64_t> (
            load64 (&storage->underrunCount));
        resetEpoch = static_cast<std::uint64_t> (
            load64 (&storage->producerResetEpoch));
    };
    for (int attempt = 0; attempt < 2; ++attempt)
    {
        const LONG before = ::InterlockedCompareExchange (
            &storage->statusSequence, 0, 0);
        if ((before & 1) != 0) continue;
        read ();
        const LONG after = ::InterlockedCompareExchange (
            &storage->statusSequence, 0, 0);
        if (before == after && (after & 1) == 0) return true;
    }
    return false;
}

void publishRequest (std::uint64_t id, double scoreSeconds,
                     std::uint32_t sampleRate, std::uint32_t blockFrames,
                     bool playing)
{
    AudioStorage* storage = g_hostAudioView;
    if (!storage) return;
    ::InterlockedIncrement (&storage->requestSequence);
    storage->requestId = id;
    storage->requestAtUs = nowMicrosWin ();
    storage->requestScoreSeconds = scoreSeconds;
    storage->requestedSampleRate = sampleRate;
    storage->requestedBlockFrames = blockFrames;
    storage->requestFlags = playing ? RequestPlaying : 0u;
    ::MemoryBarrier ();
    ::InterlockedIncrement (&storage->requestSequence);
}

bool requestNeedsReset (std::uint32_t sampleRate, double scoreSeconds,
                        bool playing, std::uint64_t seekRevision,
                        std::uint32_t frames, std::uint32_t blockFrames)
{
    auto& state = g_hostAudioState;
    if (!state.haveLast) return true;
    if (sampleRate != state.lastSampleRate) return true;
    // Rebuild only when the producer's actual jitter target changes. Common
    // callback-size variations share the 50 ms minimum and should not turn
    // ordinary playback into repeated seek generations.
    if (producerAudioBridgeTargetFrames (sampleRate, blockFrames) !=
        producerAudioBridgeTargetFrames (sampleRate, state.lastBlockFrames))
        return true;
    if (seekRevision != state.lastSeekRevision) return true;

    const double elapsed = sampleRate
        ? static_cast<double> (frames) / static_cast<double> (sampleRate)
        : 0.0;
    const double expected = playing
        ? state.lastEndScoreSeconds : state.lastScoreSeconds;
    const double allowed = playing ? std::max (0.075, elapsed * 3.0) : 0.012;
    return std::fabs (scoreSeconds - expected) > allowed;
}

bool canReuseRequestAcrossTransportEdge (
    std::uint32_t sampleRate, double scoreSeconds, std::uint64_t seekRevision,
    std::uint32_t blockFrames)
{
    const auto& state = g_hostAudioState;
    if (!state.haveLast || !state.pendingRequestId) return false;
    if (sampleRate != state.lastSampleRate ||
        seekRevision != state.lastSeekRevision ||
        producerAudioBridgeTargetFrames (sampleRate, blockFrames) !=
            producerAudioBridgeTargetFrames (
                sampleRate, state.lastBlockFrames))
        return false;
    // Reuse the paused pre-roll only at the same score coordinate. A larger
    // pause-time seek must invalidate the samples and request a new generation.
    return std::fabs (scoreSeconds - state.lastScoreSeconds) <= 0.012;
}

void issueHostRequest (std::uint32_t sampleRate, double scoreSeconds,
                       std::uint32_t blockFrames, bool playing,
                       std::uint64_t seekRevision)
{
    auto& state = g_hostAudioState;
    AudioStorage* storage = g_hostAudioView;
    if (!storage) return;
    const std::uint64_t id = state.nextRequestId++;
    publishRequest (id, scoreSeconds, sampleRate, blockFrames, playing);
    store64 (&storage->consumedFrame, load64 (&storage->producedFrame));
    state.pendingRequestId = id;
    state.acknowledgedRequestId = 0;
    state.generation = 0;
    state.readFrame = 0;
    state.lastSeekRevision = seekRevision;
    state.lastSampleRate = sampleRate;
    state.lastBlockFrames = blockFrames;
    state.lastScoreSeconds = scoreSeconds;
    state.lastEndScoreSeconds = scoreSeconds;
    state.lastPlaying = playing;
    state.lastRequestUs = nowMicrosWin ();
    state.fadeFramesRemaining = std::min<std::uint32_t> (
        256, static_cast<std::uint32_t> (std::lround (sampleRate * 0.005)));
    state.haveLast = true;
}

std::uint64_t bufferedFramesLocked ()
{
    AudioStorage* storage = g_hostAudioView;
    if (!storage) return 0;
    const auto produced = static_cast<std::uint64_t> (
        load64 (&storage->producedFrame));
    const auto consumed = static_cast<std::uint64_t> (
        load64 (&storage->consumedFrame));
    return produced > consumed ? produced - consumed : 0;
}

#endif // _WIN32

} // namespace

bool hostAudioBridgeOpen ()
{
#if defined(_WIN32)
    std::lock_guard<std::mutex> lock (g_hostAudioMutex);
    if (g_hostAudioView) return true;
    const std::wstring name = audioMappingName ();
    HANDLE mapping = nullptr;
    if (!createFreshAudioMapping (name, mapping)) return false;
    auto* view = static_cast<AudioStorage*> (
        ::MapViewOfFile (mapping, FILE_MAP_ALL_ACCESS, 0, 0,
                         sizeof (AudioStorage)));
    if (!view)
    {
        ::CloseHandle (mapping);
        return false;
    }
    std::memset (view, 0, sizeof (*view));
    view->magic = kAudioMagic;
    view->version = kAudioVersion;
    view->abiSize = static_cast<std::uint32_t> (sizeof (AudioStorage));
    view->channels = kAudioChannels;
    view->capacityFrames = kAudioRingFrames;
    const std::uint64_t sessionSeed = nowMicrosWin ();
    view->hostSessionId =
        ((static_cast<std::uint64_t> (::GetCurrentProcessId ()) << 32) ^
         sessionSeed ^
         static_cast<std::uint64_t> (::GetTickCount64 ())) |
        1ull;
    store64 (&view->hostHeartbeatUs,
             static_cast<LONG64> (sessionSeed));
    g_hostAudioMapping = mapping;
    g_hostAudioView = view;
    ::InterlockedExchange (&view->statusSequence, 0);
    ::InterlockedExchange (&view->requestSequence, 0);
    g_hostAudioState = HostAudioState {};
    g_hostAudioState.lastProducerResetEpoch = static_cast<std::uint64_t> (
        load64 (&view->producerResetEpoch));
    return true;
#else
    return false;
#endif
}

void hostAudioBridgeClose ()
{
#if defined(_WIN32)
    std::lock_guard<std::mutex> lock (g_hostAudioMutex);
    if (g_hostAudioView)
    {
        g_hostAudioView->magic = 0;
        ::UnmapViewOfFile (g_hostAudioView);
        g_hostAudioView = nullptr;
    }
    if (g_hostAudioMapping)
    {
        ::CloseHandle (g_hostAudioMapping);
        g_hostAudioMapping = nullptr;
    }
    g_hostAudioState = HostAudioState {};
#endif
}

bool hostAudioBridgeAvailable ()
{
#if defined(_WIN32)
    return validAudioMagic (g_hostAudioView);
#else
    return false;
#endif
}

bool hostAudioBridgeProducerConnected ()
{
#if defined(_WIN32)
    std::uint32_t flags = 0, rate = 0;
    std::uint64_t generation = 0, request = 0, validFrom = 0, heartbeat = 0;
    std::uint64_t underrun = 0, resetEpoch = 0;
    if (!readProducerStatus (flags, rate, generation, request, validFrom,
                             heartbeat, underrun, resetEpoch))
        return false;
    if ((flags & AudioProducerOpen) == 0) return false;
    const std::uint64_t now = nowMicrosWin ();
    return heartbeat && now >= heartbeat &&
        now - heartbeat <= kProducerStaleUs;
#else
    return false;
#endif
}

bool hostAudioBridgeMix (float* interleavedStereo,
                         std::uint32_t frames,
                         std::uint32_t sampleRate,
                         double scoreSeconds,
                         bool playing,
                         std::uint64_t seekRevision,
                         std::uint32_t blockFrames)
{
#if defined(_WIN32)
    if (!interleavedStereo || frames == 0) return false;
    // Add to MuseScore's existing mix. Clearing here would erase the score's
    // synthesizer output before this bridge gets a chance to contribute.
    AudioStorage* storage = g_hostAudioView;
    if (!validAudioMagic (storage) || sampleRate < 8000 || sampleRate > 384000 ||
        !std::isfinite (scoreSeconds) || scoreSeconds < 0.0)
        return false;
    store64 (&storage->hostHeartbeatUs,
             static_cast<LONG64> (nowMicrosWin ()));

    // `frames` may be the host's full output period while this bridge is
    // called after a partial remaining block. Prefer the explicitly supplied
    // driver period; otherwise keep the period captured by the first request.
    if (!blockFrames)
        blockFrames = g_hostAudioState.haveLast
            ? g_hostAudioState.lastBlockFrames : frames;
    const bool transportEdge = g_hostAudioState.haveLast &&
        playing != g_hostAudioState.lastPlaying;
    if (transportEdge)
    {
        if (canReuseRequestAcrossTransportEdge (
                sampleRate, scoreSeconds, seekRevision, blockFrames))
        {
            // Stop and Play are transport changes, not seek edges. Reuse the
            // silently pre-rolled ring so the first audible accompaniment
            // block is already available when MuseScore resumes.
            auto& state = g_hostAudioState;
            publishRequest (state.pendingRequestId, scoreSeconds, sampleRate,
                            blockFrames, playing);
            state.lastScoreSeconds = scoreSeconds;
            state.lastEndScoreSeconds =
                scoreSeconds + static_cast<double> (frames) / sampleRate;
            state.lastPlaying = playing;
            state.lastRequestUs = nowMicrosWin ();
        }
        else
        {
            // The position/device generation changed while stopped. Never
            // resume by splicing a stale pre-roll onto the new coordinate.
            issueHostRequest (
                sampleRate, scoreSeconds, blockFrames, playing, seekRevision);
        }
    }
    else if (requestNeedsReset (sampleRate, scoreSeconds, playing,
                                seekRevision, frames, blockFrames))
    {
        issueHostRequest (
            sampleRate, scoreSeconds, blockFrames, playing, seekRevision);
    }

    std::uint32_t flags = 0, producerRate = 0;
    std::uint64_t generation = 0, acknowledged = 0, validFrom = 0;
    std::uint64_t heartbeat = 0, producerUnderruns = 0, resetEpoch = 0;
    if (!readProducerStatus (flags, producerRate, generation, acknowledged,
                             validFrom, heartbeat, producerUnderruns, resetEpoch))
        return false;

    const std::uint64_t now = nowMicrosWin ();
    if ((flags & AudioProducerOpen) == 0 || !heartbeat ||
        now < heartbeat || now - heartbeat > kProducerStaleUs ||
        acknowledged != g_hostAudioState.pendingRequestId ||
        producerRate != sampleRate)
        return false;

    auto& state = g_hostAudioState;
    if (resetEpoch != state.lastProducerResetEpoch)
    {
        state.lastProducerResetEpoch = resetEpoch;
        // If this is the first producer status after host startup, normal
        // request detection above already created the request. Duplicating it
        // would make the producer acknowledge one id while the host waits for
        // the next. Ignore the initial zero epoch in that case.
        if (resetEpoch != 0 || state.pendingRequestId == 0)
        {
            issueHostRequest (
                sampleRate, scoreSeconds, frames, playing, seekRevision);
            return true;
        }
    }
    if (generation != state.generation)
    {
        state.generation = generation;
        state.acknowledgedRequestId = acknowledged;
        // A new producer generation starts at validFrom. Reusing the previous
        // generation's cursor would skip the beginning of the new jitter
        // buffer (or read old samples after a seek).
        state.readFrame = validFrom;
    }
    if (!playing || (flags & AudioSourceAvailable) == 0)
    {
        state.lastScoreSeconds = scoreSeconds;
        state.lastEndScoreSeconds = scoreSeconds;
        state.lastPlaying = playing;
        return true;
    }
    const bool sourceEnded = (flags & AudioSourceEnded) != 0;

    const std::uint64_t produced = static_cast<std::uint64_t> (
        load64 (&storage->producedFrame));
    if (state.readFrame < validFrom) state.readFrame = validFrom;
    const std::uint64_t available = produced > state.readFrame
        ? produced - state.readFrame : 0;
    const std::uint32_t count = static_cast<std::uint32_t> (
        std::min<std::uint64_t> (frames, available));

    const float* samples = audioSamples (storage);
    const std::uint32_t fadeFrames = std::max<std::uint32_t> (
        1, static_cast<std::uint32_t> (std::lround (sampleRate * 0.005)));
    for (std::uint32_t frame = 0; frame < count; ++frame)
    {
        const std::uint64_t ring = (state.readFrame + frame) % kAudioRingFrames;
        float gain = 1.0f;
        if (state.fadeFramesRemaining)
        {
            gain = static_cast<float> (state.fadeFramesRemaining) /
                static_cast<float> (fadeFrames);
            --state.fadeFramesRemaining;
        }
        interleavedStereo[frame * 2 + 0] += samples[ring * 2 + 0] * gain;
        interleavedStereo[frame * 2 + 1] += samples[ring * 2 + 1] * gain;
    }

    state.readFrame += count;
    store64 (&storage->consumedFrame, static_cast<LONG64> (state.readFrame));
    state.lastScoreSeconds = scoreSeconds;
    state.lastEndScoreSeconds =
        scoreSeconds + static_cast<double> (frames) / sampleRate;
    state.lastPlaying = playing;

    // End-of-source is sticky, but there may still be one or more committed
    // blocks in the ring. Consume them before reporting silence; never issue a
    // new request here because that would restart the finished source.
    if (count != frames && !sourceEnded)
    {
        ++state.underrunCount;
        ::InterlockedIncrement64 (&storage->underrunCount);
        // Re-anchor at the position where silence began. This prevents the
        // producer from filling obsolete samples and keeps a transient host
        // overload from turning into permanent audio/score drift.
        issueHostRequest (
            sampleRate,
            state.lastScoreSeconds + static_cast<double> (count) / sampleRate,
                blockFrames, playing, seekRevision);
    }
    return true;
#else
    (void) interleavedStereo;
    (void) frames;
    (void) sampleRate;
    (void) scoreSeconds;
    (void) playing;
    (void) seekRevision;
    return false;
#endif
}

std::uint64_t hostAudioBridgeUnderrunCount ()
{
#if defined(_WIN32)
    return g_hostAudioState.underrunCount;
#else
    return 0;
#endif
}

bool producerAudioBridgeOpen ()
{
#if defined(_WIN32)
    {
        std::shared_lock<std::shared_mutex> viewLock (g_producerViewMutex);
        if (g_producerAudioView && validAudioMagic (g_producerAudioView) &&
            hostHeartbeatFresh (g_producerAudioView, nowMicrosWin ()))
            return true;
    }

    std::unique_lock<std::shared_mutex> viewLock (g_producerViewMutex);
    if (g_producerAudioView)
    {
        if (validAudioMagic (g_producerAudioView) &&
            hostHeartbeatFresh (g_producerAudioView, nowMicrosWin ()))
            return true;
        // The host closed or replaced the mapping. Drop the stale view before
        // trying to attach to a restarted host. The orphaned mapping can remain
        // alive while this process still holds a view after a host crash.
            closeProducerView ();
    }
    const std::uint64_t now = nowMicrosWin ();
    if (g_producerLastOpenAttemptUs && now >= g_producerLastOpenAttemptUs &&
        now - g_producerLastOpenAttemptUs < 200000)
        return false;
    g_producerLastOpenAttemptUs = now;
    const std::wstring name = audioMappingName ();
    HANDLE mapping = ::OpenFileMappingW (
        FILE_MAP_ALL_ACCESS, FALSE, name.c_str ());
    if (!mapping) return false;
    auto* view = static_cast<AudioStorage*> (
        ::MapViewOfFile (mapping, FILE_MAP_ALL_ACCESS, 0, 0,
                         sizeof (AudioStorage)));
    if (!view || !validAudioMagic (view))
    {
        if (view) ::UnmapViewOfFile (view);
        ::CloseHandle (mapping);
        return false;
    }
    if (!hostHeartbeatFresh (view, now))
    {
        ::UnmapViewOfFile (view);
        ::CloseHandle (mapping);
        return false;
    }
    g_producerGeneration = ProducerGeneration {};
    g_producerAudioMapping = mapping;
    g_producerAudioView = view;
    publishProducerStatus (AudioProducerOpen, 0, 0, 0, 0);
    store64 (&view->producerHeartbeatUs, static_cast<LONG64> (now));
    return true;
#else
    return false;
#endif
}

void producerAudioBridgeClose ()
{
#if defined(_WIN32)
    std::unique_lock<std::shared_mutex> viewLock (g_producerViewMutex);
    closeProducerView ();
    g_producerLastOpenAttemptUs = 0;
#endif
}

bool producerAudioBridgeAvailable ()
{
#if defined(_WIN32)
    {
        std::shared_lock<std::shared_mutex> viewLock (g_producerViewMutex);
        if (!g_producerAudioView) return false;
        if (validAudioMagic (g_producerAudioView) &&
            hostHeartbeatFresh (g_producerAudioView, nowMicrosWin ()))
            return true;
    }
    std::unique_lock<std::shared_mutex> viewLock (g_producerViewMutex);
    if (g_producerAudioView && !validAudioMagic (g_producerAudioView))
        closeProducerView ();
    return g_producerAudioView &&
        hostHeartbeatFresh (g_producerAudioView, nowMicrosWin ());
#else
    return false;
#endif
}

std::uint64_t producerAudioBridgeHostSession ()
{
#if defined(_WIN32)
    std::shared_lock<std::shared_mutex> viewLock (g_producerViewMutex);
    AudioStorage* storage = g_producerAudioView;
    if (!hostHeartbeatFresh (storage, nowMicrosWin ())) return 0;
    return storage->hostSessionId;
#else
    return 0;
#endif
}

bool producerAudioBridgeReadRequest (AudioProducerRequest& request)
{
#if defined(_WIN32)
    std::shared_lock<std::shared_mutex> viewLock (g_producerViewMutex);
    AudioStorage* storage = g_producerAudioView;
    return readProducerRequestView (storage, request);
#else
    (void) request;
    return false;
#endif
}

bool producerAudioBridgeBegin (std::uint64_t requestId,
                               std::uint32_t sampleRate)
{
#if defined(_WIN32)
    std::shared_lock<std::shared_mutex> viewLock (g_producerViewMutex);
    std::lock_guard<std::mutex> lock (g_producerGenerationMutex);
    AudioStorage* storage = g_producerAudioView;
    if (!validAudioMagic (storage) || !requestId ||
        sampleRate < 8000 || sampleRate > 384000)
        return false;
    AudioProducerRequest current;
    if (!readProducerRequestView (storage, current) ||
        current.id != requestId ||
        current.sampleRate != sampleRate)
        return false;

    g_producerGeneration.active = true;
    g_producerGeneration.requestId = requestId;
    g_producerGeneration.sampleRate = sampleRate;
    g_producerGeneration.startFrame = static_cast<std::uint64_t> (
        load64 (&storage->producedFrame));
    ++g_producerGeneration.generation;
    publishProducerStatus (0, sampleRate, g_producerGeneration.generation,
                           requestId, g_producerGeneration.startFrame);
    return true;
#else
    (void) requestId;
    (void) sampleRate;
    return false;
#endif
}

std::uint32_t producerAudioBridgeWrite (const float* interleavedStereo,
                                        std::uint32_t frames,
                                        std::uint64_t requestId)
{
#if defined(_WIN32)
    std::shared_lock<std::shared_mutex> viewLock (g_producerViewMutex);
    std::lock_guard<std::mutex> lock (g_producerGenerationMutex);
    AudioStorage* storage = g_producerAudioView;
    if (!validAudioMagic (storage) || !interleavedStereo || !frames ||
        !g_producerGeneration.active ||
        g_producerGeneration.requestId != requestId)
        return 0;

    AudioProducerRequest current;
    if (!readProducerRequestView (storage, current) ||
        current.id != requestId)
        return 0;

    const std::uint64_t produced = static_cast<std::uint64_t> (
        load64 (&storage->producedFrame));
    const std::uint64_t consumed = static_cast<std::uint64_t> (
        load64 (&storage->consumedFrame));
    const std::uint64_t used = produced > consumed ? produced - consumed : 0;
    if (used >= kAudioRingFrames) return 0;

    frames = std::min<std::uint32_t> (
        frames, static_cast<std::uint32_t> (kAudioRingFrames - used));
    const std::uint32_t start =
        static_cast<std::uint32_t> (produced % kAudioRingFrames);
    const std::uint32_t first = std::min (frames, kAudioRingFrames - start);
    std::memcpy (audioSamples (storage) +
                     static_cast<size_t> (start) * kAudioChannels,
                 interleavedStereo,
                 static_cast<size_t> (first) * kAudioChannels * sizeof (float));
    if (first < frames)
        std::memcpy (audioSamples (storage), interleavedStereo +
                         static_cast<size_t> (first) * kAudioChannels,
                     static_cast<size_t> (frames - first) *
                         kAudioChannels * sizeof (float));
    ::MemoryBarrier ();
    store64 (&storage->producedFrame,
             static_cast<LONG64> (produced + frames));
    store64 (&storage->producerHeartbeatUs, static_cast<LONG64> (nowMicrosWin ()));
    return frames;
#else
    (void) interleavedStereo;
    (void) frames;
    (void) requestId;
    return 0;
#endif
}

bool producerAudioBridgeCommit (std::uint64_t requestId)
{
#if defined(_WIN32)
    std::shared_lock<std::shared_mutex> viewLock (g_producerViewMutex);
    std::lock_guard<std::mutex> lock (g_producerGenerationMutex);
    AudioStorage* storage = g_producerAudioView;
    if (!validAudioMagic (storage)) return false;
    if (!g_producerGeneration.active ||
        g_producerGeneration.requestId != requestId)
        return false;
    AudioProducerRequest current;
    if (!readProducerRequestView (storage, current) ||
        current.id != requestId)
        return false;
    publishProducerStatus (
        AudioProducerOpen | AudioSourceAvailable,
        g_producerGeneration.sampleRate,
        g_producerGeneration.generation,
        g_producerGeneration.requestId,
        g_producerGeneration.startFrame);
    store64 (&storage->producerHeartbeatUs,
             static_cast<LONG64> (nowMicrosWin ()));
    return true;
#else
    (void) requestId;
    return false;
#endif
}

std::uint64_t producerAudioBridgeBufferedFrames ()
{
#if defined(_WIN32)
    std::shared_lock<std::shared_mutex> viewLock (g_producerViewMutex);
    std::lock_guard<std::mutex> lock (g_producerGenerationMutex);
    AudioStorage* storage = g_producerAudioView;
    if (!validAudioMagic (storage)) return 0;
    const std::uint64_t produced = static_cast<std::uint64_t> (
        load64 (&storage->producedFrame));
    const std::uint64_t base = g_producerGeneration.active
        ? std::max (g_producerGeneration.startFrame,
                    static_cast<std::uint64_t> (load64 (&storage->consumedFrame)))
        : static_cast<std::uint64_t> (load64 (&storage->consumedFrame));
    return produced > base ? produced - base : 0;
#else
    return 0;
#endif
}

std::uint64_t producerAudioBridgeWrittenFrames ()
{
#if defined(_WIN32)
    std::shared_lock<std::shared_mutex> viewLock (g_producerViewMutex);
    AudioStorage* storage = g_producerAudioView;
    if (!validAudioMagic (storage)) return 0;
    return static_cast<std::uint64_t> (load64 (&storage->producedFrame));
#else
    return 0;
#endif
}

std::uint32_t producerAudioBridgeTargetFrames (std::uint32_t sampleRate,
                                                std::uint32_t blockFrames)
{
    if (sampleRate < 8000 || sampleRate > 384000) return 0;
    const std::uint64_t callbackTarget = blockFrames
        ? static_cast<std::uint64_t> (blockFrames) * 2
        : static_cast<std::uint64_t> (std::lround (
            sampleRate * kUnknownBlockTargetBufferSeconds));
    const std::uint64_t minimumTarget = static_cast<std::uint64_t> (
        std::lround (sampleRate * kMinimumTargetBufferSeconds));
    return static_cast<std::uint32_t> (
        std::max<std::uint64_t> (
            512,
            std::min<std::uint64_t> (
                std::max (callbackTarget, minimumTarget),
                kAudioRingFrames / 2)));
}

void producerAudioBridgeSetSourceAvailable (bool available, bool ended)
{
#if defined(_WIN32)
    std::shared_lock<std::shared_mutex> viewLock (g_producerViewMutex);
    std::lock_guard<std::mutex> lock (g_producerGenerationMutex);
    if (!validAudioMagic (g_producerAudioView)) return;
    std::uint32_t flags = AudioProducerOpen;
    if (available) flags |= AudioSourceAvailable;
    if (ended) flags |= AudioSourceEnded;
    publishProducerStatus (
        flags, g_producerGeneration.sampleRate,
        g_producerGeneration.generation,
        g_producerGeneration.requestId,
        g_producerGeneration.startFrame);
    store64 (&g_producerAudioView->producerHeartbeatUs,
             static_cast<LONG64> (nowMicrosWin ()));
#else
    (void) available;
    (void) ended;
#endif
}

void producerAudioBridgeRequestReset ()
{
#if defined(_WIN32)
    std::shared_lock<std::shared_mutex> viewLock (g_producerViewMutex);
    std::lock_guard<std::mutex> lock (g_producerGenerationMutex);
    if (!validAudioMagic (g_producerAudioView)) return;
    g_producerGeneration.active = false;
    g_producerGeneration.requestId = 0;
    ::InterlockedIncrement64 (&g_producerAudioView->producerResetEpoch);
    store64 (&g_producerAudioView->producerHeartbeatUs,
             static_cast<LONG64> (nowMicrosWin ()));
#endif
}

void producerAudioBridgeHeartbeat ()
{
#if defined(_WIN32)
    std::shared_lock<std::shared_mutex> viewLock (g_producerViewMutex);
    if (!validAudioMagic (g_producerAudioView)) return;
    store64 (&g_producerAudioView->producerHeartbeatUs,
             static_cast<LONG64> (nowMicrosWin ()));
#endif
}

} // namespace ms3
} // namespace ap
