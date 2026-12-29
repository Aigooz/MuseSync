#include "ms3_playhead.h"
#include "ms3_play_button.h"

// UI Automation is available on every supported Windows version. The interfaces
// are declared through <uiautomationclient.h>; we bind to the COM objects with
// raw COM calls (no import library beyond oleaut32/ole32) so the player keeps
// linking with the same libraries as the plugin.
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <objbase.h>
#include <uiautomation.h>
#include <oleacc.h>

#include <cwchar>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <string>
#include <vector>

namespace ap {
namespace {

// The status label changes at roughly the host UI refresh rate, but transport
// button edges matter independently of whether bar:beat:tick has advanced.
// Poll at 100 Hz so a real Stop reaches the backend before another device
// packet is queued. The cross-thread mailbox below keeps the UI-side call
// lock-free and cheap.
constexpr uint64_t kRefreshIntervalMs = 10;
constexpr uint64_t kResolveRetryMs = 1500;
constexpr uint64_t kMailboxLeaseMs = 1500;
constexpr uint64_t kElementVerifyMs = 3000;
uint64_t nowMs ()
{
    return ::GetTickCount64 ();
}

} // namespace

/// Parse "  1:01:000" into bar/beat/tick. MuseScore pads the bar field with
/// spaces, so leading/trailing whitespace is expected.
bool parseMs3Readout (const std::wstring& text, PlayheadSample& out)
{
    size_t i = 0;
    auto skipSpace = [&] { while (i < text.size () && iswspace (text[i])) ++i; };
    auto readInt = [&] (int& value) -> bool {
        skipSpace ();
        if (i >= text.size () || !iswdigit (text[i])) return false;
        long long v = 0;
        int digits = 0;
        while (i < text.size () && iswdigit (text[i]) && digits < 9)
        {
            v = v * 10 + (text[i] - L'0');
            ++i;
            ++digits;
        }
        value = static_cast<int> (v);
        return true;
    };

    int bar = 0, beat = 0, tick = 0;
    if (!readInt (bar)) return false;
    skipSpace ();
    if (i >= text.size () || text[i] != L':') return false;
    ++i;
    if (!readInt (beat)) return false;
    skipSpace ();
    if (i >= text.size () || text[i] != L':') return false;
    ++i;
    if (!readInt (tick)) return false;

    // Reject trailing garbage that would suggest this is some other label.
    skipSpace ();
    if (i != text.size ()) return false;

    if (bar < 0 || beat < 0 || tick < 0) return false;
    if (beat > 64 || tick > 100000) return false;
    out.bar = bar;
    out.beat = beat;
    out.tick = tick;
    out.valid = true;
    return true;
}

struct Ms3Playhead::Impl
{
    IUIAutomation* automation = nullptr;
    IUIAutomationElement* root = nullptr;
    IUIAutomationElement* readout = nullptr;
    IUIAutomationTogglePattern* transport = nullptr;
    IUIAutomationLegacyIAccessiblePattern* legacyTransport = nullptr;
    DWORD processId = 0;
    HWND window = nullptr;
    bool comOwned = false;
};

Ms3Playhead::Ms3Playhead ()
    : m_impl (new Impl ())
{
}

Ms3Playhead::~Ms3Playhead ()
{
    release ();
    delete m_impl;
}

void Ms3Playhead::release ()
{
    if (!m_impl) return;
    if (m_impl->transport) { m_impl->transport->Release (); m_impl->transport = nullptr; }
    if (m_impl->legacyTransport) { m_impl->legacyTransport->Release (); m_impl->legacyTransport = nullptr; }
    if (m_impl->readout) { m_impl->readout->Release (); m_impl->readout = nullptr; }
    if (m_impl->root) { m_impl->root->Release (); m_impl->root = nullptr; }
    if (m_impl->automation) { m_impl->automation->Release (); m_impl->automation = nullptr; }
    if (m_impl->comOwned) { ::CoUninitialize (); m_impl->comOwned = false; }
    m_impl->processId = 0;
    m_impl->window = nullptr;
    m_resolved = false;
    m_available = false;
}

namespace {

/// Find a running MuseScore 3 window. Both MuseScore 3 and 4 are named
/// "MuseScore*"; only the 3.x executable is relevant here.
struct WindowSearch
{
    DWORD processId = 0;
    HWND window = nullptr;
    std::wstring title;
};

BOOL CALLBACK enumWindowsProc (HWND hwnd, LPARAM param)
{
    auto* search = reinterpret_cast<WindowSearch*> (param);
    if (!::IsWindowVisible (hwnd)) return TRUE;

    DWORD pid = 0;
    ::GetWindowThreadProcessId (hwnd, &pid);

    wchar_t className[256] {};
    ::GetClassNameW (hwnd, className, 256);
    if (std::wcscmp (className, L"Qt5QWindowIcon") != 0) return TRUE;

    wchar_t title[512] {};
    ::GetWindowTextW (hwnd, title, 512);
    if (!title[0]) return TRUE;

    // Confirm the process image so a Qt app with a similar class is ignored.
    HANDLE process = ::OpenProcess (PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (process)
    {
        wchar_t path[MAX_PATH] {};
        DWORD size = MAX_PATH;
        if (::QueryFullProcessImageNameW (process, 0, path, &size))
        {
            std::wstring lower (path);
            for (auto& c : lower) c = static_cast<wchar_t> (towlower (c));
            if (lower.find (L"musescore3.exe") != std::wstring::npos)
            {
                search->processId = pid;
                search->window = hwnd;
                search->title = title;
                ::CloseHandle (process);
                return FALSE;   // found it
            }
        }
        ::CloseHandle (process);
    }
    return TRUE;
}

} // namespace

bool Ms3Playhead::resolve ()
{
    if (!m_impl) return false;
    release ();

    WindowSearch search;
    ::EnumWindows (enumWindowsProc, reinterpret_cast<LPARAM> (&search));
    if (!search.window)
    {
        m_lastError = L"未找到 MuseScore 3 窗口";
        return false;
    }

    // UIA wants COM on the calling thread. The UI thread already initialised it
    // (apartment threaded); a second call with the same mode is a no-op.
    HRESULT hr = ::CoInitializeEx (nullptr, COINIT_APARTMENTTHREADED);
    const bool uninit = SUCCEEDED (hr);
    if (FAILED (hr) && hr != RPC_E_CHANGED_MODE)
    {
        m_lastError = L"无法初始化 UI Automation";
        return false;
    }

    IUIAutomation* automation = nullptr;
    hr = ::CoCreateInstance (CLSID_CUIAutomation8, nullptr, CLSCTX_INPROC_SERVER,
                             IID_PPV_ARGS (&automation));
    if (FAILED (hr))
        hr = ::CoCreateInstance (CLSID_CUIAutomation, nullptr, CLSCTX_INPROC_SERVER,
                                 IID_PPV_ARGS (&automation));
    if (FAILED (hr) || !automation)
    {
        m_lastError = L"无法创建 UI Automation 对象";
        if (uninit) ::CoUninitialize ();
        return false;
    }
    IUIAutomation2* bounded = nullptr;
    if (SUCCEEDED (automation->QueryInterface (IID_PPV_ARGS (&bounded))) && bounded)
    {
        bounded->put_ConnectionTimeout (250);
        bounded->put_TransactionTimeout (250);
        bounded->Release ();
    }

    IUIAutomationElement* root = nullptr;
    hr = automation->ElementFromHandle (search.window, &root);
    if (FAILED (hr) || !root)
    {
        automation->Release ();
        m_lastError = L"无法读取 MuseScore 窗口元素";
        if (uninit) ::CoUninitialize ();
        return false;
    }

    // The readout is a Text element whose name matches "N:N:N". Find it once
    // while resolving; subsequent timer ticks only read its cached automation
    // element, so the large subtree is not walked at 20 Hz.
    IUIAutomationCondition* condition = nullptr;
    VARIANT controlType;
    ::VariantInit (&controlType);
    controlType.vt = VT_I4;
    controlType.lVal = UIA_TextControlTypeId;
    automation->CreatePropertyCondition (UIA_ControlTypePropertyId, controlType, &condition);
    ::VariantClear (&controlType);

    IUIAutomationElement* readout = nullptr;
    if (condition)
    {
        IUIAutomationElementArray* matches = nullptr;
        if (SUCCEEDED (root->FindAll (TreeScope_Descendants, condition, &matches)) && matches)
        {
            int count = 0;
            matches->get_Length (&count);
            for (int i = 0; i < count && !readout; ++i)
            {
                IUIAutomationElement* candidate = nullptr;
                if (FAILED (matches->GetElement (i, &candidate)) || !candidate) continue;
                BSTR name = nullptr;
                PlayheadSample probe;
                if (SUCCEEDED (candidate->get_CurrentName (&name)) && name)
                {
                    if (parseMs3Readout (name, probe)) readout = candidate;
                    ::SysFreeString (name);
                }
                if (!readout) candidate->Release ();
            }
            matches->Release ();
        }
        condition->Release ();
    }

    if (!readout)
    {
        root->Release ();
        automation->Release ();
        if (uninit) ::CoUninitialize ();
        m_lastError = L"未找到 MuseScore 位置读数";
        return false;
    }

    // Qt can expose a checkable QToolButton as a CheckBox, not a Button.
    // The previous Button-only search silently missed the actual transport.
    IUIAutomationTogglePattern* transport = nullptr;
    IUIAutomationLegacyIAccessiblePattern* legacyTransport = nullptr;
    IUIAutomationCondition* buttons = nullptr;
    VARIANT buttonType;
    ::VariantInit (&buttonType);
    buttonType.vt = VT_I4;
    buttonType.lVal = UIA_ButtonControlTypeId;
    IUIAutomationCondition* buttonCondition = nullptr;
    IUIAutomationCondition* checkCondition = nullptr;
    automation->CreatePropertyCondition (UIA_ControlTypePropertyId, buttonType, &buttonCondition);
    buttonType.lVal = UIA_CheckBoxControlTypeId;
    automation->CreatePropertyCondition (UIA_ControlTypePropertyId, buttonType, &checkCondition);
    if (buttonCondition && checkCondition)
        automation->CreateOrCondition (buttonCondition, checkCondition, &buttons);
    if (buttonCondition) buttonCondition->Release ();
    if (checkCondition) checkCondition->Release ();
    ::VariantClear (&buttonType);
    if (buttons)
    {
        IUIAutomationElementArray* candidates = nullptr;
        if (SUCCEEDED (root->FindAll (TreeScope_Descendants, buttons, &candidates)) && candidates)
        {
            int count = 0;
            candidates->get_Length (&count);
            for (int i = 0; i < count; ++i)
            {
                IUIAutomationElement* candidate = nullptr;
                if (FAILED (candidates->GetElement (i, &candidate)) || !candidate) continue;
                BSTR name = nullptr, help = nullptr;
                candidate->get_CurrentName (&name);
                candidate->get_CurrentHelpText (&help);
                if (name && isMs3PlayButton (name, help ? help : L""))
                {
                    IUIAutomationTogglePattern* match = nullptr;
                    IUIAutomationLegacyIAccessiblePattern* legacy = nullptr;
                    candidate->GetCurrentPatternAs (UIA_TogglePatternId,
                        __uuidof (IUIAutomationTogglePattern), reinterpret_cast<void**> (&match));
                    if (!match)
                        candidate->GetCurrentPatternAs (UIA_LegacyIAccessiblePatternId,
                            __uuidof (IUIAutomationLegacyIAccessiblePattern),
                            reinterpret_cast<void**> (&legacy));
                    if (match || legacy)
                    {
                        // Ambiguity is safer than following the wrong control.
                        const bool ambiguous = transport || legacyTransport;
                        if (ambiguous)
                        {
                            if (match) match->Release ();
                            if (legacy) legacy->Release ();
                            if (transport) transport->Release ();
                            if (legacyTransport) legacyTransport->Release ();
                            transport = nullptr;
                            legacyTransport = nullptr;
                        }
                        else { transport = match; legacyTransport = legacy; }
                        ::SysFreeString (name);
                        if (help) ::SysFreeString (help);
                        candidate->Release ();
                        if (ambiguous) break;
                        continue;
                    }
                }
                if (name) ::SysFreeString (name);
                if (help) ::SysFreeString (help);
                candidate->Release ();
            }
            candidates->Release ();
        }
        buttons->Release ();
    }
    m_impl->automation = automation;
    m_impl->root = root;
    m_impl->readout = readout;
    m_impl->transport = transport;
    m_impl->legacyTransport = legacyTransport;
    // Keep the apartment initialized while the cached COM interfaces exist.
    m_impl->comOwned = uninit;
    m_impl->processId = search.processId;
    m_impl->window = search.window;
    m_hostDescription = search.title;
    m_resolved = true;
    m_available = true;
    m_lastError.clear ();
    return true;
}

bool Ms3Playhead::read (PlayheadSample& out)
{
    if (!m_impl || !m_impl->readout)
    {
        out.valid = false;
        return false;
    }

    HRESULT hr = ::CoInitializeEx (nullptr, COINIT_APARTMENTTHREADED);
    const bool uninit = SUCCEEDED (hr);
    if (FAILED (hr) && hr != RPC_E_CHANGED_MODE)
    {
        out.valid = false;
        return false;
    }

    BSTR name = nullptr;
    PlayheadSample parsed;
    const bool ok = SUCCEEDED (m_impl->readout->get_CurrentName (&name)) && name &&
                    parseMs3Readout (name, parsed);
    if (name) ::SysFreeString (name);
    if (ok && m_impl->transport)
    {
        ToggleState state = ToggleState_Indeterminate;
        if (SUCCEEDED (m_impl->transport->get_CurrentToggleState (&state)) &&
            (state == ToggleState_On || state == ToggleState_Off))
        {
            parsed.transportValid = true;
            parsed.playing = state == ToggleState_On;
        }
    }
    if (ok && !parsed.transportValid && m_impl->legacyTransport)
    {
        DWORD state = 0;
        if (SUCCEEDED (m_impl->legacyTransport->get_CurrentState (&state)) &&
            !(state & (STATE_SYSTEM_UNAVAILABLE | STATE_SYSTEM_MIXED)))
        {
            parsed.transportValid = true;
            parsed.playing = (state & STATE_SYSTEM_CHECKED) != 0;
        }
    }

    if (uninit) ::CoUninitialize ();

    if (!ok)
    {
        out.valid = false;
        return false;
    }
    out = parsed;
    return true;
}

void Ms3Playhead::invalidate ()
{
    m_lastReadMs = 0;
    m_lastElementCheckMs = 0;
    m_positionChangedMs = 0;
    m_havePosition = false;
    m_last = PlayheadSample {};
}

PlayheadSample Ms3Playhead::sample ()
{
    const uint64_t now = nowMs ();

    if (!m_resolved)
    {
        if (m_lastReadMs && now - m_lastReadMs < kResolveRetryMs) return PlayheadSample {};
        m_lastReadMs = now;
        if (!resolve ()) return PlayheadSample {};
    }

    if (now - m_lastReadMs < kRefreshIntervalMs && m_last.valid)
    {
        m_last.ageSec = static_cast<double> (now - m_lastReadMs) * 0.001;
        return m_last;
    }
    m_lastReadMs = now;

    // A new score can destroy and rebuild the status label. Verify the cached
    // element occasionally instead of walking the full accessibility tree on
    // every sample or waiting for a failed read to tear down the connection.
    if (m_impl->readout &&
        (now - m_lastElementCheckMs >= kElementVerifyMs))
    {
        m_lastElementCheckMs = now;
        RECT box {};
        if (FAILED (m_impl->readout->get_CurrentBoundingRectangle (&box)) || ::IsRectEmpty (&box))
        {
            release ();
            return PlayheadSample {};
        }
    }

    PlayheadSample fresh;
    if (!read (fresh))
    {
        // The window may have closed or a new document was opened; re-resolve.
        release ();
        m_positionChangedMs = 0;
        m_havePosition = false;
        m_last = PlayheadSample {};
        return m_last;
    }
    const bool positionChanged = !m_havePosition ||
        fresh.bar != m_lastBar || fresh.beat != m_lastBeat ||
        fresh.tick != m_lastTick;
    if (positionChanged)
    {
        m_positionChangedMs = now;
        m_lastBar = fresh.bar;
        m_lastBeat = fresh.beat;
        m_lastTick = fresh.tick;
        m_havePosition = true;
    }
    m_last = fresh;
    const uint64_t positionStamp = m_positionChangedMs ? m_positionChangedMs : now;
    m_last.ageSec = now >= positionStamp
        ? static_cast<double> (now - positionStamp) * 0.001 : 0.0;
    return m_last;
}

struct Ms3AsyncPlayhead::Impl
{
    Source source;
    mutable std::mutex mutex;
    std::condition_variable wake;
    std::thread thread;
    bool stopping = false;
    uint64_t generation = 0;
    uint64_t stampMs = 0;
    uint64_t positionStampMs = 0;
    bool havePosition = false;
    bool everSawTransport = false;
    bool explicitStop = false;
    uint64_t lastValidMs = 0;
    uint64_t explicitStopMs = 0;
    int lastBar = 0;
    int lastBeat = 0;
    int lastTick = 0;
    PlayheadSample latest;
    std::wstring title;

