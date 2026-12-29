"""Exercise the MS3 QML bridge offscreen with MuseScore/FileIO test doubles."""
import ctypes
import os
from pathlib import Path
import tempfile
import time

os.environ.setdefault("QT_QPA_PLATFORM", "offscreen")
os.environ.setdefault("QT_QUICK_BACKEND", "software")
try:
    from PyQt5 import sip
except ImportError:  # conda's PyQt5 installs sip as a top-level module
    import sip
from PyQt5.QtCore import QCoreApplication, QEvent, QObject, QUrl, pyqtProperty, pyqtSignal, pyqtSlot
from PyQt5.QtGui import QGuiApplication
from PyQt5.QtQml import QQmlComponent, QQmlEngine, qmlRegisterType
from PyQt5.QtQuick import QQuickItem


class Fraction(QObject):
    numerator = pyqtProperty(int, fget=lambda self: 7, constant=True)
    denominator = pyqtProperty(int, fget=lambda self: 8, constant=True)


class Measure(QObject):
    def __init__(self, parent=None):
        super().__init__(parent)
        self.fraction = Fraction(self)

    timesigNominal = pyqtProperty(QObject, fget=lambda self: self.fraction, constant=True)
    timesigActual = pyqtProperty(QObject, fget=lambda self: self.fraction, constant=True)
    noOffset = pyqtProperty(int, fget=lambda self: 0, constant=True)
    irregular = pyqtProperty(bool, fget=lambda self: False, constant=True)
    nextMeasure = pyqtProperty(QObject, fget=lambda self: None, constant=True)


class Cursor(QObject):
    tempo = pyqtProperty(float, fget=lambda self: 1.5, constant=True)
    tick = pyqtProperty(int, fget=lambda self: 0)
    filter = pyqtProperty(int, fget=lambda self: -1, fset=lambda self, value: None)
    track = pyqtProperty(int, fget=lambda self: 0, fset=lambda self, value: None)
    segment = pyqtProperty(QObject, fget=lambda self: self)
    element = pyqtProperty(QObject, fget=lambda self: None)

    @pyqtSlot(int)
    def rewind(self, mode):
        assert mode == 0

    @pyqtSlot(result=bool)
    def next(self):
        return False


class Selection(QObject):
    isRange = pyqtProperty(bool, fget=lambda self: False)

    def __init__(self, parent=None):
        super().__init__(parent)
        self.starts = []
        self.accept = True

    @pyqtSlot(int, int, int, int, result=bool)
    def selectRange(self, start, end, first_staff, last_staff):
        self.starts.append(start)
        return self.accept


class Score(QObject):
    def __init__(self, parent=None):
        super().__init__(parent)
        self.measure = Measure(self)
        self.cursor = Cursor(self)
        self.selected = Selection(self)
        self.cursor_reads = 0

    firstMeasure = pyqtProperty(QObject, fget=lambda self: self.measure, constant=True)
    ntracks = pyqtProperty(int, fget=lambda self: 1, constant=True)
    nstaves = pyqtProperty(int, fget=lambda self: 1, constant=True)
    selection = pyqtProperty(QObject, fget=lambda self: self.selected, constant=True)

    @pyqtSlot(QObject, result=bool, name="is")
    def is_(self, other):
        return other is self

    @pyqtSlot(result=QObject)
    def newCursor(self):
        self.cursor_reads += 1
        return self.cursor


class MuseScore(QQuickItem):
    run = pyqtSignal()
    scoreStateChanged = pyqtSignal("QVariantMap", arguments=["state"])

    def __init__(self, parent=None):
        super().__init__(parent)
        self.score = Score(self)
        self.commands = []

    curScore = pyqtProperty(QObject, fget=lambda self: self.score)
    division = pyqtProperty(int, fget=lambda self: 480, constant=True)

    @pyqtSlot(str)
    def cmd(self, action):
        self.commands.append(action)


class FileIO(QObject):
    def __init__(self, parent=None):
        super().__init__(parent)
        self.path = ""

    source = pyqtProperty(str, fget=lambda self: self.path,
                          fset=lambda self, value: setattr(self, "path", value))

    @pyqtSlot(str, result=bool)
    def write(self, data):
        try:
            Path(self.path).write_text(data, encoding="utf-8")
            return True
        except OSError:
            return False

    @pyqtSlot(result=str)
    def read(self):
        try:
            return Path(self.path).read_text(encoding="utf-8")
        except OSError:
            return ""

    @pyqtSlot(result=bool)
    def remove(self):
        try:
            Path(self.path).unlink()
            return True
        except OSError:
            return False

    @pyqtSlot(result=bool)
    def exists(self):
        return Path(self.path).exists()


