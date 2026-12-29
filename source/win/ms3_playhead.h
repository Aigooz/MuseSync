//==============================================================================
// ms3_playhead.h — read MuseScore 3's live playback position from outside
//
// Why this exists: MuseScore 3 has no VST support and its QML plugin API
// exposes neither audio playback nor the playback cursor, so the companion
// player cannot ask the host for its position the way the VST3 build does.
//
// MuseScore keeps a status-bar readout of the form "bar:beat:tick" and refreshes
// it at ~20 Hz while playing (Seq::heartBeatTimeout -> MuseScore::setPos ->
// TimeSigMap::tickValues). That readout is exposed through Microsoft UI
// Automation as a Text element, and measured read latency is a few milliseconds,
// so it can drive the accompaniment grid and the score-follow view.
//
// Everything here degrades to "no position" when MuseScore is not running or
// accessibility returns nothing. The companion then cannot follow the host.
//==============================================================================
#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>

namespace ap {

/// A score position parsed from MuseScore 3's status readout.
struct PlayheadSample
{
    bool   valid = false;
    int    bar = 1;        ///< 1-based, as displayed
    int    beat = 1;       ///< 1-based within the bar
    int    tick = 0;       ///< ticks into the current beat
    /// Age of the position payload being returned. This is deliberately not
    /// the age of the latest successful UIA poll: MuseScore keeps the same
    /// bar:beat:tick text during long notes, and a poller cannot turn that old
    /// coordinate into a fresh host checkpoint.
    double ageSec = 0.0;
    bool   transportValid = false;
    bool   playing = false;
};

bool parseMs3Readout (const std::wstring& text, PlayheadSample& out);

/// Locates the readout once and caches the automation element. Safe to call
/// repeatedly on the same thread; re-resolves when the window or element changes.
class Ms3Playhead
{
public:
    Ms3Playhead ();
    ~Ms3Playhead ();
    Ms3Playhead (const Ms3Playhead&) = delete;
    Ms3Playhead& operator= (const Ms3Playhead&) = delete;

    /// True when a MuseScore 3 process with a readable position exists.
    bool available () const { return m_available; }

    /// Latest reading. Cheap enough to call from the 20 Hz UI timer; the
    /// underlying UIA call is only made when the cached value is stale.
    PlayheadSample sample ();

    /// Force the current reading to be treated as stale, so the next sample()
    /// re-reads. Call after the user seeks.
    void invalidate ();

    /// Last error text, for diagnostics.
    const std::wstring& lastError () const { return m_lastError; }

    /// Human-readable description of the host, for the status line.
    std::wstring hostDescription () const { return m_hostDescription; }

private:
    bool resolve ();
    void release ();
    bool read (PlayheadSample& out);

    bool m_available = false;
    bool m_resolved = false;
    std::wstring m_lastError;
    std::wstring m_hostDescription;
    uint64_t m_lastReadMs = 0;
    uint64_t m_lastElementCheckMs = 0;
    uint64_t m_positionChangedMs = 0;
    bool m_havePosition = false;
    int m_lastBar = 0;
    int m_lastBeat = 0;
    int m_lastTick = 0;
    PlayheadSample m_last;
    struct Impl;
    Impl* m_impl = nullptr;
};

/// UIA owns a separate MTA thread. Consumers only copy a timestamped mailbox;
/// a blocked host can never block painting or renew a stale Play indefinitely.
class Ms3AsyncPlayhead
{
public:
    using Source = std::function<PlayheadSample ()>;
    explicit Ms3AsyncPlayhead (Source source = {});
    ~Ms3AsyncPlayhead ();
    Ms3AsyncPlayhead (const Ms3AsyncPlayhead&) = delete;
    Ms3AsyncPlayhead& operator= (const Ms3AsyncPlayhead&) = delete;
    PlayheadSample sample ();
    bool available () const;
    std::wstring hostDescription () const;
    void invalidate ();
    /// Unit-level entry point for the mailbox. It keeps polling/provider
    /// freshness separate from position freshness, exactly as the real worker.
    PlayheadSample ingestForTest (const PlayheadSample& reading, uint64_t sampledAtMs);
    PlayheadSample sampleForTest (uint64_t nowMs);
    /// Whether a host-side Stop was actually observed. A stale mailbox after a
    /// temporary UIA stall must not be mistaken for a deliberate pause.
    bool sawExplicitStopForTest (uint64_t nowMs) const;

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
};

} // namespace ap
