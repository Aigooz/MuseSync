// Verifies the MuseScore 3 backend end-to-end without a GUI:
//   bridge INI  ->  shared decoder  ->  backend  ->  HostTimeline
//
// This is the data path the companion player depends on. It writes a snapshot
// with a distinctive tempo and meter (values the 120 BPM / 4-4 default cannot
// produce) and checks that the backend surfaces them.

#include "win/ms3_backend.h"
#include "win/ms3_audio_format.h"
#include "win/ms3_inproc_audio.h"
#include "win/ms3_inproc_bridge.h"
#include "scorebridge.h"

#include <cstdio>
#include <cstdlib>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

namespace {

std::string hexEncode (const std::string& text)
{
    static const char* digits = "0123456789abcdef";
    std::string out;
    out.reserve (text.size () * 2);
    for (unsigned char c : text)
    {
        out.push_back (digits[c >> 4]);
        out.push_back (digits[c & 0x0F]);
    }
    return out;
}

bool waitForPitch (ap::Ms3Backend& backend)
{
    const auto limit = std::chrono::steady_clock::now () + std::chrono::seconds (15);
    while (backend.pitchProcessing () && std::chrono::steady_clock::now () < limit)
        std::this_thread::sleep_for (std::chrono::milliseconds (20));
    return !backend.pitchProcessing ();
}

std::string utf8Path (const std::filesystem::path& path)
{
    const std::wstring wide = path.wstring ();
    const int size = ::WideCharToMultiByte (CP_UTF8, 0, wide.data (), static_cast<int> (wide.size ()),
                                            nullptr, 0, nullptr, nullptr);
    std::string result (static_cast<size_t> (size), '\0');
    if (size) ::WideCharToMultiByte (CP_UTF8, 0, wide.data (), static_cast<int> (wide.size ()),
                                     result.data (), size, nullptr, nullptr);
    return result;
}

void writeTestWave (const std::filesystem::path& path,
                    uint32_t sampleRate = 16000,
                    uint32_t seconds = 4)
{
    const uint32_t frames = sampleRate * seconds;
    constexpr double pi = 3.14159265358979323846;
    std::ofstream out (path, std::ios::binary | std::ios::trunc);
    auto word = [&out] (uint16_t v) { out.put (static_cast<char> (v)); out.put (static_cast<char> (v >> 8)); };
    auto dword = [&word] (uint32_t v) { word (static_cast<uint16_t> (v)); word (static_cast<uint16_t> (v >> 16)); };
    out.write ("RIFF", 4); dword (36 + frames * 2); out.write ("WAVEfmt ", 8);
    dword (16); word (1); word (1); dword (sampleRate); dword (sampleRate * 2);
    word (2); word (16); out.write ("data", 4); dword (frames * 2);
    for (uint32_t i = 0; i < frames; ++i)
        word (static_cast<uint16_t> (static_cast<int16_t> (
            20000.0 * std::sin (2.0 * pi * 440.0 * i / sampleRate))));
}

double magnitudeAt (const std::vector<float>& samples, double frequency, double rate)
{
    constexpr double pi = 3.14159265358979323846;
    double real = 0.0, imag = 0.0;
    for (size_t i = 0; i < samples.size (); ++i)
    {
        const double phase = 2.0 * pi * frequency * static_cast<double> (i) / rate;
        real += samples[i] * std::cos (phase);
        imag -= samples[i] * std::sin (phase);
    }
    return std::hypot (real, imag) / samples.size ();
}

std::vector<float> renderedAudio (ap::Ms3Backend& backend, unsigned rate = 16000)
{
    const unsigned frames = rate / 2;
    std::vector<float> left (frames), right (frames);
    backend.seekTo (1.0);
    backend.setPlaying (true);
    backend.renderForDevice (left.data (), right.data (), frames, rate);
    return left;
}

void writeBridgeSnapshot (const std::filesystem::path& dir, uint64_t stamp,
                          const char* pattern)
{
    char payload[512] {};
    std::snprintf (payload, sizeof payload, pattern,
                   static_cast<unsigned long long> (stamp),
                   static_cast<unsigned long long> (stamp));
    std::ofstream out (dir / L"MuseSyncMS3.ini", std::ios::binary | std::ios::trunc);
    out << "[Snapshot]\r\nhex=" << hexEncode (payload) << "\r\n";
    std::ofstream heartbeat (dir / L"MuseSyncMS3Heartbeat.ini",
                             std::ios::binary | std::ios::trunc);
    heartbeat << "[Heartbeat]\r\nstamp=" << stamp << "\r\n";
}

bool drainLatestSeek (ap::Ms3Backend& backend, unsigned rate = 16000)
{
    // One frame is enough to consume the latest target without advancing the
    // regression clock by a test-sized 20 ms block.
    std::vector<float> left (1), right (1);
    backend.renderForDevice (left.data (), right.data (),
                             static_cast<unsigned> (left.size ()), rate);
    return true;
}

template <typename Predicate>
bool waitFor (Predicate condition,
              std::chrono::milliseconds timeout = std::chrono::milliseconds (1800))
{
    const auto deadline = std::chrono::steady_clock::now () + timeout;
    do
    {
        if (condition ()) return true;
        std::this_thread::sleep_for (std::chrono::milliseconds (10));
    }
    while (std::chrono::steady_clock::now () < deadline);
    return condition ();
}

class NativeBridgeFixture
{
public:
    NativeBridgeFixture ()
    {
        m_name = L"Local\\MuseSync.MS3.BackendTest." +
            std::to_wstring (::GetCurrentProcessId ()) + L"." +
            std::to_wstring (::GetTickCount64 ());
        m_hadPrevious = ::GetEnvironmentVariableW (
            L"MUSESYNC_MS3_BRIDGE_NAME", nullptr, 0) > 0;
        if (m_hadPrevious)
        {
            const DWORD size = ::GetEnvironmentVariableW (
                L"MUSESYNC_MS3_BRIDGE_NAME", nullptr, 0);
            if (size)
            {
                m_previous.resize (size);
                ::GetEnvironmentVariableW (
                    L"MUSESYNC_MS3_BRIDGE_NAME", m_previous.data (), size);
                if (!m_previous.empty () && m_previous.back () == L'\0')
                    m_previous.pop_back ();
            }
        }
        ::SetEnvironmentVariableW (
            L"MUSESYNC_MS3_BRIDGE_NAME", m_name.c_str ());
    }

