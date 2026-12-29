// Verifies the MuseScore 3 playhead reader against a live MuseScore 3 process.
//
// This is an integration test, not a unit test: it needs MuseScore 3 running to
// be meaningful. When no host is present it still checks the parser and reports
// that it skipped the live part, so CI stays green on machines without
// MuseScore 3 installed.
//
// Usage: ms3_playhead_test [seconds-to-watch]

#include "ms3_playhead.h"
#include "ms3_play_button.h"

#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <string>
#include <thread>

namespace {

bool parseCheck ()
{
    ap::PlayheadSample sample;
    if (!ap::parseMs3Readout (L"  1:01:000", sample) ||
        sample.bar != 1 || sample.beat != 1 || sample.tick != 0) return false;
    if (!ap::parseMs3Readout (L"123:04:479", sample) ||
        sample.bar != 123 || sample.beat != 4 || sample.tick != 479) return false;
    for (const auto* invalid : {L"", L"1:2", L"1:2:3 trailing", L"1:-2:3", L"1:65:0"})
        if (ap::parseMs3Readout (invalid, sample)) return false;
    if (!ap::isMs3PlayButton (L"播放", L"开始/暂停 (Space)") ||
        !ap::isMs3PlayButton (L"Play", L"Start or stop playback (Space)") ||
        ap::isMs3PlayButton (L"播放", L"播放重复") ||
        ap::isMs3PlayButton (L"Play", L"Play selection")) return false;
    return true;
}

bool asyncCheck ()
{
    std::mutex mutex;
    std::condition_variable changed;
    bool block = false, entered = false, release = false;
    ap::Ms3AsyncPlayhead reader ([&] {
        std::unique_lock<std::mutex> lock (mutex);
        if (block)
        {
            entered = true;
            changed.notify_one ();
            changed.wait (lock, [&] { return release; });
        }
        ap::PlayheadSample result;
        result.valid = result.transportValid = result.playing = true;
        return result;
    });
    bool ok = true;
    reader.sample (); // starts the fake source, never touches a real host
    auto deadline = std::chrono::steady_clock::now () + std::chrono::seconds (2);
    while (!reader.sample ().valid && std::chrono::steady_clock::now () < deadline)
        std::this_thread::sleep_for (std::chrono::milliseconds (5));
    ok = reader.sample ().valid;
    {
        std::lock_guard<std::mutex> lock (mutex);
        block = true;
    }
    {
        std::unique_lock<std::mutex> lock (mutex);
        ok = changed.wait_for (lock, std::chrono::seconds (2), [&] { return entered; }) && ok;
    }
    const auto before = std::chrono::steady_clock::now ();
    for (int i = 0; i < 100; ++i) reader.sample ();
    ok = std::chrono::steady_clock::now () - before < std::chrono::milliseconds (100) && ok;
    std::this_thread::sleep_for (std::chrono::milliseconds (300));
    ok = reader.sample ().valid && !reader.available () && ok;
    std::this_thread::sleep_for (std::chrono::milliseconds (1300));
    ok = !reader.sample ().valid && !reader.available () && ok;
    reader.invalidate (); // even an in-flight pre-seek result must be discarded
    {
        std::lock_guard<std::mutex> lock (mutex);
        release = true;
    }
    changed.notify_one ();
    std::printf ("%s: async mailbox stays responsive and expires blocked host state\n", ok ? "PASS" : "FAIL");
    return ok;
}

bool staleMailboxCheck ()
{
    // A responsive host can occasionally miss the 250 ms UIA mailbox window
    // while its main thread lays out a large score. A playing sample must
    // bridge that gap for the device, but an explicit Stop must still win.
    ap::Ms3AsyncPlayhead reader ([] {
        return ap::PlayheadSample {};
    });
    ap::PlayheadSample playing;
    playing.valid = playing.transportValid = playing.playing = true;
    playing.bar = 4;
    playing.beat = 2;
    reader.ingestForTest (playing, 1000);
    const auto duringStall = reader.sampleForTest (2200);
    const auto afterLease = reader.sampleForTest (2501);
    ap::PlayheadSample stopped;
    stopped.valid = stopped.transportValid = true;
    stopped.playing = false;
    stopped.bar = 4;
    stopped.beat = 2;
    reader.ingestForTest (stopped, 2700);
    const auto stoppedAtEdge = reader.sampleForTest (3000);
    const bool ok = duringStall.valid && duringStall.playing &&
        !afterLease.valid && stoppedAtEdge.valid && !stoppedAtEdge.playing &&
        reader.sawExplicitStopForTest (3000);
    std::printf ("%s: temporary UIA stalls keep audio while explicit Stop wins\n",
                 ok ? "PASS" : "FAIL");
    return ok;
}

} // namespace

int main (int argc, char** argv)
{
    int seconds = 5;
    if (argc > 1) seconds = std::atoi (argv[1]);
    if (seconds < 1) seconds = 1;

    std::printf ("ms3_playhead_test: watching for %d s\n", seconds);
    if (!parseCheck ())
    {
        std::printf ("FAIL: status readout parser\n");
        return 1;
    }
    if (argc > 1 && std::string (argv[1]) == "--offline")
    {
        std::printf ("PASS: status readout parser\n");
        return asyncCheck () && staleMailboxCheck () ? 0 : 1;
    }

    ap::Ms3Playhead playhead;
    const auto deadline = std::chrono::steady_clock::now () + std::chrono::seconds (seconds);

    int samples = 0;
    int valid = 0;
    int distinct = 0;
    ap::PlayheadSample previous;

    while (std::chrono::steady_clock::now () < deadline)
    {
        const ap::PlayheadSample sample = playhead.sample ();
        ++samples;
        if (sample.valid)
        {
            ++valid;
            if (!previous.valid || sample.bar != previous.bar ||
                sample.beat != previous.beat || sample.tick != previous.tick)
                ++distinct;
            previous = sample;
        }
        std::this_thread::sleep_for (std::chrono::milliseconds (50));
    }

    std::printf ("samples=%d valid=%d distinct=%d\n", samples, valid, distinct);
    if (valid)
        std::printf ("last position: %d:%02d:%03d (age %.3f s)\n",
                     previous.bar, previous.beat, previous.tick, previous.ageSec);

    if (!playhead.available () && valid == 0)
    {
        // Either MuseScore 3 is not running, or its readout was not found.
        std::printf ("SKIP: no MuseScore 3 playhead available (%s)\n",
                     std::wstring (playhead.lastError ()).empty ()
                         ? "host not found" : "window present but readout missing");
        std::printf ("ms3_playhead_test: PASS (parser passed, live part skipped)\n");
        return 0;
    }

    if (valid == 0)
    {
        std::printf ("ms3_playhead_test: FAIL (host found but no readable position)\n");
        return 1;
    }

    std::printf ("ms3_playhead_test: PASS\n");
    return 0;
}
