#include "win/ms3_inproc_bridge.h"

#include <windows.h>

#include <chrono>
#include <cstdio>
#include <string>
#include <thread>

namespace {

bool check (bool condition, const char* message)
{
    if (!condition)
        std::printf ("FAIL: %s\n", message);
    return condition;
}

std::wstring testMappingName ()
{
    return L"Local\\MuseSync.MS3.BridgeTest." +
        std::to_wstring (::GetCurrentProcessId ()) + L"." +
        std::to_wstring (::GetTickCount64 ());
}

} // namespace

int main ()
{
    const std::wstring mapping = testMappingName ();
    if (!::SetEnvironmentVariableW (L"MUSESYNC_MS3_BRIDGE_NAME", mapping.c_str ()))
    {
        std::puts ("FAIL: cannot set test mapping name");
        return 1;
    }

    bool ok = true;
    ok &= check (ap::ms3::hostBridgeOpen (), "host mapping opens");
    // Opening the mapping is part of publishing the first request. The host
    // may already be running when the player starts.
    ok &= check (ap::ms3::clientBridgeRequestSeek (2.0, true) != 0,
                 "client attaches when publishing the first seek");
    ok &= check (ap::ms3::clientBridgeOpen (), "client mapping attaches");

    ap::ms3::BridgeTransport published;
    published.valid = true;
    published.playing = true;
    published.sampleRate = 48000;
    published.scoreTick = 1920;
    published.scoreSeconds = 1.25;
    published.observedAtUs = ap::ms3::bridgeNowMicros ();
    published.seekRevision = 7;
    ap::ms3::hostBridgePublish (published);

    ap::ms3::BridgeTransport read;
    ok &= check (ap::ms3::clientBridgeRead (read, 500), "published transport reads");
    ok &= check (read.valid && read.playing, "transport flags round trip");
    ok &= check (read.sampleRate == 48000, "sample rate round trips");
    ok &= check (read.scoreTick == 1920, "score tick round trips");
    ok &= check (read.scoreSeconds > 1.249 && read.scoreSeconds < 1.251,
                 "score seconds round trip");
    ok &= check (read.seekRevision == 7, "seek revision round trips");

    published.playing = false;
    published.scoreTick = 3840;
    published.scoreSeconds = 2.5;
    published.observedAtUs = ap::ms3::bridgeNowMicros ();
    published.seekRevision = 8;
    ap::ms3::hostBridgePublish (published);
    read = {};
    ok &= check (ap::ms3::clientBridgeRead (read, 500), "updated transport reads");
    ok &= check (!read.playing, "stop edge round trips");
    ok &= check (read.seekRevision == 8, "new seek revision round trips");

    const std::uint64_t requestId = ap::ms3::clientBridgeRequestSeek (3.75, true);
    ok &= check (requestId != 0, "client publishes a seek");
    ap::ms3::BridgeSeekRequest request;
    ok &= check (ap::ms3::hostBridgeConsumeSeek (request), "host consumes the seek");
    ok &= check (request.id == requestId, "seek id matches");
    ok &= check (request.play, "seek play flag round trips");
    ok &= check (request.scoreSeconds > 3.749 && request.scoreSeconds < 3.751,
                 "seek seconds round trip");
    ok &= check (!ap::ms3::hostBridgeConsumeSeek (request),
                 "consumed seek is not replayed");

    const std::uint64_t newestId = ap::ms3::clientBridgeRequestSeek (8.0, false);
    const std::uint64_t obsoleteId = ap::ms3::clientBridgeRequestSeek (4.0, true);
    ok &= check (newestId != 0 && obsoleteId != 0, "latest seek overwrites pending target");
    request = {};
    ok &= check (ap::ms3::hostBridgeConsumeSeek (request), "latest seek is consumed");
    ok &= check (request.id == obsoleteId, "latest request id wins");
    ok &= check (request.scoreSeconds > 3.999 && request.scoreSeconds < 4.001,
                 "obsolete target is replaced by latest target");
    ok &= check (request.play, "latest transport flag wins");

    ap::ms3::clientBridgeClose ();
    ap::ms3::hostBridgePublish (published);
    ap::ms3::hostBridgeClose ();
    ok &= check (!ap::ms3::clientBridgeRead (read, 100),
                 "closed host cannot be read");
    ap::ms3::clientBridgeClose ();
    ::SetEnvironmentVariableW (L"MUSESYNC_MS3_BRIDGE_NAME", nullptr);

    std::printf ("ms3_inproc_bridge_test: %s\n", ok ? "PASS" : "FAIL");
    return ok ? 0 : 1;
}
