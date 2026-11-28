# 切屏请求与主机回执关联

日期：2026-11-28；分支：`codex/complete-workspace-2026-11-20`；工作区未提交/推送。

后续进展：[分辨率、模式列表与跟随请求关联](display-mode-follow-correlation-2026-11-28.md) 已将当前线协议升至 v81。本文 v80 及验收数据保留为切屏切片完成时的历史记录。

承接[显示操作会话边界](display-control-session-boundaries-2026-11-28.md)，本轮完成传统单流 `SwitchDisplay` 的端到端请求关联。既有 `CaptureDisplays` 多流订阅已有独立请求编号，继续使用其原协议。H01/账号安全与标签、会话、独立窗口的关闭路径保持原分工。

## 问题与修复

旧实现按成功/失败计数判断当前切屏是否结束。先选择 A、随后选择 B，A 的迟到回执会完成 B；A→B→A 时仅比对输出索引也无法区分请求。QUIC 只保留最新结果，主机自动跟随的通知还可能覆盖尚未读取的手动切屏回执。

- 每次原生切屏生成独立的非零 64 位序号，贯穿请求、主机成功/拒绝回执及接收处理。界面使用自己的 caller tag，由原生映射回传；同索引重复选择也能区分。
- QUIC 只接受最新已发送请求的编号与目标，已接收的重复结果不再替换槽位；旧编号、未知编号、错误目标及自动跟随事件不能覆盖当前结果。发送前的未知编号也不能污染后续去重状态。
- ViewerEngine 再核对最新已排队选择，避免新选择尚未发送时旧回执完成新操作；本地发送失败同样归属到请求。状态返回 caller tag、目标、结果码，计数仅用于观察。
- Flutter 按 caller tag 与目标判断完成；旧轮询快照不能完成新选择，成功已消费后的重复失败不会再弹提示。结束、换连接及新显示布局替代待选状态时同时清除编号。
- 保留中间未发送/未处理选择可合并的既有队列策略，不为每个被替代选择保证独立回执；没有新增超时或撤销已发送命令。停止后的新请求拒绝，重连清除上一连接的待处理和结果状态。
- 主机正常切屏和不支持桌面操作的拒绝路径均回传原编号；自动跟随使用 0。只读桌面连接仍允许切屏，不因此获取输入权限或修改物理显示模式。

## 兼容性

原生线协议 **v79 → v80**。`SwitchDisplay` 在 u16 输出索引后追加 u64 编号，payload 为 10 字节；`DisplaySwitchResult` 在 UTF-8 原因后追加 u64 编号，payload 为 `13 + reason.size()` 字节，整数仍为小端。0 表示无追踪调用/自动跟随事件；交互式原生切屏始终使用非零 wire id。

Hello 原有严格版本校验保持，**v79 与 v80 原生端不可混用，主控、被控及相关原生工具需要配套重建/部署**。Dart 方法通道仍接受原整数参数，新的界面调用传 `{display, requestId}`；这不是网络 v79 兼容层。

## 失败基线与验证记录

真实 pinned loopback QUIC、假解码器/帧接收端复现：旧请求成功返回后，`old reply cannot complete the newest native switch` 失败。日志 `build/display-switch-before-20261128.log`。没有物理显示切换或远端输入注入。

Dart 成功/失败 × 是否重复同一目标四场景，在旧实现上 **4/4 FAIL**，修复后定向 **4/4 PASS**；日志 `build/display-switch-dart-before-20261128.log`、`build/display-switch-dart-after-20261128.log`。

第一轮原生 **7/7 PASS，212.68 秒**，覆盖 protocol、protocol_fuzz、host_parity、display_subscriptions、display_video、viewer_display_streams、viewer_display_switch_replies。日志 `build/display-switch-native-tests-20261128.log`。生产 HostServer 的正常切屏、拒绝、重试和只读路径 helper 现同时断言编号回传。

Flutter 显示相关七文件 **146/146 PASS，51 秒**，日志 `build/display-switch-flutter-tests-20261128.log`；随后新增“成功仅消费一次且旧快照不影响后续选择” **1/1 PASS**，日志 `build/display-switch-success-test-20261128.log`。二者为不重叠的 147 项，前述四项已包含在七文件中，不能另加。状态字段解析与缺省值也已覆盖。静态分析 **No issues found，2.3 秒**，日志 `build/display-switch-analyze-20261128.log`。

补充重连测试时曾把 `announce_host` 辅助函数放入相邻测试，导致 C3861 编译失败；已放回正确测试并重建成功。这是测试代码编译问题，日志 `build/display-switch-final-build-20261128.log`、`build/display-switch-final-rebuild-20261128.log`，不计为产品运行失败。后续最终回归同时包含发送前未知编号和停止时仍有切屏等待的重连场景。

