#include "ms3_audio_out.h"
#include "crashguard.h"
#include "ms3_audio_format.h"
#include "ms3_audio_state.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <audioclient.h>
#include <mmdeviceapi.h>
#include <avrt.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <string>
#include <mutex>
#include <thread>
#include <vector>

namespace ap {

#if defined(MUSESYNC_MS3_AUDIO_OFFLINE_TEST)
// Linked only by the offline device test; production always opens MMDevice.
HRESULT ms3CreateTestAudioClient (IAudioClient** client);
#endif

struct WasapiOutput::Impl
{
    IMMDeviceEnumerator* enumerator = nullptr;
    IMMDevice* device = nullptr;
    IAudioClient* client = nullptr;
    IAudioRenderClient* render = nullptr;
    WAVEFORMATEX* mixFormat = nullptr;
    HANDLE wakeEvent = nullptr;
    HANDLE deviceEvent = nullptr;
    HANDLE stopEvent = nullptr;
    std::thread thread;
    std::atomic<bool> stopping {false};
    UINT32 targetFrames = 960;
    std::atomic<UINT32> reportedTargetFrames {0};
    UINT32 baseTargetFrames = 960;
    UINT32 devicePeriodFrames = 480;
    unsigned lowQueueEvents = 0;
    UINT32 capacityFrames = 0;
    UINT32 padding = 0;
    Ms3AudioState state;
    std::vector<float> scratchL;
    std::vector<float> scratchR;
    std::mutex readyMutex;
    std::condition_variable readyCv;
    bool ready = false;
    bool initialized = false;
    std::string startupError;
    Ms3SampleFormat sampleFormat = Ms3SampleFormat::Unsupported;
};

namespace {

void printHr (const char* what, HRESULT hr)
{
    char buffer[128];
    std::snprintf (buffer, sizeof buffer, "%s (0x%08lx)", what,
                   static_cast<unsigned long> (hr));
    ap::crashLog ("MS3 音频输出：%s", buffer);
}

} // namespace

WasapiOutput::WasapiOutput () : m_impl (new Impl ()) {}

WasapiOutput::~WasapiOutput ()
{
    stop ();
}

bool WasapiOutput::start (AudioRenderFn render, std::string& error)
{
    stop ();
    m_render = std::move (render);
    if (!m_render)
    {
        error = "没有音频回调";
        return false;
    }

    auto& d = *m_impl;
    d.wakeEvent = ::CreateEventW (nullptr, FALSE, FALSE, nullptr);
    d.stopEvent = ::CreateEventW (nullptr, TRUE, FALSE, nullptr);
    if (!d.wakeEvent || !d.stopEvent)
    {
        error = "无法创建音频事件";
        stop ();
        return false;
    }
    d.ready = d.initialized = false;
    d.startupError.clear ();
    d.stopping.store (false);
    m_started.store (true, std::memory_order_release);
    d.state.setAudible (false);
    d.thread = std::thread ([this] {
        auto& impl = *m_impl;
        // Own the complete COM/device lifetime here. Nothing is borrowed from
        // the window's STA and no device proxy crosses apartment boundaries.
        const HRESULT com = ::CoInitializeEx (nullptr, COINIT_APARTMENTTHREADED);
        std::string startupError;
        bool initialized = false;
        if (SUCCEEDED (com)) initialized = initializeDevice (startupError);
        else startupError = "无法初始化音频线程";
        m_running.store (initialized, std::memory_order_release);
        {
            std::lock_guard<std::mutex> lock (impl.readyMutex);
            impl.initialized = initialized;
            impl.startupError = std::move (startupError);
            impl.ready = true;
        }
        impl.readyCv.notify_one ();
        if (initialized) renderLoop ();
        releaseDevice ();
        m_running.store (false, std::memory_order_release);
        if (SUCCEEDED (com)) ::CoUninitialize ();
    });
    {
        std::unique_lock<std::mutex> lock (d.readyMutex);
        d.readyCv.wait (lock, [&] { return d.ready; });
        error = d.startupError;
    }
    if (!d.initialized)
    {
        stop ();
        return false;
    }
    m_error.clear ();
    return true;
}

bool WasapiOutput::start (
    std::function<bool (float*, float*, uint32_t)> render, std::string& error)
{
    if (!render)
    {
        error = "没有音频回调";
        return false;
    }
    return start ([render = std::move (render)] (
        float* left, float* right, uint32_t frames, uint64_t&) {
        return render (left, right, frames);
    }, error);
}

bool WasapiOutput::initializeDevice (std::string& error)
{
    auto& d = *m_impl;
    HRESULT hr = S_OK;

#if defined(MUSESYNC_MS3_AUDIO_OFFLINE_TEST)
    hr = ms3CreateTestAudioClient (&d.client);
#else
    hr = ::CoCreateInstance (__uuidof (MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                             IID_PPV_ARGS (&d.enumerator));
    if (FAILED (hr) || !d.enumerator)
    {
        printHr ("CoCreateInstance(MMDeviceEnumerator)", hr);
        error = "无法访问音频设备";
        return false;
    }

    hr = d.enumerator->GetDefaultAudioEndpoint (eRender, eConsole, &d.device);
    if (FAILED (hr) || !d.device)
    {
        error = "没有可用的默认播放设备";
        return false;
    }

    hr = d.device->Activate (__uuidof (IAudioClient), CLSCTX_ALL, nullptr,
                             reinterpret_cast<void**> (&d.client));
#endif
    if (FAILED (hr) || !d.client)
    {
        error = "无法打开音频客户端";
        return false;
    }

    hr = d.client->GetMixFormat (&d.mixFormat);
    if (FAILED (hr) || !d.mixFormat)
    {
        error = "无法读取音频格式";
        return false;
    }
    m_sampleRate = static_cast<double> (d.mixFormat->nSamplesPerSec);
    d.sampleFormat = ms3SampleFormat (*d.mixFormat);
    if (d.sampleFormat == Ms3SampleFormat::Unsupported)
    {
        error = "音频设备的输出格式暂不支持";
        return false;
    }

    // Event-driven shared mode follows the endpoint clock instead of polling
    // it from a WM_TIMER-like sleep. The stop/wake handles below still break
    // the wait immediately for transport commands.
    d.deviceEvent = ::CreateEventW (nullptr, FALSE, FALSE, nullptr);
    if (!d.deviceEvent)
    {
        error = "无法创建音频设备事件";
        return false;
    }
    hr = d.client->Initialize (AUDCLNT_SHAREMODE_SHARED,
                               AUDCLNT_STREAMFLAGS_EVENTCALLBACK,
                               1000000, 0, d.mixFormat, nullptr);
    if (FAILED (hr))
    {
        printHr ("IAudioClient::Initialize", hr);
        error = "无法初始化音频流";
        return false;
    }

    hr = d.client->GetService (__uuidof (IAudioRenderClient),
                               reinterpret_cast<void**> (&d.render));
    if (FAILED (hr) || !d.render)
    {
        error = "无法获取音频渲染接口";
        return false;
    }
    hr = d.client->SetEventHandle (d.deviceEvent);
    if (FAILED (hr))
    {
        printHr ("IAudioClient::SetEventHandle", hr);
        error = "无法绑定音频设备时钟";
        return false;
    }

    UINT32 bufferFrames = 0;
    if (FAILED (d.client->GetBufferSize (&bufferFrames)) || bufferFrames == 0)
    {
        error = "无法读取音频缓冲区大小";
        return false;
    }
    d.scratchL.assign (bufferFrames, 0.f);
    d.scratchR.assign (bufferFrames, 0.f);
    REFERENCE_TIME devicePeriod = 100000; // 10 ms fallback
    const HRESULT periodResult = d.client->GetDevicePeriod (&devicePeriod, nullptr);
    if (devicePeriod <= 0) devicePeriod = 100000;
    if (FAILED (periodResult)) devicePeriod = 100000;
    d.devicePeriodFrames = std::max<UINT32> (
        1, static_cast<UINT32> (std::lround (m_sampleRate * devicePeriod * 0.0000001)));
    // A device-period-sized queue is fragile under host/UI scheduling spikes.
    // Keep at least four device periods and 60 ms. External USB/DAC endpoints
    // often wake late even in shared mode; the adaptive cap below gives outliers
    // one extra device period without making that latency permanent.
    const double cushionSec = std::max (0.060, devicePeriod * 4.0 * 0.0000001);
    const UINT32 targetFrames = std::max<UINT32> (
        256, static_cast<UINT32> (std::lround (m_sampleRate * cushionSec)));
    d.baseTargetFrames = std::min (bufferFrames, targetFrames);
    // Start with one extra device period when capacity allows. Low-queue
    // events add/remove that small margin; the endpoint itself is never used as
    // the playback cushion.
    d.targetFrames = std::min (
        bufferFrames, d.baseTargetFrames + d.devicePeriodFrames);
    d.reportedTargetFrames.store (d.targetFrames, std::memory_order_release);
    d.capacityFrames = bufferFrames;

    return true;
}

void WasapiOutput::renderLoop ()
{
    auto& impl = *m_impl;
    DWORD taskIndex = 0;
    HANDLE mmcss = ::AvSetMmThreadCharacteristicsW (L"Audio", &taskIndex);
    if (mmcss) ::AvSetMmThreadPriority (mmcss, AVRT_PRIORITY_HIGH);
    bool streamStarted = false;
    uint64_t appliedCommand = impl.state.snapshot ();
    HANDLE waits[3] = {impl.stopEvent, impl.wakeEvent, impl.deviceEvent};
    while (!impl.stopping.load ())
    {
        // A bounded fallback detects a cancelled/dead endpoint even if its event
        // stops signalling. Normal refill cadence is driven by WASAPI itself.
        const DWORD waitTimeout = streamStarted ? 250 : INFINITE;
        const DWORD wait = ::WaitForMultipleObjects (3, waits, FALSE, waitTimeout);
        if (wait == WAIT_OBJECT_0 || wait == WAIT_FAILED) break;
        const uint64_t command = impl.state.snapshot ();
        if (command != appliedCommand)
        {
            // Only the device thread owns Start/Stop/Reset. Versioning also
            // catches a very fast Stop -> Play whose final bool is unchanged.
            if (streamStarted && FAILED (impl.client->Stop ())) break;
            streamStarted = false;
            if (FAILED (impl.client->Reset ())) break;
            impl.padding = 0;
            appliedCommand = command;
            // Do not go back to sleep with the endpoint drained. The command
            // may have arrived between the previous render and this event;
            // continue once so the next packet starts from the new position.
            if (Ms3AudioState::audible (command)) ::SetEvent (impl.wakeEvent);
        }
        if (!Ms3AudioState::audible (command)) continue;
        if (!fillAndQueue ()) break;
        if (!streamStarted)
        {
            if (FAILED (impl.client->GetCurrentPadding (&impl.padding))) break;
            if (impl.padding)
            {
                // The initial packet must be queued BEFORE starting the clock.
                if (FAILED (impl.client->Start ())) break;
                streamStarted = true;
            }
        }
    }
    if (streamStarted) impl.client->Stop ();
    impl.client->Reset ();
    if (mmcss) ::AvRevertMmThreadCharacteristics (mmcss);
}

bool WasapiOutput::fillAndQueue ()
{
    auto& impl = *m_impl;
    const uint64_t command = impl.state.snapshot ();
    if (!Ms3AudioState::audible (command)) return true;

    if (FAILED (impl.client->GetCurrentPadding (&impl.padding))) return false;
    if (impl.padding < impl.baseTargetFrames / 2)
        impl.lowQueueEvents = std::min (impl.lowQueueEvents + 1, 8u);
    else if (impl.lowQueueEvents)
        --impl.lowQueueEvents;
    const UINT32 desiredTarget = impl.lowQueueEvents >= 2
        ? std::min (impl.capacityFrames,
                    impl.baseTargetFrames + impl.devicePeriodFrames)
        : impl.baseTargetFrames;
    impl.targetFrames = desiredTarget;
    impl.reportedTargetFrames.store (impl.targetFrames, std::memory_order_release);
    const UINT32 frames = ms3RefillFrames (
        impl.capacityFrames, impl.targetFrames, impl.padding);
    if (!frames) return true;

    BYTE* data = nullptr;
    if (FAILED (impl.render->GetBuffer (frames, &data)) || !data) return false;
    const uint64_t initialRevision = impl.state.renderRevision ();
    const uint64_t initialCommand = impl.state.snapshot ();
    uint64_t callbackRevision = initialRevision;
    const bool ok = m_render (impl.scratchL.data (), impl.scratchR.data (),
                              frames, callbackRevision);
    if (callbackRevision != initialRevision)
    {
        impl.render->ReleaseBuffer (frames, AUDCLNT_BUFFERFLAGS_SILENT);
        ::SetEvent (impl.wakeEvent);
        return true;
    }
    // A stop/seek arriving during the callback is both reported through the
    // callback revision and visible in the command revision. Use a second
    // snapshot so a command published after the first one can never leak a
    // just-rendered old packet into the endpoint.
    const bool commandStillCurrent =
        impl.state.snapshot () == initialCommand;
    // A stop or seek raced the render. Never release these old samples as
    // audible data. Process the new command before starting again.
    if (!commandStillCurrent ||
        callbackRevision != initialRevision ||
        impl.state.renderRevision () != initialRevision ||
        impl.stopping.load ())
    {
        impl.render->ReleaseBuffer (frames, AUDCLNT_BUFFERFLAGS_SILENT);
        ::SetEvent (impl.wakeEvent);
        return true;
    }

    const UINT32 channels = impl.mixFormat->nChannels;
    if (impl.sampleFormat == Ms3SampleFormat::Float32)
    {
        auto* out = reinterpret_cast<float*> (data);
        if (channels == 2)
        {
            for (UINT32 f = 0; f < frames; ++f)
            {
                out[f * 2 + 0] = impl.scratchL[f];
                out[f * 2 + 1] = impl.scratchR[f];
            }
        }
        else
        {
            for (UINT32 f = 0; f < frames; ++f)
            {
                out[f * channels + 0] = impl.scratchL[f];
                if (channels > 1) out[f * channels + 1] = impl.scratchR[f];
                for (UINT32 c = 2; c < channels; ++c) out[f * channels + c] = 0.f;
            }
        }
    }
    else
    {
        const unsigned bytes = impl.mixFormat->wBitsPerSample / 8;
        const unsigned validBits = impl.mixFormat->wFormatTag == WAVE_FORMAT_EXTENSIBLE
            ? reinterpret_cast<const WAVEFORMATEXTENSIBLE*> (impl.mixFormat)->Samples.wValidBitsPerSample
            : impl.mixFormat->wBitsPerSample;
        for (UINT32 f = 0; f < frames; ++f)
        {
            for (UINT32 c = 0; c < channels; ++c)
            {
                const float value = c == 0 ? impl.scratchL[f] : c == 1 ? impl.scratchR[f] : 0.f;
                writeMs3Pcm (data + (f * channels + c) * bytes, bytes, validBits, value);
            }
        }
    }

    if (FAILED (impl.render->ReleaseBuffer (frames, 0))) return false;
    if (impl.state.snapshot () != initialCommand)
    {
        ::SetEvent (impl.wakeEvent);
        return true;
    }
    return ok;
}

void WasapiOutput::setAudible (bool audible)
{
    auto& d = *m_impl;
    if (!d.state.setAudible (audible)) return;
    if (d.wakeEvent) ::SetEvent (d.wakeEvent);
}

uint32_t WasapiOutput::targetFrames () const
{
    return m_impl
        ? m_impl->reportedTargetFrames.load (std::memory_order_acquire)
        : 0;
}

void WasapiOutput::flush ()
{
    auto& d = *m_impl;
    d.state.flush ();
    if (d.wakeEvent) ::SetEvent (d.wakeEvent);
}

void WasapiOutput::seeked ()
{
    auto& d = *m_impl;
    d.state.seeked ();
    if (d.wakeEvent) ::SetEvent (d.wakeEvent);
}

void WasapiOutput::stop ()
{
    auto& d = *m_impl;
    if (!d.stopping.exchange (true))
    {
        // Signal every owned event before waiting so a failed start cannot
        // block shutdown. The render thread also uses a bounded engine period.
        if (d.stopEvent) ::SetEvent (d.stopEvent);
        if (d.wakeEvent) ::SetEvent (d.wakeEvent);
        if (d.thread.joinable ()) d.thread.join ();
    }
    if (d.stopEvent) { ::CloseHandle (d.stopEvent); d.stopEvent = nullptr; }
    // wakeEvent is also closed by releaseDevice() at the end of renderLoop.
    if (d.wakeEvent) { ::CloseHandle (d.wakeEvent); d.wakeEvent = nullptr; }
    m_running.store (false, std::memory_order_release);
    m_started.store (false, std::memory_order_release);
}

void WasapiOutput::releaseDevice ()
{
    auto& d = *m_impl;
    if (d.render) { d.render->Release (); d.render = nullptr; }
    if (d.deviceEvent) { ::CloseHandle (d.deviceEvent); d.deviceEvent = nullptr; }
    if (d.mixFormat) { ::CoTaskMemFree (d.mixFormat); d.mixFormat = nullptr; }
    if (d.client) { d.client->Release (); d.client = nullptr; }
    if (d.device) { d.device->Release (); d.device = nullptr; }
    if (d.enumerator) { d.enumerator->Release (); d.enumerator = nullptr; }
    d.scratchL.clear ();
    d.scratchR.clear ();
}

} // namespace ap
