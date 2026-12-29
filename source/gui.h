//==============================================================================
// gui.h — 中文界面（AppKit 实现 VST3 IPlugView）
//
// 为什么用 AppKit 而不是 VSTGUI：
//   VSTGUI 在 vst3_public_sdk 仓库（没下载）。AppKit 是系统自带，
//   零依赖，中文显示天然支持。
//
// 界面功能：
//   - 拖拽音频文件进来（或点按钮选文件）
//   - 波形预览 + 可拖动的播放头
//   - 起始偏移滑块（核心需求：不用预先裁剪音频）
//   - 播放/停止、音量、循环
//==============================================================================
#pragma once

// 平台无关：本头文件被 aplaysdk（纯 C++）与各平台 GUI 实现共同包含。
// 平台框架（Cocoa / windows.h）由各自的实现文件自行引入，勿在此处 import，
// 否则会把 ObjC 依赖传染给 Windows 构建。
#include "pluginterfaces/base/funknown.h"
#include "pluginterfaces/gui/iplugview.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cmath>
#include <functional>
#include <memory>
#include <string>
#include <vector>
#include "tempo.h"

namespace ap {

class VideoAudioStream;

//------------------------------------------------------------------------------
// IPlugView 实现
//------------------------------------------------------------------------------
using Steinberg::tresult;
using Steinberg::FIDString;
using Steinberg::TBool;
using Steinberg::char16;
using Steinberg::int16;
using Steinberg::uint32;
using Steinberg::ViewRect;
using Steinberg::IPlugFrame;
using Steinberg::IPlugView;

//------------------------------------------------------------------------------
// 项目主页 —— 底部 MuseSync 品牌链接的跳转目标。
//
// ⭐ 三端（macOS / Windows / Linux）共用这一个常量，不要在各自的 gui 文件里
//    再各写一份 URL 字符串。本项目已经反复栽在「同一语义在三端各写一遍、
//    改的时候漏掉一端」上（见 MEMORY 铁律 9：必须逐端比对）—— 地址只此一处，
//    改地址就改这一行。
//------------------------------------------------------------------------------
inline constexpr const char* kBrandHomeUrl = "https://github.com/Aigooz/MuseSync";

//------------------------------------------------------------------------------
// 拍号变化（按小节覆盖）与共用的小节推进算法
//
// 背景：谱子里出现拍号变化时（前 8 小节 4/4、之后转 3/4），均匀网格从变化点起
// 就再也对不上谱子的小节 —— 后面所有小节线都会错位。所以网格必须「逐小节推进」：
// 每个小节用【当时生效】的拍号算自己的长度，而不是全曲一个长度。
//
// ⭐ 这套推进算法三端共用（只此一份）。以前「同一语义在三端各写一遍」已经栽过
//    一次（Win/Linux 漏加起始偏移，见 MEMORY 铁律 9），这次干脆不给自己机会。
//------------------------------------------------------------------------------
struct TimeSigChange
{
    int bar   = 1;   ///< 从第几小节（显示小节号，1 起）开始生效
    int beats = 4;   ///< 分子 N（每小节几拍）
    int denom = 4;   ///< 分母 M（以几分音符为一拍；2/4/8/16）
};

struct MeasureOverride
{
    int bar = 1;           // Sequential index, independent of the printed number.
    double quarters = 4;
    int number = 1;
    // Optional MS3 TimeSigMap denominator for an irregular measure. The
    // nominal meter still determines how the musical grid is displayed.
    int readoutDenom = 0;
};

struct TempoChange
{
    double quarter = 0;
    double bpm = 120;
};

class TempoTimeline
{
public:
    TempoTimeline (double bpm, const std::vector<TempoChange>& tempos)
    {
        points.push_back ({0, 0, bpm});
        for (const auto& change : tempos)
        {
            const auto& previous = points.back ();
            const double seconds = previous.seconds + (change.quarter - previous.quarter) * 60 / previous.bpm;
            points.push_back ({change.quarter, seconds, change.bpm});
        }
    }

    double secondsAtQuarter (double quarter) const
    {
        auto it = std::upper_bound (points.begin (), points.end (), quarter,
            [] (double q, const Point& point) { return q < point.quarter; });
        if (it != points.begin ()) --it;
        return it->seconds + (quarter - it->quarter) * 60 / it->bpm;
    }

