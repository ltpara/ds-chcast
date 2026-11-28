# 音频设备选择与本地播放恢复

日期：2026-11-28；分支：`codex/complete-workspace-2026-11-20`；未提交/推送。

后续语音独立播放器已补齐设备预选、通话中切换、失败恢复和主/子窗口入口，见[语音输出跟随记录](voice-output-following-2026-11-28.md)。本文保留系统声音与麦克风设备恢复的阶段证据。

## 本轮问题与修复

承接[原生媒体生命周期](native-media-lifecycle-2026-11-28.md)，继续核对 C03 设备体验。在设备初始化较慢、播放端点失效的场景中确认以下问题：

- 麦克风初始化期间选择另一设备或修改 AEC/降噪，旧配置仍可能先启动；旧初始化失败还会清除 wanted，使新选择必须重新手动开启。
- 输出设备初次打开失败、切换后没有可用默认设备或运行中端点报错后，播放循环只在已有 player 时处理设备选择，因此后续选择无法恢复播放。
- 输出菜单按设备字符串比较，无法重试相同设备；慢输出工厂的旧结果仍会启动。界面使用 `audioEnabled` 禁用整个按钮，播放失败时设备恢复菜单也被禁用。
- 播放不可用期间无法保存静音偏好；停止后残留 `audio_enabled` 又使旧静音命令被接受。

修复后的行为：

1. 麦克风设备和处理设置的有效变化更新请求代次，初始化返回后沿用上一轮的过期结果检查。新选择不受旧成功/失败覆盖，重复相同配置不重开。停止开始后拒绝设备/处理设置写入。
2. 输出选择使用独立代次，每次显式选择（包含相同设备重试）都会安排一次尝试。工厂返回及 start 前验证选择代次和会话存活，过期结果不启动；无新选择时不会在每次轮询自动重试失败端点。
3. 本地输出失败保留音频解码器，收流仍继续；新选择只恢复 player，不需要重连或等待主机再发 StreamInfo。主机结束音频或协议失败仍释放解码器，不能用选设备绕过远端音频状态。
4. 主窗口和显示子窗口在主机仍宣告音频、会话仍 live 时保留音频控制。故障状态允许选择当前同一设备重试，工具栏不把失败播放显示为正在播放。换连接/撤权后旧菜单与回执的原有保护保持。
5. 静音可在本地输出故障期间保存，恢复的新 player 按该偏好启动。停止/结束会话拒绝旧静音命令。

没有改变网络协议、主机安全治理或系统默认音频设备。此处“设备失效/恢复”由注入工厂和内存 player 确定性模拟，不等于真实 WASAPI 热插拔验收。

## 失败基线

| 验证 | 修复前结果 | 日志 |
| --- | --- | --- |
| 麦克风新设备/处理设置及两种旧工厂失败 | 四场景共 8 条失败断言 | `build/media-device-before-tests-20261128.log` |
| 慢 Stop 期间拒绝设备/处理写入 | 原生命周期专项新增 2 条失败断言 | 同上 |
| 输出初次失败、切换失败、运行中失效、同设备重试、慢切换替代 | 五场景共 9 条失败断言，27.22 秒 | `build/audio-output-before-tests-20261128.log` |
| 主/子窗口失败后选择及同设备重试、状态模型 | 5/5 FAIL | `build/audio-output-ui-before-tests-20261128.log` |
| 故障期间静音及停止后旧静音拒绝 | 增补五场景共 13 条失败断言，7.77 秒 | `build/audio-output-mute-before-tests-20261128.log` |

UI 基线失败发生在恢复入口不可用；首次新增测试的预期 MethodChannel 载荷误写为 map，运行前端修复时核对接口并改为原接口使用的字符串。载荷误写不计为产品缺陷。

## 已验证结果

- Flutter 音频状态、主/子窗口媒体归属、工具栏及显示偏好五文件 **105/105 PASS**：`build/audio-output-ui-fixed-tests-20261128.log`，含本轮新增的五项。`flutter analyze --no-pub` 无问题：`build/media-device-analyze-20261128.log`。
- 最终原生 **5/5 CTest PASS，38.56 秒**：`viewer_session_isolation` 3.82 秒、`viewer_media_lifecycle` 15.83 秒、`viewer_media_device_updates` 3.41 秒、`viewer_audio_output_recovery` 7.87 秒、`viewer_audio_video_isolation` 7.59 秒。两项新增专项覆盖四种麦克风更新及五种输出恢复，均零失败；已有十二种取消/撤权/重连场景和双连接隔离继续通过。
- 最终原生构建日志：`build/media-device-final-build-20261128.log`；测试概要及完整持久输出：`build/media-device-final-tests-20261128.log`、`build/media-device-final-details-20261128.log`。保留原有 LNK4098 告警。
- CTest 新增两个项目，总数 **113**；已审核非破坏性 allowlist 仍为 **74**。本轮按专项运行，没有执行全量发布门禁。
- Windows Release 构建 **78.3 秒通过**：`build/media-device-flutter-release-20261128.log`；实际验收脚本因后续头文件注释更新又构建一次，**52.6 秒通过**。保留既有 LNK4098/LNK4199。
- 实际 `-Flutter -MultiWindowAudio` **10.99 秒 PASS**：双标签静音互不串用、持续解码、首断保留兄弟 awake lease、末断释放全部租约。证据 `build/native-runtime-20261128-111210-7835bb95/acceptance.log`、`flutter-build.log` 和 `flutter-tab-audio-4105136078/` 下两个 isolation JSON，概要 `build/media-device-window-tests-20261128.log`。该 UI 专项验证正常音频集成；设备故障/恢复分别由原生假端点和 widget 回归证明，不能混称为一次物理设备端到端验收。
- `git -c core.whitespace=cr-at-eol diff --check` 通过。

复跑原生专项：

```powershell
cmake --build build/root --config Release --target chast-viewer-probe --parallel 4
ctest --test-dir build/root -C Release -R '^viewer_(media_lifecycle|media_device_updates|audio_output_recovery|session_isolation|audio_video_isolation)$' --output-on-failure
```

## 验证边界和下一步

主机/查看端通过真实 loopback QUIC 通信，视频为本机真实桌面；麦克风和播放端点均为内存假实现，输出恢复使用合成静音 Opus 源，没有打开实际麦克风或扬声器。门闩最多等待 10 秒，超时算失败，清理时总会释放。未安装服务、修改 ProgramData/防火墙、改变系统默认设备或注入真实 OS 输入。

工厂创建本身仍不能强制取消；过期对象返回后被丢弃。Stop 仍可能等待慢工厂返回。真正的设备枚举/热插拔、设备启动延迟、音质、AEC/降噪声学效果、混合 DPI/多屏/物理电源及双机验收仍待。语音独立播放器的输出跟随后续已单独修复并验证，详见上方链接，不能用系统音频的本轮结果代替其证据。H01/账号安全治理及标签关闭历史退出问题仍按原分工处理。
