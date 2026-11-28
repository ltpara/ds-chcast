# 音频采集时间戳与延迟处理下的 AEC 对齐

日期：2026-11-28；分支：`codex/complete-workspace-2026-11-20`；未提交/推送。

后续已补齐设备关闭/明确采集不连续时的 Opus 半包与采集器发送队列清理，见[采集恢复边界记录](audio-capture-boundaries-2026-11-28.md)。下文保留本轮时间戳修复的独立证据。

## 问题与实现

承接[查看端播放参考](viewer-playback-reference-2026-11-28.md)，本轮核对真实采集代码。WASAPI 麦克风和 loopback 两条路径都没有读取 `GetBuffer` 的 QPC 时间戳，使用处理时刻减去包长估算采集时间；DSP 也按处理时刻读取参考。线程迟到或连续排空积压包时，采集内容与播放参考错位。重采样器保留的样本也没有计入输出起点。

修复范围：

1. 两条采集路径读取每包首帧的 QPC 位置，以附近采样的 QPC/steady-clock 对换算到播放参考使用的时钟，不假设两个时钟的起点相同。100 ns 单位和原始计数频率分别处理。旧包保留原始年龄，不重新标成“刚采到”。
2. `TIMESTAMP_ERROR`、缺失/不合理时间或时钟配对期间超过 2 ms 的调度停顿，使用既有处理时刻回退，不把猜测的时间传给 DSP。这个回退保持可用，但不提供精确 AEC 对齐保证。
3. 转换前读取 `swr_get_delay(..., 48000)`，按保留样本量修正重采样后 PCM 起点；输出帧数决定其微秒级结束时刻。编码时间使用修正后的起点，DSP 使用采集块结束时刻。
4. `AudioPreprocessor::process` 和参考读取新增可选 `capture_end_us`，旧调用仍可用。每个 10 ms DSP 帧按其在采集块中的位置回看，跨 317 样本等不整帧输入仍保持采样位置。采集时间前跳/倒退超过 2 ms、定时/回退模式切换时重置持有的部分帧，避免拼接不连续音频。
5. WASAPI `DATA_DISCONTINUITY` 时重置 DSP、重采样历史并恢复淡入。参考环中缺少对应 timestamp 的区间现在报告 underrun，不能把缺口当作完整有效的静音参考。

代码位于 `include/chast/audio.h`、`src/audio/audio_dsp.cc`、`wasapi_mic.cc`、`wasapi_capture.cc`、`wasapi_common.h`，新增纯换算辅助 `src/audio/capture_timing.h` 和 `tests/audio_capture_timing_test.cc`。传输字段/协议版本不变。

## 依据与失败基线

本机通过指定 SOCKS5 读取 Microsoft 的 `IAudioCaptureClient::GetBuffer` 文档，副本 `build/capture-getbuffer-reference.html`；核对首帧 QPC 是换算后的 100 ns 单位、timestamp-error/discontinuity 标志语义。重采样延迟依据当前依赖头文件 `D:/vcpkg/installed/x64-windows-static/include/libswresample/swresample.h` 中 `swr_get_delay` 的输入/输出采样时基约定。

新增 DSP 回归先保留旧处理行为：**7 条失败断言，3.47 秒**，证据 `build/capture-timing-before-build-20261128.log`、`capture-timing-before-tests-20261128.log`。两种分块的回声抑制均为 0.03 dB，参考读取不足；整帧双讲相关性 0.776。该基线先引入可选参数但不使用，以验证旧处理时刻逻辑确实无法满足采集时间语义。

新增测试使用逻辑采集时间轴，参考提前交付 60/170 ms 交替变化；每包与按样本同步推进的独立 oracle 比较输出。317 样本路径的双讲对照经过相同的部分帧缓冲，避免把已有输出延迟当成语音失真。

接线初次构建因测试局部变量 `far` 与 Windows 宏重名失败，已重命名为 `far_pcm`；日志 `build/capture-timing-wired-build-20261128.log` 保留。这是测试编译问题，不计为产品失败基线。

补入实际 QPC 配对测试后，首次最终构建因新测试目标缺少项目头文件依赖失败；已让其链接 `chast.audio` 取得完整依赖。失败日志 `build/capture-timing-final-build-20261128.log` 保留，不计为已执行 CTest。

