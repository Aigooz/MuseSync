#include "ms3_selfcheck.h"

#include "crashguard.h"
#include "ms3_audio_out.h"
#include "ms3_backend.h"
#include "ms3_playhead.h"
#include "scorebridge.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdarg>
#include <string>
#include <thread>
#include <vector>

#include <windows.h>
#include <objbase.h>

namespace ap {
namespace {

using Clock = std::chrono::steady_clock;

/// The player is a WIN32 GUI binary, so printf alone would go nowhere. Every
/// line is therefore written both to the console (when one is attached, e.g. a
/// test harness) and to a report file the harness can read unconditionally.
class Reporter
{
public:
    Reporter ()
    {
        // Attach to the launching console if there is one; otherwise leave the
        // process windowless (AllocConsole would flash a window on a desktop).
        if (::AttachConsole (ATTACH_PARENT_PROCESS))
        {
            FILE* dummy = nullptr;
            freopen_s (&dummy, "CONOUT$", "w", stdout);
        }

        wchar_t dir[MAX_PATH] {};
        const DWORD got = ::GetEnvironmentVariableW (L"LOCALAPPDATA", dir, MAX_PATH);
        std::wstring path = got && got < MAX_PATH
            ? std::wstring (dir, got) + L"\\MuseSync"
            : std::wstring (L".");
        ::CreateDirectoryW (path.c_str (), nullptr);
        path += L"\\selfcheck.log";

        m_file = nullptr;
        _wfopen_s (&m_file, path.c_str (), L"wb");
        m_path = path;
    }

    ~Reporter ()
    {
        if (m_file) std::fclose (m_file);
    }

    const std::wstring& path () const { return m_path; }

