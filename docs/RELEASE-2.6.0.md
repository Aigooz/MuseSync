# MuseSync 2.6.0

Windows x64 正式版，同步组件 **MuseSync Bridge 1.4.0**。

## 主要更新

- 新增 **MuseSync for MuseScore 3**（面向官方 MuseScore 3.6.2）：由独立伴随播放器
  和 QML 桥接插件组成，单独安装包提供；不修改、替换或注入 `MuseScore3.exe`。
  详见 `RELEASE-2.6.0-ms3.md`。
- 引入统一的 **“Quiet Studio” 配色**：亮色、暗色、黑色和 MuseScore 四套主题改为
  中性底色 + 单一青绿强调色，尖锐的红色只保留给少量信号位，长时间盯谱更省眼。
- 主界面、悬浮条与视频小窗共用同一套颜色令牌，切换主题时观感一致。

## 稳定性与性能

- 谱面元数据改为一次性发布的共享只读快照，后台线程更新时界面不再读到
  半更新的速度、拍号和小节数组。
- 跟随、跳转和停止状态继续由单一后端时间轴统一处理，暂停后不重播、不累积漂移。
- 播放器更新检查同时识别 VST3 与 MuseScore 3 两种安装包，按自身类型读取对应
  的校验清单，下载目录结构更稳健。

## 安装

安装前保存谱面并退出 MuseScore，再运行对应安装包覆盖旧版：

- MuseScore 4 用户：`MuseSync-Setup-2.6.0-Windows-x64.exe`
- MuseScore 3 用户：`MuseSync-MuseScore3-Setup-2.6.0-Windows-x64.exe`
