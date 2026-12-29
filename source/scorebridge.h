#pragma once

#include "gui.h"

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace ap {

struct ScoreSyncSnapshot
{
    uint64_t timestampMs = 0;
    float bpm = 120.0f;
    int beats = 4;
    int denominator = 4;
    std::vector<TimeSigChange> timeSigChanges;
    std::vector<MeasureOverride> measures;
    std::vector<TempoChange> tempos;
    std::string session;
    /// Immutable views of the three vectors above. The MuseScore 3 backend
    /// publishes these to the UI instead of copying a large tempo/meter map
    /// every second while the bridge file itself has not changed.
    std::shared_ptr<const std::vector<TimeSigChange>> sharedTimeSigChanges;
    std::shared_ptr<const std::vector<MeasureOverride>> sharedMeasures;
    std::shared_ptr<const std::vector<TempoChange>> sharedTempos;
};

struct ScoreCommandAck
{
    std::string id;
    std::string status;
    /// The tick MuseScore actually selected. Selection snaps to the nearest
    /// playable element, so this can differ from the player's requested time.
    /// Negative means an older bridge without the extended acknowledgement.
    int64_t selectedTick = -1;
    /// MuseScore's ticks-per-quarter value used to interpret selectedTick.
    int division = 0;
};

bool parseScoreSyncSnapshot (const std::string& text, uint64_t nowMs,
                             ScoreSyncSnapshot& snapshot);
bool parseScoreSelection (const std::string& text, const std::string& session,
                         uint64_t nowMs, double& seconds);
bool parseScoreCommandAck (const std::string& text, ScoreCommandAck& ack);

#if defined(_WIN32)
uint64_t scoreBridgeNowMs ();
bool readScoreSyncSnapshot (uint64_t nowMs, ScoreSyncSnapshot& snapshot,
                            std::string& rawSnapshot);
/// Lightweight bridge view for the normal polling path.
///
/// The decoded score map is immutable until the snapshot file changes. This
/// view borrows that cached map, the semantic body, and the raw wire payload
/// without copying any of them. `rawSnapshot` is empty when the remaining data
/// is only needed for change detection (the player). Callers that display a
/// diagnostic payload can request it explicitly.
bool readScoreSyncSnapshotView (uint64_t nowMs, ScoreSyncSnapshot& snapshot,
                                const std::string** semanticRevision = nullptr,
                                std::string* rawSnapshot = nullptr);
/// Asks the companion plugin to move the score playhead.
///
/// `hostPlaying` tells the bridge whether the host transport is running, which
/// it cannot otherwise determine: MuseScore 3's `play` action is a toggle, so
/// stopping first is only correct when the host was actually playing.
bool requestScoreSeek (double scoreSeconds, uint64_t nowMs, bool hostPlaying,
                       std::string* commandId = nullptr);
/// Same command, but uses an already validated live session. This avoids
/// re-reading and decoding the complete score snapshot for every seek.
bool requestScoreSeek (double scoreSeconds, uint64_t nowMs, bool hostPlaying,
                       const std::string& session,
                       std::string* commandId = nullptr);
/// Notifies the QML side that the player's independent UIA observer has seen
/// the host transport stop for this command. MuseScore's stop action is
/// asynchronous; this replaces the bridge's unconditional 600 ms delay with
/// an observed edge while keeping the timer as a compatibility fallback.
bool signalScoreStopped (const std::string& commandId);
/// Publishes an unrelated, real host Stop with a fresh transport generation.
///
/// The QML bridge compares this generation before restoring playback after an
/// asynchronous seek. A user pressing Stop while that seek is settling must
/// therefore supersede the seek's resume authorization instead of letting the
/// bridge toggle playback on again.
bool signalScoreTransportStop (uint64_t nowMs,
                               std::string* generation = nullptr);
/// Publishes a short-lived capability lease beside the bridge files. The QML
/// bridge uses it to stop legacy command/selection polling when the native
/// transport and audio bridge are active, then restores the fallback path when
/// the lease expires.
bool publishScoreBridgeCapability (bool nativeTransport, uint64_t nowMs);
/// Returns a QML selection acknowledgement. `commandId` is the id that was
/// written by requestScoreSeek; only an exact match is accepted.
bool readScoreCommandAck (const std::string& commandId, ScoreCommandAck& ack);
bool readScoreSelection (const std::string& session, uint64_t nowMs, double& seconds);
#endif

} // namespace ap
