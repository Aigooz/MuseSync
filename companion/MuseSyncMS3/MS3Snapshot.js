// MuseSync Bridge for MuseScore 3 — score snapshot and command codec.
//
// This is the MuseScore 3 counterpart of companion/MuseToneSync/ScoreSnapshot.js.
// It uses the MT3 / MC1 / MP1 wire format shared by source/scorebridge.cpp.
// MS3 measure entries can also include the actual fraction used by its status
// readout; the decoder remains compatible with older three-field entries.
//
// Differences from the MuseScore 4 version, all verified against v3.6.2:
//   * Score.firstSegment() exists, and Segment exposes `tick` (not `fraction`).
//   * Cursor has no rewindToFraction(); it has rewindToTick(tick).
//   * Cursor.time is a property holding milliseconds from the score start.
//   * Measure has no `no`; the printed number is rebuilt from the sequential
//     index plus each measure's `noOffset`.
//   * Measure.timesigActual may be missing on very old scores; fall back to
//     the nominal signature, as the MuseScore 4 bridge does.

function readScore(score, division) {
    if (!score || !score.firstMeasure) return null;
    division = Number(division);
    if (!(division > 0)) division = 480;

    var cursor = score.newCursor();
    cursor.filter = -1;
    cursor.rewind(0);
    var bpm = Number(cursor.tempo) * 60;
    if (!isFinite(bpm) || bpm < 1 || bpm > 1000) return null;

    var changes = [];
    var measures = [];
    var initial = null;
    var previous = null;
    var measure = score.firstMeasure;
    var bar = 1;
    // Mirrors LayoutContext::adjustMeasureNo (libmscore/layout.cpp):
    //     measureNo += m->noOffset();
    //     m->setNo(measureNo);
    //     if (!m->irregular()) ++measureNo;
    // MuseScore's Measure::no() is zero-based, so the printed number is no + 1.
    // Rebuilding it here is required because the MuseScore 3 plugin API does not
    // expose the computed number the way MuseScore 4 does.
    var counted = 0;
    while (measure) {
        if (bar > 100000) return null;
        var fraction = measure.timesigNominal;
        if (!fraction) return null;
        var beats = Number(fraction.numerator);
        var denominator = Number(fraction.denominator);
        if (beats < 1 || beats > 32 || beats % 1 !== 0 ||
                [2, 4, 8, 16].indexOf(denominator) < 0) return null;
        var meter = beats + "," + denominator;
        if (!initial) initial = { beats: beats, denominator: denominator };
        else if (meter !== previous) changes.push(bar + "," + meter);
        if (changes.length > 10000) return null;

        var actual = measure.timesigActual || fraction;
        if (!isFinite(actual.numerator) || actual.numerator <= 0 ||
                actual.numerator % 1 !== 0 || actual.numerator > 100000 ||
                !isFinite(actual.denominator) || actual.denominator <= 0 ||
                actual.denominator % 1 !== 0 || actual.denominator > 1920 ||
                1920 % actual.denominator !== 0) return null;
        var quarters = 4 * Number(actual.numerator) / Number(actual.denominator);

        counted += Number(measure.noOffset) || 0;
        var irregular = measure.irregular === true;
        // setNo(measureNo) — zero-based internally, so the printed number is +1.
        var printed = counted + 1;
        if (!irregular) ++counted;

        var differentActual = Number(actual.numerator) !== beats ||
                              Number(actual.denominator) !== denominator;
        if (differentActual || printed !== bar) {
            var item = bar + "," + quarters.toFixed(9) + "," + printed;
            // MS3 TimeSigMap uses this actual fraction in its status readout;
            // duration alone cannot distinguish, for example, 2/4 from 1/2.
            if (differentActual) item += "," + actual.numerator + "," + actual.denominator;
            measures.push(item);
        }
        previous = meter;
        measure = measure.nextMeasure;
        ++bar;
    }

    var tempos = tempoChanges(score, division, bpm);
    if (tempos === null) return null;
    if (tempos.length && tempos[0].quarter === 0) bpm = tempos[0].bpm;

    return { bpm: bpm, beats: initial.beats, denominator: initial.denominator,
             changes: changes.join(";"), measures: measures.join(";"),
             tempos: temposToString(tempos) };
}

