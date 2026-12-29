#include "ms3_inproc_bridge.h"

#include <atomic>
#include <chrono>
#include <cstring>
#include <mutex>
#include <string>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace ap {
namespace ms3 {
namespace {

constexpr std::uint32_t kBridgeMagic = 0x4D53334D; // "MS3M"
constexpr std::uint16_t kBridgeVersion = 1;
constexpr std::uint64_t kMappingHandoffWaitMs = 2000;
constexpr wchar_t kDefaultMappingName[] =
    L"Local\\MuseSync.MuseScore3.Transport.v1";

enum BridgeFlags : std::uint32_t
{
    BridgeValid = 1u << 0,
    BridgePlaying = 1u << 1,
    BridgeCountIn = 1u << 2,
    BridgeSeekPlay = 1u << 8
};

#pragma pack(push, 8)
struct BridgeStorage
{
    std::uint32_t magic;
    std::uint16_t version;
    std::uint16_t abiSize;

    volatile LONG transportSequence;
    std::uint32_t flags;
    std::uint32_t sampleRate;
    std::int64_t scoreTick;
    double scoreSeconds;
    std::uint64_t observedAtUs;
    std::uint64_t seekRevision;
    std::uint64_t hostProcessId;

    volatile LONG requestSequence;
    std::uint64_t requestId;
    std::uint64_t requestAtUs;
    double requestScoreSeconds;
    std::uint32_t requestFlags;
    std::uint32_t reserved;

