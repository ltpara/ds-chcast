# C04 键盘模式切换的连接归属

日期：2026-11-28；分支：`codex/complete-workspace-2026-11-20`，未提交工作区。

## 后续：慢停止与本地焦点保护

在上一批迟到回执保护基础上继续排查，新增故障注入复现了两个独立缺口：

1. A 的捕获请求等待 `setKeyboardMode` 时页面换到 B，若旧原生 `stop` 尚未完成，旧捕获请求仍能随后发送 `setKeyCapture(true)`。目标替换此前没有立即进入重连状态或撤销捕获请求。修复前慢停止两项 **1 PASS / 1 FAIL**（普通已结束重连通过，目标替换失败），证据 `build/keyboard-capture-before-clean-20261128.log`。
2. 模式切换等待期间打开并输入聊天草稿，成功或失败回执都会再次 `_focus.requestFocus()`，将焦点抢回远端画面。两项新回归修复前 **2/2 FAIL**，证据 `build/keyboard-focus-before-20261128.log`。

目标替换现在在等待任何启动/停止任务前进入重连状态、释放输入并关闭捕获；普通重连也立即撤销捕获。`_inputActive` 和捕获意图均检查 closing/reconnecting，旧请求的捕获代次即时失效，等待停止时工具栏不能继续远端输入。停止完成后仍按正常连接生命周期恢复。键盘模式菜单发起切换时即返回画面焦点，回执只根据当时实际焦点恢复捕获，不再主动改变用户后来选择的焦点。

新增慢停止两项、聊天成功/失败两项及真实菜单交互一项；键盘专项现为 **15/15 PASS**，日志 `build/keyboard-focus-fixed-20261128.log`。保持聊天焦点/草稿和零新增捕获的同时，普通菜单成功返回仍能恢复远端控制。较早的 12/12 慢停止修复结果保留在 `build/keyboard-capture-fixed-20261128.log`。首次新夹具在断言失败后放行旧 stop 引起临时目录使用冲突，已改为先卸载页面再释放待定回执；在未修产品时取得上述干净失败基线，初始日志 `build/keyboard-capture-before-20261128.log` 保留。

本节修复后，连同设置、发送文本、显示流、快捷键、焦点遍历、启动轮询、策略身份与显示状态共十文件 **65/65 PASS**，日志 `build/keyboard-boundary-final-tests-20261128.log`；`flutter analyze --no-pub` 无问题，日志 `build/keyboard-boundary-final-analyze-20261128.log`。没有修改策略/账号安全功能，仅复验共享 SessionPage 生命周期。

最终主机/探针与 Flutter Windows Release 构建通过（Flutter **33.2 秒**）；`-Flutter -MultiWindow -MultiWindowInput -LocalIme -SendText` 实际窗口组合 **43.62 秒 PASS**。证据 `build/native-runtime-20261128-093733-cd392f93/acceptance.log`、`run-1021632014/`。正常三模式/输入法/发送文本及多标签输入/录制隔离同时通过；布局/IME 状态恢复，主机始终 dry-run，不读写用户剪贴板。慢停止和聊天抢焦点由 widget 故障注入验证，不把组合测试当作其真实网络复现证据。

以下 10/10、49/49 和 47.79 秒记录为本节修复前的阶段证据，不自动代表后续源码已完成相同验收。

## 问题与修复

`SessionPage._changeKeyboardMode()` 等待原生 `setKeyboardMode` 返回后，原本按当前 `_prefsPeerId` 保存设置并重新请求画面焦点。可控延迟测试复现：A 发起切换期间页面换到 B、A→B→A，或同主机重连，旧成功回执仍会改写当前偏好；旧失败回执也会在新会话弹出错误。旧 `_keyboardChanging` 状态还会阻止新连接发起自己的模式切换。

