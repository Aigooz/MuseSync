# MuseSync for MuseScore 3 2.6.0

本版面向官方 MuseScore 3.6.2，保留独立的 `MuseSync-MuseScore3.exe` 加 QML
桥接路线。安装包不会修改、替换或注入 `MuseScore3.exe`，也不再随包提供进程内
宿主补丁或配对二进制说明。

## 同步与稳定性

- QML 谱面元数据与选区改由专用后台 worker 读取，UI 线程不再轮询 INI。
- 同一 UI 帧只使用一份不可变 `HostTimeline`；下一帧自动取得最新停止状态。
- 后端成为选区、播放位置和音频 seek 的唯一状态机，删除 GUI 的第二套解析。
- 修复 FileIO 截断造成的瞬时空快照，速度和拍号不会再跳回 120 BPM、4/4。
- 修复新工程首轮快照与选区 session 的握手窗口，停止位置可以立即生效。
- 延迟 seek ACK、真实 Stop 和旧 Play 读数按 generation 排序，Stop 后不重播。
- 选区短暂消失时保留最后确认的停止坐标；桥接真正断开后才进入失效状态。
- 文件音频和浏览器视频都会传播真实结束状态；结束后陈旧 Play 不能从头重播。

## 音频性能

- WASAPI 保持事件驱动共享模式、专用 MTA 线程和 MMCSS。
- 基础队列至少 60 ms，且不少于四个设备周期；外接设备晚唤醒时自适应增加一个
  设备周期，正常状态不永久增加延迟。
- 停止、跳转和渲染发生竞态时整块旧音频包以静音释放，不会把过期样本送入设备。
- 共享模式队列会作为谱面跟随前瞻的一部分，减少外接设备听到的持续伴奏滞后。
- 连续播放由音频设备时钟推进。状态栏 20 Hz 阶梯读数不会触发微 seek 或变速。
- 播放器不再探测或启动其它音频图，正式 Exe 始终走单一路径。

## 界面与资源

- 修复独立播放器复用编辑器时的小窗/折叠逻辑和 DPI 重建。
- 字体按每显示器 DPI 选择，顶层窗口缺少 `WM_DPICHANGED` 时会显式转发。
- 波形、小节网格、拍号带和常用 GDI 画刷持续缓存，减少播放时整块重绘与分配。
- 缩小比赛窗口时会强制保持参数区最小布局，不再裁掉右侧按钮。
- 播放器 Exe、窗口标题栏和快捷方式统一使用 MuseSync 图标。

## 已验证

- `musesync_ms3_snapshot_test`
- `musesync_ms3_playhead_test`
- `musesync_ms3_timeline_test`
- `musesync_ms3_audio_out_test`
- `musesync_ms3_backend_test`
- `tests/video_script_test.cjs`

后端测试覆盖 173 BPM、7/8、节拍变化、选区宽限、延迟 ACK、Stop 不重播、
120 秒连续播放、自然结束和 WASAPI 命令竞态。离线测试不启动 MuseScore、GUI
或真实声卡，因此外接 DAC 的实际缓冲、驱动唤醒和长时间听感仍需实机确认。

## 已知边界

MuseScore 3 没有 VST3 或宿主音频回调。官方 3.6.2 的播放状态和位置只能从窗口、
状态栏和 QML API 获取。本版通过 UIA、后台缓存和音频时钟尽可能接近 MuseScore 4
的使用体验，但无法在架构上获得与 MuseScore 4 VST3 完全相同的采样级 transport。
第三方 UI 主题、屏幕阅读器配置和非标准 MuseScore 3 构建仍可能改变可读取的
状态文本。

## 安装

1. 退出 MuseScore 3。
2. 运行 `MuseSync-MuseScore3-Setup-2.6.0-Windows-x64.exe`，选择 MuseScore 3
   的插件目录。
3. 打开 MuseScore 3，在插件管理器启用并运行一次 `MuseSyncMS3`。
4. 打开桌面上的 MuseSync 播放器，载入伴奏并开启「跟随谱面」。

安装器会覆盖旧播放器和同名的两个桥接文件。便携包位于
`MuseSync-MuseScore3-2.6.0-Windows-x64.zip`。
