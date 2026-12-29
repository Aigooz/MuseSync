// MuseSync Bridge for MuseScore 3 (谱伴同步 · MuseScore 3 桥接)
//
// MuseScore 3 cannot load VST3 plugins and its plugin API exposes neither audio
// playback nor the playback position, so this bridge only does the two things
// the host *can* do:
//
//   1. Publish the live score (tempo map, meter changes, measure ticks) so the
//      MuseSync player can draw the accompaniment grid against the real score.
//   2. Accept seek requests and move MuseScore's playback position to the
//      requested score time.
//
// The accompaniment audio and the playhead read-out live in the companion
// player (see docs/MS3-ARCHITECTURE.md), because those are the parts MuseScore 3
// refuses to expose to plugins.
//
// Uses the shared MT3 / MC1 / MP1 formats, with optional MS3-specific actual
// measure fractions for interpreting the status-bar beat unit.

import QtQuick 2.2
import MuseScore 3.0
import FileIO 3.0
import Qt.labs.platform 1.0 as Platform
import "MS3Snapshot.js" as Snapshot

MuseScore {
    id: root
    menuPath: "Plugins.MuseSyncMS3"
    version: "1.0.0"
    description: "MuseSync 桥接：把当前谱面的速度/拍号/小节发给同步播放器，并接受跳转请求。"
    pluginType: "dock"
    dockArea: "right"
    requiresScore: false
    width: 260
    height: 190

    property var metadata: null
    property var lastScore: null
    property bool metadataDirty: true
    property double metadataRefreshAt: 0
    property string scoreSession: ""
    property int sessionCounter: 0
    property string lastCommand: ""
    property string pendingStopSignalId: ""
    property double pendingSeekSentAt: 0
    property bool commandRejected: false
    property string commandRejectedStatus: ""
    /// A rejected target still has to undo the transport Stop issued when the
    /// command arrived. Keep that state until finishSeek() rather than letting
    /// the next command bit clear observed rejection.
    property bool pendingSeekRejected: false
    property string pendingSeekRejectedStatus: ""
    property bool connected: false
    property string statusText: "正在启动…"
    property int publishedCount: 0
    property int seekCount: 0
    property string lastPositionValue: ""
    property double lastPositionRefreshAt: 0
    /// The timestamp is a freshness lease, not score data. Cache the encoded
    /// body so the periodic heartbeat does not rebuild a large hex string on
    /// the host UI thread.
    property string stableSnapshotBody: ""
    property bool stableSnapshotBodyValid: false
    /// Only a semantic score/session change invalidates the encoded body.
    /// Keeping this separate avoids a redundant scan on the first heartbeat.
    property bool stableSnapshotBodyNeedsSession: true

    // ---- 桥接目录 ----------------------------------------------------------
    // StandardPaths is shipped with MuseScore 3's Qt. Both processes use its
    // generic local-data directory; no plugin-install path has to be guessed.
    FileIO {
        id: snapshotFile
        source: ""
    }

    property string bridgeDir: ""
    property string snapshotPath: ""
    property string heartbeatPath: ""
    property string positionPath: ""
    property string commandPath: ""
    property string transportPath: ""
    property string capabilityPath: ""
    /// A fresh native lease means Seq::process() owns transport and seek. The
    /// legacy file command/selection queues then become unnecessary UI work.
    property bool nativeMode: false
    // Injected by the packaged plugin? The production default must be set by
    // the QML source itself; tests may replace the declaration below.
    property string resultPath: ""

    // ⚠️ FileIO.write() truncates the whole file. The metadata snapshot,
    // liveness heartbeat and selection position therefore go to
    // separate files. Sharing one file made the faster writer erase the other
    // section between reads: the snapshot was observable only about 1 time in 6,
    // which made the player report "no bridge" while the bridge looked healthy.
    // The split fixes a defect that was measured, not a hypothetical one.
    function resolveBridgeDir() {
        if (bridgeDir.length) return bridgeDir;
        var dir = Snapshot.localFilePath(
            Platform.StandardPaths.writableLocation(Platform.StandardPaths.GenericDataLocation));
        if (!dir.length) return "";
        bridgeDir = dir;
        snapshotPath = bridgeDir + "/MuseSyncMS3.ini";
        heartbeatPath = bridgeDir + "/MuseSyncMS3Heartbeat.ini";
        positionPath = bridgeDir + "/MuseSyncMS3Position.ini";
        commandPath = bridgeDir + "/MuseSyncMS3Commands.ini";
        transportPath = bridgeDir + "/MuseSyncMS3Transport.ini";
        capabilityPath = bridgeDir + "/MuseSyncMS3Capabilities.ini";
        resultPath = bridgeDir + "/MuseSyncMS3CommandResult.ini";
        return bridgeDir;
    }

    // Minimal INI writer: "key=value" under a single section. Hex payloads never
    // contain newlines or '=', so no escaping is needed.
    function writeIni(path, section, key, value) {
        snapshotFile.source = path;
        return snapshotFile.write("[" + section + "]\r\n" + key + "=" + value + "\r\n");
    }

    function writeCommandResult(value) {
        // FileIO.write() always truncates. In production the backend reads the
        // acknowledgement from its own file so a concurrent command write can
        // never erase it. The offscreen test build points both at one file.
        var path = resultPath.length ? resultPath : commandPath;
        return writeIni(path, "Result", "ack", value);
    }

    function readIni(path, section, key) {
        snapshotFile.source = path;
        if (!snapshotFile.exists()) return "";
        var text = snapshotFile.read();
        if (!text) return "";
        var lines = text.split(/\r?\n/);
        var inSection = false;
        for (var i = 0; i < lines.length; ++i) {
            var line = lines[i].replace(/^\s+|\s+$/g, "");
            if (!line) continue;
            if (line.charAt(0) === "[") {
                inSection = line === "[" + section + "]";
                continue;
            }
            if (!inSection) continue;
            var eq = line.indexOf("=");
            if (eq < 0) continue;
            if (line.substring(0, eq).replace(/^\s+|\s+$/g, "") !== key) continue;
            return line.substring(eq + 1).replace(/^\s+|\s+$/g, "");
        }
        return "";
    }

    function readIniText(path) {
        snapshotFile.source = path;
        if (!snapshotFile.exists()) return "";
        return snapshotFile.read();
    }

    function transportValue(text, key) {
        if (!text || !text.length) return "";
        var lines = text.split(/\r?\n/);
        var inTransport = false;
        for (var i = 0; i < lines.length; ++i) {
            var line = lines[i].replace(/^\s+|\s+$/g, "");
            if (!line) continue;
            if (line.charAt(0) === "[") {
                inTransport = line === "[Transport]";
                continue;
            }
            if (!inTransport) continue;
            var eq = line.indexOf("=");
            if (eq < 0) continue;
            if (line.substring(0, eq).replace(/^\s+|\s+$/g, "") !== key)
                continue;
            return line.substring(eq + 1).replace(/^\s+|\s+$/g, "");
        }
        return "";
    }

    function transportLooksStopped(generation) {
        var value = String(generation || "").toLowerCase();
        return value.indexOf("stop-") === 0 ||
            value.lastIndexOf("-stop") === value.length - 5;
    }

    // ---- 谱面身份 ----------------------------------------------------------
    function updateIdentity() {
        var score = curScore;
        // curScore wraps a new object each read; compare the underlying score.
        var same = score && lastScore && score.is(lastScore);
        if (!same && (score || lastScore)) {
            lastScore = score;
            ++sessionCounter;
            scoreSession = score ? Date.now() + "-" + sessionCounter : "";
            metadataDirty = true;
            metadata = null;
        }
        return score;
    }

    // ---- 发布快照 ----------------------------------------------------------
    function publish(forceSnapshot) {
        var now = Date.now();
        var score = null;
        var hex = "";
        var snapshotValid = false;
        if (!snapshotPath.length && !resolveBridgeDir().length) {
            statusText = "无法定位可写的桥接目录，请检查系统权限。";
            return false;
        }
        try {
            score = updateIdentity();
            // Score scanning walks every track and is deliberately done only
            // after a score edit/tab switch. A low-frequency safety refresh
            // covers MS3 builds whose change signal misses an edit without
            // rescanning a large score on every heartbeat.
            var scan = metadataDirty || now >= metadataRefreshAt;
            if (scan) {
                metadata = Snapshot.readScore(score, division);
                metadataDirty = false;
                stableSnapshotBodyValid = false;
                // Keep a safety net for missed change signals, but move it out
                // of ordinary playback: a full multi-track scan can make the
                // host stutter on large orchestral scores.
                metadataRefreshAt = now + 600000;
            }
            // A large score snapshot is written only when its semantics change
            // (or the host asks for a forced refresh). Silent liveness goes to
            // a tiny separate heartbeat file, so idle playback does not keep
            // truncating and re-encoding a potentially megabyte-sized payload
            // on MuseScore's UI thread.
            if (forceSnapshot === true || scan || !stableSnapshotBodyValid) {
                if (stableSnapshotBodyValid &&
                    (!stableSnapshotBodyNeedsSession || stableSnapshotBody.indexOf(scoreSession) >= 0))
                    hex = Snapshot.encodeSnapshotWithBody(metadata, now, scoreSession,
                                                          stableSnapshotBody);
                else if (scoreSession.length || !score) {
                    var bundle = Snapshot.encodeSnapshotBundle(metadata, now, scoreSession);
                    hex = bundle.hex;
                    stableSnapshotBody = bundle.body;
                    stableSnapshotBodyValid = true;
                    stableSnapshotBodyNeedsSession = false;
                }
            }
            // Closing a score must revoke the previous score's metadata. An
            // otherwise fresh heartbeat must not keep stale score data alive.
            snapshotValid = score !== null && stableSnapshotBodyValid &&
                stableSnapshotBody.length > 0 && scoreSession.length > 0;
            if (!snapshotValid) {
                hex = "";
                stableSnapshotBody = "";
                stableSnapshotBodyValid = false;
            }
        } catch (error) {
            console.log("MuseSync Bridge:", String(error));
            return false;
        }
        try {
            if (snapshotValid && hex.length &&
                !writeIni(snapshotPath, "Snapshot", "hex", hex)) {
                statusText = "无法写入桥接文件，请检查目录权限。";
                connected = false;
                return false;
            }
            if (!snapshotValid) {
                snapshotFile.source = snapshotPath;
                if (snapshotFile.exists() && !snapshotFile.remove()) {
                    statusText = "无法清除旧谱面快照，请检查目录权限。";
                    connected = false;
                    return false;
                }
                snapshotFile.source = heartbeatPath;
                if (snapshotFile.exists()) snapshotFile.remove();
            } else if (!writeIni(heartbeatPath, "Heartbeat", "stamp", String(now))) {
                statusText = "无法写入桥接心跳，请检查目录权限。";
                connected = false;
                return false;
            }
        } catch (error) {
            console.log("MuseSync Bridge write:", String(error));
            return false;
        }
        connected = snapshotValid;
        ++publishedCount;
        if (connected && metadata)
            statusText = "已连接乐谱：" + metadata.beats + "/" + metadata.denominator +
                         " · " + metadata.bpm.toFixed(0) + " BPM";
        else if (curScore)
            statusText = "已打开乐谱，但读取速度/拍号失败。";
        else
            statusText = "等待打开乐谱…";
        return connected;
    }

    // ---- 发布选择位置 ------------------------------------------------------
    // Lets the player follow a click in the score even while stopped, which is
    // how rehearsal usually works: put the cursor on the bar, then play.
    function publishSelection() {
        if (nativeMode) return;
        if (!positionPath.length) return;
        var seconds = null;
        var score = null;
        try {
            score = curScore;
            var same = score && lastScore && score.is(lastScore);
            seconds = same ? Snapshot.selectionSeconds(score, division, metadata) : null;
        } catch (error) {
            seconds = null;
        }
        var value = seconds === null || scoreSession.length === 0 ? "" :
            "MP1|" + Date.now() + "|" + scoreSession + "|" + seconds.toFixed(9);
        // The timestamp changes on every tick, so compare the semantic payload
        // rather than the whole protocol line. This removes most disk writes
        // while keeping a fresh timestamp for the player's staleness check.
        var semantic = seconds === null || scoreSession.length === 0 ? "" :
            scoreSession + "|" + seconds.toFixed(9);
        var now = Date.now();
        if (semantic !== candidateSelection) {
            candidateSelection = semantic;
            candidateSelectionCount = semantic.length ? 1 : 0;
            if (semantic.length) return;
        } else if (semantic.length && candidateSelectionCount < 2) {
            ++candidateSelectionCount;
            if (candidateSelectionCount < 2) return;
        }
        if (semantic !== lastPositionValue || now - lastPositionRefreshAt >= 5000) {
            lastPositionValue = semantic;
            lastPositionRefreshAt = now;
            try {
                // An empty payload must actually clear the old position file.
                // Writing an INI header with no value would leave the previous
                // MP1 line in place because the bridge uses a minimal FileIO
                // writer here. Preserve the last semantic value otherwise;
                // transient reads are ignored by the player, and the next real
                // selection still arrives as a different semantic payload.
                if (value.length)
                    writeIni(positionPath, "Position", "value", value);
                else {
                    snapshotFile.source = positionPath;
                    if (snapshotFile.exists()) snapshotFile.remove();
                }
            } catch (error) {
                // A failed position write must never stop the tempo publishing.
            }
        }
    }

    // ---- 接受跳转请求 ------------------------------------------------------
    function receiveCommand() {
        if (nativeMode) return;
        if (!commandPath.length) return;
        try {
            var score = updateIdentity();
            var text = readIni(commandPath, "Command", "seek");
            if (!text) return;
            var liveSession = score && scoreSession.length ? scoreSession : "";
            var liveRequest = Snapshot.parseSeekCommand(
                text, liveSession, Date.now());
            if (text === lastCommand) {
                // A valid request is one-shot. Re-reading it while the stop
                // timer is pending must not adopt a newer user generation as
                // if that generation belonged to this seek.
                //
                // Only final acknowledgement-shaped text releases the pending
                // seek. A bare/incomplete command header is FileIO's normal
                // truncate window and is not evidence of completion.
                if (!liveRequest && pendingSeekTick >= 0 &&
                    text.indexOf("MC1|") !== 0)
                {
                    seekTimer.stop();
                    stopPoll.stop();
                    finishSeek();
                }
                return;
            }
            // Consume even rejected requests; never replay an old click.
            lastCommand = text;
            var request = liveRequest;
            if (!request) return;

            var quarter = Snapshot.secondsToQuarter(metadata, request.seconds);
            if (quarter === null) {
                requestTarget(request, -1, "no-target");
            } else {
                // secondsToQuarter() returns musical quarter notes. MuseScore's
                // cursor and selection APIs address positions in score ticks.
                requestTarget(request, quarter * division);
            }
        } catch (error) {
            console.log("MuseSync Bridge seek:", String(error));
        }
    }

    function requestTarget(request, requestedTick, rejectedStatus) {
        // During the asynchronous stop, several clicks may arrive before the
        // 600 ms timer completes. Keep the latest destination without toggling
        // playback a second time or losing the original state.
        if (pendingSeekTick >= 0 && pendingSeekSession === scoreSession) {
            if (requestedTick >= 0)
                pendingSeekTick = Math.max(0, Math.round(requestedTick));
            pendingSeekId = request.id;
            pendingStopSignalId = request.id;
            if (requestedTick < 0) {
                pendingSeekRejected = true;
                pendingSeekRejectedStatus = rejectedStatus;
                commandRejected = true;
                commandRejectedStatus = rejectedStatus;
            }
            // The player versions every request in Transport/generation. A
            // second click while the first stop is still settling must adopt
            // that new version; retaining the first one makes finishSeek()
            // mistake the player's own newest seek for a user Stop.
            var newestTransportGeneration =
                readIni(transportPath, "Transport", "generation");
            if (newestTransportGeneration.length)
                pendingTransportGeneration = newestTransportGeneration;
            pendingSeekSentAt = Date.now();
            seekLog = requestedTick < 0 ? rejectedStatus :
                "seek@" + request.seconds.toFixed(2);
            return;
        }
        if (pendingSeekTick >= 0) seekTimer.stop();

        // Seek order matters, and the reason is in MuseScore's own source:
        //
        //   * Seq::start() begins playback at Score::playPos(), so the
        //     position must already be set when the transport starts.
        //   * Seq::guiStop() *overwrites* playPos with wherever playback
        //     stopped. So selecting before stopping throws the selection
        //     away, which is exactly why the first attempt never moved.
        //
        // The working order is therefore: stop, select, then start.
        pendingSeekTick = requestedTick < 0 ? 0 : Math.max(0, Math.round(requestedTick));
        pendingSeekId = request.id;
        pendingSeekSession = scoreSession;
        pendingStopSignalId = request.id;
        pendingSeekSentAt = Date.now();
        seekTimer.interval = 600;
        pendingSeekRejected = requestedTick < 0;
        pendingSeekRejectedStatus = requestedTick < 0 ? rejectedStatus : "";
        commandRejected = requestedTick < 0;
        commandRejectedStatus = requestedTick < 0 ? rejectedStatus : "";
        // `cmd("play")` is a toggle, so stopping blindly would *start* a
        // stopped host. The plugin cannot see the transport (MuseScore 3
        // exposes no such property and onScoreStateChanged never fires for
        // playback), so the player states it in its own file.
        // Read both fields from one FileIO snapshot. The companion can publish
        // a new Stop between two reads; mixing the old "play" state with the
        // new Stop generation used to resume playback after the user stopped.
        var transportSnapshot = readIniText(transportPath);
        hostWasPlaying = transportValue(transportSnapshot, "state") === "play";
        pendingTransportGeneration =
            transportValue(transportSnapshot, "generation");
        if (transportLooksStopped(pendingTransportGeneration))
            hostWasPlaying = false;
        if (hostWasPlaying) {
            try { cmd("play"); } catch (error) { }
        }
        seekLog = requestedTick < 0 ? rejectedStatus :
            "seek@" + request.seconds.toFixed(2);
        seekTimer.restart();
        pollStopSignal();
    }

    property int pendingSeekTick: -1
    property string pendingSeekId: ""
    property string pendingSeekSession: ""
    property string seekLog: ""
    // Whether the host was playing when the request arrived, as reported by the
    // player. Drives both the stop above and the resume in finishSeek(): a seek
    // made while the score is stopped should move the cursor and stay stopped,
    // the way MuseScore 4 behaves.
    property bool hostWasPlaying: false
    /// Every seek writes a fresh transport generation. If a newer Stop lands
    /// while this asynchronous seek is waiting for MuseScore's stop edge, the
    /// old seek must apply the selection but must not resume playback.
    property string pendingTransportGeneration: ""
    // One provisional selection sample is not a user seek. Requiring two
    // consecutive semantic matches filters the status-label/selection remap
    // that MuseScore performs when a score stops.
    property string candidateSelection: ""
    property int candidateSelectionCount: 0

    // Runs after the host has fully stopped: now the selection cannot be
    // overwritten, so apply it and resume playback from there.
    function finishSeek() {
        if (pendingSeekTick < 0) return;
        var score = updateIdentity();
        // A second command may arrive in the FileIO truncate window and be
        // rejected before its full payload is visible. Its acknowledgement is
        // still due, and rejecting it must not lose an accepted selection that
        // was already observed for the first command.
        var deferredId = lastCommand;
        var deferredInvalid = false;
        {
            var deferredSession = score && scoreSession.length ? scoreSession : "";
            // Only acknowledgement-shaped text is final evidence that a
            // command is invalid. A command header alone is indistinguishable
            // from FileIO's normal truncate-before-write window.
            if (deferredId.length > 0)
            {
                var deferredCommand =
                    Snapshot.parseSeekCommand(
                        deferredId, deferredSession, Date.now());
                deferredInvalid = deferredCommand === null &&
                    deferredId.indexOf("MC1|") !== 0;
            }
        }
        var id = pendingSeekId;
        var resume = hostWasPlaying;
        var currentTransport =
            readIni(transportPath, "Transport", "generation");
        if (pendingTransportGeneration.length &&
            currentTransport !== pendingTransportGeneration)
            resume = false;
        var rejected = pendingSeekRejected;
        var rejectedStatus = pendingSeekRejectedStatus;
        if (!score || scoreSession !== pendingSeekSession) {
            pendingSeekTick = -1;
            pendingSeekId = "";
            pendingSeekSession = "";
            pendingStopSignalId = "";
            pendingSeekSentAt = 0;
            pendingTransportGeneration = "";
            pendingSeekRejected = false;
            pendingSeekRejectedStatus = "";
            seekTimer.stop();
            stopPoll.stop();
            commandRejected = false;
            commandRejectedStatus = "";
            writeCommandResult(id + "|score-changed");
            if (deferredInvalid)
                writeCommandResult(deferredId + "|invalid");
            return;
        }
        var selectedTick = -1;
        var moved = Snapshot.selectPlaybackTick(score, pendingSeekTick, division, function (t) {
            selectedTick = t;
        });
        pendingSeekTick = -1;
        pendingSeekId = "";
        pendingSeekSession = "";
        pendingStopSignalId = "";
        pendingSeekSentAt = 0;
        pendingTransportGeneration = "";
        pendingSeekRejected = false;
        pendingSeekRejectedStatus = "";
        seekTimer.stop();
        stopPoll.stop();
        commandRejected = false;
        commandRejectedStatus = "";
        var selectedSeconds = -1;
        if (!rejected && moved) {
            ++seekCount;
            selectedSeconds = Snapshot.secondsAtTick(metadata, selectedTick, division);
            if (selectedSeconds === null || selectedSeconds < 0)
                selectedSeconds = -1;
            seekLog = selectedSeconds < 0 ? "selected@" + selectedTick :
                "seek@" + selectedSeconds.toFixed(3) + "|sel@" + selectedTick;
        } else {
            seekLog = rejected ? rejectedStatus : "no-selection";
        }
        // Restore the original transport even if selection failed, so an
        // unavailable target does not leave a previously playing score paused.
        if (resume) {
            try { cmd("play"); } catch (error) { }
        }
        var status = rejected ? rejectedStatus : moved ? "ok" : "no-selection";
        // selectedTick and division are the command's authoritative result:
        // the host can snap to the nearest playable note, and the old UIA
        // coordinate is not valid evidence until the playhead reaches it.
        var result = id + "|" + status;
        if (status === "ok" && selectedTick >= 0)
            result += "|" + selectedTick + "|" + division;
        result += "|" + seekLog;
        writeCommandResult(result);
        if (deferredInvalid)
            writeCommandResult(deferredId + "|invalid");

        // Publish the accepted coordinate immediately. Normal selection polling
        // may legitimately lag by several ticks, and holding the pre-seek UIA
        // sample until then causes the accompaniment to start in the old place.
        if (status === "ok" && selectedSeconds !== null && selectedSeconds >= 0) {
            try {
                var selectedValue = "MP1|" + Date.now() + "|" + scoreSession +
                    "|" + selectedSeconds.toFixed(9);
                lastPositionValue = scoreSession + "|" + selectedSeconds.toFixed(9);
                lastPositionRefreshAt = Date.now();
                writeIni(positionPath, "Position", "value", selectedValue);
            } catch (error) { }
        }
    }

    // The QML API has no transport readout, but the companion's UIA worker can
    // report a real Stop edge for this exact command. Finish immediately when
    // that arrives; retain a short elapsed-time fallback because an old backend
    // or a host whose play button is not exposed cannot provide the signal.
    function pollStopSignal() {
        if (pendingSeekTick < 0 || !hostWasPlaying || !pendingStopSignalId.length)
            return;
        var stopped = readIni(transportPath, "Transport", "stopped");
        if (stopped === pendingStopSignalId) {
            seekTimer.stop();
            finishSeek();
            return;
        }
        var elapsed = Date.now() - pendingSeekSentAt;
        if (elapsed < 600) {
            // A stop action normally settles within a few UIA ticks. Poll the
            // tiny transport file only during this bounded window, never at
            // 20 Hz for the whole session.
            stopPoll.start();
        }
    }

    Timer {
        id: seekTimer
        // Stopping is asynchronous: Seq::stop() posts a message that ends in
        // Seq::guiStop(), which writes playPos back to wherever playback had
        // reached. Selecting before that lands would let guiStop() overwrite the
        // selection, so this delay must comfortably outlast the stop round trip.
        interval: 600
        repeat: false
        onTriggered: root.finishSeek()
    }

    Timer {
        id: stopPoll
        interval: 40
        repeat: false
        onTriggered: root.pollStopSignal()
    }

    Timer {
        id: heartbeat
        interval: 5000
        repeat: true
        onTriggered: root.publish()
    }

    Timer {
        id: commandPoll
        // Transport commands are tiny, but this timer still runs on
        // MuseScore's UI thread. The seek itself needs a host stop/select/play
        // round trip, so 180 ms adds less perceptual delay than three extra
        // whole-file reads per second do during score editing.
        interval: 180
        repeat: true
        onTriggered: root.receiveCommand()
    }

    Timer {
        id: selectionPoll
        // The score-state signal below schedules a prompt double read whenever
        // the user actually clicks. This slower timer is only a missed-signal
        // safety net, not the normal selection path.
        interval: 250
        repeat: true
        onTriggered: root.publishSelection()
    }

    Timer {
        id: selectionBurst
        // publishSelection() deliberately confirms a new semantic value twice
        // to reject torn FileIO writes. Trigger the second observation just
        // after the host has settled its selection event.
        interval: 45
        repeat: false
        onTriggered: root.publishSelection()
    }

    Timer {
        id: changed
        // Score-state signals can arrive in bursts. A trailing debounce keeps
        // a full multi-track scan from running repeatedly while the user edits
        // or clicks on a large score.
        interval: 700
        onTriggered: root.publish(true)
    }

    Timer {
        id: nativeProbe
        interval: 1000
        repeat: true
        onTriggered: {
            var enabled = readIni(capabilityPath, "Capabilities", "native") === "1";
            var stampText = readIni(capabilityPath, "Capabilities", "stamp");
            var stamp = stampText.length ? Number(stampText) : 0;
            var fresh = isFinite(stamp) && stamp > 0 &&
                    Math.abs(Date.now() - stamp) <= 3000;
            var next = enabled && fresh;
            if (next === nativeMode) return;
            nativeMode = next;
            if (nativeMode) {
                commandPoll.stop();
                selectionPoll.stop();
            } else {
                commandPoll.start();
                selectionPoll.start();
            }
        }
    }

    function handleScoreStateChanged(change) {
        updateIdentity();
        // MS3 emits this signal for clicks as well as score edits. Layout
        // ticks are negative for a selection-only event. Do not walk every
        // staff merely because the selected note changed; unknown payloads
        // conservatively retain the full refresh path.
        var selectionOnly = change && change.selectionChanged === true &&
                change.excerptsChanged === false && change.instrumentsChanged === false &&
                change.undoRedo !== true &&
                typeof change.startLayoutTick === "number" && change.startLayoutTick < 0 &&
                typeof change.endLayoutTick === "number" && change.endLayoutTick < 0;
        // A selection does not dirty the score. In particular, it must not
        // restart a debounce already queued by a real edit: continuously
        // clicking while a large score is being laid out could otherwise
        // postpone that edit's refresh indefinitely.
        if (selectionOnly) {
            root.publishSelection();
            selectionBurst.restart();
            return;
        }
        metadataDirty = true;
        stableSnapshotBodyValid = false;
        stableSnapshotBodyNeedsSession = false;
        changed.restart();
    }

    onScoreStateChanged: root.handleScoreStateChanged(state)

    onRun: {
        try {
            resolveBridgeDir();
        } catch (error) {
            statusText = "无法创建桥接文件，请检查写入权限。";
            return;
        }
        publish(true);
        heartbeat.start();
        commandPoll.start();
        selectionPoll.start();
        publishSelection();
        selectionBurst.start();
        nativeProbe.start();
    }

    Component.onDestruction: {
        nativeProbe.stop();
        commandPoll.stop();
        selectionPoll.stop();
        selectionBurst.stop();
        stopPoll.stop();
        seekTimer.stop();
        if (snapshotPath.length) {
            try {
                writeIni(snapshotPath, "Snapshot", "hex", "");
                if (heartbeatPath.length) {
                    snapshotFile.source = heartbeatPath;
                    if (snapshotFile.exists()) snapshotFile.remove();
                }
                if (positionPath.length) {
                    snapshotFile.source = positionPath;
                    if (snapshotFile.exists()) snapshotFile.remove();
                }
                lastPositionValue = "";
                lastPositionRefreshAt = 0;
            } catch (error) {
            }
        }
    }

    Rectangle {
        anchors.fill: parent
        color: "#1e2124"

        Column {
            anchors.fill: parent
            anchors.margins: 12
            spacing: 8

            Text {
                text: "MuseSync 桥接"
                color: "#f2f4f6"
                font.pixelSize: 16
                font.bold: true
            }

            Text {
                width: parent.width
                text: root.statusText
                color: root.connected ? "#8fd6a0" : "#c8ccd1"
                font.pixelSize: 12
                wrapMode: Text.WordWrap
            }

            Text {
                width: parent.width
                text: "快照 " + root.publishedCount + " 次 · 跳转 " + root.seekCount + " 次"
                color: "#7f868c"
                font.pixelSize: 11
            }

            Text {
                width: parent.width
                text: "桥接目录：\n" + root.bridgeDir
                color: "#7f868c"
                font.pixelSize: 10
                wrapMode: Text.WrapAnywhere
            }

            Text {
                width: parent.width
                text: "在 MuseSync 播放器中打开同一目录读取的伴奏；桥接会跟随谱面速度与拍号，并把播放器的跳转请求转成谱面位置。"
                color: "#6c7378"
                font.pixelSize: 10
                wrapMode: Text.WordWrap
            }
        }
    }
}
