// Regression test for companion/MuseSyncMS3/MS3Snapshot.js.
//
// Runs the MuseScore 3 bridge logic under Node against mock score objects, the
// same way tests/score_snapshot_test.cjs covers the MuseScore 4 bridge. This
// catches protocol and arithmetic regressions without launching MuseScore.

const fs = require('node:fs');
const vm = require('node:vm');
const assert = require('node:assert/strict');
const path = require('node:path');

const script = fs.readFileSync(
    path.join(__dirname, '../companion/MuseSyncMS3/MS3Snapshot.js'), 'utf8');
const api = vm.createContext({});
vm.runInContext(script, api);

// A mock score shaped like the MuseScore 3 wrapper: measures carry timesig
// fractions and noOffset, and the cursor iterates segments with .next().
function score({ tempo = 2, measures = [[4, 4]], ntracks = 4, segmentTempos = null,
                 segments = null, annotations = null } = {}) {
    let next = null;
    for (let i = measures.length - 1; i >= 0; --i) {
        const [numerator, denominator, actualN, actualD, noOffset = 0, irregular = false] = measures[i];
        next = {
            timesigNominal: { numerator, denominator },
            timesigActual: { numerator: actualN ?? numerator, denominator: actualD ?? denominator },
            noOffset, irregular, nextMeasure: next,
        };
    }

    const points = segmentTempos || [{ tick: 0, tempo }];
    let cursorCreations = 0;
    let allSegment = null;
    if (segments) {
        let next = null;
        for (let i = segments.length - 1; i >= 0; --i) {
            const source = segments[i];
            const list = annotations ? (annotations[source.tick] || []) : [];
            next = { tick: source.tick, annotations: list, next };
        }
        allSegment = next;
    }
    return {
        firstMeasure: next,
        ntracks,
        nstaves: 1,
        firstSegment: segments ? () => allSegment : undefined,
        get cursorCreations() { return cursorCreations; },
        newCursor: () => {
            let i = 0;
            ++cursorCreations;
            return {
                filter: 0, track: 0,
                rewind() { i = 0; },
                next() { i += 1; return i < points.length; },
                get segment() { return i < points.length ? {} : null; },
                get tick() { return points[Math.min(i, points.length - 1)].tick; },
                get tempo() { return points[Math.min(i, points.length - 1)].tempo; },
            };
        },
    };
}

// --- basic shape ------------------------------------------------------------
assert.equal(api.readScore(null, 480), null);
assert.equal(api.readScore({}, 480), null);

const plain = api.readScore(score(), 480);
assert.equal(plain.bpm, 120, 'tempo is reported in BPM');
assert.equal(plain.beats, 4);
assert.equal(plain.denominator, 4);
assert.equal(plain.changes, '', 'a score that never changes meter has no changes');
assert.equal(plain.measures, '', 'a regular score has no measure overrides');
const bundle = api.encodeSnapshotBundle(plain, 123456, '123456-1');
const refreshed = api.encodeSnapshotWithBody(plain, 223456, '123456-1', bundle.body);
const refreshedText = Buffer.from(refreshed, 'hex').toString('ascii');
assert.equal(refreshedText, 'MT3|223456|120.000000|4|4|||123456-1|',
    'cached snapshot body refreshes only the timestamp');
assert.equal(api.encodeSnapshot(plain, 223456, '123456-1'), refreshed,
    'cached and uncached snapshot encoders agree');

// --- invalid tempo ----------------------------------------------------------
assert.equal(api.readScore(score({ tempo: 0 }), 480), null);
assert.equal(api.readScore(score({ tempo: 100 }), 480), null, 'BPM above 1000 is rejected');

// --- meter changes ----------------------------------------------------------
const changing = api.readScore(score({
    tempo: 1.5,
    measures: [[7, 8], [7, 8], [3, 4], [4, 4]],
}), 480);
assert.equal(changing.bpm, 90);
assert.equal(changing.beats, 7);
assert.equal(changing.denominator, 8);
assert.equal(changing.changes, '3,3,4;4,4,4', 'only actual changes are listed, from bar 3 on');