    std::uint8_t padding[128];
};
#pragma pack(pop)

static_assert(sizeof(BridgeStorage) >= 160, "bridge record is unexpectedly small");
static_assert(alignof(BridgeStorage) == 8, "bridge record alignment changed");

#if defined(_WIN32)

std::mutex g_hostMutex;
HANDLE g_hostMapping = nullptr;
BridgeStorage* g_hostView = nullptr;
std::atomic<std::uint64_t> g_hostConsumedRequestSequence {0};

std::mutex g_clientMutex;
HANDLE g_clientMapping = nullptr;
std::atomic<BridgeStorage*> g_clientView {nullptr};
std::atomic<std::uint32_t> g_clientMisses {0};
std::atomic<bool> g_clientMappingNameExplicit {false};
std::uint64_t g_lastOpenAttemptUs = 0;

std::wstring mappingName ()
{
    wchar_t name[256] {};
    const DWORD length = ::GetEnvironmentVariableW (
        L"MUSESYNC_MS3_BRIDGE_NAME", name,
        static_cast<DWORD> (sizeof (name) / sizeof (name[0])));
    if (length > 0 && length < sizeof (name) / sizeof (name[0]))
    {
        g_clientMappingNameExplicit.store (true, std::memory_order_relaxed);
        return std::wstring (name, length);
    }
    return std::wstring (kDefaultMappingName);
}

std::uint64_t nowMicrosWin ()
{
    static LARGE_INTEGER frequency = [] {
        LARGE_INTEGER value {};
        ::QueryPerformanceFrequency (&value);
        return value;
    } ();
    LARGE_INTEGER counter {};
    ::QueryPerformanceCounter (&counter);
    if (frequency.QuadPart <= 0 || counter.QuadPart < 0) return 0;
    // Split quotient and remainder so a machine up for more than ~10 days does
    // not overflow the intermediate tick * 1,000,000 value.
    const std::uint64_t ticks = static_cast<std::uint64_t> (counter.QuadPart);
    const std::uint64_t frequencyTicks =
        static_cast<std::uint64_t> (frequency.QuadPart);
    return (ticks / frequencyTicks) * 1000000ull +
        ((ticks % frequencyTicks) * 1000000ull) / frequencyTicks;
}

bool createFreshBridgeMapping (const std::wstring& name, HANDLE& mapping)
{
    const std::uint64_t deadline =
        static_cast<std::uint64_t> (::GetTickCount64 ()) +
        kMappingHandoffWaitMs;
    for (;;)
    {
        ::SetLastError (ERROR_SUCCESS);
        mapping = ::CreateFileMappingW (
            INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
            static_cast<DWORD> (sizeof (BridgeStorage)), name.c_str ());
        if (!mapping) return false;
        if (::GetLastError () != ERROR_ALREADY_EXISTS) return true;

        // Companion readers may keep the old named object alive after the
        // previous host closed. Wait for it to disappear instead of clearing a
        // mapped record that another process may still be reading.
        ::CloseHandle (mapping);
        mapping = nullptr;
        if (static_cast<std::uint64_t> (::GetTickCount64 ()) >= deadline)
            return false;
        ::Sleep (5);
    }
}

bool validMagic (const BridgeStorage* storage)
{
    return storage && storage->magic == kBridgeMagic &&
        storage->version == kBridgeVersion &&
        storage->abiSize == sizeof (BridgeStorage);
}

bool readTransportView (const BridgeStorage* storage, BridgeTransport& out,
                        std::uint32_t maxAgeMs)
{
    if (!validMagic (storage)) return false;
    const LONG before = ::InterlockedCompareExchange (
        const_cast<volatile LONG*> (&storage->transportSequence), 0, 0);
    if ((before & 1) != 0) return false;

    const std::uint32_t flags = storage->flags;
    const std::uint32_t sampleRate = storage->sampleRate;
    const std::int64_t scoreTick = storage->scoreTick;
    const double scoreSeconds = storage->scoreSeconds;
    const std::uint64_t observedAtUs = storage->observedAtUs;
    const std::uint64_t seekRevision = storage->seekRevision;
    ::MemoryBarrier ();
    const LONG after = ::InterlockedCompareExchange (
        const_cast<volatile LONG*> (&storage->transportSequence), 0, 0);
    if (before != after || (after & 1) != 0) return false;
    if ((flags & BridgeValid) == 0 || sampleRate == 0) return false;

    const std::uint64_t now = nowMicrosWin ();
    const std::uint64_t ageUs = now >= observedAtUs ? now - observedAtUs : 0;
    if (maxAgeMs && ageUs > static_cast<std::uint64_t> (maxAgeMs) * 1000ull)
        return false;

    out.valid = true;
    out.playing = (flags & BridgePlaying) != 0;
    out.countIn = (flags & BridgeCountIn) != 0;
    out.sampleRate = sampleRate;
    out.scoreTick = scoreTick;
    out.scoreSeconds = scoreSeconds;
    out.ageSeconds = static_cast<double> (ageUs) / 1000000.0;
    out.observedAtUs = observedAtUs;
    out.seekRevision = seekRevision;
    return true;
}

#endif // _WIN32

} // namespace

std::uint64_t bridgeNowMicros ()
{
#if defined(_WIN32)
    return nowMicrosWin ();
#else
    return static_cast<std::uint64_t> (
        std::chrono::duration_cast<std::chrono::microseconds> (
            std::chrono::steady_clock::now ().time_since_epoch ()).count ());
#endif
}

bool hostBridgeOpen ()
{
#if defined(_WIN32)
    std::lock_guard<std::mutex> lock (g_hostMutex);
    if (g_hostView) return true;
    const std::wstring name = mappingName ();
    HANDLE mapping = nullptr;
    if (!createFreshBridgeMapping (name, mapping)) return false;
    auto* view = static_cast<BridgeStorage*> (
        ::MapViewOfFile (mapping, FILE_MAP_ALL_ACCESS, 0, 0,
                         sizeof (BridgeStorage)));
    if (!view)
    {
        ::CloseHandle (mapping);
        return false;
    }
    std::memset (view, 0, sizeof (*view));
    view->magic = kBridgeMagic;
    view->version = kBridgeVersion;
    view->abiSize = static_cast<std::uint16_t> (sizeof (BridgeStorage));
    view->hostProcessId = ::GetCurrentProcessId ();
    g_hostConsumedRequestSequence.store (0, std::memory_order_relaxed);
    g_hostMapping = mapping;
    g_hostView = view;
    return true;
#else
    return false;
#endif
}

void hostBridgeClose ()
{
#if defined(_WIN32)
    std::lock_guard<std::mutex> lock (g_hostMutex);
    if (g_hostView)
    {
        g_hostView->flags = 0;
        g_hostView->magic = 0;
        ::UnmapViewOfFile (g_hostView);
        g_hostView = nullptr;
    }
    if (g_hostMapping)
    {
        ::CloseHandle (g_hostMapping);
        g_hostMapping = nullptr;
    }
    g_hostConsumedRequestSequence.store (0, std::memory_order_relaxed);
#endif
}

bool hostBridgeAvailable ()
{
#if defined(_WIN32)
    return g_hostView != nullptr;
#else
    return false;
#endif
}

void hostBridgePublish (const BridgeTransport& transport)
{
#if defined(_WIN32)
    BridgeStorage* storage = g_hostView;
    if (!storage || !transport.valid || transport.sampleRate == 0) return;
    ::InterlockedIncrement (&storage->transportSequence);
    storage->flags = BridgeValid |
        (transport.playing ? BridgePlaying : 0u) |
        (transport.countIn ? BridgeCountIn : 0u);
    storage->sampleRate = transport.sampleRate;
    storage->scoreTick = transport.scoreTick;
    storage->scoreSeconds = transport.scoreSeconds;
    storage->observedAtUs = transport.observedAtUs
        ? transport.observedAtUs : nowMicrosWin ();
    storage->seekRevision = transport.seekRevision;
    ::MemoryBarrier ();
    ::InterlockedIncrement (&storage->transportSequence);
#else
    (void) transport;
#endif
}

bool hostBridgeConsumeSeek (BridgeSeekRequest& request)
{
#if defined(_WIN32)
    BridgeStorage* storage = g_hostView;
    if (!validMagic (storage)) return false;
    const std::uint64_t consumedSequence =
        g_hostConsumedRequestSequence.load (std::memory_order_relaxed);
    for (int attempt = 0; attempt < 3; ++attempt)
    {
        const LONG before = ::InterlockedCompareExchange (
            &storage->requestSequence, 0, 0);
        if ((before & 1) != 0 || static_cast<std::uint64_t> (before) <= consumedSequence)
            return false;
        const std::uint64_t id = storage->requestId;
        const std::uint64_t atUs = storage->requestAtUs;
        const double seconds = storage->requestScoreSeconds;
        const std::uint32_t flags = storage->requestFlags;
        ::MemoryBarrier ();
        const LONG after = ::InterlockedCompareExchange (
            &storage->requestSequence, 0, 0);
        if (before != after || (after & 1) != 0) continue;
        g_hostConsumedRequestSequence.store (
            static_cast<std::uint64_t> (after), std::memory_order_relaxed);
        request.id = id;
        request.observedAtUs = atUs;
        request.scoreSeconds = seconds;
        request.play = (flags & BridgeSeekPlay) != 0;
        return true;
    }
    return false;
#else
    (void) request;
    return false;
#endif
}

bool clientBridgeOpen ()
{
#if defined(_WIN32)
    if (g_clientView.load (std::memory_order_acquire)) return true;
    std::lock_guard<std::mutex> lock (g_clientMutex);
    if (g_clientView.load (std::memory_order_acquire)) return true;
    const std::uint64_t now = nowMicrosWin ();
    // Do not hit the kernel once per 20 Hz UI tick while stock MuseScore is in
    // use. A patched host normally appears between retries immediately.
    // The first failed probe may be stale after a host restart. Keep discovery
    // bounded but responsive: 250 ms after a miss, one second while connected.
    const bool explicitName = g_clientMappingNameExplicit.load (std::memory_order_relaxed);
    const std::uint64_t retryUs = explicitName ? 100000ull :
        g_clientMisses.load (std::memory_order_relaxed) >= 3 ? 250000ull : 0ull;
    if (retryUs && g_lastOpenAttemptUs && now >= g_lastOpenAttemptUs &&
        now - g_lastOpenAttemptUs < retryUs)
        return false;
    g_lastOpenAttemptUs = now;
    const std::wstring name = mappingName ();
    HANDLE mapping = ::OpenFileMappingW (
        FILE_MAP_ALL_ACCESS, FALSE, name.c_str ());
    if (!mapping) return false;
    auto* view = static_cast<BridgeStorage*> (
        ::MapViewOfFile (mapping, FILE_MAP_ALL_ACCESS, 0, 0,
                         sizeof (BridgeStorage)));
    if (!view || !validMagic (view))
    {
        if (view) ::UnmapViewOfFile (view);
        ::CloseHandle (mapping);
        return false;
    }
    g_clientMapping = mapping;
    g_clientView.store (view, std::memory_order_release);
    g_clientMisses.store (0, std::memory_order_relaxed);
    return true;
#else
    return false;
#endif
}

void clientBridgeClose ()
{
#if defined(_WIN32)
    std::lock_guard<std::mutex> lock (g_clientMutex);
    BridgeStorage* view = g_clientView.exchange (nullptr, std::memory_order_acq_rel);
    if (view) ::UnmapViewOfFile (view);
    if (g_clientMapping)
    {
        ::CloseHandle (g_clientMapping);
        g_clientMapping = nullptr;
    }
    g_lastOpenAttemptUs = 0;
    g_clientMisses.store (0, std::memory_order_relaxed);
#endif
}

bool clientBridgeAvailable ()
{
    return clientBridgeOpen ();
}

bool clientBridgeRead (BridgeTransport& transport, std::uint32_t maxAgeMs)
{
#if defined(_WIN32)
    if (!clientBridgeOpen ())
    {
        clientBridgeNoteRead ();
        return false;
    }
    BridgeStorage* view = g_clientView.load (std::memory_order_acquire);
    if (readTransportView (view, transport, maxAgeMs))
    {
        g_clientMisses.store (0, std::memory_order_relaxed);
        return true;
    }
    if (!validMagic (view))
        clientBridgeClose ();
    clientBridgeNoteRead ();
    return false;
#else
    (void) transport;
    (void) maxAgeMs;
    return false;
#endif
}

void clientBridgeNoteRead ()
{
    g_clientMisses.fetch_add (1, std::memory_order_relaxed);
}

std::uint64_t clientBridgeRequestSeek (double scoreSeconds, bool play)
{
#if defined(_WIN32)
    if (!clientBridgeOpen () || !(scoreSeconds >= 0.0) || scoreSeconds > 86400.0)
        return 0;
    BridgeStorage* storage = g_clientView.load (std::memory_order_acquire);
    if (!validMagic (storage)) return 0;
    const LONG odd = ::InterlockedIncrement (&storage->requestSequence);
    const std::uint64_t id = static_cast<std::uint64_t> (odd + 1) / 2ull;
    storage->requestId = id;
    storage->requestAtUs = nowMicrosWin ();
    storage->requestScoreSeconds = scoreSeconds;
    storage->requestFlags = BridgeValid | (play ? BridgeSeekPlay : 0u);
    ::MemoryBarrier ();
    ::InterlockedIncrement (&storage->requestSequence);
    return id;
#else
    (void) scoreSeconds;
    (void) play;
    return 0;
#endif
}

} // namespace ms3
} // namespace ap
