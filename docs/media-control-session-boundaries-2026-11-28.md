# 音频设备菜单与会话归属

日期：2026-11-28；分支：`codex/complete-workspace-2026-11-20`，未提交/推送。

后续已继续修复本文当时未覆盖的原生初始化取消、请求代次、停止/对端结束及撤权恢复边界；十二场景零失败，相关 CTest **6/6 PASS**，详见[原生媒体生命周期记录](native-media-lifecycle-2026-11-28.md)。下文“已提交原生命令的取消仍不是本项范围”保留为此前菜单/原子更新切片的历史范围，不表示当前原生侧仍完全未处理。

## 后续补齐：原生单项更新与一致读取

本轮进一步解决下文首轮记录保留的“最后一次轮询之后又修改设置”的覆盖窗口。此前即使菜单使用最新已轮询值，调用 `setAudioProcessing` 仍发送两个字段；另一窗口刚更新但尚未轮询到的开关会被覆盖。新增主/子窗口两个开关的菜单载荷回归，修复前 **4/4 FAIL**：`build/media-patch-before-20261128.log`。

现 Dart/MethodChannel/`ViewerEngine` 支持只更新 `aec` 或 `noiseSuppression`；菜单只发送所选字段，缺省字段由原生保留，显式提交两个字段的旧调用继续兼容。Dart 和原生均拒绝空更新，原生拒绝已提供的非 bool 字段。无需更改网络协议。

`ViewerEngine` 在状态锁内合并可选字段，并将完整组合存入一个原子位图；状态快照和麦克风采集线程均一次读取完整组合，避免两个独立原子 bool 读取出中间搭配。相同开关仍按最后一次提交生效，不同开关的并发更新不互相覆盖。已提交原生命令的取消仍不是本项范围。

验证：

- 菜单/媒体归属/显示子窗口与桥接五文件 **101/101 PASS**，含新桥接 8 项，覆盖单项 true/false、双字段兼容、空更新和拒绝返回。日志：`build/media-patch-flutter-tests-20261128.log`。
- `flutter analyze --no-pub` 无问题：`build/media-patch-final-analyze-20261128.log`。
- CMake Release 探针/DSP/子窗口访问目标构建通过。`viewer_session_isolation`、`audio_dsp`、`display_window_access` **3/3 PASS**，共 6.95 秒。新增真实双 ViewerEngine loopback 检查空更新、单项保留、64 轮并发两开关更新、4,096 次成组写入期间的 **7,859 次一致快照**、兄弟连接不变和停止后拒绝。两引擎仍完成各自录制与兄弟存活检查；没有开启麦克风。日志：`build/media-patch-native-tests-20261128.log`、`build/media-patch-native-details-20261128.log`，构建日志 `build/media-patch-native-build-20261128.log`。
- 最终 Flutter Windows Release 构建 **78.3 秒通过**，保留既有 LNK4098/LNK4199 告警。实际 `-Flutter -MultiWindowAudio` 双标签合成音频/租约隔离 **10.83 秒 PASS**。证据：`build/native-runtime-20261128-102809-41203fee/acceptance.log` 和 `flutter-tab-audio-4269480371/`。该 UI 专项验证静音和生命周期；设置并发由原生引擎回归验证，菜单字段由 widget/桥接测试验证，不混称为同一条端到端验收。

原生 loopback 的视频/录制沿用现有主机桌面路径；音频 UI 专项使用合成静音源和丢弃输出的 sink。真实麦克风音质、DSP 声学效果、物理设备切换和双机仍待；未改系统配置、H01/安全治理或标签关闭处理，未提交/推送，未跑全量发布门禁。以下为首轮归属修复的历史基线，原子合并的最新状态以本节为准。

## 问题和修复

继续 C03 媒体控制核对时，复现旧连接打开的设备菜单在换连接后仍调用当前原生接口的问题。主会话的输出设备、麦克风、AEC/降噪菜单只检查打开前的可用状态，确认时没有重验上下文/权限；静音、麦克风、语音及设备/处理设置回调也未绑定连接。旧设备枚举或命令的失败返回只检查页面 mounted，因此仍会在新连接弹错。同主机重连及旧 stop 等待期间也有旧回调入口。

另外，主菜单提交 AEC 时会同时写入菜单打开时的降噪值，覆盖其他显示窗口的后续修改。显示子窗口采用最新状态反转用户所选开关，若另一窗口已完成相同修改，会把开关翻回去。两者均应按菜单展示的值表达本次操作意图，并保留另一开关的最新状态。

