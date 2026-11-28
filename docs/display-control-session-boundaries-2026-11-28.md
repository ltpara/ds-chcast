# 显示操作的会话归属与异步结果隔离

日期：2026-11-28；分支：`codex/complete-workspace-2026-11-20`；工作区未提交/推送。

承接[普通窗口工作区恢复](display-workarea-recovery-2026-11-28.md)。本轮推进 C02 的 Flutter 显示控制状态和失败恢复，修改 `app/lib/pages/session_page.dart`、`app/lib/widgets/remote_toolbar.dart`，新增 `app/test/session_display_boundaries_test.dart`。窗口集成复验另发现并修复 `session_tab_visibility.cpp` 的显示方式问题，补充 `session_tab_visibility_test.cc` 及验收脚本的状态/尺寸诊断。没有修改 H01/账号安全实现或原生标签、会话、独立窗口的关闭路径。

## 修复内容

- 显示菜单回调绑定创建时的连接代次与轮询 epoch。换目标、返回原目标、同主机重连、旧 stop 尚未结束时，旧切屏、跟随、分辨率、虚拟屏、刷新、独立平铺及新窗口回调均不能操作当前会话。
- 跟随设置、切屏、独立订阅和窗口打开在异步返回后再次核对归属。旧失败不再向新连接弹提示，旧切屏失败不会触发新连接重连，旧跟随成功不能覆盖更新的本地选择。关闭跟随提交失败时停止后续手动切屏。
- 独立窗口打开使用请求对象保存忙碌状态，旧请求返回不会阻塞或解锁新连接的打开操作；peer ID 与录制上传上下文取自同一请求。订阅请求仍忙时，不接受会覆盖其布局意图的新切屏、新窗口或跟随操作。
- 分辨率回调保存输出索引，并重新检查当前输出、输入权限、单屏状态及已公布的模式列表；分辨率弹出菜单在输出变化时退出原控件生命周期，防止已打开菜单把旧选择应用到另一块屏幕。
- 显示控制提交时重新核对当前忙碌、输入/隐私授权、驱动支持、托管布局及虚拟输出 ID。只读连接仍可切屏、查看多屏、打开独立窗口、查询显示状态；已有托管布局的恢复也不要求输入授权。
- 轮询代次结束时清除待切屏状态、窗口打开标记和模式列表查询/重试状态；切换连接身份额外清除旧显示选择和布局。同目标重连保留已接受的多屏选择。
- 原生独立窗口的可见性同步改用保持现有位置/状态的显示方式。父标签重新获得焦点、切走再返回或重复注册时，不再将最大化/最小化的独立窗口恢复成普通窗口。

本轮请求序号仅取消过期的 **Dart 后续动作与界面更新**，不是新增网络请求协议，也不撤回已经发送到原连接的命令。原生队列、主机结果关联与实际显示模式的系统副作用仍应单独核对。

## 失败基线与测试修正

最初夹具遗漏独立流的必需 `originY`，且清理只等待第一个纹理释放，出现测试数据/清理错误。`build/display-boundaries-before-20261128.log` 不作为有效基线。

修正夹具字段及等待全部测试纹理释放后，原实现 **60 项中 9 PASS / 51 FAIL**，日志 `build/display-boundaries-baseline-20261128.log`。失败包括旧回调发送新连接命令、旧提示、跟随关闭后跨连接继续订阅、模式输出归属、模式列表重试抑制和窗口忙碌状态。

第一轮产品修复后 **59/60 PASS**，剩余断言错误地要求同主机重连后多屏布局显示“单屏 0”。既有行为应保留两个屏幕，活动标记为 `kViewerDisplayAuto`；调整该断言后继续回归。日志 `build/display-boundaries-after-20261128.log`。原实现同一用例已先因旧失败提示报错，未把这个期望修正计为额外产品缺陷。

随后补充正常授权、只读恢复、快速连续操作与布局保留。审查发现“重连后保留布局”的测试只查看最后一次捕获参数，未证明发生第二次捕获，已加强为必须出现两次捕获。新增“订阅等待中点击新窗口/跟随”在第一轮修复上 **2 项失败**，切屏对照通过；在改变本地选择序号前拒绝忙碌操作后修复。日志 `build/display-boundaries-busy-before-20261128.log`。这些是修复过程中的并发缺口，不与原实现的 51 项失败简单相加。

## 验证范围

关联八文件 Flutter 回归 **182/182 PASS，2 分 38 秒**，包括显示菜单/订阅/桥接/显示列表、会话视图偏好及媒体边界，日志 `build/display-boundaries-related-20261128.log`。最后两个忙碌场景补齐后，重新执行显示相关七文件 **142/142 PASS，50 秒**，其中新边界文件最终共 **68 项**，日志 `build/display-boundaries-final-tests-20261128.log`；未重复不受这两处准入检查影响的媒体全套。两批存在重叠，不相加为独立用例总数。