// Walk the score's global Segment chain once and read the tempo at each unique
// tick, keeping only the points where the tempo actually changes.
//
// `Score.firstSegment()` wraps `score()->firstSegment(SegmentType::All)`, and
// `Segment.next` wraps `Segment::next1()` without stopping at a measure border.
// The chain therefore covers every staff and voice. This matters for both
// correctness and UI responsiveness: the previous implementation scanned every
// track separately (up to 1024 tracks), which took hundreds of milliseconds on
// a large orchestral score and blocked MuseScore's QML/UI thread.
//
// Use Segment::annotations rather than track 0. TempoText is stored in the
// global annotation list; Segment::elementAt(track) only looks at that track's
// normal element array and misses a marker attached to another voice/staff.
// For scores whose QML wrapper does not expose annotation lists, retain the
// exact per-track TempoMap sampler below as a compatibility fallback.
function tempoChanges(score, division, bpm) {
    var segment = null;
    try {
        // Score.firstSegment is Q_INVOKABLE in MuseScore 3.6.2. Keep the
        // property form as a compatibility fallback for wrappers/tests that
        // expose it as a read-only object instead.
        segment = typeof score.firstSegment === "function"
            ? score.firstSegment() : score.firstSegment;
    } catch (error) {
        segment = null;
    }

    // Qt 5.9 has the Element enum in the MuseScore import. Test doubles and
    // stripped wrappers may omit it; in that case use the legacy scan.
    var tempoType = null;
    try {
        if (typeof Element !== "undefined" && Element.TEMPO_TEXT !== undefined)
            tempoType = Element.TEMPO_TEXT;
    } catch (error) {
        tempoType = null;
    }
    var annotationsAvailable = false;
    if (segment) {
        try {
            annotationsAvailable = segment.annotations !== undefined &&
                segment.annotations !== null;
        } catch (error) {
            annotationsAvailable = false;
        }
    }
    if (!segment || tempoType === null || !annotationsAvailable)
        return trackTempoChanges(score, division, bpm);

    var fermataType = null, breathType = null, layoutBreakType = null;
    try {
        if (typeof Element !== "undefined") {
            if (Element.FERMATA !== undefined) fermataType = Element.FERMATA;
            if (Element.BREATH !== undefined) breathType = Element.BREATH;
            if (Element.LAYOUT_BREAK !== undefined) layoutBreakType = Element.LAYOUT_BREAK;
        }
    } catch (error) {
        return trackTempoChanges(score, division, bpm);
    }

    var points = [];
    var lastTick = -1;
    var guard = 0;
    var hasPlaybackPause = false;

    // TempoText is the fast discovery path, but the full TempoMap also contains
    // materialized fermata slowdown/recovery and pauses. Detect those in the
    // same global traversal. A second cursor walk doubled the QML-thread cost
    // on large scores.
    while (segment) {
        if (++guard > 1000000) return null;
        var tick = Number(segment.tick);
        if (!isFinite(tick) || tick < 0 || tick < lastTick) return null;
        var annotations = [];
        try {
            annotations = segment.annotations || [];
        } catch (error) {
            return trackTempoChanges(score, division, bpm);
        }
        for (var i = 0; i < annotations.length; ++i) {
            var annotation = annotations[i];
            if (!annotation) continue;
            if (annotation.type === fermataType) {
                // Only a fermata with playback enabled changes TempoMap.
                // Older QML wrappers may omit `play`; sample conservatively.
                if (annotation.play === undefined || annotation.play)
                    hasPlaybackPause = true;
                continue;
            }
            if (annotation.type === breathType ||
                    annotation.type === layoutBreakType) {
                hasPlaybackPause = true;
                continue;
            }
            if (annotation.type !== tempoType) continue;
            var tempo = Number(annotation.tempo) * 60;
            if (!isFinite(tempo) || tempo < 1 || tempo > 1000) return null;
            points.push({ tick: tick, bpm: tempo, order: points.length });
        }
        lastTick = tick;
        try {
            segment = segment.next;
        } catch (error) {
            return trackTempoChanges(score, division, bpm);
        }
    }

    // The cursor sampler is the strict source for a TempoMap that includes
    // temporary pauses. Scores with plain TempoText avoid up to one cursor per
    // staff entirely.
    if (hasPlaybackPause)
        return trackTempoChanges(score, division, bpm);

    points.sort(function(a, b) { return a.tick - b.tick || a.order - b.order; });
    var out = [];
    var lastBpm = bpm;
    for (var j = 0; j < points.length; ++j) {
        while (j + 1 < points.length && points[j + 1].tick === points[j].tick) ++j;
        if (Math.abs(points[j].bpm - lastBpm) > 0.000001) {
            out.push({ quarter: points[j].tick / division, bpm: points[j].bpm });
            lastBpm = points[j].bpm;
        }
    }
    return out;
}