本轮修改：

- `SessionPage` 的媒体回调绑定创建时的连接代次和轮询代次，执行前要求仍是原连接、live、未关闭/重连；命令及设备枚举返回再次核对归属。旧失败/列表不写入当前 UI，同一主机重连和慢 stop 期间的旧回调也拒绝。
- 工具栏 key 同时包含连接/轮询代次，使重连开始后旧菜单上下文失效。菜单返回检查 mounted 与最新可用状态，但执行仍使用原菜单的回调，不能借当前回调跨到新连接。
- 设备选择/处理设置执行前复查当前音频或麦克风权限。麦克风设备切换失败现在给当前会话反馈，静音失败不再静默丢弃；旧回执仍静默丢弃。语音待接通期间不重复提交切换。
- 主窗口和显示子窗口均仅提交所选开关的目标值，保留另一个开关的最新已轮询值；显示子窗口设备列表返回、菜单确认时补关闭/权限检查。

这不是原生媒体请求的事务取消或跨窗口原子合并：已经提交给原生的操作沿用原有执行路径，其他窗口在最后一次状态轮询之后又修改设置的竞争仍不由此证明消除。本轮修复的是已取得证据的旧回调/旧 UI 回执及菜单快照覆盖问题。

## 失败基线

- `app/test/session_media_boundaries_test.dart` 首批 **10 PASS / 20 FAIL**：正常菜单和部分当前会话错误反馈通过；旧菜单、撤权、旧错误、重连回调和另一开关被覆盖失败。日志：`build/media-boundaries-before-20261128.log`。
- `app/test/display_media_boundaries_test.dart` 有效基线 **3 PASS / 6 FAIL**：正常三种选择通过，撤权后操作、迟到列表仍开菜单及同项重复翻转失败。日志：`build/display-media-before-valid-20261128.log`。
- 子窗口最初夹具缺少 `originX/originY`，导致流解析失败并关闭窗口；初始 `display-media-before-20261128.log` 不作为产品缺陷证据。补齐字段并确认正常菜单调用后，才取得上述有效基线。

## 修复后验证

1. 首批主会话专项 **30/30 PASS**：`build/media-boundaries-fixed-20261128.log`。
2. 最终产品实现的主/子窗口媒体边界、显示窗口偏好、工具栏菜单、键盘模式、特殊键和设置归属七文件共 **132/132 PASS**：`build/media-boundaries-final-tests-20261128.log`。其中新增媒体专项为主窗口 30 + 子窗口 9 项。
3. 再补慢 stop 期间所有六类旧/当前回调拒绝、两种旧成功枚举丢弃、同主机重连后的麦克风拒绝提示归属，**4/4 PASS**：`build/media-boundaries-extra-tests-20261128.log`。本轮新增媒体专项共 43 项；未把不同批次冒充单次全量门禁。
4. `flutter analyze --no-pub` 无问题：`build/media-boundaries-final-analyze-20261128.log`。`git -c core.whitespace=cr-at-eol diff --check` 通过。
5. 主机/探针、音频夹具和 Flutter Windows Release 构建成功，Flutter 35.4 秒；音频夹具保留既有 LNK4098 告警。
6. `tools/test-native-runtime.ps1 -BuildDirectory build/root -Flutter -MultiWindowAudio` **11.11 秒 PASS**。真实 Flutter 双标签分别静音/恢复，兄弟状态保持，合成 Opus 收流解码继续；首断保留兄弟 awake lease，末断释放全部租约。

实际窗口证据：`build/native-runtime-20261128-101932-a9092710/acceptance.log` 与 `flutter-tab-audio-1020729040/` 下 `flutter-tab-audio-isolation.json`、`flutter-tab-awake-lease-isolation.json`。

## 验证边界与后续

故障注入使用 Flutter MethodChannel fake，不打开真实麦克风或改变系统默认音频设备；原生 loopback 使用合成音频和丢弃输出的 audio sink。它证明本机窗口操作/媒体隔离和租约生命周期，不能替代真实语音可懂度、下行参考下的 AEC/降噪、物理设备热插拔/切换和双机听感。没有安装服务或修改 ProgramData/防火墙、安全设置；未修改 H01/账号安全治理或标签关闭处理。

后续继续按可用环境补 C03 音频/显示/电源和 C04 实际应用输入互通，屏幕阅读器及 11-22 历史关闭退出根因继续待办。本轮未执行全量发布门禁，未提交/推送。