现在每次切换固定发起时的设备偏好键、连接身份代次和轮询代次。只有这些标识仍匹配的返回才能更新模式/持久化值、显示错误、结束本次等待和恢复捕获。连接停止轮询时撤销旧等待状态，因此新连接可以独立切换；旧 `finally` 不会清除新请求的等待状态。换目标时立即读取新设备保存的键盘模式，并重置旧的本地输入法不可用提示状态。

等待开始和结束现在立即刷新工具栏状态，避免在模式尚未确认时显示可用的远端输入操作。当前连接正常切换成功仍保存偏好，失败仍保留原值并显示错误。

## 定向回归

新增 `app/test/session_keyboard_mode_test.dart`，使用真实 SessionPage、隔离偏好文件和 mocked 原生通道。延迟仅注入原生回执，不操作系统键盘布局或真实 OS 输入。

10 项覆盖：

- 当前连接成功和失败各一项；
- 换目标、A→B→A、同主机重连三种边界，各验证迟到成功/失败；检查持久化模式、工具栏模式、错误提示和新增捕获调用；
- 换目标立即恢复新设备保存的模式；
- 新目标已经发起第二次切换时，第一条旧回执不能解除其输入等待，第二条有效回执仍可正常完成。

修复前 **2 PASS / 8 FAIL**：`build/keyboard-mode-before-clean-20261128.log`。首次夹具清理过早移除 GPU mock 还产生额外的 `unregisterTexture` 异常，已让夹具等待纹理释放后再清理通道，并在未修产品代码时重新取得上述干净失败基线；初次日志 `build/keyboard-mode-before-20261128.log` 保留。

修复后专项 **10/10 PASS**：`build/keyboard-mode-fixed-20261128.log`。

连同发送文本、设置归属、显示流、快捷键及原生焦点遍历、启动轮询共八个文件 **49/49 PASS**：`build/keyboard-mode-final-tests-20261128.log`。`flutter analyze --no-pub` 无问题，日志 `build/keyboard-mode-final-analyze-20261128.log`；分析器要求将错误提示分支的 mounted 检查显式放在当前作用域，已补齐。

在 `app` 目录复跑：

```powershell
flutter test --no-pub test/session_keyboard_mode_test.dart
flutter test --no-pub test/session_keyboard_mode_test.dart test/session_send_text_test.dart test/session_view_preferences_test.dart test/session_display_streams_test.dart test/remote_shortcuts_test.dart test/viewer_bridge_shortcuts_test.dart test/native_session_focus_traversal_test.dart test/session_start_polling_test.dart
flutter analyze --no-pub
```

## 实际窗口集成复验

当前源码的主机/原生探针及 Flutter Windows Release 构建通过，Flutter 构建 **33.2 秒**。仓库根目录执行：

```powershell
tools/test-native-runtime.ps1 -BuildDirectory build\root -Flutter -MultiWindow -MultiWindowInput -LocalIme -SendText
```

组合验收 **47.79 秒 PASS**，证据目录 `build/native-runtime-20261128-092655-53c16860/`，运行产物 `run-1750023413/`。同次覆盖三种键盘模式及标签导航、输入法 12 场景、发送文本预览/取消与 Unicode/换行/空白确认、切换时持键释放、后台指针拒绝、A 持续收流而 B 录制的隔离。Go 从主机 dry-run trace 独立核对发送内容；输入布局/IME 状态恢复通过。

上述实际窗口验收证明正常交互路径未回归；迟到回执和交叠请求由前节 widget 故障注入验证，未在原生产品中人为延迟回执。主机始终 dry-run，不注入远端 OS 输入，不读写用户剪贴板。

## 范围与剩余项

以上证据验证的是 Dart 回执归属及偏好/输入等待的隔离，不代表实际双机网络重连、物理键盘/触控板、其他输入法、候选窗和安全桌面已验收。未改 H01/账号安全治理或标签关闭路径，未安装服务或修改 ProgramData/防火墙。本轮尚未提交/推送，未运行全量发布门禁。
