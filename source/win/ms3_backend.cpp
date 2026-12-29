//==============================================================================
// ms3_backend.cpp — the MuseSync player's audio/score backend for MuseScore 3
//
// The VST3 build gets its audio graph, score metadata and playhead from the
// host. MuseScore 3 provides none of those to plugins (no VST at all, no audio
// API, no position), so this backend supplies all three itself:
//
//   * audio      — the same ap::Player + Media Foundation decode + Vorbis
//                  fallback the VST3 build uses;
//   * score data — the MuseSync MS3 bridge plugin's INI, decoded with the
//                  shared scorebridge.cpp readers;
//   * playhead   — MuseScore 3's status readout via UI Automation
//                  (see ms3_playhead.h), with bounded drift correction.
//
// Implementing the existing ap::PlugView::Backend interface means the whole
// Windows UI in gui_win.cpp is reused unchanged.
//==============================================================================
#include "ms3_backend.h"
#include "ms3_backstep_filter.h"
#include "ms3_bar_cache.h"
#include "ms3_host_clock.h"
#include "ms3_inproc_audio_producer.h"
#include "ms3_inproc_bridge.h"
#include "ms3_seek_channel.h"
#include "ms3_transport.h"

#include "audiofile.h"
#include "crashguard.h"
#include "scorebridge.h"
#include "tempo.h"
#include "video_audio.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <chrono>
#include <condition_variable>
#include <exception>
#include <functional>
#include <limits>
#include <mutex>
#include <string>
#include <thread>

namespace ap {
namespace {

/// If no real transport is exposed, prefer a bounded stop over letting stale
/// position evidence play for seven seconds. Long held notes in this fallback
/// may pause; the actual checked button state is the preferred path.
constexpr uint64_t kInferredTransportHoldMs = 700;
/// Commands to MuseScore's QML side are rate-limited because each one uses the
/// host's Stop -> move -> Play sequence. This is unrelated to audio-following
/// seeks, which always consume the newest authoritative score position.
constexpr uint64_t kHostCommandCooldownMs = 80;
/// A host-side seek normally needs ~600 ms to finish its asynchronous stop.
/// Keep the command's old-UIA guard for an initial wait and then a second
/// bounded window for a delayed exact acknowledgement. Releasing at the first
/// deadline allowed an old status-bar coordinate to rewind and restart audio
/// before a still-valid bridge reply arrived.
constexpr uint64_t kHostCommandTimeoutMs = 1500;
constexpr uint64_t kHostCommandLateAckWaitMs = kHostCommandTimeoutMs;
/// After a successful stop/select/resume command, UIA can report the old Off
/// state once more. Ignore that edge for a few polls, but not long enough to
/// hide a genuine user Stop.
constexpr uint64_t kHostResumeEdgeGraceMs = 320;
/// FileIO rewrites the selection file by truncating it first. A reader that
/// lands inside that tiny window sees a valid, fresh file with no value. Keep
/// the last confirmed selection through that window instead of dropping the
/// stopped anchor and letting an old start position become audible again.
constexpr uint64_t kSelectionReadGraceMs = 1400;
/// The score snapshot and selection are written by the QML bridge through
/// FileIO. Read them on a dedicated worker so a busy disk, antivirus scan or
/// large orchestral tempo map never stalls the GUI/WASAPI owner thread. The UI
/// continues to receive a fresh playhead/UIA sample on every frame.
constexpr uint64_t kBridgeWorkerPollMs = 250;

} // namespace

struct Ms3Backend::Impl
{
    // ---- audio ------------------------------------------------------------
    Player player;
    std::shared_ptr<VideoAudioStream> videoAudio;
    std::shared_ptr<TempoAnalyzer> analyzer = std::make_shared<TempoAnalyzer> ();
    std::string filePath;
    std::string loadError;
    bool loaded = false;
    std::unique_ptr<ms3::AudioProducer> hostAudioProducer;
    std::unique_ptr<ProducerPlayerAdapter> hostProducerPlayer;

    // ---- score grid -------------------------------------------------------
    // Match the MuseScore 4 backend: zero means automatic tempo. A live score
    // snapshot supplies the actual score BPM while the bridge is connected.
    float bpm = 0.0f;
    int beatsPerBar = 4;
    int denominator = 4;
    bool followScore = true;
    std::vector<TimeSigChange> timeSigChanges;
    std::vector<MeasureOverride> measures;
    std::vector<TempoChange> tempos;
    std::string scorePath;
    bool liveScore = false;
    float liveBpm = 120.0f;
    int liveBeats = 4;
    int liveDenominator = 4;
    std::shared_ptr<const std::vector<TimeSigChange>> liveChangesView;
    std::shared_ptr<const std::vector<MeasureOverride>> liveMeasuresView;
    std::shared_ptr<const std::vector<TempoChange>> liveTemposView;
    uint64_t liveStampMs = 0;
    std::string liveSession;
    uint64_t liveMetadataRevision = 0;
    std::mutex liveSessionMutex;
    bool observationConnected = false;
    uint64_t observationStampMs = 0;
    bool selectionObservationChanged = false;
    /// A folder poll with neither a fresh snapshot nor a fresh selection can
    /// leave the large semantic payload untouched while the QML heartbeat is
    /// still live. Keep the last coherent metadata and only expire after the
    /// same 15-second freshness window the bridge parser uses.
    uint64_t lastCoherentBridgeMs = 0;

    struct BridgePublication
    {
        bool valid = false;
        bool snapshot = false;
        ScoreSyncSnapshot score;
        uint64_t metadataRevision = 0;
        bool selection = false;
        double selectionSec = 0.0;
        uint64_t stampMs = 0;
    };

    std::mutex bridgeMailboxMutex;
    std::shared_ptr<const BridgePublication> bridgeMailbox;
    std::atomic<bool> bridgeStop {false};
    std::thread bridgeThread;
    std::mutex bridgeWaitMutex;
    std::condition_variable bridgeWaitCv;

    void pollBridge ()
    {
        const uint64_t now = scoreBridgeNowMs ();
        auto publication = std::make_shared<BridgePublication> ();
        publication->stampMs = now;

        ScoreSyncSnapshot snapshot;
        const std::string* semantic = nullptr;
        if (readScoreSyncSnapshotView (now, snapshot, &semantic))
        {
            publication->valid = true;
            publication->snapshot = true;
            std::hash<std::string> hash;
            publication->metadataRevision =
                semantic && !semantic->empty ()
                    ? static_cast<uint64_t> (hash (*semantic))
                    : now;
            publication->score = std::move (snapshot);
        }

        // A newly decoded snapshot carries the session needed by the selection
        // file. Prefer it over the previously applied session so a first poll
        // after a project switch can publish both pieces atomically. Falling
        // back to the applied session preserves heartbeat-only polls.
        std::string session = publication->snapshot
            ? publication->score.session : std::string {};
        if (session.empty ())
        {
            std::lock_guard<std::mutex> lock (liveSessionMutex);
            session = liveSession;
        }
        double selected = 0.0;
        if (readScoreSelection (session, now, selected))
        {
            publication->valid = true;
            publication->selection = true;
            publication->selectionSec = selected;
        }

        std::lock_guard<std::mutex> lock (bridgeMailboxMutex);
        bridgeMailbox = std::move (publication);
    }

    // ---- view state -------------------------------------------------------
    double viewStart = 0.0;
    double viewSpan = 0.0;
    /// The bridge's stopped-position channel is separate from the status-bar
    /// playhead. It must be consumed here, not only by the video path: a score
    /// click made while playback is stopped is how the companion knows where
    /// to start the accompaniment.
    bool selectionValid = false;
    double selectionSec = 0.0;
    double selectionTimelineSeconds = 0.0;
    bool selectionTimelineKnown = false;
    uint64_t selectionMissingSinceMs = 0;
    /// Last position that was actually shown while the host was stopped. A
    /// temporary missing status readout must not turn that stable position into
    /// zero and let an old pre-play selection restart the accompaniment.
    double stoppedScoreSec = 0.0;
    bool stoppedScoreValid = false;
    int theme = 1;

    // ---- pitch ------------------------------------------------------------
    int semitones = 0;
    int cents = 0;
    bool pitchPending = false;
    bool pitchStop = false;
    std::atomic<bool> pitchBusy {false};
    std::atomic<uint64_t> pitchGeneration {0};
    std::atomic<float> pitchProgress {0.0f};
    mutable std::mutex pitchMutex;
    std::condition_variable pitchCv;
    std::string pitchError;
    int pitchRequestedSemitones = 0;
    int pitchRequestedCents = 0;
    int pitchAppliedSemitones = 0;
    int pitchAppliedCents = 0;
    std::thread pitchThread;
    std::shared_ptr<const AudioData> pitchSource;

    // ---- host timeline ----------------------------------------------------
    Ms3AsyncPlayhead playhead;
    mutable HostTimeline timeline;
    mutable uint64_t hostFrameSequence = 0;
    mutable uint64_t timelineFrameSequence = 0;
    mutable uint64_t timelineStampMs = 0;
    mutable bool timelineCached = false;
    mutable bool hostFrameOpen = false;
    double lastHostSeconds = 0.0;
    bool haveHostSeconds = false;
    /// Position reported by UIA on the first stopped observation. MuseScore
    /// rewrites guiStop()'s frozen coordinate with the selection shortly after
    /// pausing; that one pending position becomes the authoritative restart
    /// point only after a real Play edge, never during the stopped display.
    bool holdStoppedStream = false;
    double stoppedStreamSec = 0.0;
    bool stoppedUiPending = false;
    double stoppedUiPendingSec = 0.0;
    bool haveRawPosition = false;
    int lastRawBar = 0;
    int lastRawBeat = 0;
    int lastRawTick = 0;
    Ms3Transport transport;
    Ms3HostClock hostClock;
    /// A single latest-target handoff from the UI thread to the device thread.
    /// Normal 20 Hz playhead stair-steps never enter this channel: only starts,
    /// pauses caught during a callback, and confirmed host discontinuities do.
    Ms3SeekChannel hostSeek;
    uint64_t hostJumpGeneration = 0;
    uint64_t consumedHostJumpGeneration = 0;
    uint64_t lastHostCommandMs = 0;
    bool lastCommandPlaying = false;
    double lastCommandScoreSec = 0.0;
    bool lastCommandValid = false;
    bool hostCommandPending = false;
    bool hostCommandAckSeen = false;
    bool hostCommandExtendedAck = false;
    bool hostCommandApplied = false;
    uint64_t hostCommandAckMs = 0;
    /// The extended acknowledgement may arrive before MuseScore has refreshed
    /// its status label. Keep the exact target authoritative until UIA has made
    /// at least one fresh observation after that acknowledgement; clearing the
    /// hold merely because the command left the pending state lets the next
    /// stale 20 Hz sample become another hard seek backwards.
    uint64_t hostCommandStaleUntilMs = 0;
    bool hostStopSignalSent = false;
    /// The command's own Stop edge has already been published. A later
    /// explicit Off transition while the QML command is still settling is a
    /// real user Stop and must cancel that command's resume authorization.
    bool hostCommandUserStopped = false;
    double hostCommandTargetSec = 0.0;
    double hostCommandAckHostSec = 0.0;
    bool hostCommandAckHostValid = false;
    /// Extended acknowledgements are anchored immediately at the exact tick.
    /// Until MuseScore's status label catches up, replace that stale pre-seek
    /// UIA coordinate with the clock's continuous estimate in hostTimeline().
    bool hostCommandHoldStaleSample = false;
    /// MuseScore can expose the old Off state for one or two UIA polls after
    /// the bridge has already selected and resumed. Keep the accepted command
    /// transport authoritative during that short edge, then accept a persistent
    /// Stop normally.
    uint64_t hostCommandTransportGraceUntilMs = 0;
    std::string hostCommandId;
    uint32_t devicePreRollFrames = 0;
    uint32_t preRollFrames = 0;
    bool haveFollowAnchor = false;
    double followAnchorSec = 0.0;
    uint64_t followAnchorMs = 0;
    bool followActive = false;
    double lastFollowScoreSec = 0.0;
    uint64_t lastFollowMs = 0;
    /// The audio reached its own end. MuseScore may keep reporting Play at the
    /// last score position indefinitely; that stale transport is not a new
    /// restart until the host stops, moves backwards, or requests a new seek.
    bool endHoldActive = false;
    double endHoldScoreSec = 0.0;
    /// The host is paused/stopped, and its exact stopped coordinate has been
    /// established after any stale first stopped sample.
    bool stoppedPositionSettled = false;
    uint64_t stoppedEdgeMs = 0;
    /// Whether the host transport was running at the last playhead read. Only
    /// used to tell the bridge whether a seek should stop first; the `play`
    /// action is a toggle, so this must reflect reality.
    bool hostPlaying = false;
    /// The latest playhead sample carried a real TogglePattern state rather
    /// than an inferred position. A UIA outage must not look like a Stop to the
    /// QML stop-edge notification.
    bool hostTransportExplicit = false;
    /// The last explicit TogglePattern observation was Off. While that remains
    /// true, an inferred Play cannot turn a selection bounce into a restart.
    bool hostKnownStopped = false;
    /// The transport users see. The Player gate is separate so a resume can
    /// keep the device alive while the device thread applies its first seek.
    std::atomic<bool> desiredPlaying {false};
    std::atomic<uint64_t> seekRevision {0};
    Ms3BackstepFilter backstepFilter;
    /// Last bridge publication consumed by the UI thread. Several GUI calls
    /// share one frame, so never apply a mailbox entry twice.
    mutable std::shared_ptr<const BridgePublication> consumedBridge;
    mutable uint64_t consumedBridgeStampMs = 0;
    /// A patched 3.6.2 host publishes the exact transport from Seq::process().
    /// When present it supersedes UIA-derived coordinates entirely.
    bool nativeTransport = false;
    bool haveCapabilityPublication = false;
    bool publishedNativeCapability = false;
    uint64_t lastCapabilityPublishMs = 0;
    ms3::BridgeTransport nativeTransportSample;
    uint64_t nativeTransportSeekSeen = 0;
    double nativeTransportLastScoreSec = 0.0;
    bool nativeTransportHaveLast = false;
    /// A native seek is a latest-target request, not an acknowledgement. Keep
    /// the accompaniment muted until the host publishes a new Seq seek
    /// revision (or reaches the requested coordinate), otherwise the old
    /// transport sample can restart audio at the pre-seek position.
    bool nativeSeekPending = false;
    double nativeSeekTargetSec = 0.0;
    uint64_t nativeSeekStartRevision = 0;
    uint64_t nativeSeekDeadlineMs = 0;
    /// Bar table for the bar:beat:tick readout. Rebuilt only when the grid
    /// changes or the reading walks past its end (see BarCache).
    Ms3BarCache barCache;

