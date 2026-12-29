//==============================================================================
// ms3_selfcheck.h — headless self-check for the MuseScore 3 companion
//
// Why this exists: "the player follows the score" is the whole point of the
// MuseScore 3 build, and it is also the hardest claim to verify — it depends on
// a running host, a live playback cursor and a real audio device. This mode
// makes that claim measurable instead of asserted:
//
//   MuseSync-MuseScore3.exe --selfcheck <audio> <seconds> [--seek <sec>]
//
// It loads the accompaniment, opens the real output device, then for the given
// duration samples both sides of the bargain every 50 ms — the host's position
// (via UI Automation) and the player's own read position — and reports how far
// apart they stayed. It also exercises the seek round-trip when asked, so the
// path that moves MuseScore from the player is covered too.
//==============================================================================
#pragma once

namespace ap {

/// Runs the self-check. Returns 0 when the measured agreement is within
/// tolerance, 1 when it is not, and 2 when the check could not run (no host,
/// no audio device) — so "not applicable" never looks like "passed".
int runSelfCheck (int argc, wchar_t** argv);

} // namespace ap