// --- anacrusis --------------------------------------------------------------
// A pickup measure carries noOffset -1, so it prints as measure 0. MS3 also
// transmits its actual fraction to preserve the status-bar beat unit.
const pickup = api.readScore(score({
    tempo: 2,
    measures: [[4, 4, 1, 4, -1], [4, 4, 4, 4, 0], [3, 4, 2, 4, 0]],
}), 480);
assert.equal(pickup.beats, 4);
assert.equal(pickup.changes, '3,3,4');
assert.equal(pickup.measures, '1,1.000000000,0,1,4;2,4.000000000,1;3,2.000000000,2,2,4',
    'anacrusis, restore and meter change all appear as measure overrides');
const halfNotePickup = api.readScore(score({
    measures: [[4, 4, 1, 2], [4, 4]],
}), 480);
assert.equal(halfNotePickup.measures, '1,2.000000000,1,1,2',
    'the actual fraction preserves MS3 status-bar beat units');
const equivalentButDifferentFraction = api.readScore(score({
    measures: [[4, 4, 1, 1]],
}), 480);
assert.equal(equivalentButDifferentFraction.measures, '1,4.000000000,1,1,1',
    'equal duration with a different denominator still changes the readout');

// --- measure numbering follows MuseScore's layout rule ----------------------
// libmscore/layout.cpp LayoutContext::adjustMeasureNo:
//     measureNo += m->noOffset();
//     m->setNo(measureNo);
//     if (!m->irregular()) ++measureNo;
// Measure::no() is zero-based, so the printed number is no + 1. "Add 9 to
// measure number" on the third measure therefore prints 12.
const numbered = api.readScore(score({
    tempo: 2,
    measures: [[4, 4, 4, 4, 0], [4, 4, 4, 4, 0], [4, 4, 4, 4, 9]],
}), 480);
assert.equal(numbered.measures, '3,4.000000000,12');

// A single measure with an offset behaves like the MuseScore 4 case where the
// API already folded the offset into `no`.
const offsetOnly = api.readScore(score({ tempo: 2, measures: [[4, 4, 4, 4, 9]] }), 480);
assert.equal(offsetOnly.measures, '1,4.000000000,10');

// --- irregular measures do not advance the count ----------------------------
// layout.cpp skips `++measureNo` for irregular measures, so the bar *after* one
// repeats a number. Tracing bars 1..4 with bar 3 irregular:
//   bar 1: no=0 print 1, ++         bar 2: no=1 print 2, ++
//   bar 3: no=2 print 3, no ++      bar 4: no=2 print 3, ++
// Bar 4 therefore prints 3 while sitting at index 4, which is an override.
const irregular = api.readScore(score({
    tempo: 2,
    measures: [[4, 4, 4, 4, 0], [4, 4, 4, 4, 0], [4, 4, 4, 4, 0, true], [4, 4, 4, 4, 0]],
}), 480);
assert.equal(irregular.measures, '4,4.000000000,3',
    'the bar after an irregular measure repeats the number it consumed');

// A trailing irregular measure changes nothing visible, because the skip only
// affects the measure that follows it.
const trailingIrregular = api.readScore(score({
    tempo: 2,
    measures: [[4, 4, 4, 4, 0], [4, 4, 4, 4, 0], [4, 4, 4, 4, 0, true]],
}), 480);
assert.equal(trailingIrregular.measures, '');

// --- tempo map --------------------------------------------------------------
const tempoMap = api.readScore(score({
    tempo: 2,
    measures: [[4, 4], [3, 4], [3, 4]],
    segmentTempos: [
        { tick: 0, tempo: 2 }, { tick: 960, tempo: 1 },
        { tick: 1920, tempo: 1 }, { tick: 2400, tempo: 3 },
    ],
}), 480);
assert.equal(tempoMap.tempos, '2.000000000,60.000000;5.000000000,180.000000');
assert.equal(tempoMap.changes, '2,3,4');

// --- global segment tempo scan ----------------------------------------------
// MuseScore marks the final segment as the end of the score. The public cursor
// is advanced alongside the segment chain instead of calling rewindToTick at
// that final tick (which dereferences a missing segment in 3.6.2).
const globalSegments = [
    { tick: 0 }, { tick: 960 }, { tick: 1920 }, { tick: 2400 },
];
api.Element = { TEMPO_TEXT: 87 };
const globalTempo = api.readScore(score({
    tempo: 2,
    measures: [[4, 4], [3, 4], [3, 4]],
    segmentTempos: [
        { tick: 0, tempo: 2 }, { tick: 960, tempo: 1 },
        { tick: 1920, tempo: 1 }, { tick: 2400, tempo: 3 },
    ],
    segments: globalSegments,
    annotations: {
        0: [{ type: 87, tempo: 2 }],
        960: [{ type: 87, tempo: 1 }],
        2400: [{ type: 87, tempo: 3 }],
    },
}), 480);
assert.equal(globalTempo.tempos, tempoMap.tempos,
    'annotation tempo map and legacy cursor scan agree for plain TempoText');