    // Waveform peaks depend only on the immutable audio snapshot and the
    // visible interval. Playback moves the playhead over the same waveform many
    // times, so retain the last envelope instead of scanning source samples on
    // every repaint.
    mutable std::mutex waveformCacheMutex;
    mutable std::shared_ptr<const AudioData> waveformCacheSnapshot;
    mutable std::vector<float> waveformCachePeaks;
    mutable int waveformCacheBuckets = 0;
    mutable double waveformCacheFromSec = 0.0;
    mutable double waveformCacheToSec = 0.0;
};

class Ms3Backend::ProducerPlayerAdapter final : public ms3::ProducerPlayer
{
public:
    explicit ProducerPlayerAdapter (Impl& state) : m_state (state) {}

    bool seekScoreTime (double scoreSeconds) override
    {
        const double audioSeconds =
            scoreSeconds + m_state.player.startOffsetSec ();
        m_finishedSeen = m_state.player.finishedCount ();
        const auto videoAudio = std::atomic_load (&m_state.videoAudio);
        if (videoAudio)
        {
            // A browser video is decoded in the player process and its PCM is
            // supplied by the WebView capture callback, not by player.trySeekTo
            // (which only seeks a decoded audio file). Flush the old video
            // packet queue and let the producer prime the new generation from
            // the host coordinate.
            videoAudio->synchronize (false, true);
            m_lastPlaying = false;
            m_ended = false;
            return true;
        }
        m_lastPlaying = false;
        const bool seeked = m_state.player.trySeekTo (audioSeconds);
        if (seeked) m_ended = false;
        return seeked;
    }

    void setPlaying (bool playing) override
    {
        const auto videoAudio = std::atomic_load (&m_state.videoAudio);
        if (videoAudio && playing != m_lastPlaying)
            videoAudio->synchronize (playing, true);
        m_lastPlaying = playing;
        m_state.player.setPlaying (playing);
    }

    bool playing () const override
    {
        return m_state.player.playing ();
    }

    bool sourceAvailable () const override
    {
        if (std::atomic_load (&m_state.videoAudio)) return true;
        return m_state.loaded && m_state.player.hasAudio ();
    }

    std::uint32_t render (float* left, float* right,
                          std::uint32_t frames, double sampleRate) override
    {
        if (!left || !right || !frames || sampleRate <= 0.0 ||
            !m_state.player.playing ())
            return 0;
        const auto videoAudio = std::atomic_load (&m_state.videoAudio);
        std::uint32_t produced = frames;
        if (videoAudio)
            produced = static_cast<std::uint32_t> (videoAudio->render (
                left, right, frames, sampleRate, m_state.player.volume (), true));
        else
            m_state.player.render (&left, &right, frames, sampleRate);
        if (!m_ended)
        {
            // Every ProducerPlayer control call (seek, play/pause, source
            // change) records the current natural-end generation. Checking the
            // edge here is what prevents a bridge-only host from replaying a
            // finished file after a stale Play sample.
            m_ended = m_state.player.finishedCount () != m_finishedSeen;
        }
        if (videoAudio && !produced && videoAudio->ended ())
        {
            // Browser media has no decoder completion callback here. Empty PCM
            // while the host still claims Play marks the same endpoint hold as
            // file audio, preventing an old Play sample from restarting it.
            m_ended = true;
        }
        return produced;
    }

