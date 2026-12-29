# MuseScore 3 plugin API — differences that matter

Verified against `v3.6.2` sources and by running probes in the real host.

## Available and reliable

* `Score`: `nmeasures`, `ntracks`, `nstaves`, `duration` (ms), `firstMeasure`,
  `lastMeasure`, `firstSegment`, `lastSegment`, `newCursor()`,
  `startCmd()/endCmd()`, `ntracks`.
* `Measure`: `timesigNominal`, `timesigActual` (Fraction-like with
  `numerator`/`denominator`), `nextMeasure`, `prevMeasure`, `firstSegment`,
  `lastSegment`, plus the generic `Element` property bag which includes
  `noOffset`, `irregular`, `measureNumberMode`, `repeatCount`, `playRepeats`.
* `Segment`: `tick`, `next`, `prev`, `segmentType`, `elementAt(track)`.
* `Cursor`: `tick`, `time` (milliseconds), `tempo` (quarter notes per second),
  `rewind(mode)`, `rewindToTick(tick)`, `next()`, `nextMeasure()`,
  `staffIdx`, `track`, `voice`, `filter`, `element`, `segment`, `measure`.
* `Selection`: `select(element, add)`, `selectRange(startTick, endTick,
  startStaff, endStaff)`, `isRange`, `startSegment`, `endSegment`, `elements`.
* `cmd(action)` — confirmed working for `play` (toggle), and the shortcut table
  provides `rewind`, `seek-begin`, `seek-end`, `play-prev-measure`,
  `play-next-measure`, `play-prev-chord`, `play-next-chord`, `repeat`,
  `loop`, `loop-in`, `loop-out`.

  Verified working from a plugin: `play` (toggles), `rewind`, `select-next-measure`.
  **Careful:** `play-prev-measure` / `play-next-measure` are only valid in
  `STATE_NORMAL`; when they are not, MuseScore raises a **modal** "Invalid
  Command" message box (`MuseScore::cmd` → `QMessageBox::warning`). In headless
  `-p` runs that dialog blocks forever, which is why a probe batch must be
  monitored and the invalid actions avoided in production code.
* `FileIO` (read/write/remove), `QProcess`, `Qt.labs.settings`,
  `QtQuick.Window`, both Controls modules, `QtWebEngine`, `QtGraphicalEffects`.

## Missing versus MuseScore 4

* **No playback position anywhere in the plugin API.** No `playPos` on `Score`
  or `Cursor`, and `onScoreStateChanged` never fires for playback progress.
* **No `Measure.no`.** MuseScore 4 exposes the printed measure number directly;
  in MuseScore 3 the wrapper only carries the generic `noOffset`/`irregular`
  properties, so the printed number must be reconstructed from the sequential
  index plus `noOffset`.
* **No `Segment.fraction`** (MuseScore 4 addition); use `Segment.tick`.
* **No `Cursor.time()` signature variants.** `Cursor.time` is a plain property
  returning milliseconds.
* **`MScore` is not importable as an identifier**, so enum constants (
  `MScore.play`, `MScore.LEFT`, …) are not available to plugins.
* **No `QtMultimedia`**, so a plugin cannot decode or play audio by itself.
* **No VST/VST3 hosting in the application at all.**

## Playhead consequence

On stock MuseScore 3.6.2 the plugin cannot see playback progress, so the live
playhead has to be observed from outside the host. The status bar text
`bar:beat:tick` is exposed through UI Automation and was measured updating at
playback rate, which is what the compatibility path uses.

That limitation is a property of the plugin API, not of the standalone player.
The current product path deliberately accepts this limit and does not patch,
replace, or inject the official MuseScore 3.6.2 binary. The older process-internal
source experiment is not enabled in release builds or shipped in the installer.

## Measure numbering in MuseScore 3

Reconstructing the printed number:

* Start from the 1-based sequential index of the measure.
* Add the cumulative `noOffset` values up to and including the current measure.
* A measure with `irregular: true` still occupies one sequence slot but does not
  advance the printed number.

This matches how MuseScore itself computes `Measure::no()` on the layout side
and is what the existing MuseScore 4 bridge does with its MT2 `measures` list.