// TempoText is stored in Segment::annotations, not in track 0's element list.
// A marker on a later voice/staff must still be found.
const nonTrackZeroScore = score({
    tempo: 2,
    ntracks: 8,
    segments: [{ tick: 0 }, { tick: 960 }],
    annotations: {
        0: [{ type: 87, tempo: 2 }],
        960: [{ type: 87, tempo: 1.25 }],
    },
});
const nonTrackZero = api.readScore(nonTrackZeroScore, 480);
assert.equal(nonTrackZero.tempos, '2.000000000,75.000000',
    'global annotation scan finds a TempoText outside track zero');
assert.equal(nonTrackZeroScore.cursorCreations, 1,
    'the fast map scan uses one cursor instead of one per track');

// Two TempoTexts at one tick retain the last textual marker, matching the
// host's ordered annotation application, and still produce one change.
const sameTick = api.readScore(score({
    tempo: 2,
    segments: [{ tick: 0 }, { tick: 960 }, { tick: 1440 }],
    annotations: {
        0: [{ type: 87, tempo: 2 }],
        960: [{ type: 87, tempo: 1.1 }, { type: 87, tempo: 1.4 }],
    },
}), 480);
assert.equal(sameTick.tempos, '2.000000000,84.000000');

// If the host/test double cannot expose annotations, the legacy exact TempoMap
// scan is still used. This is important for all supported 3.5.x builds.
delete api.Element;
const fallback = api.readScore(score({
    tempo: 2,
    segmentTempos: [{ tick: 0, tempo: 2 }, { tick: 960, tempo: 1 }],
    segments: globalSegments,
}), 480);
assert.equal(fallback.tempos, '2.000000000,60.000000',
    'missing the QML annotation enum falls back to cursor tempo mapping');

// --- encoding ---------------------------------------------------------------
assert.equal(api.encodeSnapshot(null, 1000, '1-1'), '');
assert.equal(
    Buffer.from(api.encodeSnapshot(plain, 1000, '1000-1'), 'hex').toString(),
    'MT3|1000|120.000000|4|4|||1000-1|',
    'the MT3 wire format matches the MuseScore 4 bridge exactly');

// --- seek commands ----------------------------------------------------------
assert.equal(api.parseSeekCommand('MC1|123-1|1000|100-1|1.25', '100-1', 1100).seconds, 1.25);
for (const text of ['MC1|123-1|1000|other|1', 'MC1|123-1|1000|100-1|-1',
    'MC1|123-1|1000|100-1|NaN', 'MC1|123-1|9999|100-1|1', 'MC1|123-1|1|100-1|1']) {
    assert.equal(api.parseSeekCommand(text, '100-1', 4000), null, text);
}

// --- seconds <-> quarters ---------------------------------------------------
assert.equal(api.secondsToQuarter(plain, 0), 0);
assert.equal(api.secondsToQuarter(plain, 2), 4, '2 s at 120 BPM is 4 quarters');
assert.equal(api.secondsToQuarter(plain, 3), 6);
assert.equal(api.secondsToQuarter(plain, -1), null);

// --- selection position -----------------------------------------------------
const metadata = { bpm: 120, tempos: '' };
assert.equal(api.selectionSeconds(null, 480, metadata), null);
assert.equal(api.selectionSeconds({ selection: {} }, 480, metadata), null);
assert.equal(api.selectionSeconds(0, 480, metadata), null, 'division 0 is rejected');
assert.equal(api.selectionSeconds({
    selection: { isRange: true, startSegment: { tick: 960 } },
}, 480, metadata), 1, 'a range selection reports its start');
assert.equal(api.selectionSeconds({
    selection: { elements: [{ parent: { parent: { tick: 480 } } }] },
}, 480, metadata), 0.5, 'a list selection reports its earliest element');