    double bpmAtSeconds (double seconds) const
    {
        auto it = std::upper_bound (points.begin (), points.end (), seconds + 1e-8,
            [] (double s, const Point& point) { return s < point.seconds; });
        if (it != points.begin ()) --it;
        return it->bpm;
    }

    // Invert the same piecewise-constant tempo map used by secondsAtQuarter.
    // The MS3 UI asks for a musical position on every refresh; keeping this
    // lookup logarithmic avoids rebuilding all preceding bars just to label the
    // current one.
    double quarterAtSeconds (double seconds) const
    {
        if (!(seconds > 0.0)) return 0.0;
        auto it = std::upper_bound (points.begin (), points.end (), seconds + 1e-8,
            [] (double s, const Point& point) { return s < point.seconds; });
        if (it != points.begin ()) --it;
        return it->quarter + (seconds - it->seconds) * it->bpm / 60.0;
    }

private:
    struct Point { double quarter, seconds, bpm; };
    std::vector<Point> points;
};

/// 一个小节的网格几何（时间轴与音频同一坐标系：第 1 小节起点 = 起始偏移）
struct BarMark
{
    int    bar      = 1;      ///< 显示小节号（1 起；时间轴最前面可能是 0 或负数）
    double startSec = 0.0;    ///< 小节起点（秒）
    double startQuarter = 0.0; ///< 四分音符为单位的谱面起点
    double beatSec  = 0.5;    ///< 该小节每拍时长 = quarterSec × (4/denom)
    double durationSec = 2.0;
    int number = 1;
    int    beats    = 4;
    int    denom    = 4;
    int    readoutDenom = 4;
    bool   changed  = false;  ///< 该小节是不是拍号变化点
    std::vector<double> beatOffsets;
};

/// 拍号分母只允许这几个值；其余一律回落到 fallback。
inline int normalizeBeatDenom (int denom, int fallback)
{
    return (denom == 2 || denom == 4 || denom == 8 || denom == 16) ? denom : fallback;
}

/// 拍号分子合法区间（与后端 setGridBeatsPerBar 的钳制范围一致）。
inline int normalizeBeatsPerBar (int beats, int fallback)
{
    return (beats >= 1 && beats <= 32) ? beats : fallback;
}

// 逐小节推进，生成覆盖 [minSec, maxSec] 的小节表（按 startSec 升序）。
//   · 第 1 小节起点 = offsetSec，之后每小节按【当时生效】的拍号各自累加；
//   · changes 必须按 bar 升序（后端返回时已保证）；
//   · 第 1 小节之前（小节号 <= 0）一律用默认拍号 —— 变化只可能从第 1 小节起。
// quarterSec = 一个四分音符的时长 = 60 / BPM。
inline void buildBars (double minSec, double maxSec, double offsetSec, double quarterSec,
                       int defBeats, int defDenom,
                       const std::vector<TimeSigChange>& changes,
                       std::vector<BarMark>& out,
                       const std::vector<MeasureOverride>& measures = {},
                       const std::vector<TempoChange>& tempos = {},
                       int stopBar = 0)
{
    out.clear ();
    if (!(quarterSec > 0.0) || !(maxSec > minSec)) return;

    defBeats = normalizeBeatsPerBar (defBeats, 4);
    defDenom = normalizeBeatDenom (defDenom, 4);

    const double defBeatSec = quarterSec * (4.0 / static_cast<double> (defDenom));
    const TempoTimeline tempoTimeline (60 / quarterSec, tempos);
    // 上限只是防御性的（视野已被钳制，正常远达不到）
    const int kGuard = 100000;

    // ---- 第 1 小节起，逐小节向后推进 ----
    int    curBeats = defBeats;
    int    curDenom = defDenom;
    std::size_t ci  = 0;
    std::size_t mi = 0;
    double t        = offsetSec;
    double quarter = 0;
    // stopBar：只推进到第几小节为止（0 = 推到 maxSec）。
    // 「小节号 -> 秒」这种查询只需要第 1 小节到目标小节这一段；没有这个上限时
    // 每次查询都会把整曲推到 86400 秒（75 BPM 4/4 约 2.7 万小节，每小节还要分配
    // 一个 beatOffsets 数组）。20 Hz 下那是每秒上百万次分配 —— 实测让播放器在
    // 空闲时也吃掉 87% 的一个核，界面和音频线程互相抢核，读数就跟着抖。
    for (int n = 1; t <= maxSec && n <= kGuard && (stopBar <= 0 || n <= stopBar); ++n)
    {
        bool changed = false;
        // 把所有「起小节 <= 当前小节」的变化都吃掉（ci 只前进，n 单调递增）
        while (ci < changes.size () && changes[ci].bar <= n)
        {
            curBeats = normalizeBeatsPerBar (changes[ci].beats, defBeats);
            curDenom = normalizeBeatDenom (changes[ci].denom, defDenom);
            if (changes[ci].bar == n) changed = true;
            ++ci;
        }
        double barQuarters = 4.0 / curDenom * curBeats;
        int number = n;
        int readoutDenom = curDenom;
        while (mi < measures.size () && measures[mi].bar < n) ++mi;
        if (mi < measures.size () && measures[mi].bar == n)
        {
            if (measures[mi].quarters > 0.0) barQuarters = measures[mi].quarters;
            number = measures[mi].number;
            if (measures[mi].readoutDenom > 0) readoutDenom = measures[mi].readoutDenom;
        }
        const double startSeconds = tempoTimeline.secondsAtQuarter (quarter);
        const double barSec = tempoTimeline.secondsAtQuarter (quarter + barQuarters) - startSeconds;
        if (t + barSec > minSec)
        {
            BarMark m;
            m.bar      = n;
            m.startSec = t;
            m.startQuarter = quarter;
            m.durationSec = barSec;
            m.number = number;
            m.beats    = curBeats;
            m.denom    = curDenom;
            m.readoutDenom = readoutDenom;
            m.beatSec  = quarterSec * (4.0 / static_cast<double> (curDenom));
            m.changed  = changed;
            for (int beat = 0; beat < curBeats; ++beat)
            {
                const double q = beat * 4.0 / curDenom;
                if (q >= barQuarters) break;
                m.beatOffsets.push_back (tempoTimeline.secondsAtQuarter (quarter + q) - startSeconds);
            }
            out.push_back (m);
        }
        // ⚠️ 即便本小节不在视野内也必须继续累加 —— 否则后面小节的起点全错
        t += barSec;
        quarter += barQuarters;
    }

    // ---- 第 1 小节之前：默认拍号向前铺（小节号 0, -1, -2 …）----
    t = offsetSec;
    for (int k = 0; k >= -kGuard; --k)
    {
        t -= defBeatSec * defBeats;
        if (t + defBeatSec * defBeats <= minSec) break;
        BarMark m;
        m.bar      = k;
        m.startSec = t;
        m.durationSec = defBeatSec * defBeats;
        m.number = k;
        m.beats    = defBeats;
        m.denom    = defDenom;
        m.beatSec  = defBeatSec;
        m.changed  = false;
        out.push_back (m);
    }

    std::sort (out.begin (), out.end (),
               [] (const BarMark& a, const BarMark& b) { return a.startSec < b.startSec; });
}


// 注意：不要显式再继承 Steinberg::FUnknown —— IPlugView 已经继承它，
// 重复继承会触发 MSVC C4584（base-class already a base-class）。
class PlugView : public IPlugView
{
public:
    // 需要操作的处理器（在 plugin.cpp 里传入）
    class Backend
    {
    public:
        virtual ~Backend () = default;
        // 从文件加载音频
        virtual bool loadFile (const std::string& path) = 0;
        virtual void unloadFile () = 0;
        virtual bool hasAudio () const = 0;
        virtual double durationSec () const = 0;
        virtual std::string currentPath () const = 0;
        virtual std::string lastError () const = 0;
        virtual void setVideoAudio (std::shared_ptr<VideoAudioStream>) {}
        virtual std::shared_ptr<TempoAnalyzer> tempoAnalyzer () const { return {}; }

