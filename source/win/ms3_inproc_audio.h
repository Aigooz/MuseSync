//==============================================================================
// ms3_inproc_audio.h — PCM handoff into a patched MuseScore 3 audio callback
//
// Stock MuseScore 3 owns its WASAPI/PortAudio stream but exposes no callback
// to plugins. A maintained MuseScore 3.6.2 fork can call hostAudioBridgeMix()
// from Seq::process(), which is the exact place a VST3 host would call the
// plugin's process() method.
//
// The companion remains responsible for decoding and pitch processing. It
// writes stereo float PCM into a bounded lock-free shared-memory ring. The
// patched host consumes that ring on its own audio thread and mixes it into the
// existing MuseScore buffer. No second output device is opened in this mode,
// so score and accompaniment share one device clock and one Stop/seek path.
//==============================================================================
#pragma once

#include <cstdint>

namespace ap {
namespace ms3 {

struct AudioProducerRequest
{
    std::uint64_t id = 0;
    std::uint64_t observedAtUs = 0;
    double scoreSeconds = 0.0;
    std::uint32_t sampleRate = 0;
    /// Host audio callback size. The producer uses this to size its jitter
    /// target instead of assuming a fixed period.
    std::uint32_t blockFrames = 0;
    bool playing = false;
};

/// Host side. Open once while Seq initializes. The mapping is fixed size and
/// remains mapped for the lifetime of the host.
bool hostAudioBridgeOpen ();
void hostAudioBridgeClose ();
bool hostAudioBridgeAvailable ();
bool hostAudioBridgeProducerConnected ();

/// Called from Seq::process(). `scoreSeconds` is the score coordinate at the
/// first frame of this block (not count-in elapsed time). The function adds
/// stereo PCM to MuseScore's interleaved float buffer and never allocates,
/// logs, waits, or calls into the companion process.
/// `frames` is the number of samples produced by this call.
/// `blockFrames` is the host's full device period, so a partial slice does not
/// look like a callback-size change. Zero means `frames` is the full period.
bool hostAudioBridgeMix (float* interleavedStereo,
                         std::uint32_t frames,
                         std::uint32_t sampleRate,
                         double scoreSeconds,
                         bool playing,
                         std::uint64_t seekRevision,
                         std::uint32_t blockFrames = 0);

std::uint64_t hostAudioBridgeUnderrunCount ();

/// Producer side (the companion process). Open may fail until a patched host
/// has created the mapping, so callers should retry without blocking audio.
bool producerAudioBridgeOpen ();
void producerAudioBridgeClose ();
bool producerAudioBridgeAvailable ();
/// Non-zero only while the current mapped host session has a fresh heartbeat.
std::uint64_t producerAudioBridgeHostSession ();

/// Latest-target request. A new request id means "discard the old ring and
/// begin a new generation at scoreSeconds". Re-reading the same id is harmless.
bool producerAudioBridgeReadRequest (AudioProducerRequest& request);

/// Reset the producer to a new request/generation and report whether that
/// request is still current. Call Commit only after the initial jitter buffer
/// has been supplied. Host output remains silent between Begin and Commit.
bool producerAudioBridgeBegin (std::uint64_t requestId,
                               std::uint32_t sampleRate);
std::uint32_t producerAudioBridgeWrite (const float* interleavedStereo,
                                        std::uint32_t frames,
                                        std::uint64_t requestId);
bool producerAudioBridgeCommit (std::uint64_t requestId);

/// Buffered frames include the current pre-commit fill or, after Commit, the
/// frames not yet consumed by the host. It is a diagnostic/refill target, not
/// a realtime synchronization primitive.
std::uint64_t producerAudioBridgeBufferedFrames ();
/// Number of successfully published PCM frames in the current process. This
/// includes the initial jitter-buffer prime, so the pump can prove that a
/// request was acknowledged without reaching into private atomics.
std::uint64_t producerAudioBridgeWrittenFrames ();
/// At least two host callback periods and 50 ms, kept below half of the ring.
/// A zero block size uses the same 50 ms floor.
std::uint32_t producerAudioBridgeTargetFrames (
    std::uint32_t sampleRate, std::uint32_t blockFrames = 0);

/// Tell the host whether a decoded source currently exists. Disabled sources
/// produce silence immediately; a later load can reuse the pending request.
void producerAudioBridgeSetSourceAvailable (bool available, bool ended = false);
/// Ask the host to begin a new request generation at its next transport block.
/// Used when a file, offset or pitch source changes during playback.
void producerAudioBridgeRequestReset ();
void producerAudioBridgeHeartbeat ();

} // namespace ms3
} // namespace ap