// --- local path helper ------------------------------------------------------
assert.equal(api.localFilePath('file:///D:/MuseScore%203/plugins/x.ini'), 'D:/MuseScore 3/plugins/x.ini');
assert.equal(api.localFilePath('file://server/share/x.ini'), '//server/share/x.ini');

// --- selectPlaybackTick -----------------------------------------------------
// Builds a score whose staves look like real MuseScore 3 wrappers: segments
// carry chords (rejected by the host) holding notes (accepted), and a staff may
// be empty over a region, which is what broke single-track seeking.
function seekScore(tracks, notes, rangeAccepted = true) {
    const calls = { selections: [], ranges: [] };
    const score = {
        nstaves: Math.max(1, Math.ceil(tracks / 4)),
        ntracks: tracks,
        selection: {
            select(element, add) {
                calls.selections.push({ element, add });
                return element && element.isNote === true;
            },
            selectRange(start, end, from, to) {
                calls.ranges.push([start, end, from, to]);
                return rangeAccepted;
            },
        },
        newCursor() {
            // The code sets `track` after creating the cursor, so the points for
            // the track must be resolved lazily, on first segment access.
            const cursor = {
                filter: 0,
                track: 0,
                rewind() { i = 0; resolved = false; },
                next() { i += 1; return i < points().length; },
                get segment() { return i < points().length ? {} : null; },
                get tick() { const p = points(); return p[Math.min(i, p.length - 1)] ?? 0; },
                get element() {
                    if (i >= points().length) return null;
                    // A chord whose only selectable part is its note.
                    return { name: 'Chord', notes: [{ name: 'Note', isNote: true }] };
                },
            };
            let i = 0;
            const points = () => notes[cursor.track] || [];
            return cursor;
        },
    };
    return { score, calls };
}

// A note is chosen, and the closest one to the requested tick wins.
const single = seekScore(4, [[0, 960, 1920]]);
assert.equal(api.selectPlaybackTick(single.score, 1000, 480), true,
    'a note is selected');
assert.equal(single.calls.ranges.length, 1,
    'a valid exact range avoids scanning every staff');
assert.equal(single.calls.ranges[0][0], 1000);
assert.equal(single.calls.ranges[0][1], 1000,
    'the fast range starts and ends at the exact requested tick');
assert.equal(single.calls.selections.length, 0);

const slow = seekScore(4, [[0, 960, 1920]], false);
assert.equal(api.selectPlaybackTick(slow.score, 1000, 480), true,
    'a note is selected when the exact range is refused');
assert.equal(slow.calls.selections.length, 1);
assert.equal(slow.calls.selections[0].element.name, 'Note',
    'the note inside the chord is selected, never the chord itself');
assert.equal(slow.calls.selections[0].add, false);

// Track 0 being empty must not fail the seek: another staff supplies the note.
const sparse = seekScore(8, [[], [], [4800], []]);
assert.equal(api.selectPlaybackTick(sparse.score, 4800, 480), true,
    'a note on a later staff is found when the first staff is empty');
assert.equal(sparse.calls.ranges[0][0], 4800,
    'the exact range reaches a position no early staff contains');

// With nothing selectable anywhere, the range fallback is used.
const empty = seekScore(4, [[], [], [], []], true);
assert.equal(api.selectPlaybackTick(empty.score, 2400, 480), true,
    'the range fallback keeps the seek working in a sparse region');
assert.equal(empty.calls.ranges[0][0], 2400, 'the range starts at the target');
assert.equal(empty.calls.ranges[0][2], 0);
assert.equal(empty.calls.ranges[0][3], empty.score.nstaves, 'the range spans every staff');

// And when even the range is refused, the seek reports failure honestly.
const refused = seekScore(4, [[], [], [], []], false);
assert.equal(api.selectPlaybackTick(refused.score, 2400, 480), false);

assert.equal(api.selectPlaybackTick(sparse.score, NaN, 480), false, 'NaN ticks are rejected');
assert.equal(api.selectPlaybackTick(sparse.score, -1, 480), false, 'negative ticks are rejected');
assert.equal(api.selectPlaybackTick(sparse.score, 480, 0), false, 'division 0 is rejected');
assert.equal(api.selectPlaybackTick(null, 0, 480), false);

console.log('ms3_snapshot_test: all assertions passed');