## 已有专项证据

- 接入采集时间后的 DSP 和换算专项 **2/2 PASS，3.84 秒**：`build/capture-timing-resample-tests-20261128.log`、`capture-timing-resample-details-20261128.log`。
- 480 / 317 样本分块与逻辑 oracle **逐样本一致**；ERLE 分别 **27.29 / 27.28 dB**，按相同输出缓冲对齐后的双讲相关性均为 **0.999**。两种情况参考 underrun 为零；前跳/倒退清除旧部分帧、参考空洞报告不足均通过。
- 真实 libswresample 的 **44.1 / 96 kHz → 48 kHz**，每种 120 包交替 317/1000 输入样本，输出起点相对累计样本时钟最大误差均为 **11 μs**（门槛一个输出样本，22 μs）；重置后内部历史归零。没有打开音频设备。
- 纯时间换算覆盖不同 QPC 频率/时钟起点、积压包间距、旧包年龄、未来/缺失时间及部分输出帧；后续补入实际 Windows QPC 配对和 timestamp-error 标志回退检查，纳入最终批次。

## 最终验证

- Windows Release **106.0 秒通过**：`build/capture-timing-flutter-release-20261128.log`，保留已有 LNK4098/LNK4199 及主机宏重定义/getenv 告警。
- 最终原生 **12/12 PASS，62.60 秒**：`host_voice` 2.26 秒、`audio` 0.07 秒、`audio_dsp` 3.71 秒、`audio_capture_timing` 0.03 秒、`quic_microphone_reference` 0.07 秒、`viewer_session_isolation` 3.84 秒、`viewer_media_lifecycle` 15.78 秒、`viewer_media_device_updates` 3.49 秒、`viewer_audio_output_recovery` 7.89 秒、`viewer_voice_output` 9.40 秒、`viewer_playback_reference` 8.32 秒、`viewer_audio_video_isolation` 7.57 秒。
- 最终构建、概要与完整输出：`build/capture-timing-final-fixed-build-20261128.log`、`capture-timing-final-tests-20261128.log`、`capture-timing-final-details-20261128.log`。实际 Windows QPC 配对/错误标志回退及真实重采样测试均通过，原有媒体生命周期、播放恢复和语音参考继续通过。
- 实际双标签合成音频/awake lease **11.19 秒 PASS**：静音隔离、持续解码、首断保留兄弟租约及末断释放通过。证据 `build/native-runtime-20261128-120311-cd8dd562/acceptance.log`、`flutter-tab-audio-2175975829/` 下两个 isolation JSON，概要 `build/capture-timing-window-tests-20261128.log`。脚本内增量 Release 构建 7.9 秒通过。该项证明正常窗口音频集成，不替代真实采集包时间戳或声学验收。
- `git -c core.whitespace=cr-at-eol diff --check` 通过。

CTest 当前 **116 项**，已审核非破坏性 allowlist **74**，新增 `audio_capture_timing` 未自动加入 allowlist。本轮未改 Dart，未重跑 Flutter widget/静态分析或全量发布门禁。

复跑：

```powershell
cmake --build build/root --config Release --target chast-viewer-probe chast-audio-dsp-test chast-audio-capture-timing-test chast-audio-codec-test chast-host-voice-test chast-quic --parallel 4
ctest --test-dir build/root -C Release -R '^(audio|audio_dsp|audio_capture_timing|host_voice|quic_microphone_reference|viewer_(session_isolation|media_lifecycle|media_device_updates|audio_output_recovery|voice_output|playback_reference|audio_video_isolation))$' --output-on-failure
```

## 剩余边界

证据包括实际 Windows 单调时钟、实际重采样库、合成 DSP 信号和已有真实 QUIC/内存音频端点回归；不包含真实 WASAPI 采集包、驱动 timestamp-error/热插拔、扬声器/麦克风声学链路。采集时间精度仍取决于设备驱动及时间戳有效性；回退路径和参考 500 ms 停滞保护保留。

物理音质/双讲/降噪听感、混合显示与电源、C04 应用互通及双机仍待。双机后置；H01/账号安全治理及标签关闭历史退出问题保持原分工。未安装服务、修改 ProgramData/防火墙/系统安全设置，也未实际录音、播放或注入远端 OS 输入。