        // 波形数据（峰值包络），供 GUI 绘制。
        // fromSec / toSec 限定取样区间 —— 放大后必须按可见范围重新取样，
        // 否则波峰糊成一片，看不出鼓点在哪。toSec <= fromSec 表示全曲。
        virtual void waveformPeaks (std::vector<float>& out, int buckets,
                                    double fromSec, double toSec) const = 0;

        //---- 参数（原子读写，与音频线程共享）----
        virtual void setOffsetSec (float sec) = 0;
        virtual float offsetSec () const = 0;
        virtual void setVolume (float v) = 0;
        virtual float volume () const = 0;
        // Whole-track pitch controls.  The backend renders these off the audio
        // callback and keeps the resulting audio at the original duration.
        virtual void setSemitones (int value) { (void) value; }
        virtual int semitones () const { return 0; }
        virtual void setCents (int value) { (void) value; }
        virtual int cents () const { return 0; }
        virtual bool pitchProcessing () const { return false; }
        virtual std::string pitchStatus () const { return std::string (); }
        virtual void setPlaying (bool b) = 0;
        virtual bool playing () const = 0;
        virtual void setLooping (bool b) = 0;
        virtual bool looping () const = 0;
        virtual void seekTo (double sec) = 0;
        virtual double positionSec () const = 0;

