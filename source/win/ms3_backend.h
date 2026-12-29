//==============================================================================
// ms3_backend.h — MuseSync player backend for MuseScore 3
//
// Implements ap::PlugView::Backend so the existing Win32 UI (source/win/gui_win.cpp)
// and audio engine (source/player.cpp + audiofile) are reused unchanged.
//==============================================================================
#pragma once

#include "gui.h"
#include "pitchshift.h"
#include "win/ms3_audio_out.h"
#include "win/ms3_playhead.h"
#include "ui_theme.h"

#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
// windows.h defines min/max as macros, which breaks std::min/std::max below.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

namespace ap {

class Ms3Backend final : public PlugView::Backend
{
public:
    Ms3Backend ();
    ~Ms3Backend () override;
    Ms3Backend (const Ms3Backend&) = delete;
    Ms3Backend& operator= (const Ms3Backend&) = delete;

    //---- audio ------------------------------------------------------------
    bool loadFile (const std::string& path) override;
    void unloadFile () override;
    bool hasAudio () const override;
    double durationSec () const override;
    std::string currentPath () const override;
    std::string lastError () const override;
    void setVideoAudio (std::shared_ptr<VideoAudioStream> stream) override;
    std::shared_ptr<TempoAnalyzer> tempoAnalyzer () const override;
    void waveformPeaks (std::vector<float>& out, int buckets,
                        double fromSec, double toSec) const override;
    uint64_t lockDropCount () const override;

    //---- transport --------------------------------------------------------
    void setPlaying (bool value) override;
    bool playing () const override;
    void setLooping (bool value) override;
    bool looping () const override;
    void seekTo (double sec) override;
    double positionSec () const override;
    void setVolume (float value) override;
    float volume () const override;
    void setOffsetSec (float sec) override;
    float offsetSec () const override;

    //---- pitch ------------------------------------------------------------
    void setSemitones (int value) override;
    int semitones () const override;
    void setCents (int value) override;
    int cents () const override;
    bool pitchProcessing () const override;
    std::string pitchStatus () const override;

    //---- grid -------------------------------------------------------------
    void setGridBPM (float value) override;
    float gridBPM () const override;
    void setGridBeatsPerBar (int value) override;
    int gridBeatsPerBar () const override;
    void setGridBeatDenominator (int value) override;
    int gridBeatDenominator () const override;
    void setFollowScore (bool value) override;
    bool followScore () const override;
    bool loadScore (const std::string& path) override;
    std::string scorePath () const override;
    void setLiveScoreMetadata (float bpm, int beats, int denominator,
                              const std::vector<TimeSigChange>& changes,
                              const std::vector<MeasureOverride>& measures = {},
                              const std::vector<TempoChange>& tempos = {}) override;
    void setLiveScoreMetadataShared (
        float bpm, int beats, int denominator,
        std::shared_ptr<const std::vector<TimeSigChange>> changes,
        std::shared_ptr<const std::vector<MeasureOverride>> measures = {},
        std::shared_ptr<const std::vector<TempoChange>> tempos = {}) override;
    void clearLiveScoreMetadata () override;
    void setTheme (int value) override;
    int theme () const override;

    //---- view / meter changes --------------------------------------------
    void setViewState (double startSec, double spanSec) override;
    void getViewState (double& startSec, double& spanSec) const override;
    void getTimeSigChanges (std::vector<TimeSigChange>& out) const override;
    void setTimeSigChange (int bar, int beats, int denom) override;
    void clearTimeSigChange (int bar) override;

    //---- host timeline ----------------------------------------------------
    /// Reads the MuseScore 3 playhead and refreshes the bridge snapshot.
    /// Called from the UI timer; cheap when nothing changed.
    HostTimeline hostTimeline () const override;
    void beginHostFrame () override;
    void endHostFrame () override;
    /// The MuseScore 3 view can be reused by an ordinary VST3 build, so this
    /// source-local probe determines whether backend-owned bridge metadata is
    /// available. It is not part of the cross-platform Backend interface.
    static constexpr bool ownsMuseScore3Bridge () { return true; }

    /// Convenience for the UI: is a MuseScore 3 window being tracked?
    bool hostConnected () const;
    /// Title of the tracked host window, for the status line.
    std::wstring hostDescription () const;

    /// Follows transport edges and confirmed score jumps. Continuous audio is
    /// clocked by the output device; quantized UI readings never micro-seek it.
    void chaseHost (double hostScoreSeconds, bool hostPlaying,
                    uint64_t hostJumpRevision = 0) override;
    uint64_t seekRevision () const;

    enum class HostSeekResult
    {
        /// The request was accepted and is pending host/QML confirmation.
        Scheduled,
        /// The previous host command is still settling. The UI must ignore the
        /// click instead of falling back to a second, unversioned command.
        Cooldown,
        /// A malformed or out-of-range position.
        Invalid,
        /// The bridge snapshot could not be read; the host plugin is not ready.
        BridgeUnavailable
    };
    /// Requests a seek in the score through the bridge command channel.
    HostSeekResult requestHostSeek (double scoreSeconds);
    /// True when the running MuseScore build publishes its native Seq
    /// transport through the process-internal bridge.
    bool nativeTransportConnected () const;
    /// Starts the decoded-PCM pump used by a patched MuseScore 3.6.2 host.
    /// Returns true only when the audio mapping is currently attached. While
    /// false, the standalone player keeps its WASAPI fallback alive.
    bool ensureHostAudioProducer ();
    bool hostAudioProducerConnected () const;
    void stopHostAudioProducer ();
    /// Applies the same host-side PCM mix used by Seq::process(). Offline
    /// integration tests call it with the exact callback coordinate.
    void mixHostAudioBlock (float* interleavedStereo, std::uint32_t frames,
                            std::uint32_t sampleRate, double scoreSeconds,
                            bool playing);

    /// Renders one block for the player's own output device. This is what the
    /// VST3 build never needs: there the host calls the plugin's process().
    bool renderForDevice (float* left, float* right, unsigned frames, double sampleRate);
    /// Tell the renderer how many device frames precede the first audible
    /// packet after a seek. The player restarts WASAPI with a short silent
    /// pre-roll; otherwise shared-mode buffering makes the first audible block
    /// arrive late and labels continuous playback as a discontinuity.
    void setDevicePreRoll (uint32_t frames);

    /// Loads an accompaniment by path (used for a command-line argument).
    bool loadOnStartup (const std::wstring& path);

private:
    class ProducerPlayerAdapter;
    void requestPitchRender ();
    void pitchRenderLoop ();

    struct Impl;
    std::unique_ptr<Impl> m_impl;
};

/// Entry point used by the player executable.
int runMs3Player (HINSTANCE instance);

} // namespace ap
