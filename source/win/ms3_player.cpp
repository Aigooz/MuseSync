//==============================================================================
// ms3_player.cpp — MuseSync 伴随播放器（MuseScore 3 版）
//
// MuseScore 3 不能加载 VST3，插件 API 也不提供音频与播放位置，所以伴奏由一个
// 独立进程播放，与 MuseScore 3 通过桥接文件配合：
//
//   桥接插件（在 MuseScore 里） → MuseSyncMS3.ini   ：谱面速度 / 拍号 / 小节
//   本进程                     ← UI Automation     ：宿主状态栏的 bar:beat:tick
//   本进程                     → MuseSyncMS3Commands.ini ：跳转请求
//
// 播放器复用插件里那套已经过回归测试的 Windows 界面（gui_win.cpp 的 WinView）
// 和音频引擎（player.cpp + audiofile_win.cpp），所以只有「窗口宿主」和
// 「WASAPI 输出」是新写的。
//==============================================================================
#include "ms3_audio_out.h"
#include "ms3_backend.h"
#include "ms3_selfcheck.h"

#include "gui.h"
#include "crashguard.h"
#include "hostcompat.h"
#include "ms3_player_resource.h"
#include "ui_layout.h"
#include "video_view.h"

#include <windows.h>
#include <commctrl.h>
#include <objbase.h>
#include <shellapi.h>
#include <shlobj.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <memory>
#include <string>

#ifndef WM_DPICHANGED
#define WM_DPICHANGED 0x02E0
#endif