/// Compatibility path for early MS3 builds and test doubles whose `firstSegment`
/// is unavailable. This retains the old per-track scan as a fallback only.
function trackTempoChanges(score, division, bpm) {
    var points = [];
    var guard = 0;
    var tracks = Math.min(Number(score.ntracks) || 1, 1024);
    for (var track = 0; track < tracks; ++track) {
        var cursor = score.newCursor();
        cursor.filter = -1;
        cursor.track = track;
        cursor.rewind(0);
        var lastTick = -1;
        while (cursor.segment) {
            if (++guard > 1000000) return null;
            var tick = Number(cursor.tick);
            var tempo = Number(cursor.tempo) * 60;
            if (!isFinite(tick) || tick < 0 || tick < lastTick ||
                    !isFinite(tempo) || tempo < 1 || tempo > 1000) return null;
            points.push({ tick: tick, bpm: tempo, order: points.length });
            lastTick = tick;
            if (!cursor.next()) break;
        }
    }
    points.sort(function(a, b) { return a.tick - b.tick || a.order - b.order; });

    var out = [];
    var lastBpm = bpm;
    for (var i = 0; i < points.length; ++i) {
        while (i + 1 < points.length && points[i + 1].tick === points[i].tick) ++i;
        if (Math.abs(points[i].bpm - lastBpm) > 0.000001) {
            out.push({ quarter: points[i].tick / division, bpm: points[i].bpm });
            lastBpm = points[i].bpm;
        }
    }
    return out;
}

function temposToString(tempos) {
    var out = [];
    for (var i = 0; i < tempos.length; ++i)
        out.push(tempos[i].quarter.toFixed(9) + "," + tempos[i].bpm.toFixed(6));
    return out.join(";");
}

// Score seconds for a position expressed in whole notes (quarters from the
// score start), using the same piecewise-constant tempo integration the C++
// TempoTimeline performs. Used to turn an incoming seek request into a tick.
function secondsToQuarter(metadata, seconds) {
    if (!metadata || !(seconds >= 0)) return null;
    var bpm = Number(metadata.bpm);
    if (!isFinite(bpm) || bpm <= 0) return null;
    var points = parseTempos(metadata.tempos);
    var previous = 0, elapsed = 0;
    for (var i = 0; i < points.length; ++i) {
        var at = points[i].quarter;
        if (at <= previous) continue;
        var span = (at - previous) * 60 / bpm;
        if (elapsed + span > seconds)
            return previous + (seconds - elapsed) * bpm / 60;
        elapsed += span;
        previous = at;
        bpm = points[i].bpm;
        if (!isFinite(bpm) || bpm <= 0) return null;
    }
    return previous + (seconds - elapsed) * bpm / 60;
}

// Selection polling converts the same immutable tempo map every 150 ms.
// Qt 5.9's JS engine re-runs string splitting on each call, so retain the last
// parsed point list by its wire value. Metadata replacement changes the text
// and naturally invalidates the cache.
var cachedTempoText = null;
var cachedTempoPoints = [];

function parseTempos(text) {
    var source = text ? String(text) : "";
    if (source === cachedTempoText) return cachedTempoPoints;
    var out = [];
    var list = source.length ? source.split(";") : [];
    for (var i = 0; i < list.length; ++i) {
        if (!list[i]) continue;
        var fields = list[i].split(",");
        var quarter = Number(fields[0]), bpm = Number(fields[1]);
        if (isFinite(quarter) && isFinite(bpm) && quarter >= 0 && bpm > 0)
            out.push({ quarter: quarter, bpm: bpm });
    }
    cachedTempoText = source;
    cachedTempoPoints = out;
    return out;
}

function encodeSnapshot(metadata, now, session) {
    return encodeSnapshotBundle(metadata, now, session).hex;
}

// Split the timestamped line into a stable timestamp-free body. The QML host
// writes a small liveness heartbeat; rebuilding and encoding the whole tempo/meter
// snapshot each time was a needless UI-thread cost on large scores.
function encodeSnapshotBundle(metadata, now, session) {
    if (!metadata) return { hex: "", body: "" };
    var body = "MT3|" + metadata.bpm.toFixed(6) + "|" +
            metadata.beats + "|" + metadata.denominator + "|" + metadata.changes + "|" +
            metadata.measures + "|" + session + "|" + (metadata.tempos || "");
    return { hex: encodeSnapshotWithBody(metadata, now, session, body), body: body };
}

