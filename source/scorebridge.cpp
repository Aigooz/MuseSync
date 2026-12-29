#include "scorebridge.h"

#include <cmath>
#include <atomic>
#include <charconv>
#include <locale>
#include <sstream>
#if defined(_WIN32)
#include <windows.h>
#include <shlobj.h>
#endif

namespace ap {
namespace {

bool parseUnsigned (const std::string& text, uint64_t& value)
{
    if (text.empty ()) return false;
    const auto result = std::from_chars (text.data (), text.data () + text.size (), value);
    return result.ec == std::errc {} && result.ptr == text.data () + text.size ();
}

bool parseInt (const std::string& text, int& value)
{
    if (text.empty ()) return false;
    const auto result = std::from_chars (text.data (), text.data () + text.size (), value);
    return result.ec == std::errc {} && result.ptr == text.data () + text.size ();
}

bool parseDecimal (const std::string& text, double& value)
{
    if (text.empty () || text.find_first_not_of ("0123456789.") != std::string::npos) return false;
    std::istringstream input (text);
    input.imbue (std::locale::classic ());
    input >> std::noskipws >> value;
    return !input.fail () && input.eof () && std::isfinite (value);
}

bool validSession (const std::string& session)
{
    const auto split = session.find ('-');
    uint64_t first = 0, second = 0;
    return session.size () <= 64 && split != std::string::npos &&
        parseUnsigned (session.substr (0, split), first) &&
        parseUnsigned (session.substr (split + 1), second);
}

bool validCommandId (const std::string& id)
{
    const auto split = id.find ('-');
    uint64_t first = 0, second = 0;
    return id.size () <= 64 && split != std::string::npos && split != 0 &&
        split + 1 < id.size () && id.find ('-', split + 1) == std::string::npos &&
        parseUnsigned (id.substr (0, split), first) && first != 0 &&
        id.substr (split + 1).find_first_not_of ("0123456789") == std::string::npos &&
        parseUnsigned (id.substr (split + 1), second);
}

} // namespace

namespace {

bool parseScoreSyncSnapshotInternal (const std::string& text, uint64_t nowMs,
                                     ScoreSyncSnapshot& snapshot,
                                     bool allowExpiredSnapshot)
{
    if (text.size () > 1024 * 1024 || text.find_first_of ("\r\n\0", 0, 3) != std::string::npos)
        return false;
    std::istringstream input (text);
    std::string version, timestamp, bpm, beats, denominator, changes, measures, session, tempos;
    if (!std::getline (input, version, '|') || (version != "MT1" && version != "MT2" && version != "MT3") ||
        !std::getline (input, timestamp, '|') ||
        !std::getline (input, bpm, '|') ||
        !std::getline (input, beats, '|') ||
        !std::getline (input, denominator, '|'))
        return false;
    if (input.eof ()) return false;
    if (version == "MT2" || version == "MT3")
    {
        if (!std::getline (input, changes, '|') || !std::getline (input, measures, '|') ||
            !std::getline (input, session, '|') || !validSession (session)) return false;
        if (version == "MT3")
        {
            if (input.eof ()) return false;
            std::getline (input, tempos);
        }
        else if (!input.eof ()) return false;
    }
    else std::getline (input, changes);
    if (changes.find ('|') != std::string::npos) return false;

    ScoreSyncSnapshot parsed;
    int beatCount = 0, beatDenominator = 0;
    if (!parseUnsigned (timestamp, parsed.timestampMs) ||
        parsed.timestampMs > nowMs ||
        (!allowExpiredSnapshot && nowMs - parsed.timestampMs > 15000) ||
        !parseInt (beats, beatCount) || !parseInt (denominator, beatDenominator))
        return false;

    if (bpm.empty () || bpm.find_first_not_of ("0123456789.") != std::string::npos) return false;
    std::istringstream bpmInput (bpm);
    bpmInput.imbue (std::locale::classic ());
    double parsedBpm = 0;
    bpmInput >> std::noskipws >> parsedBpm;
    if (bpmInput.fail () || !bpmInput.eof () || !std::isfinite (parsedBpm) || parsedBpm < 1 || parsedBpm > 1000 ||
        beatCount < 1 || beatCount > 32 || normalizeBeatDenom (beatDenominator, 0) == 0)
        return false;
    parsed.bpm = static_cast<float> (parsedBpm);
    parsed.beats = beatCount;
    parsed.denominator = beatDenominator;
    parsed.session = session;

    std::istringstream list (changes);
    if (!changes.empty () && changes.back () == ';') return false;
    std::string item;
    int previousBar = 1;
    while (std::getline (list, item, ';'))
    {
        if (item.empty ()) return false;
        std::istringstream fields (item);
        if (item.back () == ',') return false;
        std::string barText, beatsText, denominatorText, trailing;
        if (!std::getline (fields, barText, ',') || !std::getline (fields, beatsText, ',') ||
            !std::getline (fields, denominatorText, ',') || std::getline (fields, trailing, ','))
            return false;
        TimeSigChange change;
        if (!parseInt (barText, change.bar) || !parseInt (beatsText, change.beats) ||
            !parseInt (denominatorText, change.denom) || change.bar <= previousBar ||
            change.bar > 1000000 || change.beats < 1 || change.beats > 32 ||
            normalizeBeatDenom (change.denom, 0) == 0)
            return false;
        parsed.timeSigChanges.push_back (change);
        previousBar = change.bar;
        if (parsed.timeSigChanges.size () > 10000) return false;
    }

    std::istringstream measureList (measures);
    previousBar = 0;
    if (!measures.empty () && measures.back () == ';') return false;
    while (std::getline (measureList, item, ';'))
    {
        const auto a = item.find (','), b = item.find (',', a == std::string::npos ? 0 : a + 1);
        const auto c = item.find (',', b == std::string::npos ? 0 : b + 1);
        MeasureOverride measure;
        if (a == std::string::npos || b == std::string::npos ||
            !parseInt (item.substr (0, a), measure.bar) ||
            !parseDecimal (item.substr (a + 1, b - a - 1), measure.quarters) ||
            !parseInt (item.substr (b + 1, c == std::string::npos ? c : c - b - 1), measure.number) ||
            measure.bar <= previousBar || measure.bar > 100000 ||
            measure.quarters <= 0 || measure.quarters > 256 ||
            measure.number < -1000000 || measure.number > 1000000) return false;
        if (c != std::string::npos)
        {
            const auto d = item.find (',', c + 1);
            int actualNumerator = 0, actualDenominator = 0;
            if (d == std::string::npos || item.find (',', d + 1) != std::string::npos ||
                !parseInt (item.substr (c + 1, d - c - 1), actualNumerator) ||
                !parseInt (item.substr (d + 1), actualDenominator) ||
                actualNumerator <= 0 || actualNumerator > 100000 ||
                actualDenominator <= 0 || actualDenominator > 1920 ||
                1920 % actualDenominator != 0 ||
                std::abs (measure.quarters - 4.0 * actualNumerator / actualDenominator) > 1e-8)
                return false;
            measure.readoutDenom = actualDenominator;
        }
        previousBar = measure.bar;
        parsed.measures.push_back (measure);
    }

    std::istringstream tempoList (tempos);
    double previousQuarter = -1;
    if (!tempos.empty () && tempos.back () == ';') return false;
    while (std::getline (tempoList, item, ';'))
    {
        const auto comma = item.find (',');
        TempoChange tempo;
        if (comma == std::string::npos || !parseDecimal (item.substr (0, comma), tempo.quarter) ||
            !parseDecimal (item.substr (comma + 1), tempo.bpm) || tempo.quarter <= previousQuarter ||
            tempo.quarter > 10000000 || tempo.bpm < 1 || tempo.bpm > 1000 || parsed.tempos.size () >= 100000)
            return false;
        previousQuarter = tempo.quarter;
        parsed.tempos.push_back (tempo);
    }
    parsed.sharedTimeSigChanges =
        std::make_shared<const std::vector<TimeSigChange>> (parsed.timeSigChanges);
    parsed.sharedMeasures =
        std::make_shared<const std::vector<MeasureOverride>> (parsed.measures);
    parsed.sharedTempos =
        std::make_shared<const std::vector<TempoChange>> (parsed.tempos);
    snapshot = std::move (parsed);
    return true;
}

} // namespace

bool parseScoreSyncSnapshot (const std::string& text, uint64_t nowMs,
                             ScoreSyncSnapshot& snapshot)
{
    return parseScoreSyncSnapshotInternal (text, nowMs, snapshot, false);
}

bool parseScoreSelection (const std::string& text, const std::string& session,
                         uint64_t nowMs, double& seconds)
{
    std::istringstream input (text);
    std::string version, stamp, identity, position;
    uint64_t timestamp = 0;
    double parsed = 0;
    if (text.size () > 256 || !validSession (session) ||
        !std::getline (input, version, '|') || version != "MP1" ||
        !std::getline (input, stamp, '|') || !std::getline (input, identity, '|') ||
        !std::getline (input, position) || identity != session ||
        !parseUnsigned (stamp, timestamp) || timestamp > nowMs || nowMs - timestamp > 15000 ||
        !parseDecimal (position, parsed) || parsed > 86400) return false;
    seconds = parsed;
    return true;
}

bool parseScoreCommandAck (const std::string& text, ScoreCommandAck& ack)
{
    if (text.size () > 512) return false;
    std::istringstream input (text);
    std::string id, status, field;
    if (!std::getline (input, id, '|') || !std::getline (input, status, '|') ||
        !validCommandId (id) || status.empty ())
        return false;
    ack.id = id;
    ack.status = status;
    ack.selectedTick = -1;
    ack.division = 0;
    if (status == "ok")
    {
        // Extended acknowledgements start with the tick and division that the
        // QML selection actually produced. Accept the old free-form tail as a
        // compatibility path; the player then waits for UIA rather than risking
        // an immediate seek back to a stale status-bar coordinate.
        if (std::getline (input, field, '|') && !field.empty () &&
            field.rfind ("seek@", 0) != 0 && field.rfind ("sel@", 0) != 0)
        {
            uint64_t tick = 0;
            int division = 0;
            std::string divisionText;
            if (!parseUnsigned (field, tick) || tick > static_cast<uint64_t> (INT64_MAX) ||
                !std::getline (input, divisionText, '|') ||
                !parseInt (divisionText, division) || division <= 0)
                return false;
            ack.selectedTick = static_cast<int64_t> (tick);
            ack.division = division;
        }
        return true;
    }
    return status == "no-target" || status == "score-changed" ||
        status == "no-selection";
}

#if defined(_WIN32)
namespace {
/// Candidate locations for the bridge files, in priority order.
///
/// The two hosts use different companions, and a build must only ever read its
/// own — a MuseScore 4 session must never act on a MuseScore 3 bridge file, or
/// vice versa. The choice is therefore a compile-time decision, not a fallback
/// chain:
///
///   * MuseScore 4 (the VST3 plugin): the companion sits beside MuseScore's
///     bundled QML plugins, so the file is found relative to this module.
///   * MuseScore 3 (the companion player): the bridge plugin writes to a
///     per-user folder, because the install directory may not be writable.
///
/// The file names differ too, which keeps a stale file from one host out of the
/// other's way even if the folders ever coincide.
#if defined(MUSESYNC_MS3_BRIDGE)
constexpr const wchar_t* kBridgeFile = L"MuseSyncMS3.ini";
// The small heartbeat is rewritten while idle; the metadata snapshot is then
// left untouched. It mirrors MT3's timestamp so the parser applies one
// freshness rule and remains compatible with a bridge that publishes full
// snapshots instead.
constexpr const wchar_t* kHeartbeatFile = L"MuseSyncMS3Heartbeat.ini";
// The MuseScore 3 bridge keeps the selection in its own file: FileIO.write()
// truncates, so sharing one file with the metadata snapshot would let the faster
// selection writer erase it (measured, not theoretical).
constexpr const wchar_t* kPositionFile = L"MuseSyncMS3Position.ini";
constexpr const wchar_t* kCommandFile = L"MuseSyncMS3Commands.ini";
#if defined(MUSESYNC_MS3_OFFLINE_TEST)
// The acknowledgement is read back by the backend only in tests; production
// releases keep the command and its result in one FileIO file.
constexpr const wchar_t* kCommandResultFile = L"MuseSyncMS3Commands.ini";
#else
constexpr const wchar_t* kCommandResultFile = L"MuseSyncMS3CommandResult.ini";
#endif
// Third file for the same reason as the second: the player writes the transport
// state at seek time, and a writer that truncates must not share a file with
// another one. Kept apart from kCommandFile so the bridge's read of the request
// and of the transport hint can never erase each other.
constexpr const wchar_t* kTransportFile = L"MuseSyncMS3Transport.ini";
constexpr const wchar_t* kCapabilityFile = L"MuseSyncMS3Capabilities.ini";
#else
constexpr const wchar_t* kBridgeFile = L"MuseToneSync.ini";
constexpr const wchar_t* kHeartbeatFile = L"MuseToneSync.ini";
// The MuseScore 4 companion writes both sections through QSettings, which does
// not truncate the whole file, so one file remains correct there.
constexpr const wchar_t* kPositionFile = L"MuseToneSync.ini";
constexpr const wchar_t* kCommandFile = L"MuseToneCommands.ini";
constexpr const wchar_t* kCommandResultFile = L"MuseToneCommands.ini";
constexpr const wchar_t* kTransportFile = L"MuseToneTransport.ini";
constexpr const wchar_t* kCapabilityFile = L"MuseToneTransport.ini";
#endif

/// Where this build's companion keeps its files.
///
/// This is immutable for the lifetime of the process. Resolving the known
/// folder performs COM allocation and was previously repeated for every
/// snapshot, selection and acknowledgement poll (several times at 20-30 Hz).
const std::vector<std::wstring>& bridgeDirs ()
{
#if defined(MUSESYNC_MS3_TEST_DIR_OVERRIDE)
    // Tests set a fresh isolated directory before each fixture. Production
    // never compiles this branch and keeps the process-wide cached lookup below.
    thread_local std::vector<std::wstring> testDirs;
    wchar_t value[32768] {};
    const DWORD length = GetEnvironmentVariableW (
        L"MUSESYNC_MS3_TEST_DIR", value, 32768);
    testDirs.clear ();
    if (length && length < 32768)
        testDirs.push_back (std::wstring (value, length) + L"\\");
    return testDirs;
#else
    static const std::vector<std::wstring> out = [] {
        std::vector<std::wstring> result;

#if defined(MUSESYNC_MS3_BRIDGE)
        // Qt's GenericDataLocation is FOLDERID_LocalAppData on Windows. The
        // existing directory works regardless of where either binary is
        // installed.
#if defined(MUSESYNC_MS3_OFFLINE_TEST)
        // Test-only override keeps the real bridge untouched.
        wchar_t testDir[32768] {};
        const DWORD got = GetEnvironmentVariableW (
            L"MUSESYNC_MS3_TEST_DIR", testDir, 32768);
        if (got && got < 32768)
            result.push_back (std::wstring (testDir, got) + L"\\");
#else
        PWSTR localAppData = nullptr;
        if (SUCCEEDED (SHGetKnownFolderPath (
                FOLDERID_LocalAppData, 0, nullptr, &localAppData)) &&
            localAppData)
            result.push_back (std::wstring (localAppData) + L"\\");
        if (localAppData) CoTaskMemFree (localAppData);
#endif
#else
        // MuseScore 4: beside this module, under the host's plugin folder. The
        // module lives in .../plugins/MuseToneSync/, so go up two levels to
        // reach .../plugins/ and then back down.
        wchar_t executable[32768] {};
        const DWORD length = GetModuleFileNameW (nullptr, executable, 32768);
        if (length > 0 && length < 32768)
        {
            std::wstring path (executable, length);
            const auto bin = path.find_last_of (L"\\/");
            if (bin != std::wstring::npos)
            {
                path.resize (bin);
                const auto root = path.find_last_of (L"\\/");
                if (root != std::wstring::npos)
                {
                    path.resize (root);
                    result.push_back (path + L"\\plugins\\MuseToneSync\\");
                }
            }
        }
#endif
        return result;
    } ();
    return out;
#endif
}

/// Reads a value from the newest existing bridge file that contains it.
///
/// Returns the decoded bytes in `value`; false when no candidate yields a value.
bool readBridgeValue (const wchar_t* file, const wchar_t* section, const wchar_t* key,
                      std::vector<wchar_t>& value)
{
    bool found = false;
    uint64_t newest = 0;
    for (const auto& dir : bridgeDirs ())
    {
        const std::wstring candidate = dir + file;
        const DWORD attributes = GetFileAttributesW (candidate.c_str ());
        if (attributes == INVALID_FILE_ATTRIBUTES) continue;
        HANDLE file = CreateFileW (candidate.c_str (), GENERIC_READ,
                                   FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                   nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file == INVALID_HANDLE_VALUE) continue;
        FILETIME write {};
        uint64_t stamp = 0;
        if (GetFileTime (file, nullptr, nullptr, &write))
        {
            ULARGE_INTEGER ticks {};
            ticks.LowPart = write.dwLowDateTime;
            ticks.HighPart = write.dwHighDateTime;
            stamp = ticks.QuadPart;
        }
        CloseHandle (file);
        if (found && stamp <= newest) continue;

        // Reuse the caller-provided buffer instead of allocating a fresh
        // multi-megabyte temporary for every bridge poll.
        const size_t capacity = value.capacity ();
        if (capacity < 2) continue;
        value.resize (capacity);
        const DWORD count = GetPrivateProfileStringW (section, key, L"",
                                                     value.data (),
                                                     static_cast<DWORD> (value.size ()),
                                                     candidate.c_str ());
        if (!count || count >= value.size () - 1) continue;
        value.resize (count);
        newest = stamp;
        found = true;
    }
    return found;
}

struct BridgeFileRevision
{
    std::wstring path;
    uint64_t stamp = 0;
    uint64_t size = 0;
};

bool newestBridgeFile (const wchar_t* file, BridgeFileRevision& newest)
{
    bool found = false;
    for (const auto& dir : bridgeDirs ())
    {
        const std::wstring candidate = dir + file;
        HANDLE handle = CreateFileW (
            candidate.c_str (), FILE_READ_ATTRIBUTES,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
            OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (handle == INVALID_HANDLE_VALUE) continue;

        FILETIME write {};
        BY_HANDLE_FILE_INFORMATION info {};
        ULARGE_INTEGER ticks {};
        if (GetFileTime (handle, nullptr, nullptr, &write) &&
            GetFileInformationByHandle (handle, &info))
        {
            ticks.LowPart = write.dwLowDateTime;
            ticks.HighPart = write.dwHighDateTime;
            const uint64_t size =
                (static_cast<uint64_t> (info.nFileSizeHigh) << 32) |
                info.nFileSizeLow;
            if (!found || ticks.QuadPart > newest.stamp ||
                (ticks.QuadPart == newest.stamp && size > newest.size))
            {
                newest.path = candidate;
                newest.stamp = ticks.QuadPart;
                newest.size = size;
                found = true;
            }
        }
        CloseHandle (handle);
    }
    return found;
}
} // namespace

uint64_t scoreBridgeNowMs ()
{
    FILETIME time {};
    GetSystemTimeAsFileTime (&time);
    ULARGE_INTEGER stamp {};
    stamp.LowPart = time.dwLowDateTime;
    stamp.HighPart = time.dwHighDateTime;
    return (stamp.QuadPart - 116444736000000000ULL) / 10000;
}

bool readScoreSyncSnapshot (uint64_t nowMs, ScoreSyncSnapshot& snapshot,
                            std::string& rawSnapshot)
{
    struct Cache
    {
        BridgeFileRevision revision;
        ScoreSyncSnapshot snapshot;
        std::string raw;
        bool valid = false;
    };
    thread_local Cache cache;

    BridgeFileRevision revision;
    if (!newestBridgeFile (kBridgeFile, revision))
    {
        cache.valid = false;
        return false;
    }
    // Reuse the parsed copy until the metadata file itself changes. A separate
    // tiny heartbeat supplies liveness, so idle playback no longer depends on
    // rewriting the full snapshot every second.
    const bool mustReload = !cache.valid || cache.revision.path != revision.path ||
        cache.revision.stamp != revision.stamp ||
        cache.revision.size != revision.size;

    // The player polls more often than the bridge publishes. Keep this large
    // decode buffer on the polling thread to avoid repeated heap churn.
    thread_local std::vector<wchar_t> buffer;
    if (mustReload)
    {
        if (buffer.capacity () < 2 * 1024 * 1024 + 1)
            buffer.reserve (2 * 1024 * 1024 + 1);
        buffer.resize (buffer.capacity ());
        if (!readBridgeValue (kBridgeFile, L"Snapshot", L"hex", buffer)) return false;
        const DWORD count = static_cast<DWORD> (buffer.size ());
        if (count % 2) return false;
        std::string decoded;
        decoded.reserve (count / 2);
        const auto digit = [] (wchar_t c) -> int {
            if (c >= L'0' && c <= L'9') return c - L'0';
            if (c >= L'a' && c <= L'f') return c - L'a' + 10;
            if (c >= L'A' && c <= L'F') return c - L'A' + 10;
            return -1;
        };
        for (DWORD i = 0; i < count; i += 2)
        {
            const int high = digit (buffer[i]), low = digit (buffer[i + 1]);
            if (high < 0 || low < 0) return false;
            decoded.push_back (static_cast<char> ((high << 4) | low));
        }
        // Read and parse the old payload first so an unchanged snapshot does
        // not lose its ability to resume on the first live poll.
        if (!parseScoreSyncSnapshotInternal (decoded, nowMs, cache.snapshot, true))
        {
            cache.valid = false;
            return false;
        }
        cache.revision = revision;
        cache.raw = std::move (decoded);
        cache.valid = true;
    }

    // The heartbeat proves the bridge is alive even when the semantic snapshot
    // is unchanged. Legacy bridges that still rewrite the snapshot every second
    // continue to work because the snapshot fallback is accepted too.
    thread_local std::vector<wchar_t> heartbeatBuffer (65);
    heartbeatBuffer.resize (65);
    uint64_t heartbeatMs = 0;
    const bool heartbeat = readBridgeValue (
        kHeartbeatFile, L"Heartbeat", L"stamp", heartbeatBuffer);
    if (heartbeat)
    {
        const std::string stamp (heartbeatBuffer.begin (), heartbeatBuffer.end ());
        std::istringstream input (stamp);
        uint64_t parsed = 0;
        if (!(input >> parsed) || parsed > nowMs || nowMs - parsed > 15000)
            return false;
        heartbeatMs = parsed;
    }
    // A full-snapshot bridge (old versions) is fresh for 15 seconds. A split
    // heartbeat bridge is fresh only while a heartbeat has recently arrived;
    // no heartbeat after a lapse cannot revive old metadata by itself.
    if (!heartbeat && cache.snapshot.timestampMs &&
        (cache.snapshot.timestampMs > nowMs ||
         nowMs - cache.snapshot.timestampMs > 15000))
        return false;

    snapshot = cache.snapshot;
    rawSnapshot = cache.raw;
    if (heartbeatMs) snapshot.timestampMs = std::max (snapshot.timestampMs, heartbeatMs);
    return true;
}

bool readScoreSyncSnapshotView (uint64_t nowMs, ScoreSyncSnapshot& snapshot,
                                const std::string** semanticRevision,
                                std::string* rawSnapshot)
{
    struct Cache
    {
        BridgeFileRevision revision;
        ScoreSyncSnapshot snapshot;
        std::string raw;
        std::string semantic;
        bool valid = false;
    };
    thread_local Cache cache;

    BridgeFileRevision revision;
    if (!newestBridgeFile (kBridgeFile, revision))
    {
        cache.valid = false;
        return false;
    }
    const bool mustReload = !cache.valid || cache.revision.path != revision.path ||
        cache.revision.stamp != revision.stamp ||
        cache.revision.size != revision.size;

    thread_local std::vector<wchar_t> buffer;
    if (mustReload)
    {
        if (buffer.capacity () < 2 * 1024 * 1024 + 1)
            buffer.reserve (2 * 1024 * 1024 + 1);
        buffer.resize (buffer.capacity ());
        if (!readBridgeValue (kBridgeFile, L"Snapshot", L"hex", buffer)) return false;
        const DWORD count = static_cast<DWORD> (buffer.size ());
        if (count % 2) return false;
        std::string decoded;
        decoded.reserve (count / 2);
        const auto digit = [] (wchar_t c) -> int {
            if (c >= L'0' && c <= L'9') return c - L'0';
            if (c >= L'a' && c <= L'f') return c - L'a' + 10;
            if (c >= L'A' && c <= L'F') return c - L'A' + 10;
            return -1;
        };
        for (DWORD i = 0; i < count; i += 2)
        {
            const int high = digit (buffer[i]), low = digit (buffer[i + 1]);
            if (high < 0 || low < 0) return false;
            decoded.push_back (static_cast<char> ((high << 4) | low));
        }
        if (!parseScoreSyncSnapshotInternal (decoded, nowMs, cache.snapshot, true))
        {
            cache.valid = false;
            return false;
        }
        cache.revision = revision;
        cache.raw = std::move (decoded);
        const auto firstSeparator = cache.raw.find ('|');
        const auto secondSeparator = firstSeparator == std::string::npos
            ? std::string::npos : cache.raw.find ('|', firstSeparator + 1);
        cache.semantic = secondSeparator == std::string::npos
            ? std::string {} : cache.raw.substr (secondSeparator);
        // A view owns no payload storage. Leaving the temporary vectors empty
        // makes accidental fallback use harmless and ensures callers must use
        // effective*() / shared views rather than treating the fields as data.
        cache.snapshot.timeSigChanges.clear ();
        cache.snapshot.measures.clear ();
        cache.snapshot.tempos.clear ();
        cache.valid = true;
    }

    thread_local std::vector<wchar_t> heartbeatBuffer (65);
    heartbeatBuffer.resize (65);
    uint64_t heartbeatMs = 0;
    const bool heartbeat = readBridgeValue (
        kHeartbeatFile, L"Heartbeat", L"stamp", heartbeatBuffer);
    if (heartbeat)
    {
        const std::string stamp (heartbeatBuffer.begin (), heartbeatBuffer.end ());
        std::istringstream input (stamp);
        uint64_t parsed = 0;
        if (!(input >> parsed) || parsed > nowMs || nowMs - parsed > 15000)
            return false;
        heartbeatMs = parsed;
    }
    if (!heartbeat && cache.snapshot.timestampMs &&
        (cache.snapshot.timestampMs > nowMs ||
         nowMs - cache.snapshot.timestampMs > 15000))
        return false;

    snapshot = cache.snapshot;
    if (heartbeatMs) snapshot.timestampMs = std::max (snapshot.timestampMs, heartbeatMs);
    if (semanticRevision) *semanticRevision = &cache.semantic;
    if (rawSnapshot) *rawSnapshot = cache.raw;
    return true;
}

bool readScoreSelection (const std::string& session, uint64_t nowMs, double& seconds)
{
    if (session.empty ()) return false;
    thread_local std::vector<wchar_t> buffer (257);
    buffer.resize (257);
    if (!readBridgeValue (kPositionFile, L"Position", L"value", buffer)) return false;
    const DWORD count = static_cast<DWORD> (buffer.size ());
    thread_local std::string text;
    text.resize (count);
    for (DWORD i = 0; i < count; ++i)
        text[i] = static_cast<char> (buffer[i]);
    return parseScoreSelection (text, session, nowMs, seconds);
}

namespace {

bool writeScoreSeekCommand (double scoreSeconds, uint64_t nowMs, bool hostPlaying,
                            std::string session, std::string* commandId)
{
    if (!std::isfinite (scoreSeconds) || scoreSeconds < 0 || scoreSeconds > 86400 ||
        session.empty ()) return false;
    static std::atomic<uint64_t> sequence {0};
    const uint64_t requestSequence = ++sequence;
    const std::string id =
        std::to_string (GetCurrentProcessId ()) + '-' +
        std::to_string (requestSequence);
    std::ostringstream command;
    command.imbue (std::locale::classic ());
    command.precision (15);
    command << "MC1|" << id << '|' << nowMs << '|'
            << session << '|' << scoreSeconds;
    const auto text = command.str ();
    const std::wstring wide (text.begin (), text.end ());
    const std::wstring wideId (id.begin (), id.end ());

    // The MS3 data and commands use the same standard local-data folder.
    for (const auto& dir : bridgeDirs ())
    {
        if (GetFileAttributesW (dir.c_str ()) == INVALID_FILE_ATTRIBUTES) continue;
        // Transport first. The bridge polls the command file and acts as soon
        // as it sees a new id, so the hint has to be on disk before the request
        // — writing it afterwards would let a poll read the new request next to
        // the previous transport value and restart playback the user stopped.
        const std::wstring transportPath = dir + kTransportFile;
        if (!WritePrivateProfileStringW (L"Transport", L"state",
                                        hostPlaying ? L"play" : L"stop", transportPath.c_str ()) ||
            !WritePrivateProfileStringW (L"Transport", L"generation",
                                        wideId.c_str (), transportPath.c_str ()))
            continue;

        const std::wstring target = dir + kCommandFile;
        if (WritePrivateProfileStringW (L"Command", L"seek", wide.c_str (), target.c_str ()))
        {
            if (commandId) *commandId = id;
            return true;
        }
    }
    return false;
}

} // namespace

bool requestScoreSeek (double scoreSeconds, uint64_t nowMs, bool hostPlaying,
                       std::string* commandId)
{
    if (!std::isfinite (scoreSeconds) || scoreSeconds < 0 || scoreSeconds > 86400) return false;
    ScoreSyncSnapshot snapshot;
    std::string raw;
    if (!readScoreSyncSnapshot (nowMs, snapshot, raw) || snapshot.session.empty ()) return false;
    return writeScoreSeekCommand (scoreSeconds, nowMs, hostPlaying,
                                  snapshot.session, commandId);
}

bool requestScoreSeek (double scoreSeconds, uint64_t nowMs, bool hostPlaying,
                       const std::string& session, std::string* commandId)
{
    return writeScoreSeekCommand (scoreSeconds, nowMs, hostPlaying,
                                  std::move (session), commandId);
}

bool signalScoreStopped (const std::string& commandId)
{
    if (!validCommandId (commandId)) return false;
    const std::wstring wide (commandId.begin (), commandId.end ());
    for (const auto& dir : bridgeDirs ())
    {
        if (GetFileAttributesW (dir.c_str ()) == INVALID_FILE_ATTRIBUTES)
            continue;
        const std::wstring transportPath = dir + kTransportFile;
        if (WritePrivateProfileStringW (L"Transport", L"stopped",
                                       wide.c_str (), transportPath.c_str ()))
            return true;
    }
    return false;
}

bool signalScoreTransportStop (uint64_t nowMs, std::string* generation)
{
    static std::atomic<uint64_t> sequence {0};
    const uint64_t stopSequence = ++sequence;
    const std::string id =
        "stop-" + std::to_string (GetCurrentProcessId ()) + '-' +
        std::to_string (nowMs) + '-' + std::to_string (stopSequence);
    const std::wstring wide (id.begin (), id.end ());
    for (const auto& dir : bridgeDirs ())
    {
        if (GetFileAttributesW (dir.c_str ()) == INVALID_FILE_ATTRIBUTES)
            continue;
        const std::wstring transportPath = dir + kTransportFile;
        // Generation is the cancellation token. Write it with the state so a
        // bridge which starts a new command immediately after this Stop cannot
        // read a stale "play" hint.
        if (WritePrivateProfileStringW (L"Transport", L"state", L"stop",
                                       transportPath.c_str ()) &&
            WritePrivateProfileStringW (L"Transport", L"generation",
                                       wide.c_str (), transportPath.c_str ()))
        {
            if (generation) *generation = id;
            return true;
        }
    }
    return false;
}

bool publishScoreBridgeCapability (bool nativeTransport, uint64_t nowMs)
{
    const std::wstring stamp = std::to_wstring (nowMs);
    for (const auto& dir : bridgeDirs ())
    {
        if (GetFileAttributesW (dir.c_str ()) == INVALID_FILE_ATTRIBUTES)
            continue;
        const std::wstring path = dir + kCapabilityFile;
        const bool native = WritePrivateProfileStringW (
            L"Capabilities", L"native", nativeTransport ? L"1" : L"0",
            path.c_str ());
        const bool freshness = WritePrivateProfileStringW (
            L"Capabilities", L"stamp", stamp.c_str (), path.c_str ());
        if (native && freshness) return true;
    }
    return false;
}

bool readScoreCommandAck (const std::string& commandId, ScoreCommandAck& ack)
{
    if (commandId.empty ()) return false;
    // A command acknowledgement is tiny; a fixed buffer avoids allocating on
    // each 20 Hz UI poll while a seek is pending.
    thread_local std::vector<wchar_t> buffer (513);
    if (!readBridgeValue (kCommandResultFile, L"Result", L"ack", buffer))
        return false;
    thread_local std::string text;
    text.resize (buffer.size ());
    for (size_t i = 0; i < buffer.size (); ++i)
        text[i] = static_cast<char> (buffer[i]);
    ScoreCommandAck parsed;
    if (!parseScoreCommandAck (text, parsed) || parsed.id != commandId)
        return false;
    ack = std::move (parsed);
    return true;
}
#endif

} // namespace ap