namespace {

const wchar_t* kPlayerClass = L"MuseSyncMs3Player";
constexpr wchar_t kSettingsFile[] = L"MuseSync-MuseScore3.ini";
constexpr wchar_t kLastFileValue[] = L"LastFile";
constexpr wchar_t kWindowXValue[] = L"WindowX";
constexpr wchar_t kWindowYValue[] = L"WindowY";
constexpr wchar_t kWindowWidthValue[] = L"WindowWidth";
constexpr wchar_t kWindowHeightValue[] = L"WindowHeight";

struct PlayerSettings
{
    std::wstring lastFile;
    int x = CW_USEDEFAULT;
    int y = CW_USEDEFAULT;
    int width = 0;
    int height = 0;
};

std::wstring settingsFilePath ()
{
    PWSTR localAppData = nullptr;
    if (FAILED (::SHGetKnownFolderPath (FOLDERID_LocalAppData, 0, nullptr, &localAppData)) ||
        !localAppData)
        return {};
    std::wstring path (localAppData);
    ::CoTaskMemFree (localAppData);
    path += L"\\MuseSync\\";
    ::CreateDirectoryW (path.c_str (), nullptr);
    path += kSettingsFile;
    return path;
}

PlayerSettings loadPlayerSettings ()
{
    PlayerSettings settings;
    const std::wstring ini = settingsFilePath ();
    if (ini.empty ()) return settings;

    auto readInt = [&ini] (const wchar_t* key, int fallback) {
        return static_cast<int> (::GetPrivateProfileIntW (L"Window", key, fallback, ini.c_str ()));
    };
    settings.x = readInt (kWindowXValue, CW_USEDEFAULT);
    settings.y = readInt (kWindowYValue, CW_USEDEFAULT);
    settings.width = std::max (0, readInt (kWindowWidthValue, 0));
    settings.height = std::max (0, readInt (kWindowHeightValue, 0));

    wchar_t path[32768] {};
    const DWORD length = ::GetPrivateProfileStringW (L"Files", kLastFileValue, L"",
                                                     path, 32768, ini.c_str ());
    if (length && length < 32768) settings.lastFile.assign (path, length);
    return settings;
}

void saveWindowSettings (HWND hwnd)
{
    if (!hwnd || !::IsWindow (hwnd)) return;
    const std::wstring ini = settingsFilePath ();
    if (ini.empty ()) return;

    WINDOWPLACEMENT placement {sizeof placement};
    if (!::GetWindowPlacement (hwnd, &placement)) return;
    const RECT& normal = placement.rcNormalPosition;
    auto writeInt = [&ini] (const wchar_t* key, int value) {
        const std::wstring text = std::to_wstring (value);
        ::WritePrivateProfileStringW (L"Window", key, text.c_str (), ini.c_str ());
    };
    writeInt (kWindowXValue, normal.left);
    writeInt (kWindowYValue, normal.top);
    writeInt (kWindowWidthValue, std::max (1L, normal.right - normal.left));
    writeInt (kWindowHeightValue, std::max (1L, normal.bottom - normal.top));
}

void saveLastFile (const std::wstring& path)
{
    if (path.empty ()) return;
    const std::wstring ini = settingsFilePath ();
    if (ini.empty ()) return;
    ::WritePrivateProfileStringW (L"Files", kLastFileValue, path.c_str (), ini.c_str ());
}

bool restoreWindowPlacement (HWND hwnd, const PlayerSettings& settings)
{
    if (!hwnd || settings.width <= 0 || settings.height <= 0) return false;
    RECT rect {settings.x, settings.y,
               settings.x + settings.width, settings.y + settings.height};
    HMONITOR monitor = ::MonitorFromRect (&rect, MONITOR_DEFAULTTONULL);
    if (!monitor) monitor = ::MonitorFromPoint (
        POINT {settings.x + settings.width / 2, settings.y + settings.height / 2},
        MONITOR_DEFAULTTONULL);
    if (!monitor) return false;

    MONITORINFO info {sizeof info};
    if (!::GetMonitorInfoW (monitor, &info)) return false;
    const int width = std::clamp<int> (settings.width, 1,
        info.rcWork.right - info.rcWork.left);
    const int height = std::clamp<int> (settings.height, 1,
        info.rcWork.bottom - info.rcWork.top);
    const int x = std::clamp<int> (settings.x, info.rcWork.left, info.rcWork.right - width);
    const int y = std::clamp<int> (settings.y, info.rcWork.top, info.rcWork.bottom - height);
    return ::SetWindowPos (hwnd, nullptr, x, y, width, height,
                           SWP_NOZORDER | SWP_NOACTIVATE) != FALSE;
}

double uiScaleForPlayer (HWND hwnd)
{
    double scale = 1.0;
    if (HMODULE user32 = ::LoadLibraryW (L"user32.dll"))
    {
        using GetDpiForWindowFn = UINT (WINAPI*) (HWND);
        using GetDpiForSystemFn = UINT (WINAPI*) ();
        if (hwnd)
        {
            auto getDpi = reinterpret_cast<GetDpiForWindowFn> (
                reinterpret_cast<void*> (::GetProcAddress (user32, "GetDpiForWindow")));
            if (getDpi)
            {
                const UINT dpi = getDpi (hwnd);
                if (dpi >= 96) scale = static_cast<double> (dpi) / 96.0;
            }
        }
        if (scale == 1.0)
        {
            auto getDpi = reinterpret_cast<GetDpiForSystemFn> (
                reinterpret_cast<void*> (::GetProcAddress (user32, "GetDpiForSystem")));
            if (getDpi)
            {
                const UINT dpi = getDpi ();
                if (dpi >= 96) scale = static_cast<double> (dpi) / 96.0;
            }
        }
        ::FreeLibrary (user32);
    }
    if (scale == 1.0)
    {
        if (HDC dc = ::GetDC (nullptr))
        {
            const int dpi = ::GetDeviceCaps (dc, LOGPIXELSX);
            ::ReleaseDC (nullptr, dc);
            if (dpi >= 96) scale = static_cast<double> (dpi) / 96.0;
        }
    }

    // Match the shared WinView scaling: clamp and quantize so layout and
    // non-client frame calculations use the same physical size.
    scale = std::clamp (scale, 1.0, 3.0);
    return std::max (1.0, std::round (scale * 4.0) / 4.0);
}

/// Opt this process into native per-monitor rendering before the first window
/// exists. Without this, Windows treats the EXE as DPI-unaware and bitmap-
/// stretches the complete editor on scaled displays, which makes every glyph
/// look soft even though the view already creates ClearType fonts in its own
/// coordinate system. The VST3 build inherits MuseScore 4's awareness instead.
void enablePerMonitorDpi ()
{
    if (HMODULE user32 = ::GetModuleHandleW (L"user32.dll"))
    {
        using SetDpiAwarenessContextFn = BOOL (WINAPI*) (DPI_AWARENESS_CONTEXT);
        auto setContext = reinterpret_cast<SetDpiAwarenessContextFn> (
            reinterpret_cast<void*> (::GetProcAddress (user32, "SetProcessDpiAwarenessContext")));
        if (setContext)
        {
            const auto perMonitorV2 = reinterpret_cast<DPI_AWARENESS_CONTEXT> (-4);
            if (setContext (perMonitorV2)) return;
            const auto perMonitor = reinterpret_cast<DPI_AWARENESS_CONTEXT> (-3);
            if (setContext (perMonitor)) return;
        }
    }

    if (HMODULE shcore = ::LoadLibraryW (L"shcore.dll"))
    {
        using SetDpiAwarenessFn = HRESULT (WINAPI*) (int);
        auto setAwareness = reinterpret_cast<SetDpiAwarenessFn> (
            reinterpret_cast<void*> (::GetProcAddress (shcore, "SetProcessDpiAwareness")));
        // PROCESS_PER_MONITOR_DPI_AWARE = 2; PROCESS_DPI_AWARE = 1.
        if (setAwareness && SUCCEEDED (setAwareness (2)))
        {
            ::FreeLibrary (shcore);
            return;
        }
        if (setAwareness && SUCCEEDED (setAwareness (1)))
        {
            ::FreeLibrary (shcore);
            return;
        }
        ::FreeLibrary (shcore);
    }

    // Windows 7 fallback; on modern Windows this is system DPI awareness.
    using SetDpiAwareFn = BOOL (WINAPI*) ();
    if (HMODULE user32 = ::GetModuleHandleW (L"user32.dll"))
    {
        auto setDpiAware = reinterpret_cast<SetDpiAwareFn> (
            reinterpret_cast<void*> (::GetProcAddress (user32, "SetProcessDPIAware")));
        if (setDpiAware) setDpiAware ();
    }
}

/// Adjust the outer frame for a new monitor DPI. The suggested rectangle comes
/// from Windows in physical pixels and already includes the correct non-client
/// frame, so applying it keeps the shared view's logical layout intact.
void applyDpiChangeToPlayer (HWND hwnd, LPARAM lp)
{
    const auto* suggested = reinterpret_cast<const RECT*> (lp);
    if (!hwnd || !suggested) return;
    ::SetWindowPos (hwnd, nullptr, suggested->left, suggested->top,
                    suggested->right - suggested->left,
                    suggested->bottom - suggested->top,
                    SWP_NOZORDER | SWP_NOACTIVATE);
    ::InvalidateRect (hwnd, nullptr, TRUE);
}

bool clientSizeToWindow (HWND hwnd, int clientW, int clientH, int& windowW, int& windowH)
{
    const double scale = uiScaleForPlayer (hwnd);
    const int physicalW = std::max (1, static_cast<int> (std::lround (clientW * scale)));
    const int physicalH = std::max (1, static_cast<int> (std::lround (clientH * scale)));
    RECT frame {0, 0, physicalW, physicalH};
    if (!::AdjustWindowRectEx (&frame, WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN,
                               FALSE, 0))
        return false;
    windowW = frame.right - frame.left;
    windowH = frame.bottom - frame.top;
    return true;
}

/// Top-level window that hosts the shared WinView and owns the audio device.
class PlayerWindow
{
public:
    bool create (HINSTANCE instance, int width, int height, const PlayerSettings& settings);
    int run ();
    HWND hwnd () const { return m_hwnd; }
    void loadOnStartup (const wchar_t* path);
    /// Follow work is scheduled by the shared editor's 20 Hz timer. Keeping one
    /// UI clock avoids two independent WM_TIMER streams probing the host in the
    /// same frame. The fallback covers a detached editor.
    void onEditorTimer ();
    double deviceLatencySec () const;

private:
    static LRESULT CALLBACK windowProc (HWND, UINT, WPARAM, LPARAM);
    LRESULT handle (UINT msg, WPARAM wp, LPARAM lp);
    bool renderAudio (float* left, float* right, uint32_t frames,
                      uint64_t& seekRevision);
    void followHost ();
    void ensureAudioOutput ();