        //---- 小节网格 ----
        // 波形上按「每分钟几拍 + 拍号 N/M」画小节线与拍线，原点就是起始偏移，
        // 于是「网格线是否落在鼓点上」直接反映当前的谱面/音频对齐状况。
        // bpm 是每分钟「四分音符」的个数；拍号 N/M 表示每小节 N 个「M 分音符」，
        // 每拍时长 = 60/bpm × (4/M)。bpm == 0 表示自动（优先用宿主速度）。
        virtual void setGridBPM (float bpm) = 0;
        virtual float gridBPM () const = 0;
        virtual void setGridBeatsPerBar (int beats) = 0;
        virtual int gridBeatsPerBar () const = 0;
        virtual void setGridBeatDenominator (int denom) = 0;   ///< 拍号分母 M（2/4/8/16）
        virtual int gridBeatDenominator () const = 0;
        virtual void setFollowScore (bool) {}
        virtual bool followScore () const { return true; }
        virtual bool loadScore (const std::string&) { return false; }
        virtual std::string scorePath () const { return {}; }
        virtual void setLiveScoreMetadata (float, int, int,
                                           const std::vector<TimeSigChange>&,
                                           const std::vector<MeasureOverride>& = {},
                                           const std::vector<TempoChange>& = {}) {}
        /// Shared-pointer form used by the MuseScore 3 bridge reader. The file
        /// cache owns immutable vectors, so republishing the same snapshot can
        /// be O(1) instead of copying a large tempo/meter map every second.
        /// A distinct name avoids making existing `{}` calls ambiguous.
        virtual void setLiveScoreMetadataShared (
            float bpm, int beats, int denominator,
            std::shared_ptr<const std::vector<TimeSigChange>> changes,
            std::shared_ptr<const std::vector<MeasureOverride>> measures = {},
            std::shared_ptr<const std::vector<TempoChange>> tempos = {})
        {
            static const std::vector<TimeSigChange> emptyChanges;
            static const std::vector<MeasureOverride> emptyMeasures;
            static const std::vector<TempoChange> emptyTempos;
            setLiveScoreMetadata (
                bpm, beats, denominator,
                changes ? *changes : emptyChanges,
                measures ? *measures : emptyMeasures,
                tempos ? *tempos : emptyTempos);
        }
        virtual void clearLiveScoreMetadata () {}
        virtual void setTheme (int) {}
        virtual int theme () const { return 1; }

