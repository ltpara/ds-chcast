# 共享系统声音在采集恢复时清理各连接缓存

日期：2026-11-28；分支：`codex/complete-workspace-2026-11-20`；未提交/推送。

## 问题与实现

承接[采集端半包和队列清理](audio-capture-boundaries-2026-11-28.md)。`SharedLoopback` 为每个连接保存独立队列；底层 WASAPI 设备关闭或发生明确采集不连续时，清理底层队列不会移除已分发到慢连接的旧包。即使设备还没有恢复，慢连接仍可继续取出这些包。

另一个问题是旧包排空速度：共享层一次取到过期包就返回 false，转发线程因而再等待 5 ms，尽管底层队列后方已经有新音频。设备恢复后的过期队列会增加不必要的等待。

本轮修改：

1. `EncodedAudio::capture_generation` 和 `ILoopbackCapture::capture_generation()` 标记本地采集代次。普通固定源默认为零；WASAPI loopback 在设备关闭/明确采集不连续时，与队列清理持有同一把锁并发布新代次，之后入队的包带新标记。代次不是设备恢复次数，重复的缓存失效也可以推进代次，但空队列不会重复计算丢包。
2. 共享层观察到代次改变时清空全部订阅者的旧队列，即使还没有新音频包。每个连接只增加自己丢弃的队列包计数；停止的订阅者不参与后续分发，正常兄弟连接继续使用同一个底层采集器。
3. 在底层取包前后重新观察代次。若恢复发生在取包过程中，返回的旧代次包被拒绝；返回的新代次包正常分发，避免笼统丢弃恢复后的首包。
4. 过期或已失效包可以在同一次读取内继续排空，读取到新包后立即返回。每次最多向底层取 32 包，避免过长地持有共享锁；超过该预算会让出，由后续轮询继续。

`AudioHeader`、协议版本和 AudioInfo 不变，新增代次仅用于本地队列，不传到网络，也不重建编解码器。原有每连接 25 包上限和 500 ms 过期门槛保持不变。采集恢复/溢出计入 `dropped`，时间过期仍独立计入 `stale_dropped`。

实现主要位于 `include/chast/audio.h`、`src/audio/capture_buffer.h`、`src/audio/wasapi_capture.cc`、`src/host/shared_loopback.cc`。麦克风没有这层共享订阅队列，沿用上一切片的清理逻辑。

## 失败基线与验证

基线先加入元数据/默认接口及用例，但尚未实现代次发布或共享层处理：**2/2 CTest 失败，13 条断言失败，0.32 秒**，其中 `audio` 2 条、`shared_loopback` 11 条。旧编解码与原有共享队列三场景仍通过。日志 `build/shared-capture-generation-before-build-20261128.log`、`shared-capture-generation-before-tests-20261128.log`；基线中尚未使用的 generation 参数告警随实现消除。

初次修复后的两个专项 **2/2 PASS，0.30 秒**：`build/shared-capture-generation-fixed-tests-20261128.log`。

后续补足恢复后首包和长队列让出检查，两个专项 **2/2 PASS，0.31 秒**：`build/shared-capture-generation-race-build-20261128.log`、`shared-capture-generation-race-tests-20261128.log`、`shared-capture-generation-race-details-20261128.log`。新增五个场景：

- 双订阅者中的快连接提前分发两包，慢连接保留副本；设备中断后未生成新包也须清空旧副本，之后两者收到相同的新包；单个停止/重新启动不影响兄弟连接，不重新创建源。
- 中断发生在底层已取出旧包后、共享层接收前：拒绝旧包，准确计算各连接损失，并继续取得新包。
- 中断发生在底层取出包之前：接受返回的新代次首包，只统计原先队列中的损失。
- 六个已过期包之后紧跟新包：一次共享读取直接返回新包，六个过期包全部计入 stale。
- 96 个过期包之后的新包：第一次读取须让出共享锁，后续有限次轮询仍能取得新包，丢包分类不变。

`audio` 同时验证清队列时发布新代次、空队列边界也推进代次，原有 Opus 半包/预测状态和 flush 终态回归继续通过。这些用例通过可控内存源，在真实 `SharedLoopback` 取包函数中确定性触发恢复时序；不构成真实驱动热插拔证据。

## 最终关联验证

- 原生相关目标构建通过，关联 **14/14 CTest PASS，63.22 秒**。包括 `audio`、`shared_loopback`、`audio_forwarder`、`audio_dsp`、`audio_capture_timing`、`host_voice`、`quic_microphone_reference`，以及七个查看端会话/媒体生命周期/设备更新/播放恢复/语音/播放参考/音视频隔离场景。
- 构建、测试概要和完整断言输出分别位于 `build/shared-capture-generation-final-build-20261128.log`、`shared-capture-generation-final-tests-20261128.log`、`shared-capture-generation-final-details-20261128.log`。
- Windows Release **94.2 秒通过**，日志 `build/shared-capture-generation-flutter-release-20261128.log`；保留已有 LNK4098/LNK4199 及主机宏重定义/getenv 告警。`git -c core.whitespace=cr-at-eol diff --check` 通过。
- CTest 注册总数 **116**、已审核非破坏性 allowlist **74**，新增断言加入既有 `audio` 和 `shared_loopback`。本轮未改 Dart，未重跑 widget/静态分析、窗口专项或全量发布门禁，不将此前窗口证据记为本轮新验证。

复跑：

```powershell
cmake --build build/root --config Release --target chast-viewer-probe chast-audio-dsp-test chast-audio-capture-timing-test chast-audio-codec-test chast-audio-forwarder-test chast-shared-loopback-test chast-host-voice-test chast-quic --parallel 4
ctest --test-dir build/root -C Release -R '^(audio|audio_forwarder|shared_loopback|audio_dsp|audio_capture_timing|host_voice|quic_microphone_reference|viewer_(session_isolation|media_lifecycle|media_device_updates|audio_output_recovery|voice_output|playback_reference|audio_video_isolation))$' --output-on-failure
```

## 验收边界与后续

本轮保证共享层观察到采集恢复后不再交付其缓存中的旧包。已经从共享读取器返回给转发线程、进入传输或接收端队列的包不能被本地代次撤回；现有传输/播放时效机制继续负责这些范围。

物理设备中断/热插拔、真实麦克风/扬声器声学和听感、C02 显示/电源、C04 真实应用互通及双机仍待；双机后置。H01/账号安全治理与历史标签关闭退出问题保持原分工。本轮未安装服务、修改 ProgramData/防火墙/系统安全设置，未实际录音、播放或注入远端 OS 输入。