第一轮 Windows Release **38.8 秒通过**。实际双标签/独立屏幕联动 **24.14 秒 PASS**，证据：

`build/native-runtime-20261128-134751-81348a80/flutter-display-window-1218812325/flutter-display-window-lifecycle.json`

全屏归属、DPI/拓扑消息、工作区恢复、窗口跟随父标签和父断开隔离字段全为 true，B 解码 **21→327**。该项使用两个逻辑显示器共享一个只读本地捕获，不修改物理分辨率或系统显示布局。脚本首次因当前进程 PATH 找不到 Flutter 未启动验收；仅为测试进程添加 `D:\flutter\bin` 后运行成功，前置错误不计作产品失败。

最终 analyze **No issues found，2.7 秒**，Windows Release **41.5 秒通过**；日志 `build/display-boundaries-final-analyze-20261128.log`、`build/display-boundaries-final-release-20261128.log`。未新增原生 CTest 项或调整非破坏性 allowlist，未运行全量发布门禁。

## 集成复验发现的原生窗口状态问题

上述 41.5 秒构建后的窗口复验 **24.07 秒失败**：最大化→最小化→还原后，普通外框仍为 `(-8,-8)-(2568,1448)`，应为 `(20,0)-(660,480)`。日志 `build/display-boundaries-window-complete-20261128.log`。随后增加“普通状态且原矩形连续两次稳定”的有界观察，仍 **25.63 秒失败**，没有通过额外等待解决。日志 `build/display-boundaries-window-settled-20261128.log`。不能把这两次记为单纯测试时序问题。

增加 `GetWindowPlacement` 阶段诊断后，第三次 **19.08 秒失败**直接显示最小化状态被恢复，日志 `build/display-boundaries-placement-trace-20261128.log`。沿父窗口激活后的可见性同步定位到 `SessionTabVisibility` 使用 `SW_SHOWNOACTIVATE`，会恢复被管理独立窗口的位置/状态；改为 `SW_SHOWNA` 保持现状，不改变关闭处理。

新增独立原生回归在修复前 **6 条断言全部失败**，分别覆盖最大化/最小化时重复同步、隐藏再显示及重复注册。日志 `build/display-visibility-before-test-20261128.log`。修复后相关原生 **6/6 PASS，1.23 秒**，日志 `build/display-visibility-final-tests-20261128.log`。本次明确的原生失败更新了前一工作区切片中“最大化/最小化保持”的已知边界：此前单次实际窗口成功不足以覆盖激活触发的重复可见性同步。

原生修复后重新构建 Release **11.5 秒通过**（保留已有 LNK4098/LNK4199 告警），实际窗口验收最终 **24.19 秒 PASS**。诊断顺序为正常→最大化→最小化→恢复最大化→恢复正常，保存的普通矩形始终为 `(20,0)-(660,480)`。所有窗口生命周期、全屏、拓扑/DPI 和工作区字段继续为 true，B 解码 **19→338**。日志 `build/display-boundaries-visibility-final-20261128.log`；产物：

`build/native-runtime-20261128-135810-5aa19a0c/flutter-display-window-3055282710/flutter-display-window-lifecycle.json`

`git -c core.whitespace=cr-at-eol diff --check`、Dart 格式检查和 PowerShell 语法检查通过。上述失败记录保留，最终通过来自产品可见性修复，不以延长等待代替产品修复。

复跑：

```powershell
cd D:\ds-chcast\app
D:\flutter\bin\flutter.bat test test/session_display_boundaries_test.dart test/session_display_streams_test.dart test/display_menu_test.dart test/display_stream_controller_test.dart test/display_stream_bridge_test.dart test/display_list_test.dart test/session_view_preferences_test.dart
D:\flutter\bin\flutter.bat analyze --no-pub lib/pages/session_page.dart lib/widgets/remote_toolbar.dart test/session_display_boundaries_test.dart
cd D:\ds-chcast
$env:PATH = 'D:\flutter\bin;' + $env:PATH
.\tools\test-native-runtime.ps1 -BuildDirectory build/root -Flutter -MultiWindowDisplay
```

## 下一步

继续核对原生显示控制队列与主机回执在快速切屏、跟随、模式变更及拓扑更新时的关联和恢复。真实分辨率切换、虚拟显示驱动、隐私布局、物理热插拔/混合 DPI、全屏关闭后位置持久化、历史标签关闭退出和双机仍待；本轮不能据此宣布 C02 全部完成。

仍仅做非破坏性测试：未安装服务、修改 ProgramData/防火墙/系统安全设置，也未向远端操作系统注入输入。