        //---- 宿主时间轴 ----
        // 宿主（MuseScore）会在 ProcessContext 里附带速度、拍号和谱面位置。
        // 拿到了就能让网格自动跟随乐谱速度，并把谱面播放头画在波形上 ——
        // 一眼看出「谱面第几小节正对着音频的哪一段」。
        struct HostTimeline
        {
            bool   tempoValid = false;
            float  bpm = 0.0f;
            bool   timeSigValid = false;
            int    beatsPerBar = 0;
            int    beatDenominator = 4;
            bool   playheadValid = false;
            double playheadSec = 0.0;   ///< 谱面位置（秒，自乐谱开头算）
            bool   playing = false;
            bool   inferredTransport = false;
            /// The host revision of the playhead changed discontinuously and
            /// the backend has a pending audio seek for it. The standalone MS3
            /// player consumes this before rendering the next device block.
            bool   seekPending = false;
            /// Monotonically changes only when the host clock confirms a real
            /// score discontinuity, not for ordinary 20 Hz stair steps.
            uint64_t seekRevision = 0;
            bool   scoreTempoValid = false;
            float  scoreBpm = 0.0f;
            bool   scoreMeterValid = false;
            int    scoreBeats = 4;
            int    scoreDenominator = 4;
            bool   scoreSourceLive = false;
            /// Bridge session and semantic-snapshot revision currently owned
            /// by the backend. The MS3 UI consumes these fields instead of
            /// reopening and decoding the same bridge INI a second time.
            std::string bridgeSession;
            uint64_t bridgeMetadataRevision = 0;
            bool bridgeConnected = false;
            /// The backend's already-merged stopped score position. This is
            /// the single value the waveform and video should consume for the
            /// MS3 status readout. Repositories must not independently parse
            /// the selection file and run a second state machine over it.
            bool   selectionValid = false;
            double selectionSec = 0.0;
            /// Immutable snapshot shared by repeated timeline reads. It may be
            /// null for the MuseScore 4 backend, whose vectors come from atomic
            /// host state.
            std::shared_ptr<const std::vector<TimeSigChange>> sharedScoreTimeSigChanges;
            std::shared_ptr<const std::vector<MeasureOverride>> sharedScoreMeasures;
            std::shared_ptr<const std::vector<TempoChange>> sharedScoreTempos;
            std::vector<TimeSigChange> scoreTimeSigChanges;
            std::vector<MeasureOverride> scoreMeasures;
            std::vector<TempoChange> scoreTempos;
            const std::vector<TimeSigChange>& effectiveTimeSigChanges () const
            {
                return sharedScoreTimeSigChanges
                    ? *sharedScoreTimeSigChanges : scoreTimeSigChanges;
            }
            const std::vector<MeasureOverride>& effectiveMeasures () const
            {
                return sharedScoreMeasures ? *sharedScoreMeasures : scoreMeasures;
            }
            const std::vector<TempoChange>& effectiveTempos () const
            {
                return sharedScoreTempos ? *sharedScoreTempos : scoreTempos;
            }
            // ProcessContext.state 的原始位图。仅用于一次性诊断：
            // 让用户实测一次就能从日志看出宿主到底填了哪些字段。
            uint32 rawState = 0;
        };
        virtual HostTimeline hostTimeline () const = 0;
        /// Marks the start of one UI frame. Backends may use this to freeze
        /// expensive host reads for the duration of a repaint. The next frame
        /// starts a fresh read, so a Stop still wins at the next timer edge.
        virtual void beginHostFrame () {}
        /// Marks the end of the frame opened by beginHostFrame(). Backends must
        /// not retain frame-only caches for direct hostTimeline() callers.
        virtual void endHostFrame () {}

        //---- 视野状态（关掉编辑器再打开必须恢复）--------------------------------
        // 编辑器视图的寿命比处理器短：宿主关界面只销毁 PlugView，重开时视图是
        // 【新建】的，里面所有控件与状态都是初值。而「用户放大到多细、正看着哪
        // 一段」和 BPM 一样是用户的操作结果，必须存在后端里 —— 不存的话重开界面
        // 就回到默认视野（用户实测：「把插件界面关掉再打开，波形变成整曲全览」）。
        //
        // spanSec <= 0 表示「还没设置过」（或换了音频文件）→ 视图自己回落到
        // 新载入的默认视野（见各端 kDefaultViewSpanSec）。
        virtual void setViewState (double startSec, double spanSec) = 0;
        virtual void getViewState (double& startSec, double& spanSec) const = 0;

