# MuseSync for MuseScore 3 — 架构与限制

本版本只支持官方 MuseScore 3.6.2 的独立伴奏播放器路线。安装包不修改、不替换、
不注入 `MuseScore3.exe`，也不包含其它 MuseScore 宿主二进制。

## 为什么需要两个进程

MuseScore 3 不加载 VST/VST3，QML 插件 API 也没有实时 transport、播放位置或
音频回调。因此不存在与 MuseScore 4 VST3 完全相同的进程内接口。MuseSync 使用
两个配合运行的组件：

* `MuseSyncMS3.qml` 与 `MS3Snapshot.js` 位于 MuseScore 3 进程内，只发布谱面
  速度、拍号、小节和选区，并接受跳转请求。
* `MuseSync-MuseScore3.exe` 是独立播放器，负责界面、音频解码、变调、同步和
  WASAPI 输出。

两部分之间使用带版本号的 INI 文件通信。播放器不依赖 MuseScore 4 的 VST3 SDK
宿主接口，也不会尝试第二套进程内音频图。

## 数据路径

```text
MuseScore 3.6.2
  ├─ QML Bridge ── 谱面/速度/拍号/选区 ──→ 后台桥接 worker
  └─ 状态栏 小节:拍:刻度 ── UIA MTA ──→ 播放位置观测
                                              │
                                              ▼
                                  MuseSync 后端统一时间轴
                                              │
                                              ▼
                              独立 WASAPI 音频线程 / 播放器界面
```

桥接文件：

| 文件 | 方向 | 用途 |
|---|---|---|
| `MuseSyncMS3.ini` | 插件 → 播放器 | 谱面、速度、拍号和小节元数据 |
| `MuseSyncMS3Heartbeat.ini` | 插件 → 播放器 | 插件存活心跳 |
| `MuseSyncMS3Position.ini` | 插件 → 播放器 | 当前选区及停顿位置 |
| `MuseSyncMS3Commands.ini` | 播放器 → 插件 | 带命令 id 的跳转请求 |
| `MuseSyncMS3CommandResult.ini` | 插件 → 播放器 | ACK、实际 tick 和失败原因 |
| `MuseSyncMS3Transport.ini` | 播放器 → 插件 | Stop 与异步 seek 的代数协作 |

## 为流畅度做的处理

### 桥接读取

谱面快照和选区由专用后台 worker 每 250 ms 读取。UI 线程只消费不可变快照，
不会因为大谱面、磁盘繁忙或杀毒扫描而阻塞。同一 UI 帧内的多个调用共享同一份
`HostTimeline`，到下一帧才重新取最新状态。

FileIO 会先截断再写入。读取端对短暂空文件有宽限，不会把一次撕裂读取解释成
120 BPM、4/4 或位置归零；真正断开的桥接会在 15 秒租约后失效。

### UIA 与音频跟随

播放位置来自 MuseScore 状态栏，由独立 MTA 线程轮询并通过无锁邮箱发布给 UI。
状态栏是阶梯读数，播放器只在开始、真实回跳或成功 ACK 的跳转时重新定位；
连续播放由音频设备时钟推进，不对每次 20 Hz 数值变化做微 seek。

暂停和跳转走统一状态：

* 旧音频包在 WASAPI 提交前经过命令和 seek revision 双重检查；
* 停止、跳转或源切换与渲染竞争时，整块旧样本以静音释放；
* 延迟 ACK 到达后只恢复精确目标一次，不重新从头播放；
* 自然结束会进入粘性静音保持，陈旧的 Play 读数不能重播；
* 快速多次暂停、拖动和恢复通过最新目标合并，不排队执行过期跳转。

### 输出缓冲

输出采用事件驱动共享模式 WASAPI、专用 MTA 音频线程和 MMCSS。基础队列至少
60 ms 且不少于四个设备周期，容量允许时多留一个设备周期，并在连续低队列事件
出现时自适应补足。外接 USB/DAC 的晚唤醒因此不会直接形成爆音或变调。

伴奏只在正常连续状态按原速播放；重采样只处理设备采样率差异。播放暂停后输出
不可闻并清空旧队列，恢复时从当前确认的谱面坐标预装，而不是复用上一段音频。

### 界面

播放器复用 MuseScore 4 版编辑器布局、主题、DPI 缩放和紧凑窗口逻辑。波形、
小节网格和拍号带只在内容变化时重绘，画刷和字体按 DPI 缓存，避免每帧创建 GDI
对象。窗口尺寸、位置、主题、同步参数和上次媒体会自动恢复。

## 支持范围

支持：

* Windows 10 / 11 x64；
* 官方 MuseScore 3.6.2；
* 本地音频与视频伴奏；
* 速度、拍号、小节结构、选区、暂停、恢复和播放器发起的跳转；
* 独立默认播放设备及共享模式采样率转换。

不支持：

* 与 MuseScore 4 VST3 等价的宿主内 Audio Processor 回调；
* 未经 UIA 可用的逐采样谱面位置；
* 保证每个第三方主题、屏幕阅读器状态或 MuseScore 3 衍生构建都能读取按钮和
  状态栏；
* 绕过 MuseScore 3 本身修改或注入其内部 `Seq`。

## 安装

1. 关闭 MuseScore 3。
2. 运行 `MuseSync-MuseScore3-Setup-<版本>-Windows-x64.exe`。
3. 确认 MuseScore 3 的「我的插件」目录，完成安装。
4. 重新打开 MuseScore 3，在「编辑 > 插件管理器」启用 `MuseSyncMS3`。
5. 从「插件」菜单运行一次 `MuseSyncMS3`，看到已连接提示。
6. 从开始菜单或桌面打开 MuseSync 播放器，载入伴奏并开启「跟随谱面」。

便携包的 `MuseScore3-Bridge` 文件夹包含同样的两个插件文件。替换旧版时两个文件
必须一起更新，不能只换 `MuseSyncMS3.qml`。

播放器设置保存在 `%LOCALAPPDATA%\MuseSync\MuseSync-MuseScore3.ini`。

## 验证

离线回归覆盖快照解码、FileIO 撕裂、选区宽限、延迟 ACK、停止不重播、连续
两分钟无 corrective seek、自然结束、WASAPI 命令竞态、UIA 邮箱失效和 QML
协议。自动化测试不启动真实 MuseScore、GUI 或声卡；最终听感、缓冲和持续稳定性
仍应在目标电脑、目标音频设备和实际谱面上检查。