    ~NativeBridgeFixture ()
    {
        ap::ms3::clientBridgeClose ();
        ap::ms3::hostBridgeClose ();
        ::SetEnvironmentVariableW (
            L"MUSESYNC_MS3_BRIDGE_NAME",
            m_hadPrevious ? m_previous.c_str () : nullptr);
    }

    bool open ()
    {
        if (!ap::ms3::hostBridgeOpen ()) return false;
        m_open = true;
        return ap::ms3::clientBridgeOpen ();
    }

    void publish (bool playing, double seconds, std::uint64_t revision,
                  bool countIn = false)
    {
        ap::ms3::BridgeTransport transport;
        transport.valid = true;
        transport.playing = playing;
        transport.countIn = countIn;
        transport.sampleRate = 48000;
        transport.scoreTick = static_cast<std::int64_t> (
            seconds * 480.0 * 2.0);
        transport.scoreSeconds = seconds;
        transport.observedAtUs = ap::ms3::bridgeNowMicros ();
        transport.seekRevision = revision;
        ap::ms3::hostBridgePublish (transport);
    }

    bool consume (ap::ms3::BridgeSeekRequest& request)
    {
        return ap::ms3::hostBridgeConsumeSeek (request);
    }

    bool replaysLastRequest ()
    {
        // A newly opened host mapping must start with a clean consume cursor.
        // Republishing while the same mapping is open is still one-shot.
        ap::ms3::BridgeSeekRequest ignored;
        return ap::ms3::hostBridgeConsumeSeek (ignored);
    }

    bool restartHostMapping ()
    {
        ap::ms3::clientBridgeClose ();
        ap::ms3::hostBridgeClose ();
        if (!ap::ms3::hostBridgeOpen ()) return false;
        return true;
    }

private:
    std::wstring m_name;
    std::wstring m_previous;
    bool m_hadPrevious = false;
    bool m_open = false;
};

} // namespace

namespace {

/// Read-only mode: decode whatever the real bridge last published and print it.
/// Used to check the file written by the QML plugin is readable by this reader
/// (the plugin writes through Qt's FileIO, not the Win32 profile API).
int readOnly ()
{
    ap::Ms3Backend backend;
    auto timeline = backend.hostTimeline ();
    waitFor ([&] {
        timeline = backend.hostTimeline ();
        return timeline.scoreSourceLive;
    });
    if (!timeline.scoreSourceLive)
    {
        ap::ScoreSyncSnapshot direct;
        std::string raw;
        const bool directOk =
            ap::readScoreSyncSnapshot (ap::scoreBridgeNowMs (), direct, raw);
        std::printf ("    initial bridge live=%d direct=%d session=%s\n",
                     timeline.scoreSourceLive ? 1 : 0, directOk ? 1 : 0,
                     direct.session.c_str ());
    }
    std::printf ("ms3_backend_test --read-only\n");
    std::printf ("  live: %s\n", timeline.scoreSourceLive ? "yes" : "no");
    if (!timeline.scoreSourceLive)
    {
        std::printf ("  (no live snapshot)\n");
        return 2;
    }
    std::printf ("  bpm=%.3f beats=%d denom=%d changes=%zu measures=%zu tempos=%zu\n",
                 static_cast<double> (timeline.scoreBpm), timeline.scoreBeats,
                 timeline.scoreDenominator, timeline.effectiveTimeSigChanges ().size (),
                 timeline.effectiveMeasures ().size (), timeline.effectiveTempos ().size ());
    return 0;
}

} // namespace