function encodeSnapshotWithBody(metadata, now, session, body) {
    if (!metadata || !body) return "";
    var prefix = "MT3|";
    var first = body.indexOf("|");
    if (first < 0 || body.substr(0, 4) !== prefix) return encodeSnapshot(metadata, now, session);
    var text = prefix + Math.floor(now) + body.substr(first);
    // Hex keeps QSettings' INI escaping of commas and semicolons out of the protocol.
    var hex = "";
    for (var i = 0; i < text.length; ++i)
        hex += ("0" + text.charCodeAt(i).toString(16)).slice(-2);
    return hex;
}

function parseSeekCommand(text, session, now) {
    var parts = String(text).split("|");
    if (parts.length !== 5 || parts[0] !== "MC1" || !session || parts[3] !== session ||
            !/^[0-9]+-[0-9]+$/.test(parts[1]) || !/^[0-9]+$/.test(parts[2]) ||
            !/^[0-9]+(\.[0-9]+)?$/.test(parts[4])) return null;
    var stamp = Number(parts[2]);
    var seconds = Number(parts[4]);
    // The 3 s staleness window matches the MuseScore 4 bridge, so both bridges
    // accept and reject exactly the same command stream.
    if (stamp > now || now - stamp > 3000 || !isFinite(seconds) || seconds > 86400) return null;
    return { id: parts[1], seconds: seconds };
}

// MuseScore 3 has no seek-to-tick action, but it does not need one either:
// Selection.select(note) is itself the seek. Score::select() ends with
// MasterScore::setPlayPos(e->playTick()), and Seq::start() begins at
// Score::playPos() (*both verified in the 3.6.2 sources*), so selecting the
// target note and then pressing play starts playback exactly there.
//
// An earlier revision also issued cmd("loop-in") + cmd("loop") after selecting.
// That was the bug behind the jumping tempo/bar/meter readout: cmd("loop-in")
// calls Seq::setLoopIn() *and* turns the loop on, and cmd("loop") does not
// toggle it — it calls setLoopSelection(), which rebuilds loopIn/loopOut from
// the *current selection*. With a single note selected the loop collapsed to
// that note (~0.8 s at 83 BPM 4/4), playback wrapped inside it, and the status
// bar's tick snapped back to the loop start every pass. The playhead read-out
// then jumped backwards far enough to trip the player's hard-seek threshold,
// which looked like the tempo and bar number flapping. Selection alone is the
// whole seek; nothing else is required.
function selectPlaybackTick(score, tick, division, onSelected) {
    if (!score || !score.selection || !(tick >= 0) || !(division > 0)) return false;

    // Try the exact position first. The previous implementation always walked
    // every staff from tick 0 and then walked backwards through the cursor,
    // which is several hundred thousand QML property reads on a large score.
    // MuseScore 3's Cursor and Selection accept a broad list of element types,
    // while selectRange() is always accepted for a valid interval. Prefer the
    // exact range when it genuinely moves the play position; fall back to the
    // nearest selectable note only when the host rejects it.
    var fastStaffCount = Math.min(Math.max(1, Number(score.nstaves) || 1), 64);
    try {
        if (score.selection.selectRange(tick, tick, 0, fastStaffCount)) {
            if (onSelected) onSelected(tick);
            return true;
        }
    } catch (error) {
        // Older MuseScore 3 wrappers can reject a zero-width range; the nearest
        // note path below remains the compatibility route.
    }

    // MuseScore 3 accepts a narrower set of elements than MuseScore 4:
    // UndoMacro::canRecordSelectedElement() allows notes, rests, most text and
    // fret diagrams — but explicitly *excludes chords. The element to select is
    // therefore the Note inside the chord, as in the MuseScore 4 bridge.
    //
    // Every track is tried and the closest element to the requested tick wins.
    // One track is not enough: an empty or rest-only staff fails the walk for
    // whole regions — measured on an 8-staff ensemble where a seek to 65 s
    // failed because track 0 had nothing selectable there.
    // ⚠️ MuseScore 3 ships Qt 5.9, whose QML JS engine rejects ES6 `const`/`let`
    // in this position: the whole .js import fails and the plugin is dropped from
    // the Plugin Manager with no error. Every declaration in this file must stay
    // `var`. (This was found the hard way: a single `const` here silently
    // unregistered the plugin.)
    var tracks = Math.min(Number(score.ntracks) || 1, 1024);
    var bestTick = -1;
    var bestElement = null;

    for (var track = 0; track < tracks; ++track) {
        var cursor = score.newCursor();
        cursor.filter = -1;
        cursor.track = track;
        // Cursor.rewindToTick() is part of the public MuseScore 3.5+ API and
        // positions the cursor at the requested tick without walking the whole
        // score from its beginning. The old loop was O(score length) for every
        // track and could block MuseScore's GUI during a seek in a large score.
        var positioned = false;
        try {
            if (typeof cursor.rewindToTick === "function") {
                cursor.rewindToTick(tick);
                positioned = true;
            }
        } catch (error) {
            positioned = false;
        }
        if (!positioned) {
            // Compatibility with early MS3 builds and test doubles. Keep the
            // old bounded walk only as a fallback, not on the normal path.
            cursor.rewind(0);
            var guard = 0;
            var lastTick = -1;
            while (cursor.segment && ++guard < 200000) {
                var at = Number(cursor.tick);
                if (!isFinite(at) || at < 0 || at < lastTick) break;
                lastTick = at;
                if (at >= tick) break;
                if (!cursor.next()) break;
            }
        }
        // Walk a little forward from the nearest segment on this track.
        var attempts = 0;
        while (cursor.segment && attempts++ < 64) {
            var element = noteOf(cursor.element);
            if (element) {
                var here = Number(cursor.tick);
                if (isFinite(here) && here >= 0 &&
                        (bestTick < 0 || Math.abs(here - tick) < Math.abs(bestTick - tick))) {
                    bestTick = here;
                    bestElement = element;
                }
            }
            if (!cursor.next()) break;
        }
    }

    if (bestElement) {
        try {
            if (score.selection.select(bestElement, false)) {
                if (onSelected) onSelected(bestTick);
                return true;
            }
        } catch (error) {
            // Fall through to the range fallback below.
        }
    }

    // Very sparse region: fall back to a range selection, which the host accepts
    // and which still moves the view to the requested position.
    var nstaves = Math.min(Number(score.nstaves) || 1, 64);
    var step = Math.max(1, Math.floor(division));
    for (var i = 0; i < 8; ++i) {
        if (score.selection.selectRange(tick, tick + step * (i + 1), 0, nstaves)) {
            if (onSelected) onSelected(tick);
            return true;
        }
    }
    return false;
}