    HWND m_hwnd = nullptr;
    HINSTANCE m_instance = nullptr;
    std::unique_ptr<ap::Ms3Backend> m_backend;
    ap::PlugView* m_view = nullptr;   // refcounted; released on WM_DESTROY
    ap::WasapiOutput m_output;
    std::wstring m_loadedFile;
    uint64_t m_outputSeekRevision = 0;
    uint64_t m_lastOutputRecoveryMs = 0;
    bool m_usingHostAudio = false;
};

void PlayerWindow::loadOnStartup (const wchar_t* path)
{
    if (m_backend && path && *path && m_backend->loadOnStartup (path))
    {
        m_loadedFile = path;
        saveLastFile (m_loadedFile);
    }
}

bool PlayerWindow::create (HINSTANCE instance, int width, int height,
                           const PlayerSettings& settings)
{
    m_instance = instance;
    m_backend = std::make_unique<ap::Ms3Backend> ();
    // Resolve the host once so the first timer tick already knows.
    m_backend->hostTimeline ();

    // Match the VST editor's logical panel size. The shared WinView performs
    // its own DPI scaling, so the top-level frame is converted from the
    // requested client size rather than reusing the client dimensions.
    int windowWidth = width;
    int windowHeight = height;
    if (!clientSizeToWindow (nullptr, width, height, windowWidth, windowHeight))
        return false;

    WNDCLASSEXW wc = {};
    wc.cbSize = sizeof wc;
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = windowProc;
    wc.hInstance = instance;
    wc.hCursor = ::LoadCursorW (nullptr, IDC_ARROW);
    wc.hbrBackground = nullptr;
    wc.lpszClassName = kPlayerClass;
    wc.hIcon = static_cast<HICON> (::LoadImageW (
        instance, MAKEINTRESOURCEW (IDI_MUSESYNC),
        IMAGE_ICON, ::GetSystemMetrics (SM_CXICON),
        ::GetSystemMetrics (SM_CYICON), LR_DEFAULTCOLOR));
    wc.hIconSm = static_cast<HICON> (::LoadImageW (
        instance, MAKEINTRESOURCEW (IDI_MUSESYNC),
        IMAGE_ICON, ::GetSystemMetrics (SM_CXSMICON),
        ::GetSystemMetrics (SM_CYSMICON), LR_DEFAULTCOLOR));
    if (!wc.hIcon) wc.hIcon = ::LoadIconW (nullptr, IDI_APPLICATION);
    if (!wc.hIconSm) wc.hIconSm = wc.hIcon;
    if (!::RegisterClassExW (&wc) && ::GetLastError () != ERROR_CLASS_ALREADY_EXISTS)
        return false;

    m_hwnd = ::CreateWindowExW (0, kPlayerClass, L"MuseSync 谱伴同步（MuseScore 3）",
                                 WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN,
                                 CW_USEDEFAULT, CW_USEDEFAULT, windowWidth, windowHeight,
                                 nullptr, nullptr, instance, this);
    if (m_hwnd)
    {
        restoreWindowPlacement (m_hwnd, settings);
        // The shared view is an HWND child. A user resize must reach a client
        // area matching the logical VST editor size, not the outer frame.
        RECT rc {};
        if (::GetClientRect (m_hwnd, &rc))
        {
            Steinberg::ViewRect view {};
            view.right = rc.right;
            view.bottom = rc.bottom;
            m_view->onSize (&view);
        }
    }
    return m_hwnd != nullptr;
}

int PlayerWindow::run ()
{
    // The audio callback renders into the shared engine. Playback only produces
    // sound while the transport is running, so an idle player is silent.
    ensureAudioOutput ();

    MSG msg;
    while (::GetMessageW (&msg, nullptr, 0, 0) > 0)
    {
        ::TranslateMessage (&msg);
        ::DispatchMessageW (&msg);
    }
    return static_cast<int> (msg.wParam);
}

void PlayerWindow::ensureAudioOutput ()
{
    if (!m_backend) return;
#if !defined(MUSESYNC_MS3_STANDALONE_ONLY)
    // A patched MuseScore 3 already owns the output device. In that mode the
    // companion must not open WASAPI at all: accompaniment is decoded into the
    // PCM ring and Seq::process() mixes it into the score's own callback.
    if (m_backend->ensureHostAudioProducer ())
    {
        if (m_output.started ()) m_output.stop ();
        m_usingHostAudio = true;
        return;
    }
    if (m_usingHostAudio)
    {
        // The host closed or crashed. Recover to the stock-MuseScore fallback
        // instead of leaving the editor silent.
        m_usingHostAudio = false;
        m_outputSeekRevision = 0;
    }
#endif
    if (m_output.running ()) return;
    // A failed engine may have left handles or a thread object behind. Reap it
    // before creating the next event-driven endpoint.
    if (m_output.started ()) m_output.stop ();
    const uint64_t now = ::GetTickCount64 ();
    // A device can disappear while Windows is switching endpoints. Never spin
    // on activation; retry at most once per second and only from the UI thread.
    if (m_lastOutputRecoveryMs && now >= m_lastOutputRecoveryMs &&
        now - m_lastOutputRecoveryMs < 1000)
        return;
    m_lastOutputRecoveryMs = now;

    std::string error;
    const bool ok = m_output.start (
        [this] (float* left, float* right, uint32_t frames,
                uint64_t& seekRevision) {
            return renderAudio (left, right, frames, seekRevision);
        }, error);
    if (ok)
    {
        m_backend->setDevicePreRoll (static_cast<uint32_t> (
            std::lround (m_output.sampleRate () * 0.030)));
        // Force the next follow pass to publish a fresh device target after a
        // device switch or default-endpoint change.
        m_outputSeekRevision = 0;
    }
    else
    {
        ap::crashLog ("MS3 播放器：音频输出启动失败：%s", error.c_str ());
    }
}

bool PlayerWindow::renderAudio (float* left, float* right, uint32_t frames,
                                uint64_t& seekRevision)
{
    if (!m_backend || frames == 0) return true;
    const uint64_t before = m_backend->seekRevision ();
    const bool rendered = m_backend->renderForDevice (
        left, right, frames, m_output.sampleRate ());
    const uint64_t after = m_backend->seekRevision ();
    // This callback runs on the WASAPI thread. Pass the post-render version
    // back to the output loop; if a seek arrived while the block was being
    // produced, the loop drops the whole packet instead of queueing old audio.
    if (after != before) seekRevision = after;
    return rendered;
}

LRESULT CALLBACK PlayerWindow::windowProc (HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    if (msg == WM_NCCREATE)
    {
        auto* cs = reinterpret_cast<CREATESTRUCTW*> (lp);
        auto* self = static_cast<PlayerWindow*> (cs->lpCreateParams);
        ::SetWindowLongPtrW (hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR> (self));
        self->m_hwnd = hwnd;
        return ::DefWindowProcW (hwnd, msg, wp, lp);
    }
    auto* self = reinterpret_cast<PlayerWindow*> (::GetWindowLongPtrW (hwnd, GWLP_USERDATA));
    return self ? self->handle (msg, wp, lp) : ::DefWindowProcW (hwnd, msg, wp, lp);
}

LRESULT PlayerWindow::handle (UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg)
    {
        case WM_CREATE:
        {
            // The shared view is created through the very same entry point the
            // VST3 host uses, so the tested layout path is reused verbatim; this
            // player window simply plays the role of the host's parent window.
            m_view = new ap::PlugView (m_backend.get ());
            if (m_view->attached (m_hwnd, Steinberg::kPlatformTypeHWND) != Steinberg::kResultOk)
            {
                ap::crashLog ("MS3 播放器：界面创建失败");
                m_view->release ();
                m_view = nullptr;
                return -1;
            }
            m_view->setHostFrameObserver ([this] {
                onEditorTimer ();
            });
            ::SetWindowTextW (m_hwnd, L"MuseSync 谱伴同步（MuseScore 3）");
            return 0;
        }
        case WM_SIZE:
        {
            if (m_view)
            {
                Steinberg::ViewRect rect;
                rect.left = 0;
                rect.top = 0;
                rect.right = LOWORD (lp);
                rect.bottom = HIWORD (lp);
                m_view->onSize (&rect);
            }
            return 0;
        }
        case WM_GETMINMAXINFO:
        {
            // The shared layout has fixed minimum geometry. Letting the
            // standalone host shrink below it clips the parameter band.
            auto* info = reinterpret_cast<MINMAXINFO*> (lp);
            int minW = 0, minH = 0;
            if (clientSizeToWindow (m_hwnd, ap::ui::minWidth, ap::ui::minHeight, minW, minH))
            {
                info->ptMinTrackSize.x = minW;
                info->ptMinTrackSize.y = minH;
            }
            return 0;
        }
        case WM_DPICHANGED:
            // The child WinView receives its own DPI notifications on current
            // Windows; some versions deliver only to the top-level frame. Apply
            // the suggested physical frame and explicitly rebuild the child at
            // the new scale so both paths produce crisp, correctly-sized text.
            applyDpiChangeToPlayer (m_hwnd, lp);
            if (m_view) m_view->notifyDpiChanged ();
            return 0;
        case WM_CLOSE:
            ::DestroyWindow (m_hwnd);
            return 0;
        case WM_DESTROY:
            if (m_backend) m_backend->stopHostAudioProducer ();
            m_output.stop ();
            saveWindowSettings (m_hwnd);
            if (m_view)
            {
                m_view->removed ();
                m_view->release ();
                m_view = nullptr;
            }
            ::PostQuitMessage (0);
            return 0;
        default:
            break;
    }
    return ::DefWindowProcW (m_hwnd, msg, wp, lp);
}

