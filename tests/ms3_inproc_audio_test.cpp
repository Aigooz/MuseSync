// Offline tests for the shared-memory PCM ring used by the patched MuseScore
// 3.6.2 host. No audio device, window or MuseScore process is opened.
#include "win/ms3_inproc_audio.h"

#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

namespace {

bool check (bool condition, const char* message)
{
    if (!condition) std::printf ("FAIL: %s\n", message);
    return condition;
}

std::vector<float> stereoBuffer (unsigned frames, float base)
{
    return std::vector<float> (static_cast<size_t> (frames) * 2, base);
}

} // namespace

int main ()
{
    const std::wstring mapping =
        L"Local\\MuseSync.MS3.AudioTest." +
        std::to_wstring (::GetCurrentProcessId ()) + L"." +
        std::to_wstring (::GetTickCount64 ());
    ::SetEnvironmentVariableW (L"MUSESYNC_MS3_AUDIO_BRIDGE_NAME",
                               mapping.c_str ());

    bool ok = true;
    ok &= check (ap::ms3::hostAudioBridgeOpen (), "host creates audio mapping");
    ok &= check (ap::ms3::hostAudioBridgeAvailable (), "audio mapping is valid");

    constexpr std::uint32_t rate = 8000;
    constexpr std::uint32_t frames = 256;
    auto mixer = stereoBuffer (frames, 0.25f);

    // A missing producer must not erase MuseScore's current synthesizer mix.
    ok &= check (!ap::ms3::hostAudioBridgeMix (
                     mixer.data (), frames, rate, 12.0, true, 4),
                 "host stays silent before a producer attaches");
    ok &= check (mixer.front () == 0.25f && mixer.back () == 0.25f,
                 "bridge adds to rather than clears MuseScore output");

    ok &= check (ap::ms3::producerAudioBridgeOpen (),
                 "companion opens the audio mapping");
    ap::ms3::AudioProducerRequest request;
    ok &= check (ap::ms3::producerAudioBridgeReadRequest (request),
                 "companion reads the host request");
    ok &= check (request.id != 0, "request has an id");
    ok &= check (request.sampleRate == rate, "request carries host sample rate");
    ok &= check (request.blockFrames == frames,
                 "request carries the host callback size");
    ok &= check (std::fabs (request.scoreSeconds - 12.0) < 1e-9,
                 "request carries score coordinate");
    ok &= check (request.playing, "request carries transport state");

    std::vector<float> source (static_cast<size_t> (frames) * 2);
    for (std::uint32_t i = 0; i < frames; ++i)
    {
        source[i * 2 + 0] = 0.5f;
        source[i * 2 + 1] = 0.25f;
    }
    ok &= check (ap::ms3::producerAudioBridgeBegin (request.id, rate),
                 "producer starts a request generation");
    ok &= check (ap::ms3::producerAudioBridgeWrite (
                     source.data (), frames, request.id) == frames,
                 "producer fills the shared ring");
    ok &= check (ap::ms3::producerAudioBridgeCommit (request.id),
                 "producer acknowledges the primed buffer");

    mixer = stereoBuffer (frames, 0.25f);
    ok &= check (ap::ms3::hostAudioBridgeMix (
                     mixer.data (), frames, rate, 12.0, true, 4),
                 "host consumes the primed ring");
    // The resynchronization ramp is five milliseconds. At 8 kHz, a 256-frame
    // block is longer than the ramp, so the first frame is already audible.
    // The production stream ramps in over its first five milliseconds.
    ok &= check (mixer[38 * 2] > 0.25f && mixer[38 * 2] < 0.75f,
                 "request generation starts with a bounded fade");
    ok &= check (mixer[(frames - 1) * 2] > 0.72f &&
                 mixer[(frames - 1) * 2] < 0.77f,
                 "left channel is mixed at full gain after fade-in");
    ok &= check (mixer[(frames - 1) * 2 + 1] > 0.49f &&
                 mixer[(frames - 1) * 2 + 1] < 0.51f,
                 "right channel is mixed independently");

    // End-of-source is sticky, but PCM already committed to the ring still
    // belongs to the source and must be drained once before going silent.
    ap::ms3::producerAudioBridgeRequestReset ();
    mixer = stereoBuffer (frames, 0.0f);
    ok &= check (ap::ms3::hostAudioBridgeMix (
                     mixer.data (), frames, rate,
                     12.0 + static_cast<double> (frames) / rate, true, 4),
                 "tail test creates a fresh host generation");
    ap::ms3::AudioProducerRequest tailRequest;
    ok &= check (ap::ms3::producerAudioBridgeReadRequest (tailRequest),
                 "tail test reads its request");
    ok &= check (ap::ms3::producerAudioBridgeBegin (tailRequest.id, rate),
                 "producer starts a tail generation");
    ok &= check (ap::ms3::producerAudioBridgeWrite (
                     source.data (), frames, tailRequest.id) == frames,
                 "producer commits PCM before end-of-source status");
    ok &= check (ap::ms3::producerAudioBridgeCommit (tailRequest.id),
                 "tail generation acknowledges its ring");
    ap::ms3::producerAudioBridgeSetSourceAvailable (true, true);
    mixer = stereoBuffer (frames, 0.0f);
    ok &= check (ap::ms3::hostAudioBridgeMix (
                     mixer.data (), frames, rate,
                     12.0 + static_cast<double> (frames) / rate, true, 4),
                 "ended source still mixes committed tail PCM");
    ok &= check (std::any_of (mixer.begin (), mixer.end (),
                              [] (float value) {
                                  return std::fabs (value) > 0.01f;
                              }),
                 "ended source plays its final buffered block");
    mixer = stereoBuffer (frames, 0.0f);
    ok &= check (ap::ms3::hostAudioBridgeMix (
                     mixer.data (), frames, rate,
                     12.0 + 2.0 * static_cast<double> (frames) / rate,
                     true, 4),
                 "ended source reports silence after the tail");
    ok &= check (std::all_of (mixer.begin (), mixer.end (),
                              [] (float value) { return value == 0.0f; }),
                 "ended source never restarts after the tail");

    const std::uint32_t callbackTarget =
        ap::ms3::producerAudioBridgeTargetFrames (48000, 512);
    ok &= check (callbackTarget >= 2400 && callbackTarget <= 32768,
                 "jitter target follows the host callback size");
    ok &= check (ap::ms3::producerAudioBridgeTargetFrames (48000, 0) >= 2400,
                 "unknown callback size keeps the 50 ms safety floor");
    ok &= check (ap::ms3::producerAudioBridgeTargetFrames (48000, 8192) <=
                     16384,
                 "jitter target stays below half the ring");

    // A stopped host must never consume or replay buffered PCM.
    mixer = stereoBuffer (frames, 0.125f);
    ap::ms3::hostAudioBridgeMix (
        mixer.data (), frames, rate, 12.0, false, 4);
    ok &= check (std::all_of (mixer.begin (), mixer.end (),
                              [] (float value) { return value == 0.125f; }),
                 "paused host adds no stale accompaniment");
    ap::ms3::AudioProducerRequest paused;
    ok &= check (ap::ms3::producerAudioBridgeReadRequest (paused) &&
                 !paused.playing, "stop publishes a paused request");

    // Pause -> Play is a transport edge. The host reuses the silently pre-rolled
    // generation instead of replaying the consumed pre-pause buffer.
    mixer = stereoBuffer (frames, 0.125f);
    ap::ms3::hostAudioBridgeMix (
        mixer.data (), frames, rate, 12.0, true, 4);
    ok &= check (std::all_of (mixer.begin (), mixer.end (),
                              [] (float value) { return value == 0.125f; }),
                 "resume waits for a fresh producer generation");
    ap::ms3::AudioProducerRequest resumed;
    ok &= check (ap::ms3::producerAudioBridgeReadRequest (resumed),
                 "resume reaches the producer");
    ok &= check (resumed.id == paused.id,
                 "resume reuses the paused pre-roll generation");
    for (float& value : source) value *= 0.5f;
    ok &= check (ap::ms3::producerAudioBridgeBegin (resumed.id, rate),
                 "producer begins the resumed generation");
    ok &= check (ap::ms3::producerAudioBridgeWrite (
                     source.data (), frames, resumed.id) == frames,
                 "producer fills resume audio");
    ok &= check (ap::ms3::producerAudioBridgeCommit (resumed.id),
                 "producer commits resume audio");
    mixer = stereoBuffer (frames, 0.0f);
    ok &= check (ap::ms3::hostAudioBridgeMix (
                     mixer.data (), frames, rate, 12.0, true, 4),
                 "host consumes the resumed generation");
    ok &= check (mixer[(frames - 1) * 2] > 0.24f &&
                 mixer[(frames - 1) * 2] < 0.27f,
                 "resume data is neither stale nor replayed twice");

    // Changing a file or its processing source during playback must not splice
    // new samples onto the old ring. The explicit reset epoch makes the host
    // request a clean generation at the current score coordinate.
    ap::ms3::producerAudioBridgeRequestReset ();
    mixer = stereoBuffer (frames, 0.0f);
    ok &= check (ap::ms3::hostAudioBridgeMix (
                     mixer.data (), frames, rate,
                     12.0 + static_cast<double> (frames) / rate, true, 4),
                 "source reset is observed by the host");
    ap::ms3::AudioProducerRequest replacement;
    ok &= check (ap::ms3::producerAudioBridgeReadRequest (replacement),
                 "source reset produces a replacement request");
    ok &= check (replacement.id != resumed.id,
                 "source reset invalidates the old ring");

    // A callback-period change that alters the producer's actual jitter target
    // starts a new generation. A smaller change that retains the same target
    // must not turn ordinary playback into repeated seeks.
    ap::ms3::producerAudioBridgeRequestReset ();
    mixer = stereoBuffer (256, 0.0f);
    ap::ms3::hostAudioBridgeMix (
        mixer.data (), 256, rate, 20.0, true, 12);
    ap::ms3::AudioProducerRequest blockRequest;
    ok &= check (ap::ms3::producerAudioBridgeReadRequest (blockRequest),
                 "callback sizing test reads its initial request");
    mixer = stereoBuffer (200, 0.0f);
    ap::ms3::hostAudioBridgeMix (
        mixer.data (), 200, rate, 20.0 + 256.0 / rate, true, 12, 256);
    ap::ms3::AudioProducerRequest unchangedBlock;
    ok &= check (ap::ms3::producerAudioBridgeReadRequest (unchangedBlock) &&
                 unchangedBlock.id == blockRequest.id,
                 "callback changes with the same target keep one generation");
    mixer = stereoBuffer (512, 0.0f);
    ap::ms3::hostAudioBridgeMix (
        mixer.data (), 512, rate, 20.0 + 456.0 / rate, true, 12, 512);
    ap::ms3::AudioProducerRequest changedBlock;
    ok &= check (ap::ms3::producerAudioBridgeReadRequest (changedBlock) &&
                 changedBlock.id != blockRequest.id &&
                 changedBlock.blockFrames == 512,
                 "a changed jitter target publishes the new callback size");

    ap::ms3::producerAudioBridgeClose ();
    ap::ms3::hostAudioBridgeClose ();
    ::SetEnvironmentVariableW (L"MUSESYNC_MS3_AUDIO_BRIDGE_NAME", nullptr);

    std::printf ("ms3_inproc_audio_test: %s\n", ok ? "PASS" : "FAIL");
    return ok ? 0 : 1;
}
