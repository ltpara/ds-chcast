# 原生麦克风与语音请求生命周期

日期：2026-11-28；分支：`codex/complete-workspace-2026-11-20`。本轮未提交/推送。

后续已继续补齐麦克风配置变化代次与本地输出失败恢复，见[音频设备恢复记录](audio-device-recovery-2026-11-28.md)。本文的十二场景与 111 项 CTest 数量为当时基线；后续增加两个专项，当前共 113 项。

## 问题与修复

此前 UI 菜单已经绑定连接归属，但提交给原生的请求仍有独立的生命周期缺口：停止后的授权快照残留；设备工厂返回后直接启动；快速关闭再开启只有一个 bool，无法区分新旧请求；撤权后恢复可能被传输层合并为最后一次授权值；对端断开后，迟到的语音播放器仍可能启动。

本轮修改 `ViewerEngine`：

- 开启麦克风/语音必须满足运行中、未请求停止、Streaming 且获得授权。检查、请求写入和请求代次更新在同一状态锁内完成。关闭保持幂等，停止后也可以安全调用。
- `Stop()` 在等待线程之前撤销两类请求和授权。对端关闭及其他会话退出路径也关闭媒体入口、停止语音播放、清除最终活动状态。
- 两类请求各有代次；关闭再开启会产生新代次。旧采集器、解码器或播放器初始化返回后复查归属；过期结果释放，不覆盖新请求。最终 start 与本地取消/Stop 使用同一锁串行，工厂创建及设备停止仍在锁外。
- 启动前及音频收发循环复查传输连接、视频结束和当前麦克风权限。已有语音响应队列在取消旧请求时丢弃；尚未入队的旧响应继续由传输层 request_id 过滤。
- 撤权无条件清除 pending 请求，不再依赖采集器/通话已经 active。QUIC 客户端增加连接内的麦克风撤权计数，保留被最新权限值合并掉的撤权事件；媒体线程发现变化后先取消旧授权下的请求，再应用当前权限。恢复权限不会自行开启音频。没有修改协议报文或版本。
- 新增可注入的麦克风工厂，默认仍使用原 WASAPI 实现；测试注入内存采集器。既有播放器工厂继续复用。

## 失败证据

1. `viewer_session_isolation` 增加停止后的开启拒绝断言，原实现返回 `mic=1 voice=1`：`build/media-stop-before-tests-20261128.log`。
2. 首批八个场景（两种媒体 × 取消/替换/Stop/撤权）修复前共 **31 条失败断言**，22.73 秒：`build/media-lifecycle-before-tests-20261128.log`。修复后该专项与双会话隔离 **2/2 PASS**，12.43 秒：`build/media-lifecycle-fixed-tests-20261128.log`。
3. 再补快速撤权恢复，两种媒体出现 **4 条失败断言**，17.76 秒：`build/media-revoke-restore-before-tests-20261128.log`。补撤权计数后十个场景零失败，12.13 秒：`build/media-revoke-restore-fixed-tests-20261128.log`。
4. 对端关闭的首版夹具等待默认结束统计，导致工厂门闩超时；`build/media-peer-close-before-tests-20261128.log` **不作为产品缺陷证据**。测试主机设置 `finish_timeout_ms=200` 后，取得有效基线：语音旧播放器仍启动，**1 条失败断言**，其余场景通过，15.80 秒：`build/media-peer-close-valid-before-tests-20261128.log`。

## 最终原生验证

Release 探针和主机语音测试构建通过，保留既有 LNK4098 告警：`build/media-lifecycle-final2-build-20261128.log`。

以下 **6/6 CTest PASS**，共 **36.37 秒**：

| 测试 | 结果及范围 |
| --- | --- |
| `viewer_media_lifecycle` | 15.52 秒；十二个场景零失败：麦克风/语音各覆盖取消、关闭再开启、Stop、对端关闭、撤权、快速撤权恢复；另检查同引擎重连保持关闭、停止释放已启动端点及关闭幂等 |
| `host_voice` | 2.25 秒；原语音收发/撤权回归，加连接初始计数为零、两次撤权累计、恢复及合并通知不清掉历史的检查 |
| `viewer_session_isolation` | 4.01 秒；双引擎处理设置/录制隔离和停止后媒体开启拒绝 |
| `viewer_recording_revocation` | 4.05 秒；录制撤权、恢复不自动重录、兄弟会话保持 |
| `viewer_audio_video_isolation` | 7.66 秒；合成静音、独立播放 sink、静音/收流/重连隔离 |
| `audio_dsp` | 2.81 秒；既有 DSP 定向回归 |

概要：`build/media-lifecycle-final-tests-20261128.log`；完整输出持久副本：`build/media-lifecycle-final-details-20261128.log`。新增 `viewer_media_lifecycle` 后 CTest 共 **111 项**；已审核非破坏性 allowlist 仍为 **74 项**，本轮按审查过的专项单独运行，没有执行全量发布门禁。

复跑：

```powershell
cmake --build build/root --config Release --target chast-viewer-probe chast-host-voice-test --parallel 4
ctest --test-dir build/root -C Release -R '^(viewer_media_lifecycle|viewer_session_isolation|viewer_recording_revocation|viewer_audio_video_isolation|host_voice|audio_dsp)$' --output-on-failure
```

## 验证边界与待办

Windows Release 构建 **125.3 秒通过**：`build/media-lifecycle-flutter-release-20261128.log`。保留已有 LNK4098/LNK4199、UNICODE 宏重定义和 `getenv` 弃用告警。本轮未改 Dart，未重复上一切片已通过的 widget/analyze 批次。

实际 `-Flutter -MultiWindowAudio` **10.44 秒 PASS**：A/B 静音独立、两会话继续解码、首断保留兄弟 awake lease、末断释放全部租约。证据 `build/native-runtime-20261128-105616-c1775f75/acceptance.log` 及 `flutter-tab-audio-276846158/` 下的两个 isolation JSON。运行概要：`build/media-lifecycle-window-final-tests-20261128.log`。首轮脚本因当前进程 PATH 缺少 Flutter 未启动验收；仅为复跑进程补入 `D:\flutter\bin` 后通过，未修改系统 PATH。首轮日志 `build/media-lifecycle-window-tests-20261128.log` 保留。

该实际窗口专项验证静音和租约集成，使用合成静音源及丢弃输出的 sink；十二种麦克风/语音竞争由原生假端点探针验证，不能混称为 UI 实际麦克风验收。`git -c core.whitespace=cr-at-eol diff --check` 通过。

十二场景使用真实 ViewerEngine、loopback QUIC 和 HostServer，视频沿用本机真实桌面捕获；两端麦克风/播放器均为内存假端点，不打开实际麦克风或扬声器，也不注入 OS 输入。撤权场景在工厂阻塞期间给网络回调留出 200 ms 接收时间，工厂门闩有 10 秒超时且超时算失败，退出时始终释放门闩。

本项丢弃过期初始化结果，不提供对正在执行的 WASAPI 工厂的强制中断；Stop 仍需等待工厂返回。已经运行的端点由媒体线程收尾，不能据此声称实际设备停止延迟、可懂度、AEC/降噪声学效果或热插拔体验已经验收。

下一步继续 C03 可用设备下的真实音频、显示/电源场景和 C04 实际应用输入互通。双机后置，真实屏幕阅读器环境及历史标签关闭后退出根因仍待。本轮未修改 H01/账号安全治理、标签关闭处理或系统服务/ProgramData/防火墙配置。