    void line (const char* fmt, ...)
    {
        char buffer[1024] {};
        va_list args;
        va_start (args, fmt);
        std::vsnprintf (buffer, sizeof buffer, fmt, args);
        va_end (args);

        std::printf ("%s\n", buffer);
        std::fflush (stdout);
        if (m_file)
        {
            std::fprintf (m_file, "%s\n", buffer);
            std::fflush (m_file);
        }
    }

private:
    FILE* m_file = nullptr;
    std::wstring m_path;
};

double secondsSince (Clock::time_point start)
{
    return std::chrono::duration<double> (Clock::now () - start).count ();
}

void sleepMs (int ms)
{
    std::this_thread::sleep_for (std::chrono::milliseconds (ms));
}

double median (std::vector<double> values)
{
    if (values.empty ()) return 0.0;
    std::sort (values.begin (), values.end ());
    return values[values.size () / 2];
}

double percentile (std::vector<double> values, double fraction)
{
    if (values.empty ()) return 0.0;
    std::sort (values.begin (), values.end ());
    const size_t index = std::min (values.size () - 1,
        static_cast<size_t> (fraction * static_cast<double> (values.size () - 1) + 0.5));
    return values[index];
}

/// UTF-8 for logging, so Chinese paths survive the report file.
std::string toUtf8 (const std::wstring& text)
{
    if (text.empty ()) return {};
    const int size = ::WideCharToMultiByte (CP_UTF8, 0, text.c_str (),
                                            static_cast<int> (text.size ()),
                                            nullptr, 0, nullptr, nullptr);
    if (size <= 0) return {};
    std::string out (static_cast<size_t> (size), '\0');
    ::WideCharToMultiByte (CP_UTF8, 0, text.c_str (), static_cast<int> (text.size ()),
                           out.data (), size, nullptr, nullptr);
    return out;
}

/// Waits until the bridge has published a fresh snapshot.
bool waitForBridge (Ms3Backend& backend, double timeoutSec)
{
    const auto start = Clock::now ();
    while (secondsSince (start) < timeoutSec)
    {
        if (backend.hostTimeline ().scoreSourceLive) return true;
        sleepMs (100);
    }
    return false;
}

} // namespace

int runSelfCheck (int argc, wchar_t** argv)
{
    // ---- arguments --------------------------------------------------------
    std::wstring audioPath;
    double durationSec = 8.0;
    double seekTarget = -1.0;
    bool traceRequested = false;
    for (int i = 2; i < argc; ++i)
    {
        const std::wstring arg = argv[i] ? argv[i] : L"";
        if (arg == L"--seek" && i + 1 < argc)
        {
            seekTarget = std::wcstod (argv[++i], nullptr);
            continue;
        }
        if (arg == L"--trace")
        {
            traceRequested = true;
            continue;
        }
        if (audioPath.empty ()) { audioPath = arg; continue; }
        durationSec = std::wcstod (arg.c_str (), nullptr);
    }
    if (durationSec <= 0.0) durationSec = 8.0;

    Reporter report;
    report.line ("ms3_selfcheck");
    report.line ("  audio      : %s", toUtf8 (audioPath.empty () ? L"(none)" : audioPath).c_str ());
    report.line ("  duration   : %.1f s", durationSec);
    if (seekTarget >= 0.0) report.line ("  seek target: %.3f s", seekTarget);

    Ms3Backend backend;
    if (!audioPath.empty ())
    {
        if (!backend.loadOnStartup (audioPath))
        {
            report.line ("  RESULT: FAIL (audio did not load: %s)", backend.lastError ().c_str ());
            return 2;
        }
        report.line ("  decoded    : %.3f s", backend.durationSec ());
    }

    // ---- host -------------------------------------------------------------
    if (!waitForBridge (backend, 10.0))
    {
        report.line ("  RESULT: SKIP (no MuseSync bridge snapshot; is the plugin running?)");
        return 2;
    }
    const auto bridge = backend.hostTimeline ();
    report.line ("  bridge     : bpm=%.2f meter=%d/%d changes=%zu measures=%zu tempos=%zu",
                 static_cast<double> (bridge.scoreBpm), bridge.scoreBeats,
                 bridge.scoreDenominator, bridge.effectiveTimeSigChanges ().size (),
                 bridge.effectiveMeasures ().size (), bridge.effectiveTempos ().size ());

    Ms3Playhead playhead;
    if (!playhead.sample ().valid)
    {
        report.line ("  RESULT: SKIP (MuseScore 3 playhead not readable)");
        return 2;
    }

    // ---- audio device -----------------------------------------------------
    WasapiOutput output;
    std::string error;
    // The render callback must use the device's own mix rate: handing the player
    // a different rate makes it resample against the wrong clock and the
    // accompaniment runs at the ratio between the two (measured: a 22050 value
    // against a 96000 Hz device played 4.3x too fast).
    const bool audioOk = output.start (
        [&backend, &output] (float* left, float* right, uint32_t frames,
                              uint64_t& seekRevision) {
            const uint64_t before = backend.seekRevision ();
            const bool rendered = backend.renderForDevice (
                left, right, frames, output.sampleRate ());
            const uint64_t after = backend.seekRevision ();
            if (after != before) seekRevision = after;
            return rendered;
        }, error);
    if (!audioOk)
    {
        // A device is required for a truthful end-to-end run; without one this
        // is "not applicable" rather than a pass.
        report.line ("  RESULT: SKIP (no audio device: %s)", error.c_str ());
        return 2;
    }
    report.line ("  device     : %.0f Hz, %.1f s", output.sampleRate (), backend.durationSec ());

    // Prime the initial position; chaseHost starts playback when the host moves.
    backend.setVolume (0.05f);   // quiet: this also runs on a user's machine
    {
        const auto align = backend.hostTimeline ();
        backend.seekTo (align.playheadValid ? align.playheadSec + backend.offsetSec () : 0.0);
    }

    // ---- follow loop ------------------------------------------------------
    std::vector<double> drifts;
    // Per-sample trace, written to the report so an unexplained percentile can
    // be traced to an actual moment instead of guessed at.
    std::vector<std::string> trace;
    int samples = 0, hostValid = 0, hostPlaying = 0;
    double minAudio = 0.0, maxAudio = 0.0, hostFirst = -1.0, hostLast = -1.0;
    uint64_t outputRevision = backend.seekRevision ();

    // ---- 显示层抖动统计 ----
    // 用户看到的是 plugin 界面上的「小节-拍」「BPM」「拍号」，它们不是播放头的
    // 原始读数，而是 resolveGridMetadata + musicalPosition 从秒反推出来的。所以
    // 「乱跳」只能在这一层观测：这里用与界面完全相同的两个函数，逐帧记录显示的
    // 小节/拍/BPM/拍号，数它们反向变化的次数。位置本身单调前进时，反推结果也
    // 必须单调，否则就是换算或网格不一致。
    struct DisplaySample { int bar, beat, beats, denom; double bpm; };
    int displaySamples = 0;
    int barBackSteps = 0, beatBackSteps = 0, meterFlips = 0, bpmFlips = 0;
    int barWorstBack = 0;
    int firstBar = -1, lastBar = -1;    // 显示小节号的首末帧（判断「暂停后还在爬」）
    DisplaySample previousDisplay {};
    bool havePreviousDisplay = false;
    std::vector<int> distinctMeters;     // 出现过的拍号，按出现顺序去重
    std::vector<double> distinctBpms;

    const auto start = Clock::now ();
    // A separate reader for the raw bar:beat:tick, so the trace can show what
    // MuseScore actually reported rather than only our converted seconds.
    Ms3Playhead rawReader;
    // Declared outside the per-frame block so the trace can print which grid the
    // display conversion actually used. An unexpected BPM or meter can come from
    // the wire (bridge payload) or from picking the wrong grid source here, and
    // those two have completely different fixes.
    ap::GridMetadata grid;
    while (secondsSince (start) < durationSec)
    {
        const auto timeline = backend.hostTimeline ();
        const double audio = backend.positionSec ();
        const PlayheadSample raw = rawReader.sample ();
        ++samples;

        // 与 WinView::refreshLabels 完全同一条换算路径。
        if (timeline.playheadValid)
        {
            grid = ap::resolveGridMetadata (backend);
            const auto musical = ap::musicalPosition (grid, timeline.playheadSec);
            DisplaySample current {musical.bar, musical.beat, musical.beats,
                                   musical.denominator, musical.bpm};
            ++displaySamples;
            if (firstBar < 0) firstBar = current.bar;
            lastBar = current.bar;
            if (havePreviousDisplay)
            {
                // 回退 1 小节算正常（小节边界处播放头读到上一拍），回退 2 小节
                // 以上只可能是反推换算出了分歧。
                const int back = previousDisplay.bar - current.bar;
                if (back >= 1) ++barBackSteps;
                if (back > barWorstBack) barWorstBack = back;
                if (current.bar == previousDisplay.bar && current.beat < previousDisplay.beat)
                    ++beatBackSteps;
                if (current.beats != previousDisplay.beats ||
                    current.denom != previousDisplay.denom) ++meterFlips;
                if (std::fabs (current.bpm - previousDisplay.bpm) > 0.5) ++bpmFlips;
            }
            if (distinctMeters.empty () ||
                distinctMeters.back () != current.beats * 100 + current.denom)
                distinctMeters.push_back (current.beats * 100 + current.denom);
            if (distinctBpms.empty () || std::fabs (distinctBpms.back () - current.bpm) > 0.5)
                distinctBpms.push_back (current.bpm);
            previousDisplay = current;
            havePreviousDisplay = true;
        }
        {
            // tempoN is the bridge's tempo-map size for this frame. Displaying it
            // next to the shown BPM is what tells "the playhead crossed a tempo
            // change" apart from "the tempo map briefly went missing".
            char row[200] {};
            std::snprintf (row, sizeof row,
                           "    t=%6.3f host=%8.3f audio=%8.3f drift=%+7.3f playing=%d "
                           "tempoN=%zu dispBpm=%6.1f raw=%d:%d:%d "
                           "grid=%d bpm=%.1f m=%d/%d chg=%zu meas=%zu tmp=%zu live=%d",
                           secondsSince (start),
                           timeline.playheadValid ? timeline.playheadSec : -1.0,
                           audio,
                           timeline.playheadValid ? (audio - (timeline.playheadSec + backend.offsetSec ())) : 0.0,
                           timeline.playing ? 1 : 0,
                           timeline.effectiveTempos ().size (),
                           havePreviousDisplay ? previousDisplay.bpm : -1.0,
                           raw.bar, raw.beat, raw.tick,
                           static_cast<int> (grid.source),
                           static_cast<double> (grid.bpm),
                           grid.beats, grid.denominator,
                           grid.effectiveChanges ().size (), grid.effectiveMeasures ().size (),
                           grid.effectiveTempos ().size (),
                           timeline.scoreSourceLive ? 1 : 0);
            if (trace.size () < 400) trace.push_back (row);
        }
        if (timeline.playheadValid)
        {
            ++hostValid;
            if (timeline.playing) ++hostPlaying;
            if (hostFirst < 0.0) hostFirst = timeline.playheadSec;
            hostLast = timeline.playheadSec;
            // The score position maps to accompaniment time by adding the offset
            // (zero here), which is exactly what chaseHost corrects for.
            if (timeline.playing)
                drifts.push_back (audio - (timeline.playheadSec + backend.offsetSec ()));
        }
        minAudio = samples == 1 ? audio : std::min (minAudio, audio);
        maxAudio = std::max (maxAudio, audio);
        if (!timeline.playing) output.setAudible (false);
        backend.chaseHost (timeline.playheadValid ? timeline.playheadSec : -1.0,
                           timeline.playing, timeline.seekRevision);
        if (backend.seekRevision () != outputRevision)
        {
            output.seeked ();
            outputRevision = backend.seekRevision ();
        }
        output.setAudible (timeline.playing && backend.playing ());
        sleepMs (50);
    }
    output.setAudible (false);
    backend.setPlaying (false);

    report.line ("  samples    : %d (host position valid in %d, playing in %d)",
                 samples, hostValid, hostPlaying);
    report.line ("  host moved : %.3f -> %.3f s", hostFirst < 0 ? 0 : hostFirst,
                 hostLast < 0 ? 0 : hostLast);
    report.line ("  audio moved: %.3f -> %.3f s", minAudio, maxAudio);

    if (hostValid == 0)
    {
        report.line ("  RESULT: FAIL (host position never became readable)");
        output.stop ();
        return 1;
    }
    if (drifts.empty ())
    {
        report.line ("  RESULT: FAIL (no drift samples collected)");
        output.stop ();
        return 1;
    }

    const double absMedian = median ([&] {
        std::vector<double> v; v.reserve (drifts.size ());
        for (double d : drifts) v.push_back (std::fabs (d));
        return v;
    } ());
    const double absP95 = percentile ([&] {
        std::vector<double> v; v.reserve (drifts.size ());
        for (double d : drifts) v.push_back (std::fabs (d));
        return v;
    } (), 0.95);
    const double absMax = *std::max_element (drifts.begin (), drifts.end (),
        [] (double a, double b) { return std::fabs (a) < std::fabs (b); });

    report.line ("  drift      : median=%.3f s  p95=%.3f s  max=%.3f s",
                 absMedian, absP95, std::fabs (absMax));

    // ---- 显示层抖动 ----
    // 判据刻意宽松：小节号回退 1 次都算数（位置单调前进时不该出现）。
    report.line ("  display    : %d frames  barBack=%d (worst %d)  beatBack=%d  "
                 "meterFlips=%d  bpmFlips=%d",
                 displaySamples, barBackSteps, barWorstBack, beatBackSteps,
                 meterFlips, bpmFlips);
    report.line ("  bars shown : %d -> %d", firstBar < 0 ? 0 : firstBar,
                 lastBar < 0 ? 0 : lastBar);
    {
        std::string meters;
        for (size_t i = 0; i < distinctMeters.size (); ++i)
        {
            char item[32] {};
            std::snprintf (item, sizeof item, "%s%d/%d", i ? " -> " : "",
                           distinctMeters[i] / 100, distinctMeters[i] % 100);
            meters += item;
            if (i > 12) { meters += " -> ..."; break; }
        }
        report.line ("  meters seen: %s", meters.empty () ? "(none)" : meters.c_str ());
        std::string bpms;
        for (size_t i = 0; i < distinctBpms.size (); ++i)
        {
            char item[32] {};
            std::snprintf (item, sizeof item, "%s%.1f", i ? " -> " : "", distinctBpms[i]);
            bpms += item;
            if (i > 12) { bpms += " -> ..."; break; }
        }
        report.line ("  bpms  seen: %s", bpms.empty () ? "(none)" : bpms.c_str ());
    }
    // The trace is only useful when something looked wrong, so keep it behind a
    // flag rather than bloating the normal report.
    if (traceRequested)
    {
        report.line ("  trace:");
        for (const auto& row : trace) report.line ("%s", row.c_str ());
    }

    // ---- seek round-trip --------------------------------------------------
    int seekResult = 0;
    if (seekTarget >= 0.0)
    {
        report.line ("  seek       : requesting %.3f s from the player", seekTarget);
        const auto result = backend.requestHostSeek (seekTarget);
        const bool sent =
            result == ap::Ms3Backend::HostSeekResult::Scheduled;
        report.line ("  seek       : %s", sent ? "command written" : "command REJECTED");
        if (!sent) seekResult = 1;
        else
        {
            // The host needs a moment to act; poll until it lands or we give up.
            double observed = -1.0;
            const auto seekStart = Clock::now ();
            while (secondsSince (seekStart) < 3.0)
            {
                const auto after = backend.hostTimeline ();
                if (after.playheadValid)
                {
                    observed = after.playheadSec;
                    if (std::fabs (observed - seekTarget) < 2.0) break;
                }
                sleepMs (100);
            }
            report.line ("  seek       : host now at %.3f s", observed < 0 ? 0 : observed);
            if (observed < 0 || std::fabs (observed - seekTarget) >= 2.0) seekResult = 1;
            report.line ("  seek       : %s", seekResult ? "did NOT land" : "landed");
        }
    }

    output.stop ();

    // Tolerance: the companion is a rehearsal aid, not a sample-locked DAW.
    // Half a beat at 120 BPM is 0.25 s; requiring better than that proves the
    // loop is actually correcting rather than free-running.
    constexpr double kToleranceSec = 0.25;
    const bool followed = absMedian <= kToleranceSec && absP95 <= 0.5 && std::fabs (absMax) <= 1.0;
    const bool moved = (hostLast - hostFirst) > 0.5;
    const bool displayStable = barBackSteps == 0 && beatBackSteps == 0;

    report.line ("  RESULT: %s",
                 (followed && moved && displayStable && seekResult == 0)
                     ? "PASS (accompaniment followed the score)"
                     : "FAIL");
    if (!moved) report.line ("          (host position barely advanced; start playback?)");
    if (!followed) report.line ("          (drift exceeded tolerance)");
    if (!displayStable) report.line ("          (bar or beat moved backward; disable looping for this check)");
    report.line ("  report     : %s", toUtf8 (report.path ()).c_str ());
    return (followed && moved && displayStable && seekResult == 0) ? 0 : 1;
}

} // namespace ap