void PlayerWindow::followHost ()
{
    if (!m_backend) return;
    const auto timeline = m_backend->hostTimeline ();
    const bool audible = timeline.playing && m_backend->hasAudio ();
#if !defined(MUSESYNC_MS3_STANDALONE_ONLY)
    if (m_usingHostAudio)
    {
        m_backend->chaseHost (
            timeline.playheadValid ? timeline.playheadSec : -1.0,
            timeline.playing, timeline.seekRevision);
        return;
    }
#endif
    // Mute/flush before chaseHost can prime a stopped position at bar one.
    if (!audible) m_output.setAudible (false);
    // The UI's UIA estimate is current. The following WASAPI packet becomes
    // audible after the shared-mode endpoint queue plus the silent preroll, so
    // publish that exact coordinate instead of the stale sample currently at
    // the speaker. This is the MS3 equivalent of the host sample clock MuseScore
    // 4 uses to drive a VST process callback.
    const double lead = deviceLatencySec ();
    const double audibleScoreSec = timeline.playheadValid
        ? timeline.playheadSec + (timeline.playing ? lead : 0.0)
        : -1.0;
    m_backend->chaseHost (audibleScoreSec, timeline.playing,
                          timeline.seekRevision);
    const uint64_t revision = m_backend->seekRevision ();
    if (revision != m_outputSeekRevision)
    {
        m_output.seeked ();
        m_outputSeekRevision = revision;
    }
    m_output.setAudible (audible && m_backend->playing ());
}

