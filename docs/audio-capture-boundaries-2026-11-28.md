# 音频采集中断后的编码半包与待发送队列清理

日期：2026-11-28；分支：`codex/complete-workspace-2026-11-20`；未提交/推送。

后续进一步清理已分发到共享采集各连接的旧队列，并覆盖取包过程中的恢复时序，见[共享采集恢复记录](shared-audio-capture-recovery-2026-11-28.md)。下文保留采集器自身半包/队列修复的独立证据。

## 问题与实现

承接[采集时间戳与 DSP 对齐](audio-capture-timing-2026-11-28.md)，继续核对设备恢复边界。麦克风和系统声音的 `close_device()` 及 `DATA_DISCONTINUITY` 分支会清理 DSP/重采样器，但 Opus 编码器中尚不足 10 ms 的 PCM、其时间起点和采集器待发送队列此前仍然保留。短中断或时间倒退可能把旧样本拼入新包；超过 100 ms 的间隔则先补齐并输出旧半包。

本轮改动：

1. `IAudioEncoder::discard_pending()` 只清除尚未编码的 PCM、偏移和采集时间起点。保留 libopus 编码器、预测状态、格式与 OpusHead；不调用编码器 reset，也不能让已经 flush 的编码器重新接受输入。
2. 新增 `src/audio/capture_buffer.h` 公共清理函数，同时丢弃采集器队列中尚未被消费者取走的编码包。队列沿用 `take_packet()` 的同一把互斥锁，丢弃的包数计入 `AudioCaptureStats.dropped`。未编码的半包不计为一个编码包。
3. 两条实际 WASAPI 路径在设备关闭和明确的采集不连续标志处调用清理函数，再沿用已有 DSP/重采样清理与淡入逻辑。编码器仍只在采集线程操作；设备关闭的重复调用和编码器尚未创建的路径均可接受。
4. 下一次输入以新的采集时间建立时间线。普通输入在没有显式边界时仍保留原有长间隔补包行为。协议字段、AudioInfo 和接收端代码未改。

这项保证针对采集端尚未交付的缓存。消费者已经取走、传输中或接收端已排队的包不在此次清理范围内；丢弃已编码包也不等于撤回 libopus 已经处理的预测历史。

## 失败基线与回归范围

基线先增加接口及回归，但让 `discard_pending()` 和公共清理函数保持空实现，以保留原有行为。`audio` 出现 **20 条失败断言，0/1 CTest 通过，0.13 秒**；原有编解码回环及丢包补偿检查继续通过。日志：

- `build/capture-boundary-before-build-20261128.log`
- `build/capture-boundary-before-tests-20261128.log`

新增回归使用真实 libopus 与合成 PCM，不打开音频设备：

- 单声道/双声道各覆盖短间隔、长间隔、时间倒退，共六组边界；先编码完整包建立预测状态，再留下 317 帧旧 PCM。
- 清理后新输入产生恰好三个 10 ms 包，首包时间来自新的采集时间，后续每包递增 10 ms。
- payload 与独立连续编码对照逐字节比较。最终对照既不接收旧半包，也不调用被测清理接口，因此还能检出误重置 libopus 预测状态。
- OpusHead 保持相同，flush 不再输出被丢弃的半包，清理不能恢复已经 flush 的编码器。
- 队列清理验证包计数、重复调用幂等、未创建编码器时仍清队列，以及清理后第一包的时间。

修复后的首轮 `audio` **1/1 PASS，0.11 秒**；日志 `build/capture-boundary-fixed-build-20261128.log`、`capture-boundary-fixed-tests-20261128.log`。

## 最终验证

- 关联原生目标构建通过，最终 **14/14 CTest PASS，63.70 秒**：`host_voice` 2.26 秒、`audio` 0.06 秒、`audio_forwarder` 0.53 秒、`audio_dsp` 3.70 秒、`audio_capture_timing` 0.03 秒、`shared_loopback` 0.18 秒、`quic_microphone_reference` 0.08 秒、`viewer_session_isolation` 3.79 秒、`viewer_media_lifecycle` 16.19 秒、`viewer_media_device_updates` 3.40 秒、`viewer_audio_output_recovery` 7.70 秒、`viewer_voice_output` 9.48 秒、`viewer_playback_reference` 8.51 秒、`viewer_audio_video_isolation` 7.60 秒。
- 构建、概要与完整断言日志分别为 `build/capture-boundary-final-build-20261128.log`、`capture-boundary-final-tests-20261128.log`、`capture-boundary-final-details-20261128.log`。
- Windows Release **92.7 秒通过**，日志 `build/capture-boundary-flutter-release-20261128.log`；保留已有 LNK4098/LNK4199 及主机宏重定义/getenv 告警。产物为 `app/build/windows/x64/runner/Release/chast_viewer.exe`。`git -c core.whitespace=cr-at-eol diff --check` 通过。
- CTest 注册总数仍为 **116**，已审核非破坏性 allowlist **74**；新增断言进入既有 `audio` 项。本轮未改 Dart，未重跑 widget/静态分析及全量发布门禁。前一切片的双标签窗口证据仍归[采集时间专题](audio-capture-timing-2026-11-28.md)，不计作本切片的新窗口验收。

复跑：

```powershell
cmake --build build/root --config Release --target chast-viewer-probe chast-audio-dsp-test chast-audio-capture-timing-test chast-audio-codec-test chast-audio-forwarder-test chast-shared-loopback-test chast-host-voice-test chast-quic --parallel 4
ctest --test-dir build/root -C Release -R '^(audio|audio_forwarder|shared_loopback|audio_dsp|audio_capture_timing|host_voice|quic_microphone_reference|viewer_(session_isolation|media_lifecycle|media_device_updates|audio_output_recovery|voice_output|playback_reference|audio_video_isolation))$' --output-on-failure
```

## 验收边界与后续

本轮使用合成信号、真实编解码库及已有非破坏性回归。实际 WASAPI 调用点经编译验证；驱动产生中断标志、物理设备热插拔与真实听感仍待实测，不能据此宣称已经完成物理恢复验收。

C03 的真实声学/设备验收、混合显示与电源、C04 真实应用互通及双机继续待办；双机后置。H01/账号安全治理和历史标签关闭退出问题保持原分工。未安装服务、修改 ProgramData/防火墙/系统安全设置，未实际录音、播放或注入远端 OS 输入。