app = QGuiApplication([])
app.setOrganizationName("MuseSyncTests")
app.setApplicationName("MS3Bridge")
qmlRegisterType(MuseScore, "MuseScore", 3, 0, "MuseScore")
qmlRegisterType(FileIO, "FileIO", 3, 0, "FileIO")
engine = QQmlEngine()
source_dir = Path(__file__).resolve().parents[1] / "companion" / "MuseSyncMS3"
source = (source_dir / "MuseSyncMS3.qml").read_text(encoding="utf-8")
for name, kind in [("menuPath", "string"), ("description", "string"),
                   ("version", "string"), ("pluginType", "string"),
                   ("dockArea", "string"), ("requiresScore", "bool")]:
    source = source.replace("    " + name + ":", "    property " + kind + " " + name + ":")
component = QQmlComponent(engine)
# Resolving the actual StandardPaths value does not write there; all bridge
# writes below use a test-only directory.
component.setData(source.encode("utf-8"), QUrl.fromLocalFile(str(source_dir / "MuseSyncMS3.qml")))
assert component.isReady(), "\n".join(e.toString() for e in component.errors())
plugin = component.create()
assert plugin is not None, "\n".join(e.toString() for e in component.errors())

# Resolve the unmodified Qt StandardPaths call, but do not write into the user's
# real app-data directory; compare it with the same Windows known folder as C++.
resolve = plugin.metaObject().indexOfMethod(b"resolveBridgeDir()")
assert resolve >= 0
from PyQt5.QtCore import QMetaObject, Q_RETURN_ARG
resolved = QMetaObject.invokeMethod(plugin, "resolveBridgeDir", Q_RETURN_ARG("QVariant"))
known = ctypes.c_wchar_p()
folder_id = (ctypes.c_ubyte * 16)(0x85, 0x27, 0xb3, 0xf1, 0xba, 0x6f, 0xcf, 0x4f,
                                 0x9d, 0x55, 0x7b, 0x8e, 0x7f, 0x15, 0x70, 0x91)
ctypes.windll.shell32.SHGetKnownFolderPath.argtypes = [ctypes.c_void_p, ctypes.c_ulong, ctypes.c_void_p,
                                                       ctypes.POINTER(ctypes.c_wchar_p)]
assert ctypes.windll.shell32.SHGetKnownFolderPath(folder_id, 0, None, ctypes.byref(known)) == 0
expected = Path(known.value)
ctypes.windll.ole32.CoTaskMemFree.argtypes = [ctypes.c_void_p]
ctypes.windll.ole32.CoTaskMemFree(known)
assert Path(str(resolved)).resolve() == expected.resolve(), (resolved, expected)
plugin.setProperty("snapshotPath", "")  # suppress cleanup writes to the real directory