        //---- 拍号变化（按小节覆盖；见上面的 TimeSigChange）------------------------
        // 和 BPM / 拍号一样属于「用户操作产生、关掉界面后仍要有意义」的状态，
        // 所以存在后端里、随乐谱一起保存（铁律 11）。
        //
        // 三个方法都给默认实现（= 「没有任何变化」）：这样各端的空后端不必为
        // 用不到的能力补三行空函数，只有真正的后端才覆盖它们。
        virtual void getTimeSigChanges (std::vector<TimeSigChange>& out) const
        {
            out.clear ();
        }
        /// 设置「从第 bar 小节起换拍号」。bar < 1 视为第 1 小节。
        virtual void setTimeSigChange (int bar, int beats, int denom)
        {
            (void) bar; (void) beats; (void) denom;
        }
        /// 取消第 bar 小节处的拍号变化（该小节改回沿用最近一次的拍号）。
        virtual void clearTimeSigChange (int bar) { (void) bar; }

        //---- 实时健康探针（可选实现，默认 0）------------------------------------
        // 「音频线程因抢不到播放器的锁而整块丢弃音频」的累计次数。
        //
        // 为什么需要它：音频线程的 render() 用 try_lock，抢不到就整块输出静音
        // 并 return —— 每丢一块，播放位置就永久落后宿主约一个缓冲区的时长。
        // 表现是「播放中左右拖动波形越拖越错位 / 音频发抖」，而界面上完全看不
        // 出原因。有了这个计数，界面线程就能把这个隐形故障变成一条日志。
        // 正常情况下必须恒为 0（GUI 扫波形已改走不可变快照，不再持锁）。
        virtual uint64_t lockDropCount () const { return 0; }

        //---- 音画追帧（可选实现，默认不做事）--------------------------------
        // VST3 版本由宿主音频图驱动，伴奏与谱面本来就在同一条时间轴上，所以
        // 这里保持空实现，行为完全不变。
        //
        // MuseScore 3 伴随播放器则不同：伴奏在另一个进程里播放，而谱面位置
        // 只能从宿主的状态栏读数得到（见 source/win/ms3_playhead.h）。这时需要
        // 「谱面走、伴奏跟」：小偏差改播放速率，大偏差才跳转。
        // hostScoreSeconds < 0 表示宿主位置不可用（未连接或未播放）。
        virtual void chaseHost (double hostScoreSeconds, bool hostPlaying,
                                uint64_t hostJumpRevision = 0)
        {
            (void) hostScoreSeconds;
            (void) hostPlaying;
            (void) hostJumpRevision;
        }
    };

    // 后端解析器：宿主可能先 createView（此时后端还没接上）后 connect，
    // 所以在 attached 时再解析一次，拿最新的处理器实例。
    using BackendResolver = Backend* (*) ();

    PlugView (Backend* backend, BackendResolver resolver = nullptr);

    //---- FUnknown ----
    uint32 PLUGIN_API addRef () override { return ++m_refCount; }
    uint32 PLUGIN_API release () override
    {
        const uint32 r = --m_refCount;
        if (r == 0) delete this;
        return r;
    }
    tresult PLUGIN_API queryInterface (const Steinberg::TUID _iid, void** obj) override;

    //---- IPlugView ----
    tresult PLUGIN_API isPlatformTypeSupported (FIDString type) override;
    tresult PLUGIN_API attached (void* parent, FIDString type) override;
    tresult PLUGIN_API removed () override;
    tresult PLUGIN_API onWheel (float distance) override;
    tresult PLUGIN_API onKeyDown (char16 key, int16 keyCode, int16 modifiers) override;
    tresult PLUGIN_API onKeyUp (char16 key, int16 keyCode, int16 modifiers) override;
    tresult PLUGIN_API getSize (ViewRect* size) override;
    tresult PLUGIN_API onSize (ViewRect* newSize) override;
    tresult PLUGIN_API onFocus (Steinberg::TBool state) override;
    tresult PLUGIN_API setFrame (IPlugFrame* frame) override;
    tresult PLUGIN_API canResize () override;
    tresult PLUGIN_API checkSizeConstraint (ViewRect* rect) override;

    // 供验证器检查「视图是否真的拿到了音频后端」
    Backend* backendForTest () const { return m_backend; }

