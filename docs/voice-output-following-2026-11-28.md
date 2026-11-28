# 语音通话输出设备跟随与故障恢复

日期：2026-11-28；分支：`codex/complete-workspace-2026-11-20`；未提交/推送。

后续已补语音/系统声音的实际播放 AEC 参考和默认时间对齐，详见[播放参考记录](viewer-playback-reference-2026-11-28.md)。本文保留输出设备跟随的阶段证据。

## 问题与实现

承接[音频设备恢复](audio-device-recovery-2026-11-28.md)，核对语音独立播放器。原实现只在通话接通时读取系统音频使用的设备：没有系统声音时，预选输出无法传给语音；通话中切换输出也不会重建语音播放器。慢工厂返回后可能启动旧设备，本地播放失败还可能清除查看端通话状态而没有停止主机采集。仅开放语音时，界面也缺少可用的输出选择入口。

本轮完成：

1. 语音播放器直接读取会话保存的输出选择和选择代次。接通前预选、通话中切换均生效；慢工厂返回及启动前复查请求、权限、会话与输出代次，旧结果不能覆盖新选择。
2. 设备切换只重建本地播放器，保留已建立通话及解码器。所选设备创建失败时尝试默认输出，并报告实际设备与回退说明；两者都失败时保留可恢复状态。相同设备可显式重试，没有新选择时不循环重开。
3. 区分 `voiceEnabled`（已建立通话）与 `voicePlaybackEnabled`（本地播放可用），新增 `voiceDevice` / `voiceDeviceName`。本地输出失败时，通话继续存在，界面显示“语音输出不可用（点击结束，长按选择设备）”；点击可结束，长按可恢复。诊断快照记录 `playback_failed`、设备及播放状态。旧桥接 map 缺少播放字段时回退已有 `voiceEnabled`。
4. 主窗口和显示子窗口的语音按钮均支持长按选择输出，包括系统声音未开放时的预选；枚举返回和菜单确认仍检查对应权限与会话归属。失败时允许重试当前设备，菜单高亮使用语音实际输出。
5. 用户结束、撤权及连接终止继续清理整通电话；本地输出不可用时也能停止主机采集。失败期间持续消费并丢弃语音包，避免恢复后播放旧语音积压。系统声音静音不影响语音播放。

主要代码位于 `viewer_engine.{h,cc}`、原生/Dart bridge、主/子窗口、`remote_toolbar.dart` 和 `receiver_status_events.dart`。本轮不改变传输协议或系统默认设备。

## 失败基线与测试时序修正

| 检查 | 修复前结果 | 证据 |
| --- | --- | --- |
| 原生七种输出场景 | 12 条失败断言，31.69 秒 | `build/voice-output-before-tests-20261128.log` |
| 主/子窗口语音输出菜单 | 5/5 FAIL，长按后缺少设备入口 | `build/voice-output-ui-before-tests-20261128.log` |

最终增加两个无本地输出时的结束/撤权场景，共九种：`preselect`、`switch`、`combined`、`slow`、`initial-failure`、`render-failure`、`fallback`、`failure-stop`、`failure-revoke`。检查设备预选、独立/同时播放、快速替换慢初始化、失败重试、默认回退、静音独立及双方结束；切换/恢复过程中主机采集实例保持一个。

完善测试时发现两处即时断言不能代表异步完成：

- `build/voice-output-final-tests-20261128.log`：五项既有回归通过，新增语音项在语音已切换后立即检查系统声音，失败一条。语音在会话循环中处理两次、系统播放处理一次，不保证同一时刻完成；现先确认系统声音在第一设备启动，再有界等待第二设备启动及状态更新。
- `build/voice-output-settled-tests-20261128.log`：前两轮通过，第三轮在播放器已启动而状态快照尚未更新时失败一条。现在分别确认播放器启动和最终设备快照。两次修正仅改探针，等待上限仍为 4 秒；没有通过重试隐藏失败，原失败日志保留。

## 验证结果

- Flutter 六文件 **123/123 PASS**，包括状态模型、主/子窗口媒体归属、输出失败重试及结束、菜单、显示偏好和诊断快照：`build/voice-output-flutter-final-tests-20261128.log`。本地化 **7/7 PASS**：`build/voice-output-l10n-tests-20261128.log`；`flutter analyze --no-pub` 无问题：`build/voice-output-analyze-20261128.log`。
- 五项既有原生回归全部通过：`viewer_session_isolation` 3.79 秒、`viewer_media_lifecycle` 15.42 秒、`viewer_media_device_updates` 3.40 秒、`viewer_audio_output_recovery` 7.65 秒、`viewer_audio_video_isolation` 7.60 秒。日志为上述 `voice-output-final-tests-20261128.log` 及 `voice-output-final-details-20261128.log`；该批次新增语音项失败，不能把整个批次写成 6/6 PASS。
- 修正异步断言后，九场景 `viewer_voice_output` 连续 **3/3 轮 PASS**，分别 10.04 / 9.46 / 9.42 秒，总计 28.98 秒。构建、概要和三轮完整输出：`build/voice-output-verified-build-20261128.log`、`voice-output-verified-tests-20261128.log`、`voice-output-verified-details-20261128.log`。
- CTest 新增 `viewer_voice_output`，当前共 **114 项**；已审核非破坏性 allowlist 保持 **74**。本轮按专项执行，没有运行全量发布门禁。
- Windows Release 构建 **86.2 秒通过**：`build/voice-output-flutter-release-20261128.log`。保留既有 LNK4098/LNK4199 告警。
- 实际 `-Flutter -MultiWindowAudio` **10.90 秒 PASS**：双标签静音互不串用、持续解码、首断保留兄弟 awake lease、末断释放全部租约。证据为 `build/native-runtime-20261128-112833-a187ab67/acceptance.log` 和 `flutter-tab-audio-4161973328/` 下两个 isolation JSON；概要 `build/voice-output-window-tests-20261128.log`，脚本内增量 Release 构建 7.9 秒通过。该项验证正常音频集成，不等于实际语音菜单或物理设备端到端验收。

复跑原生专项：

```powershell
cmake --build build/root --config Release --target chast-viewer-probe --parallel 4
ctest --test-dir build/root -C Release -R '^viewer_voice_output$' --repeat until-fail:3 --output-on-failure
```

## 验证边界与下一步

原生探针使用真实本机 QUIC/HostServer/ViewerEngine，视频为本机桌面，语音和系统声音均为合成静音 Opus 源，采集与播放端点是内存实现。慢初始化门闩超时计失败且清理时总会释放。没有打开真实麦克风/扬声器、修改服务/ProgramData/防火墙、改变系统默认设备或注入远端 OS 输入。

“保留通话并恢复本地播放”是本轮明确的产品行为；主机麦克风在本地输出失败期间继续工作，界面保持可见故障和结束入口。工厂创建仍不能强制中断，Stop 可能等待慢工厂返回；本轮没有测量物理设备启动延迟、音质、AEC/降噪声学效果或热插拔。

后续继续 C03 真实音频/显示/电源与 C04 应用互通验收；物理设备、真实辅助技术及双机证据仍待。双机继续后置，H01/账号安全治理保持既有分工，历史标签关闭退出问题仍未关闭。本轮代码和记录保留在工作区，未提交/推送。
