// Runs the production output loop against a fake IAudioClient. No real audio
// endpoint is opened, and no samples can reach the user's speakers.
#include "win/ms3_audio_out.h"
#include <windows.h>
#include <audioclient.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>

namespace {
struct DeviceState
{
    std::mutex mutex;
    UINT32 padding = 0, acquired = 0;
    unsigned starts = 0, stops = 0, resets = 0, violations = 0, packets = 0;
    float lastSample = 0.f;
    bool running = false;
    DWORD ownerThread = 0;
    bool wrongThread = false;
    DWORD flags = 0;
    REFERENCE_TIME duration = 0;
    HANDLE eventHandle = nullptr;
    unsigned eventHandleCalls = 0;
    std::vector<float> samples = std::vector<float> (9600);
} device;

class FakeClient final : public IAudioClient, public IAudioRenderClient
{
    std::atomic<ULONG> refs {1};
    void verifyThread ()
    {
        if (device.ownerThread != ::GetCurrentThreadId ()) device.wrongThread = true;
    }
public:
    HRESULT STDMETHODCALLTYPE QueryInterface (REFIID, void**) override { return E_NOINTERFACE; }
    ULONG STDMETHODCALLTYPE AddRef () override { return ++refs; }
    ULONG STDMETHODCALLTYPE Release () override
    {
        verifyThread ();
        const ULONG count = --refs;
        if (!count) delete this;
        return count;
    }
    HRESULT STDMETHODCALLTYPE Initialize (AUDCLNT_SHAREMODE mode, DWORD flags,
        REFERENCE_TIME duration, REFERENCE_TIME, const WAVEFORMATEX*, LPCGUID) override
    {
        verifyThread ();
        std::lock_guard<std::mutex> lock (device.mutex);
        device.flags = flags;
        device.duration = duration;
        return mode == AUDCLNT_SHAREMODE_SHARED ? S_OK : E_INVALIDARG;
    }
    HRESULT STDMETHODCALLTYPE GetBufferSize (UINT32* frames) override { verifyThread (); *frames = 4800; return S_OK; }
    HRESULT STDMETHODCALLTYPE GetStreamLatency (REFERENCE_TIME* latency) override { *latency = 100000; return S_OK; }
    HRESULT STDMETHODCALLTYPE GetCurrentPadding (UINT32* padding) override
    {
        verifyThread ();
        std::lock_guard<std::mutex> lock (device.mutex);
        if (device.running) device.padding -= std::min<UINT32> (device.padding, 480);
        *padding = device.padding;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE IsFormatSupported (AUDCLNT_SHAREMODE, const WAVEFORMATEX*, WAVEFORMATEX**) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE GetMixFormat (WAVEFORMATEX** result) override
    {
        verifyThread ();
        auto* format = static_cast<WAVEFORMATEX*> (::CoTaskMemAlloc (sizeof (WAVEFORMATEX)));
        if (!format) return E_OUTOFMEMORY;
        std::memset (format, 0, sizeof (*format));
        format->wFormatTag = WAVE_FORMAT_IEEE_FLOAT;
        format->nChannels = 2;
        format->nSamplesPerSec = 48000;
        format->wBitsPerSample = 32;
        format->nBlockAlign = 8;
        format->nAvgBytesPerSec = 384000;
        *result = format;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetDevicePeriod (REFERENCE_TIME* period, REFERENCE_TIME* minimum) override
    {
        if (period) *period = 100000;
        if (minimum) *minimum = 100000;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE Start () override
    {
        verifyThread ();
        std::lock_guard<std::mutex> lock (device.mutex);
        if (!device.padding || device.running) ++device.violations;
        device.running = true;
        ++device.starts;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE Stop () override
    {
        verifyThread ();
        std::lock_guard<std::mutex> lock (device.mutex);
        device.running = false;
        ++device.stops;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE Reset () override
    {
        verifyThread ();
        std::lock_guard<std::mutex> lock (device.mutex);
        if (device.running || device.acquired) ++device.violations;
        device.padding = 0;
        ++device.resets;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE SetEventHandle (HANDLE event) override
    {
        verifyThread ();
        std::lock_guard<std::mutex> lock (device.mutex);
        device.eventHandle = event;
        ++device.eventHandleCalls;
        return event ? S_OK : E_INVALIDARG;
    }
    HRESULT STDMETHODCALLTYPE GetService (REFIID id, void** result) override
    {
        verifyThread ();
        if (!::IsEqualIID (id, __uuidof (IAudioRenderClient))) return E_NOINTERFACE;
        *result = static_cast<IAudioRenderClient*> (this);
        AddRef ();
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetBuffer (UINT32 frames, BYTE** result) override
    {
        verifyThread ();
        std::lock_guard<std::mutex> lock (device.mutex);
        if (device.acquired || frames > 4800 - device.padding)
        {
            ++device.violations;
            return AUDCLNT_E_BUFFER_TOO_LARGE;
        }
        device.acquired = frames;
        *result = reinterpret_cast<BYTE*> (device.samples.data ());
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE ReleaseBuffer (UINT32 frames, DWORD flags) override
    {
        verifyThread ();
        std::lock_guard<std::mutex> lock (device.mutex);
        if (frames != device.acquired) ++device.violations;
        device.padding += frames;
        device.acquired = 0;
        device.lastSample = flags & AUDCLNT_BUFFERFLAGS_SILENT ? 0.f : device.samples[0];
        ++device.packets;
        return S_OK;
    }
};

template<class F> bool waitFor (F predicate)
{
    const auto deadline = std::chrono::steady_clock::now () + std::chrono::seconds (2);
    do
    {
        {
            std::lock_guard<std::mutex> lock (device.mutex);
            if (predicate ()) return true;
            if (device.running && device.eventHandle)
                ::SetEvent (device.eventHandle);
        }
        std::this_thread::sleep_for (std::chrono::milliseconds (2));
    } while (std::chrono::steady_clock::now () < deadline);
    return false;
}
} // namespace

namespace ap {
HRESULT ms3CreateTestAudioClient (IAudioClient** result)
{
    device.ownerThread = ::GetCurrentThreadId ();
    *result = new FakeClient ();
    return S_OK;
}
void crashLog (const char*, ...) {}
} // namespace ap

int main ()
{
    int failures = 0;
    auto check = [&] (bool ok, const char* label) {
        std::printf ("  %-72s %s\n", label, ok ? "ok" : "FAIL");
        if (!ok) ++failures;
    };
    ap::WasapiOutput output;
    std::atomic<unsigned> callbacks {0};
    std::atomic<float> value {0.25f};
    std::atomic<bool> bounceDuringRender {false};
    std::string error;
    check (output.start ([&] (float* left, float* right, uint32_t frames) {
        ++callbacks;
        std::fill_n (left, frames, value.load ());
        std::fill_n (right, frames, -value.load ());
        if (bounceDuringRender.exchange (false))
        {
            output.setAudible (false);
            value.store (0.75f);
            output.setAudible (true);
        }
        return true;
    }, error), "production output loop initializes with fake endpoint");
    std::this_thread::sleep_for (std::chrono::milliseconds (30));
    check (callbacks == 0, "paused output performs no render callbacks");
    output.setAudible (true);
    check (waitFor ([&] { return device.starts >= 1 && device.packets >= 3; }),
           "Play primes the queue and continuously renders on the device thread");
    output.setAudible (false);
    check (waitFor ([&] { return !device.running && device.padding == 0 && device.resets >= 2; }),
           "Stop really stops the endpoint and resets queued audio to zero");
    const auto pausedCount = callbacks.load ();
    std::this_thread::sleep_for (std::chrono::milliseconds (30));
    check (callbacks == pausedCount, "stopped stream never renders or replays from start");
    value.store (0.5f);
    output.setAudible (true);
    check (waitFor ([&] { return device.starts >= 2 && device.lastSample == 0.5f; }),
           "resume starts with fresh samples, not pre-stop queued audio");
    unsigned previousResets = 0;
    { std::lock_guard<std::mutex> lock (device.mutex); previousResets = device.resets; }
    output.flush ();
    check (waitFor ([&] { return device.resets > previousResets && device.running; }),
           "explicit seek resets queued audio and primes before restarting");
    { std::lock_guard<std::mutex> lock (device.mutex); previousResets = device.resets; }
    bounceDuringRender.store (true);
    check (waitFor ([&] { return device.resets > previousResets && device.lastSample == 0.75f; }),
           "Stop/Play during a render discards its stale packet and resets queue");
    output.stop ();
    {
        std::lock_guard<std::mutex> lock (device.mutex);
        check (device.violations == 0 && !device.running && device.padding == 0,
               "no buffer overrun, reset-while-running, empty start or packet misuse");
        check ((device.flags & AUDCLNT_STREAMFLAGS_EVENTCALLBACK) != 0 &&
               device.eventHandleCalls == 1 && device.eventHandle != nullptr &&
               device.duration == 1000000,
               "event-driven shared stream binds the device clock and keeps 100 ms capacity");
        check (!device.wrongThread && device.ownerThread != ::GetCurrentThreadId (),
               "device activation, rendering and release stay on one dedicated thread");
    }
    return failures ? 1 : 0;
}