    // Windows 专用：请宿主按当前首选尺寸（含 DPI 缩放）重新调整窗口。
    // 只在 gui_win.cpp 里实现，其他平台不调用。
    void requestResizeToPreferred ();
    // Windows 专用：顶层宿主收到 WM_DPICHANGED 但子窗口没有收到时，
    // 显式把同一通知转给共享编辑器。
    void notifyDpiChanged ();
    using HostFrameObserver = std::function<void ()>;
    // 独立播放器用：共享视图每完成一轮宿主刷新后通知顶层播放器，让 WASAPI
    // 跟随与追帧复用同一份 hostTimeline 快照。VST3 宿主不安装此回调。
    void setHostFrameObserver (HostFrameObserver observer)
    {
        m_hostFrameObserver = std::move (observer);
    }
    void notifyHostFrame ()
    {
        if (m_hostFrameObserver) m_hostFrameObserver ();
    }

private:
    Backend* m_backend = nullptr;
    BackendResolver m_resolver = nullptr;
    void* m_view = nullptr;   // GUIView* （ObjC 类，用 void* 跨语言边界持有）
    // 宿主回调。Windows 版用得上：DPI 缩放系数在 attached 时才确定，若与
    // getSize 之前上报的尺寸不一致，要通过 resizeView 请宿主重新调整窗口。
    // （Mac/Linux 版按规范原样存下来，但不主动请求缩放 —— 面板尺寸由宿主决定。）
    IPlugFrame* m_frame = nullptr;
    HostFrameObserver m_hostFrameObserver;
    uint32 m_refCount = 0;
};

// Resolve display/grid metadata together so labels and bar geometry cannot disagree.
struct GridMetadata
{
    enum class Source { Manual, LiveScore, Host, LinkedFile, Default };
    float bpm = 120.0f;
    int beats = 4;
    int denominator = 4;
    Source source = Source::Default;
    // The host score map is immutable between edits. Share it instead of
    // copying every meter/measure/tempo entry several times per repaint.
    std::shared_ptr<const std::vector<TimeSigChange>> sharedChanges;
    std::shared_ptr<const std::vector<MeasureOverride>> sharedMeasures;
    std::shared_ptr<const std::vector<TempoChange>> sharedTempos;
    // Storage for manually edited grids and for any producer which only has a
    // temporary copy. Live MuseScore 3/4 data uses the shared views above.
    std::vector<TimeSigChange> changes;
    std::vector<MeasureOverride> measures;
    std::vector<TempoChange> tempos;
    const std::vector<TimeSigChange>& effectiveChanges () const
    {
        return sharedChanges ? *sharedChanges : changes;
    }
    const std::vector<MeasureOverride>& effectiveMeasures () const
    {
        return sharedMeasures ? *sharedMeasures : measures;
    }
    const std::vector<TempoChange>& effectiveTempos () const
    {
        return sharedTempos ? *sharedTempos : tempos;
    }
};

inline GridMetadata resolveGridMetadata (const PlugView::Backend& backend)
{
    GridMetadata grid;
    const auto timeline = backend.hostTimeline ();
    if (!backend.followScore ())
    {
        grid.source = GridMetadata::Source::Manual;
        grid.bpm = backend.gridBPM ();
        grid.beats = backend.gridBeatsPerBar ();
        grid.denominator = backend.gridBeatDenominator ();
        backend.getTimeSigChanges (grid.changes);
    }
    else if (timeline.scoreSourceLive && timeline.scoreTempoValid && timeline.scoreMeterValid)
    {
        grid.source = GridMetadata::Source::LiveScore;
        grid.bpm = timeline.scoreBpm;
        grid.beats = timeline.scoreBeats;
        grid.denominator = timeline.scoreDenominator;
        // MuseScore 3 supplies all three as immutable shared snapshots. Copy
        // the pointers in that case so a 20 Hz repaint does not duplicate the
        // complete score map. Older/non-smart backends fall back to one copy.
        if (timeline.sharedScoreTimeSigChanges &&
            timeline.sharedScoreMeasures && timeline.sharedScoreTempos)
        {
            grid.sharedChanges = timeline.sharedScoreTimeSigChanges;
            grid.sharedMeasures = timeline.sharedScoreMeasures;
            grid.sharedTempos = timeline.sharedScoreTempos;
        }
        else
        {
            grid.changes = timeline.effectiveTimeSigChanges ();
            grid.measures = timeline.effectiveMeasures ();
            grid.tempos = timeline.effectiveTempos ();
        }
    }
    else
    {
        if (timeline.tempoValid || timeline.timeSigValid) grid.source = GridMetadata::Source::Host;
        else if (timeline.scoreTempoValid || timeline.scoreMeterValid) grid.source = GridMetadata::Source::LinkedFile;
        grid.bpm = timeline.tempoValid ? timeline.bpm : timeline.scoreTempoValid ? timeline.scoreBpm : 120.0f;
        grid.beats = timeline.timeSigValid ? timeline.beatsPerBar : timeline.scoreMeterValid ? timeline.scoreBeats : 4;
        grid.denominator = timeline.timeSigValid ? timeline.beatDenominator : timeline.scoreMeterValid ? timeline.scoreDenominator : 4;
    }
    if (!(grid.bpm >= 1.0f && grid.bpm <= 1000.0f)) grid.bpm = 120.0f;
    grid.beats = normalizeBeatsPerBar (grid.beats, 4);
    grid.denominator = normalizeBeatDenom (grid.denominator, 4);
    return grid;
}

struct MusicalPosition
{
    int bar = 1, beat = 1, beats = 4, denominator = 4;
    double bpm = 120;
};

inline MusicalPosition musicalPosition (const GridMetadata& grid, double scoreSeconds)
{
    MusicalPosition position;
    position.bpm = grid.bpm;
    position.beats = grid.beats;
    position.denominator = grid.denominator;
    const double seconds = std::max (0.0, scoreSeconds);
    const TempoTimeline tempoTimeline (grid.bpm, grid.effectiveTempos ());
    position.bpm = tempoTimeline.bpmAtSeconds (seconds);

    // The normal MS3 snapshot has no measure overrides: bar numbers are
    // sequential and only the occasional meter change matters. Resolve that
    // common case directly in quarter-note space. The old buildBars fallback is
    // still needed for pickups, irregular bars and custom printed numbers, but
    // it is no longer on the 20 Hz hot path for ordinary scores.
    if (grid.effectiveMeasures ().empty ())
    {
        const double targetQuarter = tempoTimeline.quarterAtSeconds (seconds);
        double startQuarter = 0.0;
        int bar = 1;
        int beats = normalizeBeatsPerBar (grid.beats, 4);
        int denom = normalizeBeatDenom (grid.denominator, 4);
        for (const auto& change : grid.effectiveChanges ())
        {
            const int changeBar = std::max (bar, change.bar);
            const double barQuarters = 4.0 * beats / denom;
            const double changeQuarter = startQuarter +
                (changeBar - bar) * barQuarters;
            if (targetQuarter < changeQuarter) break;
            startQuarter = changeQuarter;
            bar = changeBar;
            beats = normalizeBeatsPerBar (change.beats, beats);
            denom = normalizeBeatDenom (change.denom, denom);
        }
        const double currentBarQuarters = 4.0 * beats / denom;
        const int barsAfter = currentBarQuarters > 0.0
            ? static_cast<int> (std::floor ((targetQuarter - startQuarter) / currentBarQuarters))
            : 0;
        position.bar = std::max (1, bar + barsAfter);
        position.beats = beats;
        position.denominator = denom;
        const double within = std::max (0.0, targetQuarter -
            (startQuarter + barsAfter * currentBarQuarters));
        const double beatQuarters = 4.0 / denom;
        position.beat = beatQuarters > 0.0
            ? std::clamp (static_cast<int> (std::floor (within / beatQuarters)) + 1, 1, beats)
            : 1;
        return position;
    }
    std::vector<BarMark> bars;
    // 上限就是查询时刻本身：buildBars 逐小节推进到 seconds 就停，所以代价与
    // 「播放到第几小节」成正比，而不是与曲长成正比。
    buildBars (seconds, seconds + 1e-6, 0, 60.0 / grid.bpm, grid.beats, grid.denominator,
               grid.effectiveChanges (), bars, grid.effectiveMeasures (),
               grid.effectiveTempos ());
    for (const auto& bar : bars)
    {
        if (bar.startSec > seconds + 1e-8) break;
        position.bar = bar.number;
        position.beats = bar.beats;
        position.denominator = bar.denom;
        position.beat = 1;
        for (size_t i = 0; i < bar.beatOffsets.size (); ++i)
            if (bar.startSec + bar.beatOffsets[i] <= seconds + 1e-8) position.beat = static_cast<int> (i) + 1;
    }
    return position;
}

} // namespace ap