with tempfile.TemporaryDirectory(prefix="MuseSync-MS3-QML-") as directory:
    # Substitute only the standard-path result to isolate bridge writes.
    isolated = source.replace(
        "Platform.StandardPaths.writableLocation(Platform.StandardPaths.GenericDataLocation)",
        '"' + directory.replace("\\", "/") + '"')
    # Production deliberately uses a 5 s heartbeat to keep idle cost low. Qt
    # 5.9's offscreen harness does not reliably wake a timer that long without
    # a render loop, so shorten only the isolated test copy.
    isolated = isolated.replace("interval: 5000", "interval: 100", 1)
    isolated = isolated.replace("interval: 80", "interval: 20", 1)
    isolated = isolated.replace('resultPath = bridgeDir + "/MuseSyncMS3CommandResult.ini";',
                                'resultPath = bridgeDir + "/MuseSyncMS3Commands.ini";')
    component.setData(isolated.encode("utf-8"), QUrl.fromLocalFile(str(source_dir / "MuseSyncMS3.qml")))
    isolated_plugin = component.create()
    assert isolated_plugin is not None, "\n".join(e.toString() for e in component.errors())
    isolated_plugin.run.emit()
    target = Path(directory) / "MuseSyncMS3.ini"
    text = target.read_text(encoding="utf-8")
    payload = bytes.fromhex(text.split("hex=", 1)[1].strip()).decode("ascii")
    assert payload.split("|")[2:7] == ["90.000000", "7", "8", "", ""], payload
    assert "已连接乐谱" in isolated_plugin.property("statusText")
    heartbeat = Path(directory) / "MuseSyncMS3Heartbeat.ini"
    assert heartbeat.exists(), "heartbeat file was not created"
    snapshot_stamp = target.stat().st_mtime_ns
    deadline = time.monotonic() + 5.5
    while time.monotonic() < deadline:
        app.processEvents()
        # Busy-spin briefly: the offscreen harness has no live render loop, and
        # sleeping by itself does not reliably wake Qt 5.9's timers.
        time.sleep(0.002)
    assert isolated_plugin.property("publishedCount") >= 2, "heartbeat did not run"
    assert target.stat().st_mtime_ns == snapshot_stamp, \
        "idle heartbeat rewrote the large metadata snapshot"
    assert "[Heartbeat]" in heartbeat.read_text(encoding="utf-8"), \
        "heartbeat file is not the expected tiny marker"
    heartbeat_stamp = int(heartbeat.read_text(encoding="utf-8").split("stamp=", 1)[1].strip())
    assert abs(heartbeat_stamp - int(time.time() * 1000)) < 7000
    scans = isolated_plugin.score.cursor_reads
    selection_only = dict(selectionChanged=True, excerptsChanged=False, instrumentsChanged=False,
                          undoRedo=False, startLayoutTick=-1, endLayoutTick=-1)
    for _ in range(20):
        isolated_plugin.scoreStateChanged.emit(selection_only)
    deadline = time.monotonic() + 1.0
    while time.monotonic() < deadline:
        app.processEvents()
        time.sleep(0.01)
    assert isolated_plugin.score.cursor_reads == scans, "selection-only events rescanned the full score"
    isolated_plugin.scoreStateChanged.emit(dict(selection_only, startLayoutTick=0, endLayoutTick=480))
    deadline = time.monotonic() + 0.3
    while time.monotonic() < deadline:
        app.processEvents()
        time.sleep(0.01)
    assert isolated_plugin.score.cursor_reads > scans, "real score edit did not refresh metadata"
    # A seek while stopped must select without toggling playback or creating a
    # loop. This exercises the QML timer and command file, not just JS helpers.
    session = payload.split("|")[7]
    request = f"MC1|123-1|{int(time.time() * 1000)}|{session}|0.25"
    (Path(directory) / "MuseSyncMS3Transport.ini").write_text("[Transport]\nstate=stop\n", encoding="utf-8")
    (Path(directory) / "MuseSyncMS3Commands.ini").write_text("[Command]\nseek=" + request + "\n", encoding="utf-8")
    deadline = time.monotonic() + 1.0
    while time.monotonic() < deadline:
        app.processEvents()
        time.sleep(0.01)
    assert isolated_plugin.property("seekCount") == 1, "seek did not select the requested position"
    assert isolated_plugin.commands == [], isolated_plugin.commands
    result = (Path(directory) / "MuseSyncMS3Commands.ini").read_text(encoding="utf-8")
    assert "ack=123-1|ok|180|480|seek@" in result, result
    request = f"MC1|123-2|{int(time.time() * 1000)}|{session}|0.5"
    (Path(directory) / "MuseSyncMS3Transport.ini").write_text("[Transport]\nstate=play\n", encoding="utf-8")
    (Path(directory) / "MuseSyncMS3Commands.ini").write_text("[Command]\nseek=" + request + "\n", encoding="utf-8")
    deadline = time.monotonic() + 1.0
    while time.monotonic() < deadline:
        app.processEvents()
        time.sleep(0.01)
    assert isolated_plugin.property("seekCount") == 2, "playing seek did not complete"
    assert isolated_plugin.commands == ["play", "play"], isolated_plugin.commands
    result = (Path(directory) / "MuseSyncMS3Commands.ini").read_text(encoding="utf-8")
    assert "ack=123-2|ok|360|480|seek@" in result, result

    def spin(seconds):
        deadline = time.monotonic() + seconds
        while time.monotonic() < deadline:
            app.processEvents()
            time.sleep(0.01)

    def spin_until(predicate, timeout=2.5):
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            app.processEvents()
            if predicate():
                return
            time.sleep(0.01)
        assert predicate(), "timed out waiting for bridge state"

    def send_seek(sequence, seconds):
        request = f"MC1|123-{sequence}|{int(time.time() * 1000)}|{session}|{seconds}"
        (Path(directory) / "MuseSyncMS3Commands.ini").write_text(
            "[Command]\nseek=" + request + "\n", encoding="utf-8")

    # The host may appear stopped after the first request. A second request
    # during the asynchronous stop must keep the first request's play state.
    (Path(directory) / "MuseSyncMS3Transport.ini").write_text(
        "[Transport]\nstate=play\ngeneration=123-3\n", encoding="utf-8")
    send_seek(3, 0.5)
    spin(0.2)
    # The player versions the next request before writing its command. Keep
    # the first request's original play state, but adopt the player's newest
    # generation so this is not mistaken for a user Stop.
    (Path(directory) / "MuseSyncMS3Transport.ini").write_text(
        "[Transport]\nstate=play\ngeneration=123-4\n", encoding="utf-8")
    send_seek(4, 1.0)
    spin(0.8)
    assert isolated_plugin.property("seekCount") == 3
    assert isolated_plugin.score.selected.starts[-1] == 720, isolated_plugin.score.selected.starts
    assert isolated_plugin.commands == ["play", "play", "play", "play"], isolated_plugin.commands

    # A resume belongs to the seek's own transport generation. A newer Stop
    # written while the 600 ms host stop is running supersedes that resume.
    (Path(directory) / "MuseSyncMS3Transport.ini").write_text(
        "[Transport]\nstate=play\ngeneration=123-8\n", encoding="utf-8")
    send_seek(8, 1.25)
    # Command polling is 180 ms. Confirm the bridge observed this request before
    # injecting the independent user Stop, otherwise the two files can race in
    # the same UI turn and the test is no longer exercising Stop cancellation.
    spin_until(lambda: len(isolated_plugin.commands) == 5, 1.0)
    assert isolated_plugin.property("hostWasPlaying") is True
    assert isolated_plugin.property("pendingTransportGeneration") == "123-8", \
        isolated_plugin.property("pendingTransportGeneration")
    (Path(directory) / "MuseSyncMS3Transport.ini").write_text(
        "[Transport]\nstate=stop\ngeneration=123-user-stop\n", encoding="utf-8")
    spin_until(lambda: isolated_plugin.property("seekCount") == 4, 1.0)
    assert isolated_plugin.property("seekCount") == 4
    assert isolated_plugin.score.selected.starts[-1] == 900, \
        isolated_plugin.score.selected.starts
    assert isolated_plugin.commands == ["play"] * 5, (
        "a new Stop cancelled the pending seek's resume: " +
        repr(isolated_plugin.commands))

    isolated_plugin.score.selected.accept = False
    (Path(directory) / "MuseSyncMS3Transport.ini").write_text("[Transport]\nstate=play\n", encoding="utf-8")
    send_seek(5, 0.5)
    spin_until(lambda: len(isolated_plugin.commands) == 6, 2.0)
    assert isolated_plugin.property("seekCount") == 4, "failed selection was reported as successful"
    assert isolated_plugin.commands == ["play"] * 6, (
        "failed selection did not restore playback: " +
        repr(isolated_plugin.commands))

    isolated_plugin.score.selected.accept = True
    send_seek(6, 0.5)
    spin(0.2)
    old_score = isolated_plugin.score
    isolated_plugin.score = Score(isolated_plugin)
    spin(0.8)
    assert not isolated_plugin.score.selected.starts, "pending seek moved the newly opened score"
    assert isolated_plugin.commands == ["play"] * 6, \
        "pending seek toggled a different score"

    # A fresh native capability lease disables the legacy command/selection
    # timers. Once it expires, stock-mode polling must resume automatically.
    (Path(directory) / "MuseSyncMS3Capabilities.ini").write_text(
        "[Capabilities]\nnative=1\nstamp=" + str(int(time.time() * 1000)) + "\n",
        encoding="utf-8")
    spin(1.3)
    assert isolated_plugin.property("nativeMode") is True, "native capability was not observed"
    before_native_seek = isolated_plugin.property("seekCount")
    send_seek(7, 0.5)
    spin(0.3)
    assert isolated_plugin.property("seekCount") == before_native_seek, \
        "legacy seek polling remained active in native mode"
    (Path(directory) / "MuseSyncMS3Capabilities.ini").write_text(
        "[Capabilities]\nnative=1\nstamp=1\n", encoding="utf-8")
    spin(1.3)
    assert isolated_plugin.property("nativeMode") is False, \
        "expired native capability did not restore stock polling"

    isolated_plugin.deleteLater()
    QCoreApplication.sendPostedEvents(None, QEvent.DeferredDelete)

plugin.deleteLater()
QCoreApplication.sendPostedEvents(None, QEvent.DeferredDelete)
sip.delete(engine)
app.processEvents()
print("PASS: MS3 QML path, heartbeat, selection-only scan filtering and stopped/playing seek commands")
