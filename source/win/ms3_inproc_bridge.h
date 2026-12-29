//==============================================================================
// ms3_inproc_bridge.h — low-latency MuseScore 3 transport handoff
//
// Stock MuseScore 3.6.2 exposes neither transport nor playback position to
// QML plugins. This file defines the narrow, versioned ABI used by a patched
// MuseScore 3 host and the MuseSync companion. The regular (unmodified) host
// never opens the mapping, so the companion automatically falls back to the
// existing UI Automation and INI bridge.
//
// This is deliberately not a private-symbol hook. The host writes two bounded
// shared-memory records from Seq; the companion reads them without calling
// into the host. No QObject, Score, QString, allocation or logging is involved
// on the realtime audio thread.
//==============================================================================
#pragma once

#include <cstdint>

namespace ap {
namespace ms3 {

struct BridgeTransport
{
    bool valid = false;
    bool playing = false;
    bool countIn = false;
    std::uint32_t sampleRate = 0;
    std::int64_t scoreTick = 0;
    double scoreSeconds = 0.0;
    double ageSeconds = 0.0;
    std::uint64_t observedAtUs = 0;
    std::uint64_t seekRevision = 0;
};

struct BridgeSeekRequest
{
    std::uint64_t id = 0;
    std::uint64_t observedAtUs = 0;
    double scoreSeconds = 0.0;
    bool play = false;
};

/// Monotonic system clock used in the shared record. QueryPerformanceCounter is
/// system-wide on Windows, so producer and consumer timestamps are comparable.
std::uint64_t bridgeNowMicros ();

/// Host side. Open once during Sequencer initialization. Publishing is safe on
/// the realtime thread after the mapping is open.
bool hostBridgeOpen ();
void hostBridgeClose ();
bool hostBridgeAvailable ();
void hostBridgePublish (const BridgeTransport& transport);

/// Returns true at most once for each request. The request is applied by the
/// host's existing realtime SEEK handling, never by calling GUI objects here.
bool hostBridgeConsumeSeek (BridgeSeekRequest& request);

/// Companion side. It retries discovery at a bounded rate when no patched host
/// is running. Reads are lock-free and return false while a host write is in
/// progress or when the record is older than `maxAgeMs`.
bool clientBridgeOpen ();
void clientBridgeClose ();
bool clientBridgeAvailable ();
bool clientBridgeRead (BridgeTransport& transport,
                       std::uint32_t maxAgeMs = 750);
void clientBridgeNoteRead ();

/// Latest-target command slot. Calling this repeatedly replaces the pending
/// target instead of queueing obsolete score jumps.
std::uint64_t clientBridgeRequestSeek (double scoreSeconds, bool play);

} // namespace ms3
} // namespace ap