    PlayheadSample ingest (const PlayheadSample& reading, uint64_t sampledAt)
    {
        if (!reading.valid)
        {
            // A single failed UIA transaction is not a host disconnect. Keep
            // the last reading until either a valid Stop arrives or the
            // separate worker-offline predicate below expires. Advancing the
            // mailbox age on a failed read would turn two missed transactions
            // on a busy host into an audible transport reset.
            return latest;
        }
        lastValidMs = sampledAt;
        if (reading.transportValid)
        {
            everSawTransport = true;
            explicitStop = !reading.playing;
            if (explicitStop) explicitStopMs = sampledAt;
        }
        const bool changed = !havePosition ||
            reading.bar != lastBar || reading.beat != lastBeat ||
            reading.tick != lastTick;
        if (changed)
        {
            positionStampMs = sampledAt;
            lastBar = reading.bar;
            lastBeat = reading.beat;
            lastTick = reading.tick;
            havePosition = true;
        }
        latest = reading;
        stampMs = sampledAt;
        const uint64_t positionStamp = positionStampMs ? positionStampMs : sampledAt;
        latest.ageSec = sampledAt >= positionStamp
            ? static_cast<double> (sampledAt - positionStamp) * 0.001 : 0.0;
        return latest;
    }

    PlayheadSample snapshot (uint64_t now) const
    {
        if (!stampMs || now < stampMs || now - stampMs > kMailboxLeaseMs)
            return PlayheadSample {};
        PlayheadSample result = latest;
        if (result.valid)
        {
            const uint64_t positionStamp = positionStampMs ? positionStampMs : stampMs;
            result.ageSec = now >= positionStamp
                ? static_cast<double> (now - positionStamp) * 0.001 : 0.0;
        }
        return result;
    }