    bool sourceEnded () const override
    {
        return m_ended;
    }

private:
    Impl& m_state;
    std::uint64_t m_finishedSeen = 0;
    bool m_ended = false;
    bool m_lastPlaying = false;
};

Ms3Backend::Ms3Backend () : m_impl (new Impl ())
{
#if !defined(MUSESYNC_MS3_OFFLINE_TEST)
    // Stock MuseScore 3 has no transport callback. Read its FileIO bridge on
    // this dedicated thread so hostTimeline() remains a bounded memory-only
    // operation from the UI and audio-following threads.
    auto& d = *m_impl;
    d.bridgeThread = std::thread ([this] {
        auto& state = *m_impl;
        while (!state.bridgeStop.load (std::memory_order_acquire))
        {
            state.pollBridge ();

            std::unique_lock<std::mutex> wait (state.bridgeWaitMutex);
            state.bridgeWaitCv.wait_for (
                wait, std::chrono::milliseconds (kBridgeWorkerPollMs),
                [&state] {
                    return state.bridgeStop.load (std::memory_order_acquire);
                });
        }
    });
#endif
}
Ms3Backend::~Ms3Backend ()
{
    auto& d = *m_impl;
    {
        std::lock_guard<std::mutex> lock (d.bridgeWaitMutex);
        d.bridgeStop.store (true, std::memory_order_release);
    }
    d.bridgeWaitCv.notify_one ();
    if (d.bridgeThread.joinable ()) d.bridgeThread.join ();
    if (d.hostAudioProducer) d.hostAudioProducer->stop ();
    {
        std::lock_guard<std::mutex> lock (d.pitchMutex);
        d.pitchStop = true;
        ++d.pitchGeneration;
        d.pitchPending = false;
    }
    d.pitchCv.notify_one ();
    if (d.pitchThread.joinable ()) d.pitchThread.join ();
}

//------------------------------------------------------------------------------
// Audio
//------------------------------------------------------------------------------
bool Ms3Backend::loadFile (const std::string& path)
{
    auto& d = *m_impl;
    if (d.hostAudioProducer) d.hostAudioProducer->sourceChanged ();
    d.hostSeek.clear ();
    d.haveFollowAnchor = false;
    d.stoppedPositionSettled = false;
    d.stoppedEdgeMs = 0;
    d.followActive = false;
    d.hostCommandPending = false;
    d.hostCommandAckSeen = false;
    d.hostCommandExtendedAck = false;
    d.hostCommandApplied = false;
    d.hostCommandHoldStaleSample = false;
    d.hostCommandAckMs = 0;
    d.hostCommandStaleUntilMs = 0;
    d.hostCommandTransportGraceUntilMs = 0;
    d.hostStopSignalSent = false;
    d.hostCommandUserStopped = false;
    d.lastCommandValid = false;
    d.desiredPlaying.store (false, std::memory_order_release);
    d.filePath = path;
    d.loadError.clear ();
    d.loaded = false;
    {
        std::lock_guard<std::mutex> lock (d.pitchMutex);
        ++d.pitchGeneration;
        d.pitchPending = false;
        d.pitchSource.reset ();
        d.pitchBusy.store (false, std::memory_order_release);
        d.pitchError.clear ();
        d.player.setPlaying (false);
        d.player.clearAudio ();
    }
    d.pitchCv.notify_one ();

    AudioData data;
    std::string error;
    if (!decodeAudioFile (path, data, error))
    {
        d.loadError = error.empty () ? std::string ("无法解码该音频文件") : error;
        ap::crashLog ("MS3 Backend 解码失败: %s", d.loadError.c_str ());
        return false;
    }
    {
        std::lock_guard<std::mutex> lock (d.pitchMutex);
        if (!d.player.setAudio (std::move (data)))
        {
            d.loadError = "音频数据为空";
            return false;
        }
        d.pitchSource = d.player.audioSnapshot ();
        d.pitchAppliedSemitones = d.pitchAppliedCents = 0;
    }
    d.loaded = true;
    d.seekRevision.fetch_add (1, std::memory_order_acq_rel);
    d.viewStart = 0.0;
    d.viewSpan = 0.0;
    if (d.analyzer) d.analyzer->analyze (d.player.audioSnapshot ());
    requestPitchRender ();
    ap::crashLog ("MS3 Backend 载入成功: %.2f 秒", d.player.durationSec ());
    return true;
}

void Ms3Backend::unloadFile ()
{
    auto& d = *m_impl;
    if (d.hostAudioProducer) d.hostAudioProducer->sourceChanged ();
    d.hostSeek.clear ();
    d.haveFollowAnchor = false;
    d.stoppedPositionSettled = false;
    d.stoppedEdgeMs = 0;
    d.followActive = false;
    d.hostCommandPending = false;
    d.hostCommandAckSeen = false;
    d.hostCommandExtendedAck = false;
    d.hostCommandApplied = false;
    d.hostCommandAckMs = 0;
    d.hostCommandStaleUntilMs = 0;
    d.hostCommandTransportGraceUntilMs = 0;
    d.hostStopSignalSent = false;
    d.hostCommandUserStopped = false;
    d.lastCommandValid = false;
    d.desiredPlaying.store (false, std::memory_order_release);
    {
        std::lock_guard<std::mutex> lock (d.pitchMutex);
        ++d.pitchGeneration;
        d.pitchPending = false;
        d.pitchSource.reset ();
        d.pitchBusy.store (false, std::memory_order_release);
        d.pitchError.clear ();
        d.player.setPlaying (false);
        d.player.clearAudio ();
    }
    d.pitchCv.notify_one ();
    d.loaded = false;
    d.seekRevision.fetch_add (1, std::memory_order_acq_rel);
    d.filePath.clear ();
    d.viewStart = 0.0;
    d.viewSpan = 0.0;
}

bool Ms3Backend::hasAudio () const { return m_impl->loaded && m_impl->player.hasAudio (); }
double Ms3Backend::durationSec () const { return m_impl->player.durationSec (); }
std::string Ms3Backend::currentPath () const { return m_impl->filePath; }
std::string Ms3Backend::lastError () const { return m_impl->loadError; }

void Ms3Backend::setVideoAudio (std::shared_ptr<VideoAudioStream> stream)
{
    std::atomic_store (&m_impl->videoAudio, std::move (stream));
    if (m_impl->hostAudioProducer)
        m_impl->hostAudioProducer->sourceChanged ();
}

std::shared_ptr<TempoAnalyzer> Ms3Backend::tempoAnalyzer () const { return m_impl->analyzer; }

void Ms3Backend::waveformPeaks (std::vector<float>& out, int buckets,
                                double fromSec, double toSec) const
{
    const int count = buckets > 0 ? buckets : 1;
    const auto snap = m_impl->player.audioSnapshot ();
    {
        std::lock_guard<std::mutex> lock (m_impl->waveformCacheMutex);
        if (m_impl->waveformCacheSnapshot == snap &&
            m_impl->waveformCacheBuckets == count &&
            m_impl->waveformCacheFromSec == fromSec &&
            m_impl->waveformCacheToSec == toSec)
        {
            out = m_impl->waveformCachePeaks;
            return;
        }
    }
    out.assign (static_cast<size_t> (count), 0.f);
    if (!snap || snap->samples.empty () || snap->sampleRate == 0) return;

    const size_t frames = snap->numFrames ();
    if (!frames) return;
    const double duration = snap->durationSec ();
    double start = fromSec;
    double end = toSec;
    if (!(end > start) || !std::isfinite (start) || !std::isfinite (end))
    {
        start = 0.0;
        end = duration;
    }
    start = std::max (0.0, std::min (start, duration));
    end = std::max (start, std::min (end, duration));

    const size_t first = static_cast<size_t> (start * snap->sampleRate);
    const size_t last = std::min (frames, static_cast<size_t> (end * snap->sampleRate) + 1);
    const size_t span = last > first ? last - first : 0;
    if (!span) return;

    const uint32_t channels = snap->numChannels;
    for (int i = 0; i < count; ++i)
    {
        const size_t begin = first + (span * static_cast<size_t> (i)) /
                             static_cast<size_t> (count);
        if (begin >= last) break;
        size_t finish = first + (span * static_cast<size_t> (i + 1)) /
                        static_cast<size_t> (count);
        finish = std::min (last, std::max (begin + 1, finish));
        const size_t bucketSpan = finish - begin;
        const size_t stride = std::max<size_t> (1, (bucketSpan + 127) / 128);
        float peak = 0.f;
        for (size_t f = begin; f < finish; f += stride)
        {
            float sample = snap->samples[f * channels];
            if (channels >= 2)
                sample = (sample + snap->samples[f * channels + 1]) * 0.5f;
            peak = std::max (peak, std::fabs (sample));
        }
        out[static_cast<size_t> (i)] = std::min (1.f, peak);
    }
    {
        std::lock_guard<std::mutex> lock (m_impl->waveformCacheMutex);
        m_impl->waveformCacheSnapshot = snap;
        m_impl->waveformCachePeaks = out;
        m_impl->waveformCacheBuckets = count;
        m_impl->waveformCacheFromSec = fromSec;
        m_impl->waveformCacheToSec = toSec;
    }
}

uint64_t Ms3Backend::lockDropCount () const { return m_impl->player.lockDropCount (); }

//------------------------------------------------------------------------------
// Playback controls
//------------------------------------------------------------------------------
void Ms3Backend::setPlaying (bool value)
{
    auto& d = *m_impl;
    d.desiredPlaying.store (value, std::memory_order_release);
    // A user Play/Pause supersedes every older host target. Publishing the new
    // transport state through the same latest-target channel prevents a stale
    // queued Stop from muting a fresh Play (and vice versa).
    const uint64_t revision =
        d.seekRevision.fetch_add (1, std::memory_order_acq_rel) + 1;
    d.hostSeek.publish (d.player.positionSec (), value, revision, 0);
}
bool Ms3Backend::playing () const
{
    return m_impl->desiredPlaying.load (std::memory_order_acquire);
}
void Ms3Backend::setLooping (bool value) { m_impl->player.setLooping (value); }
bool Ms3Backend::looping () const { return m_impl->player.looping (); }
void Ms3Backend::seekTo (double sec)
{
    auto& d = *m_impl;
    const uint64_t revision =
        d.seekRevision.fetch_add (1, std::memory_order_acq_rel) + 1;
    if (d.desiredPlaying.load (std::memory_order_acquire))
    {
        // Waveform scrubbing must not acquire the Player lock on the UI thread
        // while the device is rendering. Publish it as a latest-target command;
        // the render thread performs the seek immediately before filling.
        d.hostSeek.publish (sec, true, revision, d.devicePreRollFrames);
    }
    else
    {
        // The device is muted while stopped, so a direct seek is safe. Retire
        // any old host target first; otherwise it could be applied after this
        // seek when playback resumes.
        d.hostSeek.clear ();
        d.player.seekTo (sec);
    }
}
uint64_t Ms3Backend::seekRevision () const
{
    return m_impl->seekRevision.load (std::memory_order_acquire);
}
void Ms3Backend::setDevicePreRoll (uint32_t frames)
{
    m_impl->devicePreRollFrames = frames;
    m_impl->hostSeek.updateWaitFrames (frames);
}
double Ms3Backend::positionSec () const { return m_impl->player.positionSec (); }
void Ms3Backend::setVolume (float value) { m_impl->player.setVolume (value); }
float Ms3Backend::volume () const { return m_impl->player.volume (); }
void Ms3Backend::setOffsetSec (float sec)
{
    m_impl->player.setStartOffsetSec (sec);
    if (m_impl->hostAudioProducer)
        m_impl->hostAudioProducer->sourceChanged ();
    const auto timeline = hostTimeline ();
    if (timeline.playheadValid)
        seekTo (timeline.playheadSec + m_impl->player.startOffsetSec ());
}
float Ms3Backend::offsetSec () const { return m_impl->player.startOffsetSec (); }

//------------------------------------------------------------------------------
// Pitch shift (unchanged from the VST3 build)
//------------------------------------------------------------------------------
void Ms3Backend::setSemitones (int value)
{
    const int clamped = clampPitchSemitones (value);
    if (m_impl->semitones == clamped) return;
    m_impl->semitones = clamped;
    requestPitchRender ();
}
int Ms3Backend::semitones () const { return m_impl->semitones; }
void Ms3Backend::setCents (int value)
{
    const int clamped = clampPitchCents (value);
    if (m_impl->cents == clamped) return;
    m_impl->cents = clamped;
    requestPitchRender ();
}
int Ms3Backend::cents () const { return m_impl->cents; }

bool Ms3Backend::pitchProcessing () const
{
    return m_impl->pitchBusy.load (std::memory_order_acquire);
}

std::string Ms3Backend::pitchStatus () const
{
    std::lock_guard<std::mutex> lock (m_impl->pitchMutex);
    if (m_impl->pitchBusy.load (std::memory_order_relaxed))
        return "正在移调 " + std::to_string (static_cast<int> (
            m_impl->pitchProgress.load (std::memory_order_relaxed) * 100)) + "%";
    if (!m_impl->pitchError.empty ()) return "变调失败：" + m_impl->pitchError;
    return m_impl->pitchAppliedSemitones == 0 && m_impl->pitchAppliedCents == 0
        ? "原始音高" : "变调已应用";
}

void Ms3Backend::requestPitchRender ()
{
    auto& d = *m_impl;
    {
        std::lock_guard<std::mutex> lock (d.pitchMutex);
        ++d.pitchGeneration;
        d.pitchRequestedSemitones = d.semitones;
        d.pitchRequestedCents = d.cents;
        d.pitchError.clear ();
        d.pitchProgress.store (0.0f, std::memory_order_relaxed);
        d.pitchPending = d.pitchSource != nullptr;
        if (d.pitchSource && d.semitones * 100 + d.cents == 0)
        {
            d.player.replaceAudioPreservingPosition (d.pitchSource);
            if (d.hostAudioProducer) d.hostAudioProducer->sourceChanged ();
            d.pitchAppliedSemitones = d.semitones;
            d.pitchAppliedCents = d.cents;
            d.pitchPending = false;
        }
        d.pitchBusy.store (d.pitchPending, std::memory_order_release);
        if (d.pitchPending && !d.pitchThread.joinable ())
            d.pitchThread = std::thread ([this] { pitchRenderLoop (); });
    }
    d.pitchCv.notify_one ();
}

void Ms3Backend::pitchRenderLoop ()
{
    auto& d = *m_impl;
    for (;;)
    {
        std::shared_ptr<const AudioData> source;
        uint64_t generation = 0;
        int semitones = 0, cents = 0;
        {
            std::unique_lock<std::mutex> lock (d.pitchMutex);
            d.pitchCv.wait (lock, [&d] { return d.pitchStop || d.pitchPending; });
            if (d.pitchStop) break;
            const uint64_t waiting = d.pitchGeneration.load (std::memory_order_relaxed);
            if (d.pitchCv.wait_for (lock, std::chrono::milliseconds (90), [&d, waiting] {
                return d.pitchStop || d.pitchGeneration.load (std::memory_order_relaxed) != waiting;
            })) continue;
            d.pitchPending = false;
            generation = waiting;
            source = d.pitchSource;
            semitones = d.pitchRequestedSemitones;
            cents = d.pitchRequestedCents;
        }
        AudioData rendered;
        bool ok = false;
        std::string error;
        try
        {
            if (source)
                ok = pitchShiftFixedDuration (*source, semitones, cents, rendered,
                    [&d, generation] (float progress) {
                        if (d.pitchGeneration.load (std::memory_order_relaxed) != generation)
                            return false;
                        d.pitchProgress.store (progress, std::memory_order_relaxed);
                        return true;
                    });
            if (!ok) error = "音频数据无法完成固定时长变调";
        }
        catch (const std::exception& exception) { error = exception.what (); }
        {
            std::lock_guard<std::mutex> lock (d.pitchMutex);
            if (d.pitchStop) break;
            if (generation != d.pitchGeneration.load (std::memory_order_relaxed) ||
                source != d.pitchSource) continue;
            if (ok && d.player.replaceAudioPreservingPosition (std::move (rendered)))
            {
                if (d.hostAudioProducer)
                    d.hostAudioProducer->sourceChanged ();
                d.pitchAppliedSemitones = semitones;
                d.pitchAppliedCents = cents;
                d.pitchError.clear ();
            }
            else d.pitchError = error.empty () ? "变调结果发布失败" : error;
            d.pitchBusy.store (false, std::memory_order_release);
        }
    }
    d.pitchBusy.store (false, std::memory_order_release);
}

//------------------------------------------------------------------------------
// Grid metadata
//------------------------------------------------------------------------------
void Ms3Backend::setGridBPM (float value)
{
    // Match the MuseScore 4 backend: zero means automatic tempo, everything
    // else is a finite value in the shared editing range.
    if (!std::isfinite (value) || value <= 0.f) m_impl->bpm = 0.f;
    else m_impl->bpm = std::clamp (value, 20.f, 400.f);
}
float Ms3Backend::gridBPM () const { return m_impl->bpm; }
void Ms3Backend::setGridBeatsPerBar (int value)
{
    m_impl->beatsPerBar = normalizeBeatsPerBar (value, 4);
}
int Ms3Backend::gridBeatsPerBar () const { return m_impl->beatsPerBar; }
void Ms3Backend::setGridBeatDenominator (int value)
{
    m_impl->denominator = normalizeBeatDenom (value, 4);
}
int Ms3Backend::gridBeatDenominator () const { return m_impl->denominator; }
void Ms3Backend::setFollowScore (bool value) { m_impl->followScore = value; }
bool Ms3Backend::followScore () const { return m_impl->followScore; }
bool Ms3Backend::loadScore (const std::string& path) { m_impl->scorePath = path; return true; }
std::string Ms3Backend::scorePath () const { return m_impl->scorePath; }

void Ms3Backend::setLiveScoreMetadata (float bpm, int beats, int denominator,
                                       const std::vector<TimeSigChange>& changes,
                                       const std::vector<MeasureOverride>& measures,
                                       const std::vector<TempoChange>& tempos)
{
    if (!std::isfinite (bpm) || bpm < 1.f || bpm > 1000.f ||
        normalizeBeatsPerBar (beats, 0) == 0 ||
        normalizeBeatDenom (denominator, 0) == 0)
        return;
    auto& d = *m_impl;
    d.liveScore = true;
    d.liveBpm = bpm;
    d.liveBeats = beats;
    d.liveDenominator = denominator;
    d.liveChangesView = std::make_shared<const std::vector<TimeSigChange>> (changes);
    d.liveMeasuresView =
        std::make_shared<const std::vector<MeasureOverride>> (measures);
    d.liveTemposView = std::make_shared<const std::vector<TempoChange>> (tempos);
    d.liveStampMs = scoreBridgeNowMs ();
}

void Ms3Backend::setLiveScoreMetadataShared (
    float bpm, int beats, int denominator,
    std::shared_ptr<const std::vector<TimeSigChange>> changes,
    std::shared_ptr<const std::vector<MeasureOverride>> measures,
    std::shared_ptr<const std::vector<TempoChange>> tempos)
{
    if (!std::isfinite (bpm) || bpm < 1.f || bpm > 1000.f ||
        normalizeBeatsPerBar (beats, 0) == 0 ||
        normalizeBeatDenom (denominator, 0) == 0)
        return;
    auto& d = *m_impl;
    const bool same = d.liveScore && d.liveBpm == bpm &&
        d.liveBeats == beats && d.liveDenominator == denominator &&
        d.liveChangesView == changes && d.liveMeasuresView == measures &&
        d.liveTemposView == tempos;
    d.liveScore = true;
    d.liveBpm = bpm;
    d.liveBeats = beats;
    d.liveDenominator = denominator;
    d.liveStampMs = scoreBridgeNowMs ();
    if (same) return;

    d.liveChangesView = std::move (changes);
    d.liveMeasuresView = std::move (measures);
    d.liveTemposView = std::move (tempos);
}

void Ms3Backend::clearLiveScoreMetadata ()
{
    auto& d = *m_impl;
    d.liveScore = false;
    d.liveChangesView.reset ();
    d.liveMeasuresView.reset ();
    d.liveTemposView.reset ();
    d.liveStampMs = 0;
    d.liveMetadataRevision = 0;
    {
        std::lock_guard<std::mutex> lock (d.liveSessionMutex);
        d.liveSession.clear ();
    }
}

void Ms3Backend::setTheme (int value) { m_impl->theme = ui::clampTheme (value); }
int Ms3Backend::theme () const { return m_impl->theme; }

void Ms3Backend::setViewState (double startSec, double spanSec)
{
    m_impl->viewStart = startSec;
    m_impl->viewSpan = spanSec;
}

void Ms3Backend::getViewState (double& startSec, double& spanSec) const
{
    startSec = m_impl->viewStart;
    spanSec = m_impl->viewSpan;
}

void Ms3Backend::getTimeSigChanges (std::vector<TimeSigChange>& out) const
{
    out = m_impl->timeSigChanges;
}

void Ms3Backend::setTimeSigChange (int bar, int beats, int denom)
{
    auto& list = m_impl->timeSigChanges;
    for (auto& change : list)
        if (change.bar == bar)
        {
            change.beats = beats;
            change.denom = denom;
            return;
        }
    list.push_back ({bar, beats, denom});
    std::sort (list.begin (), list.end (),
               [] (const TimeSigChange& a, const TimeSigChange& b) { return a.bar < b.bar; });
}

void Ms3Backend::clearTimeSigChange (int bar)
{
    auto& list = m_impl->timeSigChanges;
    list.erase (std::remove_if (list.begin (), list.end (),
                                [bar] (const TimeSigChange& c) { return c.bar == bar; }),
                list.end ());
}

//------------------------------------------------------------------------------
// Host timeline
//
// MuseScore 3 gives a plugin no playback state at all, so the timeline is built
// from three outside sources:
//   * the bridge INI  — tempo map, meter changes, measure ticks, and the
//                       selection position (which follows a click in the score);
//   * UI Automation   — the live bar:beat:tick readout, at ~20 Hz;
//   * local history   — whether the readout is advancing, which is how we infer
//                       play/stop without a transport flag.
//------------------------------------------------------------------------------
bool Ms3Backend::hostConnected () const
{
    ms3::BridgeTransport sample;
    return ms3::clientBridgeRead (sample) || m_impl->playhead.available ();
}

bool Ms3Backend::nativeTransportConnected () const
{
    ms3::BridgeTransport sample;
    return ms3::clientBridgeRead (sample);
}

bool Ms3Backend::ensureHostAudioProducer ()
{
    auto& d = *m_impl;
    if (!d.hostAudioProducer)
    {
        // Attach synchronously before deciding whether to open the fallback
        // WASAPI endpoint. This makes the mode switch atomic from the UI's
        // point of view: a patched host and the companion never both become
        // audible during the first producer-map retry.
        if (!ms3::producerAudioBridgeAvailable () &&
            !ms3::producerAudioBridgeOpen ())
            return false;
        d.hostProducerPlayer =
            std::make_unique<ProducerPlayerAdapter> (d);
        d.hostAudioProducer = std::make_unique<ms3::AudioProducer> ();
        if (!d.hostAudioProducer->start (d.hostProducerPlayer.get ()))
        {
            d.hostAudioProducer.reset ();
            d.hostProducerPlayer.reset ();
            return false;
        }
    }
    return d.hostAudioProducer->mapped ();
}

bool Ms3Backend::hostAudioProducerConnected () const
{
    return m_impl->hostAudioProducer &&
        m_impl->hostAudioProducer->mapped ();
}

void Ms3Backend::stopHostAudioProducer ()
{
    if (m_impl->hostAudioProducer)
    {
        m_impl->hostAudioProducer->stop ();
        m_impl->hostAudioProducer.reset ();
        m_impl->hostProducerPlayer.reset ();
    }
}

std::wstring Ms3Backend::hostDescription () const
{
    return m_impl->playhead.hostDescription ();
}

void Ms3Backend::mixHostAudioBlock (float* interleavedStereo,
                                    std::uint32_t frames,
                                    std::uint32_t sampleRate,
                                    double scoreSeconds, bool playing)
{
    ms3::hostAudioBridgeMix (interleavedStereo, frames, sampleRate,
                             scoreSeconds, playing, seekRevision ());
}

void Ms3Backend::beginHostFrame ()
{
    m_impl->hostFrameOpen = true;
    ++m_impl->hostFrameSequence;
}

void Ms3Backend::endHostFrame ()
{
    m_impl->hostFrameOpen = false;
    // A direct hostTimeline() call outside beginHostFrame() must never retain a
    // stale frame. Keep the last value for diagnostics, but require the next
    // caller to recompute it from the current transport and mailbox.
    m_impl->timelineCached = false;
}

PlugView::Backend::HostTimeline Ms3Backend::hostTimeline () const
{
    auto& d = *m_impl;
    const uint64_t now = scoreBridgeNowMs ();
    const uint64_t motionNow = ::GetTickCount64 ();
    ms3::BridgeTransport native;
#if defined(MUSESYNC_MS3_STANDALONE_ONLY)
    constexpr bool nativeConnected = false;
#else
    const bool nativeConnected = ms3::clientBridgeRead (native);
#endif
    // The Win32 view asks for the same host state several times while painting
    // one frame (timer, labels, waveform and seek controls). UI Automation and
    // profile reads are relatively expensive compared with the MS4 atomic host
    // values, so reuse a stock snapshot for the remainder of this 20 Hz frame.
    // Never cache the native record: it is one cheap shared-memory read, and a
    // Stop or pause published between UI calls must win immediately. Caching it
    // for even 45 ms can restart a queued accompaniment packet after Stop.
    if (d.hostFrameOpen && !nativeConnected && d.timelineCached &&
        d.timelineFrameSequence == d.hostFrameSequence) {
        return d.timeline;
    }

#if defined(MUSESYNC_MS3_OFFLINE_TEST)
    // Offline tests intentionally use a fake UIA source (no replay) and need a
    // deterministic bridge result immediately after writing a fixture. This is
    // the exact same mailbox producer used by the production worker.
    const_cast<Ms3Backend*> (this)->m_impl->pollBridge ();
#endif

    // Native mode still needs the tempo/meter snapshot, but its live position
    // comes from shared memory. In stock mode the background worker already
    // fetched both files; this thread only consumes its latest immutable
    // publication. A mailbox object may be seen by multiple UI calls in one
    // frame, so application is keyed by object identity.
    std::shared_ptr<const Impl::BridgePublication> publication;
    {
        std::lock_guard<std::mutex> lock (d.bridgeMailboxMutex);
        publication = d.bridgeMailbox;
    }
    if (publication && publication != d.consumedBridge &&
        publication->stampMs > d.consumedBridgeStampMs)
    {
        d.consumedBridge = publication;
        d.consumedBridgeStampMs = publication->stampMs;
        bool selectionTimelineChanged = false;
        if (publication->snapshot)
        {
            const auto& snapshot = publication->score;
            d.lastCoherentBridgeMs = now;
            std::string currentSession;
            {
                std::lock_guard<std::mutex> lock (d.liveSessionMutex);
                currentSession = d.liveSession;
            }
            if (currentSession != snapshot.session)
                d.selectionObservationChanged = true;
            bool samePayload = false;
            {
                std::lock_guard<std::mutex> lock (d.liveSessionMutex);
                samePayload = d.liveScore &&
                    d.liveSession == snapshot.session &&
                    d.liveMetadataRevision == publication->metadataRevision &&
                    d.liveBpm == snapshot.bpm &&
                    d.liveBeats == snapshot.beats &&
                    d.liveDenominator == snapshot.denominator &&
                    d.liveChangesView == snapshot.sharedTimeSigChanges &&
                    d.liveMeasuresView == snapshot.sharedMeasures &&
                    d.liveTemposView == snapshot.sharedTempos;
            }
            std::string liveSession;
            {
                std::lock_guard<std::mutex> lock (d.liveSessionMutex);
                liveSession = d.liveSession;
            }
            const bool sessionChanged = !liveSession.empty () &&
                liveSession != snapshot.session;
            if (!samePayload)
                const_cast<Ms3Backend*> (this)->setLiveScoreMetadataShared (
                    snapshot.bpm, snapshot.beats, snapshot.denominator,
                    snapshot.sharedTimeSigChanges, snapshot.sharedMeasures,
                    snapshot.sharedTempos);
            if (sessionChanged)
            {
                d.haveHostSeconds = false;
                d.hostClock.reset ();
                d.transport.reset ();
                d.backstepFilter.reset ();
                d.stoppedScoreValid = false;
                d.stoppedPositionSettled = false;
                d.endHoldActive = false;
                d.haveFollowAnchor = false;
                d.followActive = false;
                d.selectionValid = false;
                d.selectionSec = 0.0;
                d.selectionTimelineKnown = false;
                d.selectionMissingSinceMs = 0;
            }
            {
                std::lock_guard<std::mutex> lock (d.liveSessionMutex);
                d.liveSession = snapshot.session;
            }
            d.liveMetadataRevision = publication->metadataRevision;
        }
        if (publication->selection)
        {
            selectionTimelineChanged =
                !d.selectionValid || !d.selectionTimelineKnown ||
                std::abs (d.selectionSec - publication->selectionSec) > 1e-4;
            d.selectionSec = publication->selectionSec;
            d.selectionValid = true;
            d.selectionMissingSinceMs = 0;
        }
        else if (d.selectionValid)
        {
            // The score snapshot and selection are independent files. A live
            // score does not imply a live selection; when MuseScore clears the
            // latter, still keep it through the FileIO truncate grace and then
            // expire it instead of pinning a stale stopping point forever.
            if (!d.selectionMissingSinceMs)
                d.selectionMissingSinceMs = publication->stampMs;
            if (now >= d.selectionMissingSinceMs &&
                now - d.selectionMissingSinceMs > kSelectionReadGraceMs)
            {
                d.selectionValid = false;
                d.selectionMissingSinceMs = 0;
            }
        }
        else
        {
            d.selectionMissingSinceMs = 0;
        }
        d.selectionObservationChanged = selectionTimelineChanged;
    }
    if (!nativeConnected && d.liveScore &&
        (!d.liveStampMs ||
         now - std::max (d.liveStampMs, d.lastCoherentBridgeMs) > 15000))
    {
        // The worker still publishes heartbeat failures, so this expiry is
        // reached even when no file can be decoded at all.
        const_cast<Ms3Backend*> (this)->clearLiveScoreMetadata ();
        d.selectionValid = false;
        d.selectionMissingSinceMs = 0;
    }

    HostTimeline timeline;
    timeline.scoreSourceLive = d.liveScore;
    {
        std::lock_guard<std::mutex> lock (d.liveSessionMutex);
        timeline.bridgeSession = d.liveSession;
    }
    timeline.bridgeMetadataRevision = d.liveMetadataRevision;
    // The QML heartbeat is a liveness proof even while the semantic snapshot
    // is unchanged or a single FileIO read is torn. A failure publication's
    // `valid` bit records whether that heartbeat could be decoded.
    if (publication && publication->stampMs > d.observationStampMs)
    {
        d.observationStampMs = publication->stampMs;
        d.observationConnected = publication->valid;
    }
    timeline.bridgeConnected = d.observationConnected;
    timeline.selectionValid = d.selectionValid;
    timeline.selectionSec = d.selectionSec;
    if (d.liveScore)
    {
        timeline.scoreTempoValid = true;
        timeline.scoreBpm = d.liveBpm;
        timeline.scoreMeterValid = true;
        timeline.scoreBeats = d.liveBeats;
        timeline.scoreDenominator = d.liveDenominator;
        timeline.sharedScoreTimeSigChanges = d.liveChangesView;
        timeline.sharedScoreMeasures = d.liveMeasuresView;
        timeline.sharedScoreTempos = d.liveTemposView;
    }

    // A MuseSync-patched MuseScore publishes this record directly from
    // Seq::process(). It is the same class of data the VST3 build receives from
    // MuseScore 4: authoritative transport state and the sample-clocked score
    // coordinate. Never blend it with a stale UIA estimate.
    if (nativeConnected)
    {
        if (!d.haveCapabilityPublication ||
            !d.publishedNativeCapability ||
            now - d.lastCapabilityPublishMs >= 2000)
        {
            publishScoreBridgeCapability (true, now);
            d.haveCapabilityPublication = true;
            d.publishedNativeCapability = true;
            d.lastCapabilityPublishMs = now;
        }
        if (d.nativeSeekPending)
        {
            const bool acknowledged =
                native.seekRevision > d.nativeSeekStartRevision ||
                std::abs (native.scoreSeconds - d.nativeSeekTargetSec) <= 0.02;
            const bool expired = d.nativeSeekDeadlineMs &&
                motionNow >= d.nativeSeekDeadlineMs;
            if (acknowledged || expired)
            {
                d.nativeSeekPending = false;
                d.nativeSeekDeadlineMs = 0;
            }
        }
        const bool freshRevision = !d.nativeTransportHaveLast ||
            native.seekRevision != d.nativeTransportSeekSeen ||
            native.scoreSeconds < d.nativeTransportLastScoreSec - 0.02;
        timeline.playheadValid = true;
        timeline.playheadSec = native.scoreSeconds;
        timeline.playing =
            native.playing && !native.countIn && !d.nativeSeekPending;
        timeline.inferredTransport = false;
        timeline.tempoValid = timeline.scoreTempoValid;
        timeline.bpm = timeline.scoreBpm;
        timeline.timeSigValid = timeline.scoreMeterValid;
        timeline.beatsPerBar = timeline.scoreBeats;
        timeline.beatDenominator = timeline.scoreDenominator;
        if (freshRevision)
        {
            ++d.hostJumpGeneration;
            d.nativeTransportSeekSeen = native.seekRevision;
        }
        timeline.seekRevision = d.hostJumpGeneration;
        timeline.seekPending =
            timeline.seekRevision > d.consumedHostJumpGeneration;
        d.nativeTransport = true;
        d.nativeTransportSample = native;
        d.nativeTransportHaveLast = true;
        d.nativeTransportLastScoreSec = native.scoreSeconds;
        d.hostPlaying = timeline.playing;
        d.hostTransportExplicit = true;
        d.stoppedScoreSec = native.scoreSeconds;
        d.stoppedScoreValid = true;
        d.timeline = timeline;
        d.timelineFrameSequence = d.hostFrameSequence;
        d.timelineStampMs = motionNow;
        d.timelineCached = true;
        return d.timeline;
    }
    if (d.nativeTransport)
    {
        if (!d.haveCapabilityPublication || d.publishedNativeCapability ||
            now - d.lastCapabilityPublishMs >= 2000)
        {
            publishScoreBridgeCapability (false, now);
            d.haveCapabilityPublication = true;
            d.publishedNativeCapability = false;
            d.lastCapabilityPublishMs = now;
        }
        // The patched host disappeared (closed or restarted). Drop its exact
        // transport before allowing the slower stock fallback to resume.
        d.nativeTransport = false;
        d.nativeTransportHaveLast = false;
        d.nativeTransportSeekSeen = 0;
        d.nativeTransportLastScoreSec = 0.0;
        d.nativeSeekPending = false;
        d.nativeSeekDeadlineMs = 0;
        d.desiredPlaying.store (false, std::memory_order_release);
        d.followActive = false;
        d.hostPlaying = false;
        d.hostTransportExplicit = false;
        d.hostClock.reset ();
        d.transport.reset ();
        d.timelineCached = false;
    }

    // Live playhead from the host's status readout.
#if defined(MUSESYNC_MS3_OFFLINE_TEST)
    PlayheadSample sample {};
#else
    PlayheadSample sample = d.playhead.sample ();
#endif
    double rawSec = 0.0;   // the straight reading, before interpolation
    bool sawtooth = false;
    bool hostDiscontinuity = false;
    if (sample.valid)
    {
        // Convert bar:beat:tick into seconds from the score start using the same
        // grid the waveform uses, so both agree by construction.
        GridMetadata grid;
        grid.bpm = d.liveScore ? d.liveBpm : d.bpm;
        if (!(grid.bpm >= 1.0f && grid.bpm <= 1000.0f)) grid.bpm = 120.0f;
        grid.beats = normalizeBeatsPerBar (d.liveScore ? d.liveBeats : d.beatsPerBar, 4);
        grid.denominator = normalizeBeatDenom (d.liveScore ? d.liveDenominator : d.denominator, 4);
        if (d.liveScore)
        {
            grid.sharedChanges = d.liveChangesView;
            grid.sharedMeasures = d.liveMeasuresView;
            grid.sharedTempos = d.liveTemposView;
        }
        else
        {
            grid.changes = d.timeSigChanges;
        }

        // A tempo or meter edit changes the meaning of the same readout. Do
        // not interpret that coordinate change as an actual host seek or step.
        if (d.haveHostSeconds && !d.barCache.matches (grid))
        {
            d.haveHostSeconds = false;
            d.hostClock.resetPosition ();
            d.backstepFilter.reset ();
        }
        timeline.playheadValid = true;
        rawSec = d.barCache.secondsAt (grid, sample);

        const bool freshRaw = !d.haveRawPosition ||
            sample.bar != d.lastRawBar || sample.beat != d.lastRawBeat ||
            sample.tick != d.lastRawTick;
        d.haveRawPosition = true;
        d.lastRawBar = sample.bar;
        d.lastRawBeat = sample.beat;
        d.lastRawTick = sample.tick;
        // While the exact seek result is authoritative, a pre-seek status label
        // is not a transport event at all. Ignore it until UIA reaches/passes
        // the selected tick or the bounded hold expires. Otherwise one stale
        // sample can both flip the transport and arm a second backwards seek
        // after the ACK.
        bool holdingStaleSeekSample = false;
        double observedSec = rawSec;
        bool observationFresh = freshRaw;
        if (d.hostCommandHoldStaleSample &&
            d.hostCommandTargetSec >= 0.0)
        {
            const double targetSec = d.hostCommandTargetSec;
            const bool expired = d.hostCommandStaleUntilMs &&
                motionNow >= d.hostCommandStaleUntilMs;
            if (expired)
            {
                d.hostCommandHoldStaleSample = false;
                d.hostCommandStaleUntilMs = 0;
            }
            else
            {
                holdingStaleSeekSample = true;
                observedSec = targetSec;
                // A changed stale label is still not progress. Keep the same
                // synthetic checkpoint so transport cannot infer a Play edge.
                observationFresh = false;
            }
        }
        const bool stepped = d.haveHostSeconds &&
            !holdingStaleSeekSample &&
            observedSec > d.lastHostSeconds + 1e-4;
        const double backStep = d.haveHostSeconds
            ? d.lastHostSeconds - observedSec : 0.0;
        sawtooth = d.backstepFilter.hold (
            observedSec, d.lastHostSeconds, d.haveHostSeconds, motionNow);
        const bool jumpedBack =
            !holdingStaleSeekSample && backStep > 0.05 && !sawtooth;
        const bool ignoreTransientStop =
            d.hostCommandTransportGraceUntilMs &&
            motionNow < d.hostCommandTransportGraceUntilMs &&
            d.hostCommandHoldStaleSample && d.lastCommandPlaying;
        const bool explicitTransportValid =
            sample.transportValid && !ignoreTransientStop;
        timeline.playing = d.transport.update (
            stepped, jumpedBack, motionNow, explicitTransportValid,
            ignoreTransientStop ? true : sample.playing,
            kInferredTransportHoldMs);
        if (ignoreTransientStop && !sample.playing)
        {
            // MuseScore can leave the old Off state visible for a few polls
            // after the bridge has already selected and resumed.
            timeline.playing = true;
        }
        timeline.inferredTransport = !sample.transportValid;
        if (explicitTransportValid)
        {
            // After a confirmed stop, the exact coordinate may be repeated
            // once while MuseScore starts playback. Do not let that old Off
            // state override the explicit TogglePattern Play that follows it.
            const bool exactStoppedRelease =
                d.stoppedPositionSettled && d.stoppedScoreValid &&
                std::abs (d.stoppedScoreSec - observedSec) <= 0.02;
            if (sample.playing || !exactStoppedRelease)
                d.hostKnownStopped = !sample.playing;
        }
        // Remembered for requestHostSeek(), which runs on the UI thread at a
        // moment when no fresh timeline exists. Stale by at most one timer
        // tick, which is far shorter than the 600 ms a seek takes anyway.
        d.hostPlaying = timeline.playing;
        d.hostTransportExplicit = explicitTransportValid;

        if (!holdingStaleSeekSample)
            timeline.playheadSec = d.hostClock.update (
                observedSec, stepped, jumpedBack, sawtooth, timeline.playing,
                explicitTransportValid, motionNow, sample.ageSec, observationFresh);
        else
            timeline.playheadSec = d.hostCommandTargetSec +
                (timeline.playing && motionNow >= d.lastFollowMs
                     ? static_cast<double> (motionNow - d.lastFollowMs) * 0.001
                     : 0.0);
        if (holdingStaleSeekSample)
        {
            // The acknowledgement may arrive after the bridge has already
            // resumed playback, so the status label can still hold the
            // coordinate observed before the command. Project the exact target
            // through the local clock and never expose the stale label.
            if (timeline.playing)
                d.hostClock.startAt (d.hostCommandTargetSec, motionNow);
            else
                d.hostClock.pauseAt (d.hostCommandTargetSec, motionNow);
            d.lastHostSeconds = d.hostCommandTargetSec;
            d.haveHostSeconds = true;
            d.hostClock.takeJump ();
        }
        if (d.hostClock.takeJump ())
        {
            // Increment a generation here, while the discontinuity is
            // authoritative. chaseHost() transfers only the final visible
            // coordinate to the device thread, so several observations made
            // while the user is dragging collapse into one seek.
            ++d.hostJumpGeneration;
            hostDiscontinuity = true;
        }
        if (!timeline.playing)
        {
            d.stoppedScoreSec = timeline.playheadSec;
            d.stoppedScoreValid = true;
        }
    }
    // Track the raw reading, not the interpolated value, so the next comparison
    // detects real steps rather than the estimate catching up to it.
    if (sample.valid && !sawtooth) d.lastHostSeconds = rawSec;
    d.haveHostSeconds = sample.valid;
    if (!sample.valid)
    {
        if (d.stoppedScoreValid && !d.hostPlaying)
        {
            // The status label is temporarily unavailable (selection restore,
            // accessibility re-resolve, score tab switch). Keep the stopped
            // score position instead of publishing 0. A brief disconnect is not
            // a stop transition and must not enable a replay from the start.
            timeline.playheadValid = true;
            timeline.playheadSec = d.stoppedScoreSec;
            timeline.playing = false;
        }
        d.hostPlaying = false;
        d.hostTransportExplicit = false;
        d.hostClock.reset ();
        d.transport.disconnect ();
        d.backstepFilter.reset ();
        d.haveRawPosition = false;
    }

    timeline.tempoValid = timeline.scoreTempoValid;
    timeline.bpm = timeline.scoreBpm;
    timeline.timeSigValid = timeline.scoreMeterValid;
    timeline.beatsPerBar = timeline.scoreBeats;
    timeline.beatDenominator = timeline.scoreDenominator;
    // While the host is stopped, a new score selection becomes the visible
    // playhead. During playback the status readout wins, so an old selection
    // can never drag the accompaniment backwards.
    const bool selectionWasUnknown = !d.selectionTimelineKnown;
    const bool applyingSelection = !timeline.playing && d.selectionValid &&
        !d.hostCommandHoldStaleSample;
    const bool selectionChanged = d.selectionObservationChanged && d.selectionValid &&
        (selectionWasUnknown ||
         std::abs (d.selectionSec - d.selectionTimelineSeconds) > 1e-4);
    const double visibleScoreSec = selectionChanged
        ? d.selectionSec : timeline.playheadSec;
    // A selection is a user-authored stopped coordinate, just like the score
    // cursor. Apply it only on the first observation or when its value really
    // changes. Heartbeat re-reads and invalid/recover bounces must never pull a
    // stable stopped position back to an old note.
    if (applyingSelection && selectionChanged)
    {
        if (timeline.playheadValid &&
            std::abs (timeline.playheadSec - visibleScoreSec) > 1e-4)
            hostDiscontinuity = true;
        timeline.playheadValid = true;
        timeline.playheadSec = visibleScoreSec;
        // A selection is the only source of a stopped coordinate when UIA has
        // no sample (for example while the score is loading or accessibility is
        // being re-resolved). Persist it now; otherwise the very next heartbeat
        // with unchanged selection would clear the visible playhead again.
        d.stoppedScoreSec = visibleScoreSec;
        d.stoppedScoreValid = true;
        d.selectionTimelineSeconds = d.selectionSec;
        d.selectionTimelineKnown = true;
    }
    else if (d.hostCommandHoldStaleSample)
    {
        // The bridge writes MP1 after the selection. It can still be the same
        // value as the destination, but it must not replace the exact ACK
        // coordinate with a stale or remapped stopped selection.
        timeline.playheadValid = true;
        timeline.playheadSec = d.hostCommandTargetSec;
    }
    if (hostDiscontinuity)
        ++d.hostJumpGeneration;
    timeline.seekRevision = d.hostJumpGeneration;
    timeline.seekPending =
        timeline.seekRevision > d.consumedHostJumpGeneration;
    d.timeline = timeline;
    d.timelineFrameSequence = d.hostFrameSequence;
    d.timelineStampMs = motionNow;
    d.timelineCached = true;
    return d.timeline;
}

Ms3Backend::HostSeekResult Ms3Backend::requestHostSeek (double scoreSeconds)
{
    auto& d = *m_impl;
    if (!std::isfinite (scoreSeconds) || scoreSeconds < 0.0 ||
        scoreSeconds > 86400.0)
        return HostSeekResult::Invalid;
    if (d.nativeTransport)
    {
        if (!ms3::clientBridgeRequestSeek (scoreSeconds, d.hostPlaying))
            return HostSeekResult::BridgeUnavailable;
        d.nativeSeekPending = true;
        d.nativeSeekTargetSec = scoreSeconds;
        d.nativeSeekStartRevision = d.nativeTransportSeekSeen;
        d.nativeSeekDeadlineMs = ::GetTickCount64 () + kHostCommandTimeoutMs;
        d.desiredPlaying.store (false, std::memory_order_release);
        d.lastCommandValid = true;
        d.lastCommandPlaying = d.hostPlaying;
        d.lastCommandScoreSec = scoreSeconds;
        d.hostCommandPending = false;
        d.hostCommandHoldStaleSample = false;
        d.stoppedScoreSec = scoreSeconds;
        d.stoppedScoreValid = true;
        const uint64_t seekNow =
            d.seekRevision.fetch_add (1, std::memory_order_acq_rel) + 1;
        d.hostSeek.publish (scoreSeconds + d.player.startOffsetSec (), false,
                            seekNow, d.devicePreRollFrames);
        d.haveFollowAnchor = false;
        d.followActive = false;
        d.lastFollowMs = 0;
        d.timelineCached = false;
        return HostSeekResult::Scheduled;
    }
    const uint64_t now = scoreBridgeNowMs ();
    if (d.lastHostCommandMs && now >= d.lastHostCommandMs &&
        now - d.lastHostCommandMs < kHostCommandCooldownMs)
        return HostSeekResult::Cooldown;
    // Pass the transport state through: the bridge has to decide whether to
    // stop before moving the selection, and `play` is a toggle, so a blind stop
    // would start a stopped host.
    std::string commandId;
    std::string liveSession;
    {
        std::lock_guard<std::mutex> lock (d.liveSessionMutex);
        liveSession = d.liveSession;
    }
    if (liveSession.empty () ||
        !requestScoreSeek (scoreSeconds, now, d.hostPlaying, liveSession,
                           &commandId))
        return HostSeekResult::BridgeUnavailable;
    d.hostCommandId = std::move (commandId);
    d.lastHostCommandMs = now;
    // The command bridge stops the host and resumes it according to the
    // transport hint. Until the bridge acknowledges the new coordinate, the
    // old UIA sample must not start or seek the accompaniment.
    d.desiredPlaying.store (false, std::memory_order_release);
    d.lastCommandValid = true;
    d.lastCommandPlaying = d.hostPlaying;
    d.lastCommandScoreSec = scoreSeconds;
    d.hostCommandPending = true;
    d.hostCommandUserStopped = false;
    d.hostCommandAckSeen = false;
    d.hostCommandExtendedAck = false;
    d.hostCommandAckMs = 0;
    d.hostStopSignalSent = false;
    d.hostCommandTargetSec = -1.0;
    d.hostCommandHoldStaleSample = false;
    d.hostCommandStaleUntilMs = 0;
    d.hostCommandTransportGraceUntilMs = 0;
    d.hostCommandAckHostValid = false;
    const uint64_t seekNow =
        d.seekRevision.fetch_add (1, std::memory_order_acq_rel) + 1;
    d.hostSeek.publish (scoreSeconds + d.player.startOffsetSec (), false,
                        seekNow, d.devicePreRollFrames);
    d.haveFollowAnchor = false;
    d.followActive = false;
    d.lastFollowMs = 0;
    d.timelineCached = false;
    // The host will jump; re-read immediately rather than dragging past it.
    d.playhead.invalidate ();
    d.haveHostSeconds = false;
    return HostSeekResult::Scheduled;
}

void Ms3Backend::chaseHost (double hostScoreSeconds, bool hostPlaying,
                            uint64_t hostJumpRevision)
{
    auto& d = *m_impl;
    const uint64_t motionNow = ::GetTickCount64 ();
    if (!d.loaded) return;
    const bool wasDesiredPlaying =
        d.desiredPlaying.load (std::memory_order_acquire);
    const bool validPosition =
        std::isfinite (hostScoreSeconds) && hostScoreSeconds >= 0.0;
    // chaseHost() is the single transport-entry point for both the real UIA
    // timeline and offline callers. Keep requestHostSeek() from reading a
    // transport value left behind by an earlier timeline frame.
    if (hostPlaying && validPosition) d.hostPlaying = true;
    else if (!hostPlaying) d.hostPlaying = false;
    const double offset = d.player.startOffsetSec ();
    const double target = validPosition ? hostScoreSeconds + offset : 0.0;
    const uint64_t revision =
        hostJumpRevision ? hostJumpRevision : d.hostJumpGeneration;

    const ms3::BridgeTransport nativeTransport = d.nativeTransportSample;
    if (d.nativeTransport)
    {
        if (d.nativeSeekPending)
        {
            // The old native sample is still authoritative for "stopped", but
            // it is not evidence that the host completed the requested seek.
            d.desiredPlaying.store (false, std::memory_order_release);
            d.followActive = false;
            return;
        }
        if (!hostPlaying || !validPosition)
        {
            d.desiredPlaying.store (false, std::memory_order_release);
            d.followActive = false;
            if (validPosition)
            {
                const bool alreadySettled = !wasDesiredPlaying &&
                    d.stoppedPositionSettled && d.stoppedScoreValid &&
                    std::abs (d.stoppedScoreSec - hostScoreSeconds) <= 1e-5 &&
                    revision <= d.consumedHostJumpGeneration;
                if (!alreadySettled)
                {
                    const uint64_t seekNow =
                        d.seekRevision.fetch_add (1, std::memory_order_acq_rel) + 1;
                    d.hostSeek.publish (target, false, seekNow, 0);
                    d.stoppedScoreSec = hostScoreSeconds;
                    d.stoppedScoreValid = true;
                    d.stoppedPositionSettled = true;
                    d.stoppedEdgeMs = motionNow;
                    d.consumedHostJumpGeneration =
                        std::max (d.consumedHostJumpGeneration, revision);
                }
            }
            return;
        }
        const bool mustSeek = !d.followActive ||
            revision > d.consumedHostJumpGeneration;
        // Once anchored, the patched host advances on the same audio clock as
        // the accompaniment. The native sample itself supplies a continuous
        // coordinate, so ordinary UI observations must not restart the audio.
        if (mustSeek)
        {
            const uint64_t seekNow =
                d.seekRevision.fetch_add (1, std::memory_order_acq_rel) + 1;
            d.hostSeek.publish (nativeTransport.scoreSeconds + offset, true,
                                seekNow, d.devicePreRollFrames);
        }
        d.consumedHostJumpGeneration =
            std::max (d.consumedHostJumpGeneration, revision);
        d.desiredPlaying.store (true, std::memory_order_release);
        d.followActive = true;
        d.lastFollowScoreSec = hostScoreSeconds;
        d.lastFollowMs = motionNow;
        d.followAnchorSec = hostScoreSeconds;
        d.followAnchorMs = motionNow;
        d.haveFollowAnchor = true;
        d.stoppedScoreSec = hostScoreSeconds;
        d.stoppedScoreValid = true;
        return;
    }

    // While a host seek is in flight, its first stale UIA coordinate and a
    // rapid second click both belong to the old observation. The new command's
    // target wins until the host reports that coordinate or real motion.
    if (d.hostCommandPending)
    {
        const uint64_t commandNow = scoreBridgeNowMs ();
        // The bridge has no transport API and normally waits 600 ms before
        // selecting. The player's separate UIA observer can publish the actual
        // Stop edge for this command, so the bridge finishes as soon as the
        // host has really stopped instead of guessing from a fixed delay.
        if (d.lastCommandPlaying && !hostPlaying && validPosition &&
            d.hostTransportExplicit && !d.hostStopSignalSent)
        {
            d.hostStopSignalSent =
                signalScoreStopped (d.hostCommandId);
        }
        else if (d.lastCommandPlaying && !hostPlaying && validPosition &&
                 d.hostTransportExplicit && d.hostStopSignalSent &&
                 !d.hostCommandUserStopped)
        {
            // After the command's own stop edge, another explicit Off is an
            // independent user Stop. Publish a new transport generation so
            // QML cancels the pending resume. Do this before an ACK lookup in
            // this same frame, because ACK application can clear the command.
            d.hostCommandUserStopped =
                signalScoreTransportStop (commandNow);
        }
        ScoreCommandAck ack;
        if (readScoreCommandAck (d.hostCommandId, ack))
        {
            d.hostCommandAckSeen = true;
            d.hostCommandAckMs = commandNow;
            d.hostCommandAckHostValid = validPosition;
            if (validPosition) d.hostCommandAckHostSec = hostScoreSeconds;
            if (ack.status == "ok" && ack.selectedTick >= 0 && ack.division > 0)
            {
                d.hostCommandExtendedAck = true;
                // Selection snaps to the nearest playable element. That tick,
                // not the old UIA status-bar sample, is the authoritative new
                // coordinate. Convert it through the same live tempo map.
                const float tempoBpm =
                    d.liveScore && d.liveBpm >= 1.0f && d.liveBpm <= 1000.0f
                        ? d.liveBpm : d.bpm >= 1.0f && d.bpm <= 1000.0f ? d.bpm : 120.0f;
                static const std::vector<TempoChange> emptyTempoChanges;
                const auto& tempoChanges = d.liveScore
                    ? (d.liveTemposView ? *d.liveTemposView : emptyTempoChanges)
                    : d.tempos;
                const TempoTimeline tempo (tempoBpm, tempoChanges);
                const double actual =
                    tempo.secondsAtQuarter (static_cast<double> (ack.selectedTick) /
                                            static_cast<double> (ack.division));
                if (std::isfinite (actual) && actual >= 0.0)
                {
                    d.hostCommandTargetSec = actual;
                    d.stoppedScoreSec = actual;
                    d.stoppedScoreValid = true;
                    // This acknowledgement can only arrive after the bridge
                    // has completed its stop/select/resume sequence. Re-anchor
                    // the abstract clock to the same exact coordinate immediately;
                    // otherwise hostTimeline() can briefly qualify the frozen
                    // pre-seek UIA label as a new seek before the 20 Hz poll.
                    if (d.lastCommandPlaying)
                        d.hostClock.startAt (actual, motionNow);
                    else
                        d.hostClock.pauseAt (actual, motionNow);
                    d.lastHostSeconds = actual;
                    d.haveHostSeconds = true;
                    d.hostPlaying = d.lastCommandPlaying;
                    // Direct backend tests call chaseHost() without a UIA
                    // sample, so they must not look like a verified button
                    // state. The real hostTimeline() path sets this separately.
                    d.hostTransportExplicit = false;
                    d.backstepFilter.reset ();
                    if (d.lastCommandPlaying)
                        d.transport.reset ();
                    if (d.hostCommandUserStopped)
                    {
                        d.lastCommandPlaying = false;
                        d.desiredPlaying.store (false, std::memory_order_release);
                        d.followActive = false;
                        d.lastFollowMs = 0;
                        d.hostKnownStopped = true;
                    }
                    // Make the stop-edge snapshot immediately visible to a
                    // following chaseHost() call. Without this flush the backend
                    // can process a real Stop against the pre-command snapshot,
                    // then undo the exact ACK on the next poll.
                    d.timelineCached = false;
                    // The QML bridge publishes MP1 immediately after this ack;
                    // record the same value as the stopped coordinate so the
                    // old status label cannot flash back before the background
                    // reader receives the next generation.
                    d.selectionTimelineSeconds = actual;
                    d.selectionTimelineKnown = true;
                    // The selected tick is authoritative even when UIA still
                    // shows the pre-seek coordinate. Apply it immediately and
                    // keep that stale sample out of the audio path until the
                    // host label catches up or the bounded wait expires.
                    const uint64_t seekNow =
                        d.seekRevision.fetch_add (
                            1, std::memory_order_acq_rel) + 1;
                    d.hostSeek.publish (
                        actual + d.player.startOffsetSec (),
                        d.lastCommandPlaying, seekNow, d.devicePreRollFrames);
                    // This publish is already the exact ACK seek. Mark its
                    // generation consumed before normal stop handling runs, so
                    // the same coordinate cannot produce a second unrelated
                    // seek revision in the very next 20 Hz poll.
                    d.stoppedScoreSec = actual;
                    d.stoppedScoreValid = true;
                    d.followAnchorSec = actual;
                    d.followAnchorMs = motionNow;
                    d.haveFollowAnchor = true;
                    d.stoppedPositionSettled = true;
                    d.consumedHostJumpGeneration = d.hostJumpGeneration;
                    d.hostKnownStopped = false;
                    d.desiredPlaying.store (d.lastCommandPlaying,
                                            std::memory_order_release);
                    d.followActive = d.lastCommandPlaying;
                    d.lastFollowScoreSec = actual;
                    d.lastFollowMs = motionNow;
                    d.haveFollowAnchor = d.lastCommandPlaying;
                    d.followAnchorSec = actual;
                    d.followAnchorMs = motionNow;
                    d.hostCommandApplied = true;
                    d.hostCommandHoldStaleSample = true;
                    d.hostCommandStaleUntilMs =
                        motionNow + kHostCommandTimeoutMs;
                    d.hostCommandTransportGraceUntilMs =
                        motionNow + std::min<uint64_t> (
                            kHostCommandTimeoutMs, kHostResumeEdgeGraceMs);
                    // The resume edge comes from the command that was accepted,
                    // not from any stale TogglePattern observed while the host
                    // was stopping. Unlock the inferred Play so a host that
                    // exposes no readable button can still resume.
                    if (!d.lastCommandPlaying) d.hostKnownStopped = false;
                    // The exact ACK defines the one legitimate first resumed
                    // sample. A late ACK followed by a real Stop may make UIA
                    // expose that same sample once more as Play; it must be
                    // rejected as stale, while the next advancing tick starts
                    // the accompaniment from the confirmed stop coordinate.
                    if (!d.lastCommandPlaying) d.stoppedPositionSettled = true;
                    // ACK files are level-triggered and remain on disk until
                    // the next command overwrites them. Do not leave the
                    // command pending after applying this ACK, otherwise every
                    // subsequent poll re-applies the same seek and suppresses
                    // the first genuine resume indefinitely.
                    d.lastHostCommandMs = 0;
                    d.hostCommandPending = false;
                    d.hostCommandAckSeen = d.hostCommandExtendedAck =
                        d.hostCommandApplied = false;
                    // The ACK already applied the exact coordinate and transport.
                    // Do not let this same pass reinterpret the pre-seek UIA
                    // sample and undo that resume.
                    return;
                }
            }
            if (ack.status != "ok")
            {
                // Definite failures release immediately. An old successful
                // bridge without a tick keeps waiting for a real UIA movement;
                // it must never accept the coordinate frozen before the seek.
                d.hostCommandPending = false;
            }
        }
        // A successful result is only a receipt. MuseScore may still be
        // finishing its asynchronous stop and the status label can continue
        // showing the pre-seek coordinate. Wait for the selected target or for
        // movement that occurred after the acknowledgement; use the normal
        // availability timeout only for a bridge that never replies.
        const bool extendedAck = d.hostCommandAckSeen &&
            d.hostCommandExtendedAck && d.hostCommandAckMs;
        const bool ackResolved = extendedAck && d.hostCommandApplied;
        if (ackResolved)
        {
            // A delayed ACK is data, not a silent command expiry. Once audio
            // has moved to the exact tick, stale-label suppression and the
            // accepted resume state must stay intact while UIA catches up.
            d.hostCommandPending = false;
            d.hostCommandAckSeen = d.hostCommandExtendedAck =
                d.hostCommandApplied = false;
            d.lastHostCommandMs = 0;
        }
        else if (!d.hostCommandAckSeen &&
                 commandNow >= d.lastHostCommandMs &&
                 commandNow - d.lastHostCommandMs >
                    kHostCommandTimeoutMs + kHostCommandLateAckWaitMs)
        {
            // The QML bridge is closed or the command never reached it. By now
            // both the normal and late-ACK windows have expired, so release the
            // command and resume following from the next authoritative sample.
            // Until this point the pending branch above emitted silence rather
            // than trusting the frozen pre-seek UIA coordinate.
            d.hostCommandPending = false;
            d.hostCommandAckSeen = d.hostCommandExtendedAck =
                d.hostCommandApplied = false;
            d.hostCommandHoldStaleSample = false;
            d.hostCommandStaleUntilMs = 0;
            d.hostCommandTargetSec = -1.0;
            d.hostCommandTransportGraceUntilMs = 0;
                    d.stoppedPositionSettled = false;
                    d.haveFollowAnchor = false;
            d.hostKnownStopped = d.hostTransportExplicit && !d.hostPlaying;
            d.lastHostCommandMs = 0;
        }
        else if (d.hostCommandAckSeen && d.hostCommandAckMs &&
                 commandNow >= d.hostCommandAckMs &&
                 commandNow - d.hostCommandAckMs > kHostCommandTimeoutMs)
        {
            // End command settling, but keep the exact coordinate as the last
            // valid observation. No stale UIA sample may be applied after this
            // timeout: doing so was the source of seek-back/restart loops.
            d.hostCommandPending = false;
            d.hostCommandAckSeen = d.hostCommandExtendedAck =
                d.hostCommandApplied = false;
            d.lastHostCommandMs = 0;
            d.hostCommandHoldStaleSample = d.hostCommandTargetSec >= 0.0;
            d.hostCommandStaleUntilMs = d.hostCommandHoldStaleSample
                ? commandNow + kHostCommandTimeoutMs : 0;
            d.hostCommandTransportGraceUntilMs =
                d.lastCommandPlaying
                    ? d.hostCommandStaleUntilMs
                    : 0;
        }
        if (d.hostCommandPending)
        {
            // Before an acknowledgement, hold audio until the exact target is
            // known. After an extended acknowledgement the audio already
            // follows that target; only the stale UIA label is ignored.
            if (!d.hostCommandApplied)
                d.desiredPlaying.store (false, std::memory_order_release);
            else if (!validPosition ||
                      (!hostPlaying &&
                       (!d.hostCommandTransportGraceUntilMs ||
                        commandNow >= d.hostCommandTransportGraceUntilMs)))
            {
                d.desiredPlaying.store (false, std::memory_order_release);
                d.hostCommandPending = false;
                d.hostCommandAckSeen = d.hostCommandExtendedAck =
                    d.hostCommandApplied = false;
                d.hostCommandHoldStaleSample = false;
                d.hostCommandStaleUntilMs = 0;
            }
            return;
        }
    }

    if (d.endHoldActive)
    {
        if (!hostPlaying || !validPosition)
        {
            // An explicit Stop proves that the next Play is a new user action,
            // rather than the host's old checked state surviving the EOS.
            d.endHoldActive = false;
        }
        else if (revision > d.consumedHostJumpGeneration ||
                 hostScoreSeconds < d.endHoldScoreSec - 0.05)
        {
            // A loop or an actual backward score jump is a genuine new start.
            d.endHoldActive = false;
        }
        else
        {
            // This includes a small forward UIA reading at/after the final
            // note. Replaying a finished recording from an old sample caused
            // the stop -> repeated-audio loop this guard is here to prevent.
            d.desiredPlaying.store (false, std::memory_order_release);
            return;
        }
    }

    if (!hostPlaying || !validPosition)
    {
        // Once a command is no longer pending, an explicit Play -> Stop edge is
        // a real user Stop. Publish a fresh generation before muting so a QML
        // seek that happens to finish on this same frame cannot restore the
        // transport the user just stopped. The seek's own internal Stop is
        // handled inside the pending branch above and never reaches here.
        // chaseHost() is also called by the stock backend with an explicit
        // transport sample, but direct callers and tests use Play -> Stop
        // without a UIA TogglePattern. The pending command branch above has
        // already consumed the seek's own internal Stop, so any Stop reaching
        // here is independent of that command and must supersede a pending QML
        // resume. Requiring an extra UIA flag made direct callers silently fail
        // to publish the Stop generation.
        if (wasDesiredPlaying && validPosition)
            signalScoreTransportStop (scoreBridgeNowMs ());
        d.desiredPlaying.store (false, std::memory_order_release);
        d.followActive = false;
        d.lastFollowMs = 0;
        // Preserve the explicit-Off guard for real UIA samples, but do not
        // synthesize it from an unavailable/inferred transport. Direct callers
        // and hosts without a readable button must still be able to resume.
        d.hostKnownStopped = d.hostTransportExplicit && !hostPlaying;
        uint64_t seekNow = d.seekRevision.load (std::memory_order_acquire);
        if (validPosition)
        {
            // The stopped coordinate is the last confirmed semantic position,
            // not whichever stale/frozen UIA sample happened to arrive last.
            // requestHostSeek() clears haveFollowAnchor before an asynchronous
            // stop, so using only that flag made every repeated sample look
            // new and incremented the seek revision for the same coordinate.
            const double settledPosition = d.stoppedPositionSettled &&
                d.stoppedScoreValid ? d.stoppedScoreSec
                                    : d.followAnchorSec;
            const bool samePosition =
                (d.stoppedPositionSettled ? d.stoppedScoreValid
                                          : d.haveFollowAnchor) &&
                std::abs (settledPosition - hostScoreSeconds) <= 1e-5;
            const bool sameRevision = d.stoppedPositionSettled &&
                std::max (revision, d.hostJumpGeneration) <=
                    d.consumedHostJumpGeneration;
            // A real Stop must invalidate an audio packet that was already
            // playing even when the score coordinate did not move. Repeated
            // stopped polls see wasDesiredPlaying == false and stay quiet.
            if (!samePosition || !sameRevision)
            {
                seekNow = d.seekRevision.fetch_add (1, std::memory_order_acq_rel) + 1;
                d.hostSeek.publish (hostScoreSeconds + offset, false, seekNow,
                                    d.devicePreRollFrames);
                d.followAnchorSec = hostScoreSeconds;
                d.followAnchorMs = motionNow;
                d.haveFollowAnchor = true;
                d.stoppedPositionSettled = true;
                d.stoppedEdgeMs = motionNow;
                d.consumedHostJumpGeneration = revision;
                d.stoppedScoreSec = hostScoreSeconds;
                d.stoppedScoreValid = true;
            }
            else if (wasDesiredPlaying)
            {
                // A real Stop must invalidate an audio packet that was already
                // playing even when the exact coordinate has not moved. The
                // stopped anchor itself does not need another receive-side
                // seek; the device only has to retire the audible command.
                const uint64_t muteNow =
                    d.seekRevision.fetch_add (1, std::memory_order_acq_rel) + 1;
                d.hostSeek.publish (hostScoreSeconds + offset, false, muteNow,
                                    d.devicePreRollFrames);
                seekNow = muteNow;
            }
        }
        else
        {
            d.haveFollowAnchor = false;
            d.stoppedPositionSettled = false;
        }
        return;
    }

    // With a real transport button, a stopped host stays stopped until that
    // button reports Play. This is important while the bridge is moving the
    // selection: MuseScore can redraw the status label after a stop, and an
    // inferred position advance must never start the accompaniment by itself.
    if (d.hostKnownStopped)
    {
        const bool exactStoppedPoint =
            d.stoppedPositionSettled && d.stoppedScoreValid &&
            std::abs (d.stoppedScoreSec - hostScoreSeconds) <= 0.02;
        if (!exactStoppedPoint)
        {
            // Covered host buttons do not necessarily expose Play. Once the
            // first fresh sample after a confirmed Stop has advanced from the
            // exact stopped coordinate, that is a real Play edge; keep
            // rejecting resets back to the old start coordinate.
            d.hostKnownStopped = false;
        }
    }
    if (d.hostKnownStopped)
    {
        d.desiredPlaying.store (false, std::memory_order_release);
        d.followActive = false;
        d.lastFollowMs = 0;
        return;
    }

    const bool firstMotion = !d.followActive;
    const double elapsed = d.lastFollowMs && motionNow >= d.lastFollowMs
        ? static_cast<double> (motionNow - d.lastFollowMs) * 0.001 : 0.0;
    const double movement = d.followActive
        ? hostScoreSeconds - d.lastFollowScoreSec : 0.0;
    const bool confirmedJump = revision > d.consumedHostJumpGeneration;
    // `lastFollowScoreSec` is deliberately cleared after a late-ACK Stop. At
    // that point the exact stopped coordinate has already been seeked and must
    // serve as the restart point. Without this bridge, the first genuine Play
    // was compared against a stale value and rejected as a resume from zero.
    if (firstMotion && !d.haveFollowAnchor && d.stoppedScoreValid &&
        std::abs (d.stoppedScoreSec - hostScoreSeconds) <= 0.02)
    {
        d.haveFollowAnchor = true;
        d.followAnchorSec = d.stoppedScoreSec;
        d.followAnchorMs = motionNow;
        d.stoppedPositionSettled = true;
        d.consumedHostJumpGeneration = revision;
    }
    // At the first real resumed sample, the anchor should still be the exact
    // stop coordinate. Requiring a strictly advancing tick avoids accepting a
    // repeated stale Off/Play sample while also letting a normal 1/480-tick
    // resume start immediately instead of dropping the first few frames.
    const bool staleResume = firstMotion && d.haveFollowAnchor &&
        hostScoreSeconds <= d.followAnchorSec;
    // Direct callers such as tests bypass UIA. Keep a conservative fallback
    // for a clearly impossible one-tick movement, but never treat ordinary
    // 20 Hz stair-steps as a jump.
    const bool callerJump = d.followActive && d.lastFollowMs &&
        (movement < -0.05 ||
         movement > std::max (0.75, elapsed * 5.0 + 0.35));

    if (staleResume)
    {
        d.desiredPlaying.store (false, std::memory_order_release);
        d.lastFollowScoreSec = hostScoreSeconds;
        d.lastFollowMs = motionNow;
        return;
    }

    const bool mustSeek = firstMotion || confirmedJump || callerJump;
    d.desiredPlaying.store (true, std::memory_order_release);
    if (mustSeek)
    {
        const uint64_t seekNow =
            d.seekRevision.fetch_add (1, std::memory_order_acq_rel) + 1;
        d.hostSeek.publish (target, true, seekNow, d.devicePreRollFrames);
        d.consumedHostJumpGeneration = std::max (
            d.consumedHostJumpGeneration, revision);
        d.haveFollowAnchor = false;
        d.stoppedPositionSettled = false;
    }
    d.lastFollowScoreSec = hostScoreSeconds;
    d.lastFollowMs = motionNow;
    d.followActive = true;
}

//------------------------------------------------------------------------------
// Device rendering (MuseScore 3 companion only)
//------------------------------------------------------------------------------
bool Ms3Backend::renderForDevice (float* left, float* right, unsigned frames,
                                  double sampleRate)
{
    auto& d = *m_impl;
    if (!left || !right || frames == 0) return true;

    Ms3SeekChannel::Request seek;
    if (d.hostSeek.peekLatest (seek))
    {
        if (!d.player.trySeekTo (seek.seconds))
        {
            // A snapshot swap owns the Player lock. Leave the request pending
            // and emit silence; the next device callback retries without
            // blocking the realtime thread.
            std::fill (left, left + frames, 0.0f);
            std::fill (right, right + frames, 0.0f);
            return true;
        }
        if (d.hostSeek.publishedSequence () != seek.sequence)
        {
            // A newer Play/Pause/seek was published while trySeekTo() owned the
            // player lock. Do not let this older command overwrite it.
            std::fill (left, left + frames, 0.0f);
            std::fill (right, right + frames, 0.0f);
            return true;
        }
        d.hostSeek.commit (seek.sequence);
        d.preRollFrames = std::max (d.preRollFrames, seek.waitFrames);
        d.player.setPlaying (seek.playing);
        if (!seek.playing)
        {
            std::fill (left, left + frames, 0.0f);
            std::fill (right, right + frames, 0.0f);
            return true;
        }
    }

    const auto videoAudio = std::atomic_load (&d.videoAudio);
    if (videoAudio)
    {
        const bool playing = d.player.playing ();
        // A paused video must still emit silence. The VideoAudioStream render
        // path does not know Player's transport state and can otherwise make
        // the external audio continue after MuseScore has stopped.
        if (!playing)
        {
            std::fill_n (left, frames, 0.0f);
            std::fill_n (right, frames, 0.0f);
        }
        else
        {
            const size_t produced = videoAudio->render (
                left, right, frames, sampleRate, d.player.volume (), true);
            if (!produced && videoAudio->ended ())
            {
                // The WebView PCM capture has no decoder "end" event. Once its
                // finite ring drains while the host still reports Play, apply
                // the same natural-end hold used by file audio. Without this,
                // a stale status sample can replay an already-finished video.
                d.desiredPlaying.store (false, std::memory_order_release);
                d.endHoldActive = true;
                d.endHoldScoreSec = d.followActive
                    ? d.lastFollowScoreSec : d.stoppedScoreSec;
                d.followActive = false;
            }
        }
    }
    else
    {
        const uint64_t finishedBefore = d.player.finishedCount ();
        d.player.render (&left, &right, static_cast<uint32_t> (frames), sampleRate);
        if (d.player.finishedCount () != finishedBefore)
        {
            d.desiredPlaying.store (false, std::memory_order_release);
            d.endHoldActive = true;
            d.endHoldScoreSec = d.followActive
                ? d.lastFollowScoreSec : d.stoppedScoreSec;
            d.followActive = false;
        }
    }

    // Apply the silent pre-roll AFTER rendering. Doing it before player.render()
    // let the renderer overwrite the zeros, so the configured device lead-in
    // never actually reached WASAPI. The player has already advanced its read
    // position for these frames; that offset is the intended device-clock lead.
    if (d.preRollFrames)
    {
        const uint32_t fade = std::min<uint32_t> (
            d.preRollFrames, static_cast<uint32_t> (sampleRate * 0.005));
        for (uint32_t i = 0; i < frames && i < d.preRollFrames; ++i)
        {
            if (i >= fade)
            {
                left[i] = 0.0f;
                right[i] = 0.0f;
            }
            else
            {
                const float gain = fade
                    ? static_cast<float> (i) / static_cast<float> (fade)
                    : 1.0f;
                left[i] *= gain;
                right[i] *= gain;
            }
        }
        d.preRollFrames = frames >= d.preRollFrames
            ? 0 : d.preRollFrames - frames;
    }
    return true;
}

bool Ms3Backend::loadOnStartup (const std::wstring& path)
{
    if (path.empty ()) return false;
    const int size = ::WideCharToMultiByte (CP_UTF8, WC_ERR_INVALID_CHARS, path.data (),
                                            static_cast<int> (path.size ()), nullptr, 0,
                                            nullptr, nullptr);
    if (size <= 0) return false;
    std::string utf8 (static_cast<size_t> (size), '\0');
    if (::WideCharToMultiByte (CP_UTF8, WC_ERR_INVALID_CHARS, path.data (),
                               static_cast<int> (path.size ()), utf8.data (), size,
                               nullptr, nullptr) != size) return false;
    return loadFile (utf8);
}

} // namespace ap