int main (int argc, char** argv)
{
    if (argc > 1 && std::string (argv[1]) == "--read-only") return readOnly ();

    // Keep the live MuseScore bridge untouched, even while tests run in
    // parallel with the installed player and plugin.
    const auto tempRoot = std::filesystem::temp_directory_path () /
        (L"musesync-ms3-test-" + std::to_wstring (::GetCurrentProcessId ()) + L"-" +
         std::to_wstring (::GetTickCount64 ()));
    std::error_code ec;
    if (!std::filesystem::create_directories (tempRoot, ec) ||
        !::SetEnvironmentVariableW (L"MUSESYNC_MS3_TEST_DIR", tempRoot.c_str ()))
    {
        std::fprintf (stderr, "could not create isolated test directory\n");
        return 1;
    }
    const std::filesystem::path dir (tempRoot);
    const auto ini = dir / L"MuseSyncMS3.ini";

    const uint64_t now = ap::scoreBridgeNowMs ();
    const char* pattern =
        "MT3|%llu|173.000000|7|8|2,3,4|1,3.500000000,0;2,3.500000000,1|%llu-1|";
    char payload[512] {};
    std::snprintf (payload, sizeof payload, pattern,
                   static_cast<unsigned long long> (now),
                   static_cast<unsigned long long> (now));

    {
        std::ofstream out (ini, std::ios::binary | std::ios::trunc);
        out << "[Snapshot]\r\nhex=" << hexEncode (payload) << "\r\n";
    }

    ap::Ms3Backend backend;
    auto timeline = backend.hostTimeline ();
    // The production reader is asynchronous, while the offline build also
    // exposes a synchronous poll for deterministic fixtures. Accept either:
    // wait for the first coherent mailbox publication without weakening the
    // metadata assertions below.
    waitFor ([&] {
        timeline = backend.hostTimeline ();
        return timeline.scoreSourceLive;
    });
    if (!timeline.scoreSourceLive)
    {
        ap::ScoreSyncSnapshot direct;
        std::string raw;
        const bool directOk =
            ap::readScoreSyncSnapshot (ap::scoreBridgeNowMs (), direct, raw);
        std::printf ("    initial bridge live=%d direct=%d session=%s\n",
                     timeline.scoreSourceLive ? 1 : 0, directOk ? 1 : 0,
                     direct.session.c_str ());
    }

    int failures = 0;
    auto check = [&] (bool ok, const char* what) {
        std::printf ("  %-42s %s\n", what, ok ? "ok" : "FAIL");
        if (!ok) ++failures;
    };

    std::printf ("ms3_backend_test\n");
    WAVEFORMATEXTENSIBLE format {};
    format.Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
    format.Format.cbSize = sizeof (WAVEFORMATEXTENSIBLE) - sizeof (WAVEFORMATEX);
    format.Format.nChannels = 2;
    format.Format.nSamplesPerSec = 48000;
    format.Format.wBitsPerSample = 32;
    format.Format.nBlockAlign = 8;
    format.Samples.wValidBitsPerSample = 32;
    format.SubFormat = {3, 0, 0x0010, {0x80, 0, 0, 0xaa, 0, 0x38, 0x9b, 0x71}};
    check (ap::ms3SampleFormat (format.Format) == ap::Ms3SampleFormat::Float32,
           "WASAPI extensible float is recognized");
    format.SubFormat.Data1 = 1;
    format.Samples.wValidBitsPerSample = 24;
    check (ap::ms3SampleFormat (format.Format) == ap::Ms3SampleFormat::Pcm32,
           "WASAPI 24-bit PCM in 32-bit containers is recognized");
    unsigned char pcm[4] {};
    ap::writeMs3Pcm (pcm, 4, 24, 1.0f);
    check (pcm[0] == 0 && pcm[1] == 255 && pcm[2] == 255 && pcm[3] == 127,
           "24 valid PCM bits are left-aligned in a 32-bit container");
    ap::writeMs3Pcm (pcm, 2, 16, -1.0f);
    check (pcm[0] == 0 && pcm[1] == 128, "negative PCM full scale is encoded correctly");
    ap::writeMs3Pcm (pcm, 1, 8, 0.0f);
    check (pcm[0] == 128, "8-bit PCM silence uses unsigned midpoint");
    format.Format.nBlockAlign = 4;
    check (ap::ms3SampleFormat (format.Format) == ap::Ms3SampleFormat::Unsupported,
           "invalid device block alignment is rejected");
    check (timeline.scoreSourceLive, "live score metadata detected");
    check (timeline.scoreTempoValid && std::abs (timeline.scoreBpm - 173.0f) < 0.01f,
           "tempo 173 BPM decoded from bridge");
    check (timeline.scoreMeterValid && timeline.scoreBeats == 7 && timeline.scoreDenominator == 8,
           "meter 7/8 decoded from bridge");
    check (timeline.effectiveMeasures ().size () == 2, "two measure overrides decoded");
    check (timeline.effectiveTimeSigChanges ().size () == 1, "one meter change decoded");

    // FileIO truncates before writing. Exercise the exact transient-empty /
    // persistent-empty behaviour that used to move a stopped playhead to zero.
    const auto positionFile = dir / L"MuseSyncMS3Position.ini";
    std::string selectionSession = std::to_string (now) + "-1";
    {
        std::ofstream out (positionFile, std::ios::binary | std::ios::trunc);
        out << "[Position]\r\nvalue=MP1|" << ap::scoreBridgeNowMs ()
            << '|' << selectionSession << "|4.750000000\r\n";
    }
    auto selectedTimeline = backend.hostTimeline ();
    waitFor ([&] {
        selectedTimeline = backend.hostTimeline ();
        return selectedTimeline.playheadValid &&
            std::abs (selectedTimeline.playheadSec - 4.75) < 0.001;
    });
    check (selectedTimeline.playheadValid &&
           std::abs (selectedTimeline.playheadSec - 4.75) < 0.001,
           "valid stopped selection sets the starting playhead");

    std::filesystem::remove (positionFile, ec);
    std::this_thread::sleep_for (std::chrono::milliseconds (280));
    const auto transientSelection = backend.hostTimeline ();
    check (transientSelection.playheadValid &&
           std::abs (transientSelection.playheadSec - 4.75) < 0.001,
           "one empty selection read preserves the stopped anchor");

    auto missingSelection = backend.hostTimeline ();
    waitFor ([&] {
        missingSelection = backend.hostTimeline ();
        return !missingSelection.selectionValid;
    }, std::chrono::milliseconds (3000));
    check (!missingSelection.selectionValid,
           "a persistently missing selection eventually expires");
    check (missingSelection.playheadValid &&
           std::abs (missingSelection.playheadSec - 4.75) < 0.001,
           "selection expiry keeps the last confirmed stopped anchor");

    // A stale snapshot must be rejected: rewrite the semantic payload with an
    // old timestamp while leaving no fresh heartbeat behind.
    const char* stale = "MT3|1000|90.000000|3|4|||1000-1|";
    {
        std::ofstream out (ini, std::ios::binary | std::ios::trunc);
        out << "[Snapshot]\r\nhex=" << hexEncode (stale) << "\r\n";
    }
    {
        std::ofstream heartbeat (dir / L"MuseSyncMS3Heartbeat.ini",
                                 std::ios::binary | std::ios::trunc);
        heartbeat << "[Heartbeat]\r\nstamp=1000\r\n";
    }
    ap::Ms3Backend second;
    const auto staleTimeline = second.hostTimeline ();
    check (!staleTimeline.scoreSourceLive, "stale snapshot rejected");
    check (!staleTimeline.bridgeConnected, "stale bridge heartbeat is not connected");

    const auto wave = tempRoot / L"pitch-test.wav";
    writeTestWave (wave);
    {
    ap::Ms3Backend lateAck;
    // Re-establish a live bridge after the stale-snapshot fixture. The seek
    // command is session-bound, so without this handshake requestHostSeek()
    // correctly has no session and cannot reach the delayed-ACK path.
    const uint64_t lateNow = ap::scoreBridgeNowMs ();
    char latePayload[512] {};
    std::snprintf (latePayload, sizeof latePayload, pattern,
                   static_cast<unsigned long long> (lateNow),
                   static_cast<unsigned long long> (lateNow));
    {
        std::ofstream out (ini, std::ios::binary | std::ios::trunc);
        out << "[Snapshot]\r\nhex=" << hexEncode (latePayload) << "\r\n";
    }
    {
        std::ofstream heartbeat (dir / L"MuseSyncMS3Heartbeat.ini",
                                 std::ios::binary | std::ios::trunc);
        heartbeat << "[Heartbeat]\r\nstamp=" << lateNow << "\r\n";
    }
    auto lateTimeline = lateAck.hostTimeline();
    waitFor ([&] {
        lateTimeline = lateAck.hostTimeline();
        return lateTimeline.scoreSourceLive;
    });
    check (lateTimeline.scoreSourceLive, "late-ACK fixture bridge is live");
    check (lateAck.loadFile (utf8Path (wave)), "load late-ACK seek fixture");
    lateAck.chaseHost (1.0, true);
    drainLatestSeek (lateAck);
    check (lateAck.playing (),
           "late-ACK fixture starts from a genuinely playing host");
    check (lateAck.requestHostSeek (5.0) == ap::Ms3Backend::HostSeekResult::Scheduled,
           "seek command scheduled before ACK");
    std::wstring commandText (512, L'\0');
    const auto commandFile = tempRoot / L"MuseSyncMS3Commands.ini";
    const DWORD commandLength = ::GetPrivateProfileStringW (
        L"Command", L"seek", L"", commandText.data (),
        static_cast<DWORD> (commandText.size ()), commandFile.c_str ());
    commandText.resize (commandLength);
    const auto firstBar = commandText.find (L'|');
    const auto secondBar = commandText.find (L'|', firstBar + 1);
    check (firstBar != std::wstring::npos && secondBar != std::wstring::npos,
           "seek fixture carries a command id");
    const std::wstring commandId = firstBar != std::wstring::npos &&
        secondBar != std::wstring::npos
        ? commandText.substr (firstBar + 1, secondBar - firstBar - 1)
        : std::wstring {};
    std::this_thread::sleep_for (std::chrono::milliseconds (1650));
    const auto ack = commandId + L"|ok|4800|480|late-ack";
    check (WritePrivateProfileStringW (L"Result", L"ack", ack.c_str (),
                                      commandFile.c_str ()) != 0,
           "write delayed exact seek ACK");
    const auto revisionBeforeAck = lateAck.seekRevision ();
    lateAck.chaseHost (1.0, true);
    drainLatestSeek (lateAck);
    const double lateExpected = 10.0 * 60.0 / 173.0;
    const auto revisionAfterAck = lateAck.seekRevision ();
    check (revisionAfterAck == revisionBeforeAck + 1,
           "late ACK advances seek revision exactly once");
    std::printf ("    revision %llu -> %llu, expected %.6f, actual %.6f\n",
                 static_cast<unsigned long long> (revisionBeforeAck),
                 static_cast<unsigned long long> (revisionAfterAck),
                 lateExpected, lateAck.positionSec ());
    check (std::abs (lateAck.positionSec () - lateExpected) < 0.01,
           "late ACK moves audio to the exact selected tick");

    // A delayed ACK is immediately followed by a real host Stop. This used to
    // look like a transient stop edge from the command itself and could clear
    // the exact coordinate; the stale UIA coordinate then restarted the file
    // from its old/start position. Exercise that exact ordering several times.
    const auto stoppedRevision = lateAck.seekRevision ();
    lateAck.chaseHost (lateExpected, false);
    drainLatestSeek (lateAck);
    wchar_t stopGenerationText[128] {};
    const DWORD stopGenerationLength = ::GetPrivateProfileStringW (
        L"Transport", L"generation", L"", stopGenerationText,
        static_cast<DWORD> (std::size (stopGenerationText)),
        (tempRoot / L"MuseSyncMS3Transport.ini").c_str ());
    const std::wstring stopGeneration (stopGenerationText, stopGenerationLength);
    check (!lateAck.playing (),
           "explicit Stop immediately after late ACK stays stopped");
    check (stopGeneration.rfind (L"stop-", 0) == 0,
           "real Stop publishes a fresh transport generation");
    std::printf ("    stop: revision %llu -> %llu, position %.6f, desired %s\n",
                 static_cast<unsigned long long> (stoppedRevision),
                 static_cast<unsigned long long> (lateAck.seekRevision ()),
                 lateAck.positionSec (),
                 lateAck.playing () ? "playing" : "stopped");
    check (lateAck.seekRevision () == stoppedRevision + 1 &&
           std::abs (lateAck.positionSec () - lateExpected) < 0.01,
           "late-ACK Stop keeps the exact stopped position without replay");
    for (int tick = 0; tick < 20; ++tick)
        lateAck.chaseHost (0.0, true);
    wchar_t unchangedStopGeneration[128] {};
    const DWORD unchangedLength = ::GetPrivateProfileStringW (
        L"Transport", L"generation", L"", unchangedStopGeneration,
        static_cast<DWORD> (std::size (unchangedStopGeneration)),
        (tempRoot / L"MuseSyncMS3Transport.ini").c_str ());
    check (std::wstring (unchangedStopGeneration, unchangedLength) ==
               stopGeneration,
           "repeated stopped polls do not replace the Stop generation");
    check (!lateAck.playing (),
           "old start-position Play after late-ACK Stop cannot replay");
    // MuseScore may expose the first resumed sample at the exact stop tick.
    // Keep polling until the status readout actually advances.
    lateAck.chaseHost (lateExpected, true);
    lateAck.chaseHost (lateExpected + 0.04, true);
    check (lateAck.playing (),
           "fresh host motion after late-ACK Stop can resume normally");
    lateAck.unloadFile ();
    }
    {
    ap::Ms3Backend audio;
    check (audio.loadFile (utf8Path (wave)), "load test accompaniment");
    const double duration = audio.durationSec ();
    std::vector<float> peaks;
    audio.waveformPeaks (peaks, 17, 0.0, duration);
    const auto peakMin = peaks.empty () ? 0.0f : *std::min_element (peaks.begin (), peaks.end ());
    const auto peakMax = peaks.empty () ? 0.0f : *std::max_element (peaks.begin (), peaks.end ());
    check (peaks.size () == 17 && peakMin > 0.5f && peakMax <= 1.0f,
           "waveform peaks cover every bucket without a full-scan result gap");
    audio.chaseHost (1.0, true);
    drainLatestSeek (audio);
    check (audio.playing () && std::abs (audio.positionSec () - 1.0) < 0.01,
           "host playback starts and aligns accompaniment");
    {
        std::vector<float> left (800), right (800);
        for (unsigned tick = 0; tick < 12; ++tick)
        {
            // A status-bar sample may repeat across many audio blocks. It is
            // not a new Play edge or a request to replay the same 50 ms.
            audio.chaseHost (1.0, true);
            audio.renderForDevice (left.data (), right.data (), 800, 16000);
        }
        check (std::abs (audio.positionSec () - 1.6) < 0.001,
               "repeated host ticks never restart or rewind continuous audio");
    }
    audio.chaseHost (1.0, false);
    check (!audio.playing (), "host pause stops accompaniment");
    {
        std::vector<float> left (800, 1.f), right (800, 1.f);
        audio.chaseHost (0.0, true); // stale Play alongside stop/reset-to-start
        audio.renderForDevice (left.data (), right.data (), 800, 16000);
        check (!audio.playing () &&
               std::all_of (left.begin (), left.end (), [] (float v) { return v == 0.f; }),
               "stop/reset bounce cannot restart audio from the beginning");
        std::this_thread::sleep_for (std::chrono::milliseconds (350));
        audio.chaseHost (0.0, true);
        check (!audio.playing (), "stale Play cannot rearm after a debounce timeout");
    }
    audio.chaseHost (1.5, true);
    drainLatestSeek (audio);
    check (audio.playing () && std::abs (audio.positionSec () - 1.5) < 0.01,
           "host resume realigns accompaniment");
    audio.setFollowScore (false);
    audio.chaseHost (1.5, false);
    check (!audio.playing (), "manual grid mode still follows host transport");
    audio.setSemitones (12);
    check (waitForPitch (audio) && audio.pitchStatus () == "变调已应用" &&
           std::abs (audio.durationSec () - duration) < 0.001,
           "pitch change renders without changing duration");
    const auto shifted = renderedAudio (audio);
    const double shifted440 = magnitudeAt (shifted, 440, 16000);
    const double shifted880 = magnitudeAt (shifted, 880, 16000);
    check (shifted880 > 0.05 && shifted880 > shifted440 * 5.0,
           "device render raises 440 Hz to 880 Hz");
    audio.setSemitones (0);
    check (waitForPitch (audio) && audio.pitchStatus () == "原始音高",
           "reset pitch restores original audio");
    const auto restored = renderedAudio (audio);
    const double restored440 = magnitudeAt (restored, 440, 16000);
    const double restored880 = magnitudeAt (restored, 880, 16000);
    check (restored440 > 0.05 && restored440 > restored880 * 5.0,
           "device render restores original 440 Hz");
    const auto restored48k = renderedAudio (audio, 48000);
    const double restored48k440 = magnitudeAt (restored48k, 440, 48000);
    const double restored48k456 = magnitudeAt (restored48k, 458, 48000);
    check (restored48k440 > 0.20 &&
           restored48k440 > restored48k456 * 10.0,
           "16 kHz source keeps 440 Hz pitch on a 48 kHz device");
    audio.setSemitones (7);
    audio.unloadFile ();
    check (!audio.hasAudio () && !audio.pitchProcessing (), "unload cancels pending pitch render");
    }
    std::filesystem::remove (wave, ec);
    const auto longWave = tempRoot / L"continuous-test.wav";
    writeTestWave (longWave, 16000, 122);
    {
        ap::Ms3Backend continuous;
        check (continuous.loadFile (utf8Path (longWave)), "load continuous-play regression fixture");
        continuous.chaseHost (0.0, true);
        drainLatestSeek (continuous, 48000);
        const auto startedRevision = continuous.seekRevision ();
        std::vector<float> left (1920), right (1920);
        double maxBlockMs = 0.0;
        const auto start = std::chrono::steady_clock::now ();
        for (unsigned block = 0; block < 3000; ++block)
        {
            // 120 virtual seconds at 48 kHz; the host reports stair-step
            // positions at 250 ms intervals, including long repeated readings.
            const double seconds = block * 0.040;
            continuous.chaseHost (std::floor (seconds * 4.0) / 4.0, true);
            const auto before = std::chrono::steady_clock::now ();
            continuous.renderForDevice (left.data (), right.data (), 1920, 48000);
            maxBlockMs = std::max (maxBlockMs,
                std::chrono::duration<double, std::milli> (
                    std::chrono::steady_clock::now () - before).count ());
        }
        const double renderMs = std::chrono::duration<double, std::milli> (
            std::chrono::steady_clock::now () - start).count ();
        std::printf ("  120 virtual seconds: %.2f ms, slowest 40 ms block: %.3f ms\n",
                     renderMs, maxBlockMs);
        check (std::abs (continuous.positionSec () - 120.0) < 0.001 &&
               continuous.seekRevision () == startedRevision,
               "two-minute staircase host never triggers a corrective seek");
        check (continuous.lockDropCount () == 0, "continuous offline playback drops no render blocks");
        continuous.chaseHost (12.0, true);
        drainLatestSeek (continuous, 48000);
        check (std::abs (continuous.positionSec () - 12.0) < 0.001 &&
               continuous.seekRevision () == startedRevision + 1,
               "confirmed backward score jump seeks exactly once");
        continuous.chaseHost (121.9, true);
        drainLatestSeek (continuous, 48000);
        continuous.renderForDevice (left.data (), right.data (), 1920, 48000);
        continuous.renderForDevice (left.data (), right.data (), 1920, 48000);
        continuous.renderForDevice (left.data (), right.data (), 1920, 48000);
        check (!continuous.playing (), "audio naturally stops at end of recording");
        const auto endRevision = continuous.seekRevision ();
        for (int tick = 0; tick < 30; ++tick) continuous.chaseHost (121.9, true);
        check (!continuous.playing () && continuous.seekRevision () == endRevision,
               "stale host Play cannot replay a finished recording");
        continuous.chaseHost (0.0, false);
        for (int tick = 0; tick < 20; ++tick) continuous.chaseHost (0.0, true);
        check (!continuous.playing (), "repeated stale start-position Play remains stopped");
        continuous.chaseHost (0.04, true);
        check (continuous.playing (), "fresh score motion rearms a genuine restart");
    }
    std::filesystem::remove (longWave, ec);

    // Native Seq transport is the only path that can be sample-clocked like
    // the MuseScore 4 VST3 host. Exercise it independently from the stock UIA
    // fallback, including the dangerous old-sample-after-request case.
    {
        NativeBridgeFixture bridge;
        check (bridge.open (), "native bridge mapping opens for integration test");

        const auto nativeWave = tempRoot / L"native-transport-test.wav";
        writeTestWave (nativeWave, 16000, 20);
        ap::Ms3Backend native;
        bridge.publish (false, 4.0, 1);
        const auto stopped = native.hostTimeline ();
        check (native.nativeTransportConnected (),
               "backend detects the patched native transport");
        check (stopped.playheadValid && !stopped.playing &&
               std::abs (stopped.playheadSec - 4.0) < 0.001,
               "native stopped transport is exact");

        check (native.loadFile (utf8Path (nativeWave)),
               "load native transport fixture");
        bridge.publish (true, 4.0, 1);
        std::this_thread::sleep_for (std::chrono::milliseconds (35));
        const auto started = native.hostTimeline ();
        check (started.playing && std::abs (started.playheadSec - 4.0) < 0.001,
               "native playing transport is exact");
        native.chaseHost (started.playheadSec, started.playing,
                          started.seekRevision);
        drainLatestSeek (native);
        check (native.playing () &&
               std::abs (native.positionSec () - 4.0) < 0.01,
               "native transport starts audio at the exact coordinate");

        const auto beforeStop = native.seekRevision ();
        bridge.publish (false, 4.0, 1);
        std::this_thread::sleep_for (std::chrono::milliseconds (35));
        for (int poll = 0; poll < 10; ++poll)
        {
            const auto stop = native.hostTimeline ();
            native.chaseHost (stop.playheadSec, stop.playing, stop.seekRevision);
        }
        drainLatestSeek (native);
        check (!native.playing (), "native Stop mutes audio");
        check (native.seekRevision () == beforeStop + 1,
               "identical stopped samples publish only one stop seek");

        check (native.requestHostSeek (12.0) ==
               ap::Ms3Backend::HostSeekResult::Scheduled,
               "native seek is scheduled directly");
        ap::ms3::BridgeSeekRequest request;
        check (bridge.consume (request), "native seek reaches the host slot");
        check (std::abs (request.scoreSeconds - 12.0) < 0.001,
               "native seek carries the requested score time");
        check (!bridge.replaysLastRequest (),
               "native seek request is one-shot");
        for (int poll = 0; poll < 20; ++poll)
        {
            const auto pending = native.hostTimeline ();
            native.chaseHost (pending.playheadSec, pending.playing,
                              pending.seekRevision);
        }
        check (!native.playing (),
               "pre-ack native transport cannot restart at the old coordinate");

        bridge.publish (true, 12.0, 2);
        std::this_thread::sleep_for (std::chrono::milliseconds (35));
        const auto resumed = native.hostTimeline ();
        native.chaseHost (resumed.playheadSec, resumed.playing,
                          resumed.seekRevision);
        drainLatestSeek (native);
        check (native.playing () &&
               std::abs (native.positionSec () - 12.0) < 0.01,
               "new Seq revision acknowledges seek and resumes exactly");

        check (bridge.restartHostMapping (),
               "simulate a patched host restart");
        bridge.publish (false, 2.0, 1);
        std::this_thread::sleep_for (std::chrono::milliseconds (35));
        const auto restarted = native.hostTimeline ();
        check (restarted.playheadValid &&
               std::abs (restarted.playheadSec - 2.0) < 0.001,
               "host restart uses a fresh consume and transport revision");
        std::filesystem::remove (nativeWave, ec);
    }
    check (!ap::ms3::clientBridgeOpen (),
           "native host disappearance falls back without a live mapping");

    // Full companion -> shared ring -> patched Seq callback data path. This
    // exercises the same backend producer that replaces WASAPI while attached
    // to a patched host; only the audio device itself is omitted.
    {
        const std::wstring audioMapping =
            L"Local\\MuseSync.MS3.BackendAudio." +
            std::to_wstring (::GetCurrentProcessId ()) + L"." +
            std::to_wstring (::GetTickCount64 ());
        ::SetEnvironmentVariableW (
            L"MUSESYNC_MS3_AUDIO_BRIDGE_NAME", audioMapping.c_str ());
        check (ap::ms3::hostAudioBridgeOpen (),
               "host audio mapping opens for backend integration");

        const auto hostAudioWave = tempRoot / L"host-audio-test.wav";
        writeTestWave (hostAudioWave, 16000, 8);
        ap::Ms3Backend hostAudio;
        check (hostAudio.loadFile (utf8Path (hostAudioWave)),
               "load host-audio integration fixture");
        hostAudio.chaseHost (1.0, true);
        check (hostAudio.ensureHostAudioProducer (),
               "backend attaches its producer to the patched host");

        constexpr std::uint32_t rate = 16000;
        constexpr std::uint32_t frames = 160;
        std::vector<float> mixed (frames * 2);
        bool heard = false;
        for (int attempt = 0; attempt < 100 && !heard; ++attempt)
        {
            std::fill (mixed.begin (), mixed.end (), 0.0f);
            hostAudio.mixHostAudioBlock (
                mixed.data (), frames, rate, 1.0, true);
            heard = std::any_of (mixed.begin (), mixed.end (),
                [] (float value) { return std::fabs (value) > 0.01f; });
            if (!heard)
                std::this_thread::sleep_for (std::chrono::milliseconds (2));
        }
        check (heard, "patched host receives decoded accompaniment");

        const auto stoppedRevision = hostAudio.seekRevision ();
        std::fill (mixed.begin (), mixed.end (), 0.125f);
        hostAudio.mixHostAudioBlock (
            mixed.data (), frames, rate, 1.0, false);
        check (std::all_of (mixed.begin (), mixed.end (),
                            [] (float value) { return value == 0.125f; }),
               "host pause leaves the score mix untouched");
        check (hostAudio.seekRevision () == stoppedRevision,
               "host audio pause does not create a second seek path");

        hostAudio.stopHostAudioProducer ();
        ap::ms3::hostAudioBridgeClose ();
        ::SetEnvironmentVariableW (
            L"MUSESYNC_MS3_AUDIO_BRIDGE_NAME", nullptr);
        std::filesystem::remove (hostAudioWave, ec);
    }
    std::filesystem::remove (ini, ec);
    std::filesystem::remove (tempRoot, ec);

    std::printf ("ms3_backend_test: %s\n", failures ? "FAIL" : "PASS");
    return failures ? 1 : 0;
}
