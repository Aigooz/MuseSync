#include "win/ms3_backstep_filter.h"
#include "win/ms3_bar_cache.h"
#include "win/ms3_command_state.h"
#include "win/ms3_host_clock.h"
#include "win/ms3_transport.h"
#include "win/ms3_audio_state.h"

#include <cmath>
#include <cstdio>

int main ()
{
    int failures = 0;
    const auto check = [&failures] (bool ok, const char* what) {
        std::printf ("  %-62s %s\n", what, ok ? "ok" : "FAIL");
        if (!ok) ++failures;
    };
    const auto close = [] (double a, double b) { return std::abs (a - b) < 1e-7; };
    ap::GridMetadata grid;
    ap::Ms3BarCache cache;
    ap::PlayheadSample sample;
    sample.valid = true;
    sample.bar = 2;
    sample.beat = 3;
    check (close (cache.secondsAt (grid, sample), 3.0), "ordinary 4/4 position");

    grid.measures = {{1, 1, 0}, {2, 4, 73}};
    check (close (cache.secondsAt (grid, sample), 1.5),
           "status readout uses sequential bars despite printed number offsets");
    grid.measures = {{1, 2, 0, 2}};
    sample.bar = 1;
    sample.beat = 1;
    sample.tick = 240;
    check (close (cache.secondsAt (grid, sample), 0.25), "incomplete bar tick position");
    // An actual 3/8 bar in nominal 4/4 has an eighth-note status beat.
    grid.measures = {{1, 1.5, 0, 8}};
    sample.beat = 2;
    sample.tick = 0;
    check (close (cache.secondsAt (grid, sample), 0.25),
           "incomplete bar uses actual status-readout denominator");
    sample.bar = 2;
    sample.beat = 1;
    check (close (cache.secondsAt (grid, sample), 0.75),
           "following bar starts after the incomplete bar");
    grid.measures.clear ();
    grid.tempos = {{2, 60}};
    sample.bar = 1;
    sample.beat = 4;
    sample.tick = 240;
    check (close (cache.secondsAt (grid, sample), 2.5),
           "tempo change within a bar is integrated through the tick");
    sample.bar = 2;
    sample.beat = 1;
    sample.tick = 0;
    check (close (cache.secondsAt (grid, sample), 3.0), "tempo map at next bar");
    grid.tempos.clear ();
    grid.beats = 6;
    grid.denominator = 8;
    sample.bar = 1;
    sample.beat = 4;
    sample.tick = 120;
    check (close (cache.secondsAt (grid, sample), 0.875), "compound meter and tick");
    sample.bar = 90;
    sample.beat = 1;
    sample.tick = 0;
    check (close (cache.secondsAt (grid, sample), 133.5), "cache grows past initial range");
    for (int i = 0; i < 100; ++i)
    {
        grid.bpm = i % 2 ? 120.0f : 121.0f;
        sample.bar = 1;
        cache.secondsAt (grid, sample);
    }
    check (cache.cachedBars () == 64, "editing the grid does not grow the cache indefinitely");

    ap::Ms3BackstepFilter filter;
    check (filter.hold (9.5, 10.0, true, 1000), "hold a transient backstep");
    check (!filter.hold (10.1, 10.0, true, 1100), "accept recovery from transient");
    check (filter.hold (9.5, 10.0, true, 2000), "hold possible short seek briefly");
    check (!filter.hold (9.6, 10.0, true, 2350), "follow persistent short loop or seek");
    check (filter.hold (1.0, 10.0, true, 3000) &&
           !filter.hold (1.1, 10.0, true, 3350), "follow persistent large backstep");
    check (filter.hold (9.5, 10.0, true, 4000) &&
           filter.hold (9.2, 10.0, true, 4150) &&
           !filter.hold (9.0, 10.0, true, 4350),
           "continuing backward motion cannot postpone a seek indefinitely");
    filter.reset ();
    check (filter.hold (9.6, 10.0, true, 5000) &&
           filter.hold (9.8, 10.0, true, 5100) &&
           !filter.hold (9.6, 10.0, true, 5200),
           "short loop below reference is detected before timeout");
    filter.reset ();
    check (filter.hold (9.6, 10.0, true, 6000) &&
           filter.hold (9.8, 10.0, true, 6100) &&
           !filter.hold (10.0, 10.0, true, 6200) &&
           !filter.hold (9.6, 10.0, true, 6300),
           "short loop crossing reference is detected on next backstep");
    filter.reset ();
    check (filter.hold (9.6, 10.0, true, 7000) &&
           !filter.hold (10.0, 10.0, true, 7100) &&
           filter.hold (9.6, 10.0, true, 8000),
           "an unrelated later backstep still gets filtered");

    ap::Ms3Transport transport;
    check (!transport.update (false, false, 1000), "initial position remains stopped");
    check (!transport.update (true, false, 1100), "one selection movement stays stopped");
    check (transport.update (true, false, 1300), "repeated advancement starts playback");
    check (!transport.update (false, true, 1500), "ambiguous fallback rewind stops instead of replaying start");
    check (!transport.update (false, false, 3000), "playback stops when readout freezes");
    check (!transport.update (true, false, 3200), "first movement after stop is not enough");
    check (transport.update (true, false, 3300), "continued movement resumes playback");
    transport.reset ();
    check (!transport.update (false, false, 3400), "disconnect clears transport state");
    check (transport.update (false, false, 3500, true, true),
           "explicit play state starts without waiting for readout movement");
    check (transport.update (false, false, 10000, true, true),
           "explicit play state remains active through a long note");
    check (!transport.update (true, false, 10100, true, false),
           "explicit pause stops immediately despite a changing readout");
    check (!transport.update (true, false, 10200) &&
           !transport.update (true, false, 10300),
           "missing explicit state after Stop never rearms from selection motion");
    check (!transport.update (false, false, 10400, true, true) &&
           !transport.update (false, false, 10900, true, true),
           "stale checked Play with a frozen raw readout cannot restart after Stop");
    check (transport.update (true, false, 11000, true, true) &&
           !transport.update (true, false, 11300),
           "loss of known transport fails closed rather than running for seven seconds");
    transport.disconnect ();
    check (!transport.update (false, false, 11400, true, true) &&
           !transport.update (false, false, 12000, true, true),
           "reconnecting to a stale checked Play still requires real movement");

    transport.reset ();
    check (!transport.update (true, false, 20000, false, false, 700),
           "fallback needs two movements");
    check (transport.update (true, false, 20200, false, false, 700),
           "fallback starts after two movements");
    check (transport.update (false, false, 20800, false, false, 700),
           "fallback tolerates a short gap between note events");
    check (!transport.update (false, false, 20900, false, false, 700),
           "production fallback stops at 700 ms instead of retaining stale Play");
    transport.reset ();
    check (!transport.update (false, true, 40000),
           "a backward jump while stopped does not start playback");
    check (!transport.update (false, false, 40200),
           "stopped transport stays stopped after a selection remap");

    ap::Ms3HostClock clock;
    check (close (clock.update (2.0, false, false, false, true, true, 1000), 2.0),
           "explicit play anchors immediately");
    check (close (clock.update (2.0, false, false, false, true, true, 7000), 8.0),
           "explicit play interpolates through a long held note");
    check (close (clock.update (2.0, false, false, false, true, true, 7050, 0.080), 8.05),
           "stale UIA checkpoint is projected to the observation instant");
    check (!clock.takeJump (), "ordinary status checkpoint does not request a seek");
    check (close (clock.update (2.0, false, false, false, false, true, 7500), 8.5) &&
           close (clock.update (2.0, false, false, false, false, true, 9000), 8.5),
           "pausing freezes the interpolated position");
    check (close (clock.update (2.0, false, false, false, true, true, 10000), 8.5) &&
           close (clock.update (2.0, false, false, false, true, true, 10500), 9.0),
           "resuming preserves the paused position");
    check (close (clock.update (1.0, false, true, false, true, true, 11000), 1.0),
           "a confirmed loop immediately reanchors the clock");
    check (clock.takeJump (), "confirmed loop requests one pending seek");
    check (!clock.takeJump (), "pending seek flag is consumed exactly once");
    clock.anchorAt (8.5, 11500);
    check (close (clock.update (8.5, false, false, false, false, true, 12000), 8.5),
           "selection bounce re-anchors a stopped clock without replaying zero");
    check (close (clock.update (8.5, false, false, false, false, true, 12200), 8.5),
           "paused anchor stays exact across a repeated raw readout");

    clock.reset ();
    clock.update (1.0, false, false, false, true, true, 20000);
    clock.update (1.0, false, false, false, true, true, 20300);
    check (close (clock.update (1.25, true, false, false, true, true, 20400), 1.4),
           "late MIDI/status events never rewind the continuous playback clock");
    check (close (clock.update (1.5, true, false, false, true, true, 20700), 1.7),
           "status jitter never changes playback clock rate");

    // The exact sequence that used to drift: play, jump forward, pause, jump
    // backward, resume, pause, jump again, resume. Every resume must start at
    // the last visible stopped coordinate; every real jump arms exactly one
    // pending seek.
    clock.reset ();
    clock.startAt (0.0, 30000);
    check (close (clock.update (3.0, true, false, false, true, true, 33000, 0.040), 3.04),
           "multi-jump: first checkpoint tracks age-corrected host time");
    check (close (clock.update (18.0, true, false, false, true, true, 33500, 0.040), 18.04) &&
           clock.takeJump (), "multi-jump: forward seek arms a pending seek");
    check (close (clock.update (18.2, false, false, false, false, true, 34000), 18.2),
           "multi-jump: pause keeps the predicted score position");
    clock.pauseAt (18.54, 34000);
    check (close (clock.update (7.0, false, false, false, false, true, 34500), 18.54) &&
           !clock.takeJump (), "multi-jump: stale stopped label cannot erase the exact anchor");
    check (close (clock.update (7.0, false, false, false, false, true, 34600), 7.0) &&
           clock.takeJump (), "multi-jump: confirmed paused backward seek is exact");
    clock.startAt (7.0, 34600);
    check (!clock.takeJump () &&
           close (clock.update (7.1, true, false, false, true, true, 35000, 0.020), 7.4),
           "multi-jump: resume starts at the paused destination");
    check (close (clock.update (7.2, false, false, false, false, true, 35500), 7.5),
           "multi-jump: second pause preserves the current position");
    clock.pauseAt (7.5, 35500);
    check (close (clock.update (24.0, false, false, false, false, true, 36000), 7.5) &&
           !clock.takeJump (), "multi-jump: stale stopped label is held once");
    check (close (clock.update (24.0, false, false, false, false, true, 36100), 24.0) &&
           clock.takeJump (), "multi-jump: paused forward seek is exact");
    clock.startAt (24.0, 36100);
    check (!clock.takeJump () &&
           close (clock.update (24.1, false, false, false, true, true, 36500, 0.030), 24.4),
           "multi-jump: final resume never snaps to zero or an old selection");

    ap::Ms3CommandState stopSeek;
    stopSeek.begin (4.0, false, false, 1000, 1500);
    check (stopSeek.pending () && !stopSeek.applied (),
           "command starts pending without applying its target");
    stopSeek.acknowledge (4.0, false, false, 1300, 200);
    check (stopSeek.applied () && !stopSeek.resume () && stopSeek.targetSec () == 4.0,
           "stop ACK applies its exact coordinate");
    check (stopSeek.observeStale (10.0, 1350),
           "pre-seek position remains suppressed after stop ACK");
    check (stopSeek.observeStale (4.0, 1450) &&
           !stopSeek.observeStale (4.0, 1500),
           "bounded ACK lease suppresses even near-target UIA churn");
    stopSeek.fail (1600);
    check (!stopSeek.pending () && !stopSeek.applied (),
           "normal following resumes after command completion");

    ap::Ms3CommandState resumeSeek;
    resumeSeek.begin (12.0, true, true, 2000, 1500);
    resumeSeek.acknowledge (12.0, true, true, 2300);
    check (resumeSeek.shouldIgnoreTransientStop (2350, 320) &&
           !resumeSeek.shouldIgnoreTransientStop (2700, 320),
           "resume edge suppresses only the bounded stale UIA Off state");

    ap::Ms3CommandState lateSeek;
    lateSeek.begin (7.0, true, true, 3000, 1500);
    check (lateSeek.timedOut (4600) && lateSeek.acceptAckAfterTimeout (4600),
           "late ACK is still accepted after the initial wait");
    check (lateSeek.shouldHoldOldSample (4600),
           "late ACK window continues suppressing the pre-seek UIA sample");
    lateSeek.acknowledge (7.0, true, true, 4700);
    check (lateSeek.applied () && lateSeek.resume () &&
           lateSeek.observeStale (10.0, 4800),
           "late ACK keeps stale UIA suppressed inside its bounded lease");
    check (!lateSeek.acceptAckAfterTimeout (6100) &&
           !ap::Ms3CommandState {}.shouldHoldOldSample (0),
           "late ACK window is bounded and never applies to an idle command");

    ap::Ms3AudioState state;
    const auto initial = state.snapshot ();
    check (!ap::Ms3AudioState::audible (initial) && !state.setAudible (false),
           "device starts stopped without generating repeated commands");
    state.setAudible (true);
    const auto firstPlay = state.snapshot ();
    state.setAudible (false);
    state.setAudible (true);
    check (ap::Ms3AudioState::audible (state.snapshot ()) && state.snapshot () != firstPlay,
           "rapid Stop/Play invalidates queued samples even if final bool matches");
    const auto beforeSeek = state.snapshot ();
    state.flush ();
    check (state.snapshot () != beforeSeek && ap::Ms3AudioState::audible (state.snapshot ()),
           "explicit seek flushes old device audio without changing transport");
    check (ap::ms3RefillFrames (14400, 1920, 1200) == 720 &&
           ap::ms3RefillFrames (14400, 1920, 1920) == 0 &&
           ap::ms3RefillFrames (512, 1920, 0) == 512 &&
           ap::ms3RefillFrames (512, 1920, 513) == 0,
           "every event refills only the missing frames without overfilling");
    return failures ? 1 : 0;
}
