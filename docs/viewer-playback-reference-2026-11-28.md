# 查看端实际播放参考与 AEC 时间对齐

日期：2026-11-28；分支：`codex/complete-workspace-2026-11-20`；未提交/推送。

后续已补采集侧 QPC 时间、重采样历史补偿与延迟处理下的 AEC 读取，见[采集时间记录](audio-capture-timing-2026-11-28.md)。本文保留播放参考及默认延迟修复的阶段证据。

## 本轮发现与修复

承接[语音输出设备跟随](voice-output-following-2026-11-28.md)，继续检查 C03 的麦克风/下行参考联动。确认两项问题：

1. 查看端在系统声音解码并入队时就把 PCM 写入 AEC 参考；队列后续丢弃、启动收集或端点重建中未实际播放的数据也会成为参考。语音通话的独立播放器则完全没有参考回调。系统声音静音/停止还会整体停用参考，无法支持并行语音。
2. `AudioDspConfig` 默认额外回看 120 ms，原注释用于补偿播放队列和设备缓冲。但 `render_sink` 给出的时间已经是端点实际预定发声时间，包含上述缓冲，再回看会让短延迟声学回声领先于参考。

修复行为：

- 系统声音和语音播放器都使用既有 `AudioPlayerConfig.render_sink`。原生 WASAPI 播放器仅在 `ReleaseBuffer` 成功后发回实际接受的 PCM 和 audible timestamp；查看端删除解码及丢包补偿入队阶段的直接参考写入。
- 每个播放器有独立 `PlaybackReferenceSource`，两路共享会话内的 `AudioReference` 时间轴，通过 acquire/release 平衡引用。实际同一时刻播放的单/双声道 PCM 按原有参考逻辑混合。
- 系统声音静音只停用自己的来源；取消静音恢复该来源。语音结束、播放失败、设备替换和会话停止都先停用对应来源，再停止播放器。来源锁串行化写入与停用，退役播放器保留的迟到回调不能污染新播放器的参考。
- 打开/启动失败及过期初始化不取得参考引用；最后一个来源释放后清空历史。会话退出显式停止剩余系统播放器，避免参考与播放器拖到局部变量析构才结束。
- DSP 默认额外延迟改为 **0 ms**，200 ms 自适应回声滤波长度保持不变。需要额外校准的调用者仍可显式设置 `reference_delay_ms`；原有显式 120 ms 合成测试继续保留。该默认值同时作用于查看端麦克风、主机麦克风及 loopback DSP，相关主机回归纳入本轮验证。

代码范围：`app/windows/viewer/viewer_engine.cc`、`include/chast/audio.h`、`src/audio/audio_dsp.cc`（说明）、`tools/viewer_probe.cc`、`tests/audio_dsp_test.cc` 与 CMake 注册。

## 失败基线与初步结果

| 验证 | 修复前 | 修复后初步证据 |
| --- | --- | --- |
| 查看端播放参考五场景 | **22 条失败断言**，8.39 秒 | `viewer_playback_reference` 8.54 秒 PASS；连同既有 `audio_dsp` 共 2/2 PASS、11.40 秒 |
| 默认时序下 20 ms 合成声学回声 | **2 条失败断言**；ERLE 0.03 dB，双讲相关性 0.776 | ERLE **27.29 dB**，双讲相关性 **0.994**；DSP 全项 PASS、3.00 秒 |

原生参考基线与修复日志：

- `build/playback-reference-before-build-20261128.log`、`playback-reference-before-tests-20261128.log`、`playback-reference-before-details-20261128.log`。
- `build/playback-reference-fixed-build-20261128.log`、`playback-reference-fixed-tests-20261128.log`、`playback-reference-fixed-details-20261128.log`。
- 默认延迟的失败与修复：`build/playback-reference-delay-before-tests-20261128.log`、`playback-reference-delay-fixed-tests-20261128.log`、`playback-reference-delay-fixed-details-20261128.log`。原显式 120 ms 回声测试 ERLE 28.31 dB；新的默认值下立体声整帧/317 样本分块分别为 22.93 / 27.67 dB，均满足既有 20 dB 门槛。