    PlayheadSample result (uint64_t now) const
    {
        const PlayheadSample fresh = snapshot (now);
        if (fresh.valid) return fresh;
        if (!latest.valid || !latest.playing || !stalePlayingSnapshot (now))
            return PlayheadSample {};
        PlayheadSample cached = latest;
        cached.ageSec = positionStampMs && now >= positionStampMs
            ? static_cast<double> (now - positionStampMs) * 0.001 : 0.0;
        return cached;
    }

    bool stalePlayingSnapshot (uint64_t now) const
    {
        if (!stampMs || now < stampMs) return false;
        // A real Stop edge is authoritative even when the status bar keeps its
        // last payload. A short UIA outage while the host is laying out a large
        // score must not mute the accompaniment. The lease is bounded, so a
        // permanently lost host still fails closed rather than renewing Play.
        if (everSawTransport && explicitStop) return false;
        return now - stampMs <= kMailboxLeaseMs;
    }

    void run ()
    {
        const HRESULT com = ::CoInitializeEx (nullptr, COINIT_MULTITHREADED);
        {
            // All creation, calls and releases of UIA proxies stay here.
            Ms3Playhead reader;
            uint64_t seenGeneration = 0;
            for (;;)
            {
                const auto start = std::chrono::steady_clock::now ();
                const uint64_t sampledAt = nowMs ();
                uint64_t requested = 0;
                {
                    std::lock_guard<std::mutex> lock (mutex);
                    if (stopping) break;
                    requested = generation;
                }
                if (seenGeneration != requested) reader.invalidate ();
                seenGeneration = requested;
                const PlayheadSample fresh = source ? source () : reader.sample ();
                const std::wstring description = source ? L"" : reader.hostDescription ();
                std::unique_lock<std::mutex> lock (mutex);
                if (stopping) break;
                if (generation == requested)
                {
                    ingest (fresh, sampledAt);
                    title = description;
                }
                wake.wait_until (lock, start + std::chrono::milliseconds (
                                            kRefreshIntervalMs), [&] {
                    return stopping || generation != requested;
                });
            }
        }
        if (SUCCEEDED (com)) ::CoUninitialize ();
    }
};

Ms3AsyncPlayhead::Ms3AsyncPlayhead (Source source) : m_impl (new Impl ())
{
    m_impl->source = std::move (source);
}

Ms3AsyncPlayhead::~Ms3AsyncPlayhead ()
{
    {
        std::lock_guard<std::mutex> lock (m_impl->mutex);
        m_impl->stopping = true;
    }
    m_impl->wake.notify_one ();
    if (m_impl->thread.joinable ()) m_impl->thread.join ();
}

PlayheadSample Ms3AsyncPlayhead::sample ()
{
    std::lock_guard<std::mutex> lock (m_impl->mutex);
    if (!m_impl->thread.joinable ())
        m_impl->thread = std::thread ([this] { m_impl->run (); });
    const uint64_t now = nowMs ();
    return m_impl->result (now);
}

bool Ms3AsyncPlayhead::available () const
{
    std::lock_guard<std::mutex> lock (m_impl->mutex);
    return m_impl->latest.valid && m_impl->stampMs && nowMs () - m_impl->stampMs <= 250;
}

std::wstring Ms3AsyncPlayhead::hostDescription () const
{
    std::lock_guard<std::mutex> lock (m_impl->mutex);
    return m_impl->title;
}

void Ms3AsyncPlayhead::invalidate ()
{
    {
        std::lock_guard<std::mutex> lock (m_impl->mutex);
        ++m_impl->generation;
        m_impl->latest = PlayheadSample {};
        m_impl->stampMs = 0;
        m_impl->positionStampMs = 0;
        m_impl->havePosition = false;
    }
    m_impl->wake.notify_one ();
}

PlayheadSample Ms3AsyncPlayhead::ingestForTest (const PlayheadSample& reading,
                                                uint64_t sampledAtMs)
{
    std::lock_guard<std::mutex> lock (m_impl->mutex);
    return m_impl->ingest (reading, sampledAtMs);
}

PlayheadSample Ms3AsyncPlayhead::sampleForTest (uint64_t nowMs)
{
    std::lock_guard<std::mutex> lock (m_impl->mutex);
    return m_impl->result (nowMs);
}

bool Ms3AsyncPlayhead::sawExplicitStopForTest (uint64_t nowMs) const
{
    std::lock_guard<std::mutex> lock (m_impl->mutex);
    return m_impl->everSawTransport && m_impl->explicitStop &&
        m_impl->lastValidMs && nowMs >= m_impl->lastValidMs &&
        nowMs - m_impl->lastValidMs <= 1500;
}

} // namespace ap