新增 CTest `viewer_display_switch_replies`（30 秒超时），纳入非破坏性 allowlist；本机构建树实测 **118 个注册项 / 75 个 allowlist 项**。本轮仅运行相关子集，未运行全量发布门禁。

最终原生同一组 **7/7 PASS，218.27 秒**；切屏专项 **7.97 秒**，包括自动跟随/未知编号先于首次请求、重复索引、旧成功/失败、重复冲突结果、错误目标/未知编号后的正确结果、带未决请求停止及同一 engine 重连复用 caller tag。使用同一控制流的 DisplayModes 消息作为接收屏障，再核对快照，不以固定睡眠代替接收证据。日志 `build/display-switch-final-native-tests-20261128.log`。两轮原生存在重叠，不相加为 14 个独立用例。

最后新增成功场景后的两次直接 `dart analyze` 在 analysis server 退出时出现 `FileSystemException`：无法删除 `%LOCALAPPDATA%/Dart/perf/<pid>`（errno 1920），退出码 4。日志 `build/display-switch-final-analyze-20261128.log`、`build/display-switch-final-analyze-retry-20261128.log`。这两次是工具内部失败，不能记为分析通过；此前 Flutter analyze 无问题结果仅对应当时已分析版本。

同一最终文件随后使用 `flutter analyze --no-pub` **No issues found，2.2 秒**，日志 `build/display-switch-final-flutter-analyze-20261128.log`。没有通过修改产品代码或系统临时文件掩盖上述工具错误。Dart 格式检查与 `git -c core.whitespace=cr-at-eol diff --check` 通过。

Windows Release **306.9 秒通过**，含查看器方法通道及配套 host/service 构建，日志 `build/display-switch-windows-release-20261128.log`。已有 LNK4098/LNK4199、UNICODE 宏重复定义与 getenv 弃用告警仍在，不宣称零告警构建。构建 service 不等于安装或启动服务。

实际 `-Flutter -MultiWindowDisplay` **20.38 秒 PASS**，脚本先重建 root host/live-viewer-probe/viewer-probe，再增量重建 Flutter Release（9.6 秒）。双标签独立窗口跟随父标签、父 A 断开后 B 持续解码（**21→351**）、全屏归属/恢复、拓扑/DPI 消息、普通工作区恢复及最大化/最小化状态保持字段均为 true。日志 `build/display-switch-window-20261128.log`；产物：

`build/native-runtime-20261128-142809-ebd9282b/flutter-display-window-239444814/flutter-display-window-lifecycle.json`

窗口验收使用两个逻辑输出共享一个只读本地捕获，证明 v80 构建的实际窗口/多流集成；迟到切屏回执的确定性故障由原生 QUIC 专项和 Dart 延迟快照测试覆盖。窗口通过不能替代真实物理切屏、分辨率副作用或双机验收。

复跑：

```powershell
cd D:\ds-chcast
cmake --build build/root --config Release --target chast-display-video-test chast-protocol-test chast-protocol-fuzz-test chast-host-parity-test chast-display-subscription-test -j 4
ctest --test-dir build/root -C Release --output-on-failure -R '^(protocol|protocol_fuzz|host_parity|display_subscriptions|display_video|viewer_display_streams|viewer_display_switch_replies)$'
cd app
D:\flutter\bin\flutter.bat test --no-pub test/session_display_boundaries_test.dart test/session_display_streams_test.dart test/display_menu_test.dart test/display_stream_controller_test.dart test/display_stream_bridge_test.dart test/display_list_test.dart test/session_view_preferences_test.dart
D:\flutter\bin\flutter.bat analyze --no-pub lib/viewer_bridge.dart lib/pages/session_page.dart test/display_list_test.dart test/session_display_boundaries_test.dart
cd ..
$env:PATH = 'D:\flutter\bin;' + $env:PATH
.\tools\test-native-runtime.ps1 -BuildDirectory build/root -Flutter -MultiWindowDisplay
```

## 下一步及验收边界

下一项继续检查分辨率请求/模式列表与跟随开关各自的原生队列及回执关联，覆盖连续请求、拒绝、权限变化与显示拓扑更新。切屏编号绑定的是本次输出索引，尚未引入显示拓扑代次或稳定输出身份；拓扑重排期间的选择归属仍需独立处理。

真实分辨率/虚拟显示驱动/隐私布局、物理热插拔/混合 DPI、全屏关闭后位置持久化、历史标签关闭退出、双机和正式服务/生产验收继续待办，C02 未整体完成。仅做非破坏性验收：不安装服务、不改 ProgramData/防火墙/系统安全设置、不向远端 OS 注入输入。