/// The element to hand to Selection.select(): the note of a chord, or the
/// element itself when it is a rest or other directly selectable type.
function noteOf(element) {
    if (!element) return null;
    var notes = element.notes;
    if (notes && notes.length) return notes[0];
    return element;
}

// Score seconds for the current selection, so the player can follow a click in
// the score even while playback is stopped. Mirrors the MuseScore 4 helper:
// a range selection uses its start segment, a list selection uses the earliest
// element tick, and both are converted through the tempo map.
function selectionSeconds(score, division, metadata) {
    if (!score || !score.selection || !metadata || !(division > 0)) return null;
    var selection = score.selection;
    var tick = null;
    try {
        if (selection.isRange && selection.startSegment)
            tick = Number(selection.startSegment.tick);
        else {
            var elements = selection.elements || [];
            for (var i = 0; i < elements.length; ++i) {
                var element = elements[i];
                for (var depth = 0; element && depth < 8; ++depth, element = element.parent) {
                    var t = Number(element.tick);
                    if (isFinite(t) && t >= 0) {
                        tick = tick === null ? t : Math.min(tick, t);
                        break;
                    }
                }
            }
        }
    } catch (error) {
        return null;
    }
    if (tick === null || !isFinite(tick) || tick < 0) return null;
    return secondsAtTick(metadata, tick, division);
}

function secondsAtTick(metadata, tick, division) {
    var quarter = tick / division;
    var previous = 0, seconds = 0, bpm = Number(metadata.bpm);
    if (!isFinite(bpm) || bpm <= 0) return null;
    var points = parseTempos(metadata.tempos);
    for (var i = 0; i < points.length; ++i) {
        var at = points[i].quarter;
        if (at > quarter) break;
        seconds += (at - previous) * 60 / bpm;
        previous = at;
        bpm = points[i].bpm;
        if (!isFinite(bpm) || bpm <= 0) return null;
    }
    seconds += (quarter - previous) * 60 / bpm;
    return isFinite(seconds) && seconds >= 0 && seconds <= 86400 ? seconds : null;
}

function localFilePath(url) {
    var path = decodeURIComponent(String(url));
    if (path.indexOf("file:///") === 0) path = path.slice(8);
    else if (path.indexOf("file://") === 0) path = "//" + path.slice(7);
    return path;
}
