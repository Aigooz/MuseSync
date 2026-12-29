//==============================================================================
// ms3_standalone_stubs.cpp - no process-internal path in the shipped player
//
// MuseScore 3.6.2 itself cannot host VST3, and MuseSync's supported 3.6.2
// product path is the standalone companion plus the QML metadata bridge.
// Keep the process-internal transport/audio ABI as a source and test artifact,
// but do not link its discovery, transport or PCM producer into the release
// executable. This prevents the companion from trying a second audio graph at
// startup and makes the behavior deterministic for stock 3.6.2.
//==============================================================================
#include "ms3_inproc_audio.h"
#include "ms3_inproc_audio_producer.h"
#include "ms3_inproc_bridge.h"

namespace ap {
namespace ms3 {

// Transport ABI is intentionally absent from the standalone product.
std::uint64_t bridgeNowMicros () { return 0; }
bool hostBridgeOpen () { return false; }
void hostBridgeClose () {}
bool hostBridgeAvailable () { return false; }
void hostBridgePublish (const BridgeTransport&) {}
bool hostBridgeConsumeSeek (BridgeSeekRequest&) { return false; }
bool clientBridgeOpen () { return false; }
void clientBridgeClose () {}
bool clientBridgeAvailable () { return false; }
bool clientBridgeRead (BridgeTransport&, std::uint32_t) { return false; }
void clientBridgeNoteRead () {}
std::uint64_t clientBridgeRequestSeek (double, bool) { return 0; }

// Audio producer ABI is also absent. The player owns its WASAPI endpoint.
bool hostAudioBridgeOpen () { return false; }
void hostAudioBridgeClose () {}
bool hostAudioBridgeAvailable () { return false; }
bool hostAudioBridgeProducerConnected () { return false; }
bool hostAudioBridgeMix (float*, std::uint32_t, std::uint32_t, double,
                         bool, std::uint64_t, std::uint32_t)
{
    return false;
}
std::uint64_t hostAudioBridgeUnderrunCount () { return 0; }
bool producerAudioBridgeOpen () { return false; }
void producerAudioBridgeClose () {}
bool producerAudioBridgeAvailable () { return false; }
std::uint64_t producerAudioBridgeHostSession () { return 0; }
bool producerAudioBridgeReadRequest (AudioProducerRequest&) { return false; }
bool producerAudioBridgeBegin (std::uint64_t, std::uint32_t) { return false; }
std::uint32_t producerAudioBridgeWrite (const float*, std::uint32_t,
                                        std::uint64_t) { return 0; }
bool producerAudioBridgeCommit (std::uint64_t) { return false; }
std::uint64_t producerAudioBridgeBufferedFrames () { return 0; }
std::uint64_t producerAudioBridgeWrittenFrames () { return 0; }
std::uint32_t producerAudioBridgeTargetFrames (std::uint32_t, std::uint32_t)
{
    return 0;
}
void producerAudioBridgeSetSourceAvailable (bool, bool) {}
void producerAudioBridgeRequestReset () {}
void producerAudioBridgeHeartbeat () {}

AudioProducer::AudioProducer () = default;
AudioProducer::~AudioProducer () = default;
bool AudioProducer::start (ProducerPlayer*) { return false; }
void AudioProducer::stop () {}
void AudioProducer::sourceChanged () {}
bool AudioProducer::mapped () const { return false; }
bool AudioProducer::running () const { return false; }
std::uint64_t AudioProducer::writtenFrames () const { return 0; }
std::uint64_t AudioProducer::underflows () const { return 0; }
std::uint64_t AudioProducer::requests () const { return 0; }
void AudioProducer::run () {}
bool AudioProducer::waitForWork (std::uint32_t) { return false; }
bool AudioProducer::processRequest (const AudioProducerRequest&,
                                    std::uint64_t&, bool&) { return false; }
bool AudioProducer::fill (const AudioProducerRequest&, std::uint64_t,
                          std::uint32_t) { return false; }
std::uint32_t AudioProducer::renderStereo (float*, std::uint32_t, double)
{
    return 0;
}
void AudioProducer::wake () {}

} // namespace ms3
} // namespace ap