五种 ViewerEngine/HostServer 真实 loopback 场景为 `system`、`voice`、`combined`、`open-failure`、`start-failure`。探针把“队列接受”和“端点实际播放”分开：合成静音传输只推进队列，显式回调脉冲才代表播放。检查未播放 PCM 不进入参考、两路混合、静音/恢复、运行中失效、打开/启动失败、输出替换、迟到回调及最终释放。每次脉冲等待上一段 100 ms 参考离开读头，再使用同一 timestamp 验证混合；首次 timed render 建立毫秒级 origin 后等待 2 ms 再读，避免读取尚不存在的前一帧。

新增短回声 DSP 用例以确定性的逻辑采样时钟、20 ms 两抽头回声和一秒双讲验证默认参数，沿用 **ERLE ≥20 dB / 相关性 ≥0.9** 门槛。它证明默认参考时序和 DSP 算法的合成效果，不是物理声学、WASAPI 捕获时间戳或实际用户语音的测量。

## 最终验证

- 原生 **10/10 PASS，63.83 秒**：`host_voice` 2.34 秒、`audio_dsp` 3.04 秒、`quic_microphone_reference` 0.07 秒、`viewer_session_isolation` 4.09 秒、`viewer_media_lifecycle` 17.51 秒、`viewer_media_device_updates` 3.71 秒、`viewer_audio_output_recovery` 7.67 秒、`viewer_voice_output` 9.42 秒、`viewer_playback_reference` 8.30 秒、`viewer_audio_video_isolation` 7.56 秒。
- 构建、概要和完整持久输出：`build/playback-reference-final-build-20261128.log`、`playback-reference-final-tests-20261128.log`、`playback-reference-final-details-20261128.log`。新增参考五场景零失败；原有生命周期、设备恢复、语音输出和主机参考回归继续通过。
- Windows Release **115.9 秒通过**：`build/playback-reference-flutter-release-20261128.log`，保留已有 LNK4098/LNK4199 以及主机宏重定义/getenv 告警。
- 实际双标签合成音频/awake lease **10.78 秒 PASS**：静音互不串用、持续解码、首断保留兄弟租约及末断释放均通过。证据 `build/native-runtime-20261128-114355-c3504c98/acceptance.log` 和 `flutter-tab-audio-2880240334/` 下两个 isolation JSON；概要 `build/playback-reference-window-tests-20261128.log`。脚本内增量 Release 构建 7.9 秒通过。该项证明正常窗口音频集成，播放参考和合成 DSP 效果分别由上述原生测试证明。
- `git -c core.whitespace=cr-at-eol diff --check` 通过。

CTest 当前共 **115 项**，已审核非破坏性 allowlist 仍为 **74**。本轮新增专项不自动加入 allowlist，没有运行全量发布门禁。Dart 代码本轮未改，沿用上一轮相关 123 项和本地化 7 项结果，不冒称重跑。

复跑：

```powershell
cmake --build build/root --config Release --target chast-viewer-probe chast-audio-dsp-test chast-host-voice-test chast-quic --parallel 4
ctest --test-dir build/root -C Release -R '^(audio_dsp|host_voice|quic_microphone_reference|viewer_(session_isolation|media_lifecycle|media_device_updates|audio_output_recovery|voice_output|playback_reference|audio_video_isolation))$' --output-on-failure
```

## 边界与剩余工作

探针使用真实本机 QUIC/主机/查看端和本机桌面视频；麦克风、系统声音和播放端点均为内存或合成实现。没有打开真实麦克风/扬声器、保存录音或向远端 OS 注入输入；没有修改服务、ProgramData、防火墙、系统默认设备或安全设置。

本项补齐参考来源与默认时间对齐，不能据此把 C03 音质标为完成。真实设备的采集延迟、播放时钟误差、回声路径、双讲/降噪听感、热插拔、混合 DPI/物理显示/电源，以及 C04 应用互通和双机仍待验收。双机后置；H01/账号安全治理和历史标签关闭退出保持原分工。