double PlayerWindow::deviceLatencySec () const
{
    const double rate = m_output.sampleRate ();
    if (!(rate > 0.0)) return 0.030;
    // WasapiOutput owns a 60 ms minimum shared queue; the backend preroll
    // covers another 30 ms after a seek. Normal continuous packets only need
    // the queue portion, so derive it from the device rather than adding a
    // permanent plugin-editor delay.
    const double queueSec = m_output.targetFrames () > 0
        ? static_cast<double> (m_output.targetFrames ()) / rate
        : 0.060;
    return std::clamp (queueSec + 0.005, 0.060, 0.140);
}

void PlayerWindow::onEditorTimer ()
{
    // Both windows belong to the standalone player's UI thread. The editor
    // calls this after refreshing the backend snapshot, so this is a cache hit
    // rather than a second host read.
    ensureAudioOutput ();
    followHost ();
}

} // namespace

int APIENTRY wWinMain (HINSTANCE instance, HINSTANCE, LPWSTR, int)
{
    // Must run before COM, GDI font creation, or the first HWND. A manifest
    // supplies the same policy early in process startup; this API call is the
    // belt-and-suspenders path for toolchains that merge a generic manifest.
    enablePerMonitorDpi ();

    // Match the plugin's COM expectations before creating any window: UI
    // Automation (playhead) and WASAPI (output) both live on the calling thread.
    const HRESULT comResult = ::CoInitializeEx (nullptr, COINIT_APARTMENTTHREADED);
    const bool uninitializeCom = SUCCEEDED (comResult);
    ap::installCrashGuard ();

    // Headless self-check: measures whether the accompaniment really follows the
    // host, and (optionally) whether a seek from the player lands in MuseScore.
    // Run before any window is created so it also works from a test harness.
    int argcAll = 0;
    LPWSTR* argvAll = ::CommandLineToArgvW (::GetCommandLineW (), &argcAll);
    if (argvAll && argcAll > 1 && argvAll[1] &&
        std::wcscmp (argvAll[1], L"--selfcheck") == 0)
    {
        const int code = ap::runSelfCheck (argcAll, argvAll);
        ::LocalFree (argvAll);
        if (uninitializeCom) ::CoUninitialize ();
        return code;
    }
    if (argvAll) ::LocalFree (argvAll);

    // An accompaniment passed on the command line is loaded immediately, so the
    // player can be launched from a shortcut with a file association. The
    // argument block is freed after the path has been consumed.
    std::wstring initialFile;
    int argc = 0;
    if (LPWSTR* argv = ::CommandLineToArgvW (::GetCommandLineW (), &argc))
    {
        if (argc > 1 && argv[1]) initialFile = argv[1];
        ::LocalFree (argv);
    }
    const PlayerSettings settings = loadPlayerSettings ();
    if (initialFile.empty ()) initialFile = settings.lastFile;

    int result = 1;
    {
        PlayerWindow window;
        if (!window.create (instance, ap::ui::defaultWidth, ap::ui::defaultHeight, settings))
        {
            ::MessageBoxW (nullptr, L"无法创建 MuseSync 播放器窗口。", L"MuseSync", MB_ICONERROR);
        }
        else
        {
            ::ShowWindow (window.hwnd (), SW_SHOW);
            ::UpdateWindow (window.hwnd ());

            if (!initialFile.empty ()) window.loadOnStartup (initialFile.c_str ());
            result = window.run ();
        }
    }
    // The backend owns UI Automation interfaces and must release them before COM.
    if (uninitializeCom) ::CoUninitialize ();
    return result;
}
