# C04 特殊组合键的会话与输入归属

日期：2026-11-28；分支：`codex/complete-workspace-2026-11-20`，未提交工作区。

最新结果：特殊键专项 **22/22**、菜单相关 **66/66 PASS**，analyze/Go vet 与证据校验器 **1 项/9 子项 PASS**。最终 Release 构建及实际窗口 `-SpecialKeys -LocalIme -SendText` 组合 **53.84 秒 PASS**，Go 独立核对四组按键原始 trace；主机 dry-run。过程中的两次失败与各自原因/未解边界保留如下。

## 复现与实现

工具栏的 Win、Alt+Tab、Alt+F4、Ctrl+Shift+Esc 原先只在入口检查控制权限；等待读取键盘状态或逐个发送之后，没有再次检查连接和输入归属，且忽略发送返回 false/通道异常。因此目标替换、同主机重连、关闭再恢复控制、撤权再恢复或进入聊天框后，旧组合仍继续；部分发送失败后也仍发送余下按键。

`SessionPage` 现为组合操作捕获连接身份、轮询代次和专用输入代次，逐事件检查当前连接、控制、焦点及窗口生命周期。释放远端输入或关闭捕获使旧操作立即失效；新操作可以开始，旧完成不能解除新操作的等待或释放其持键。当前归属下部分失败则停止后续事件，并调用原有输入释放路径；正常成功不释放用户原本按住的修饰键。发送期间禁止交错启动第二个菜单组合，完成后恢复入口。

Ctrl+Alt+Del 继续通过已有 SAS RPC；仅将失败提示和等待状态绑定当前操作，不改变主机 SAS 实现。该 RPC 的回归只用 mock，不在本机执行安全注意序列。

进一步复现菜单存活问题：A 打开的特殊按键菜单在页面替换到 B 后选择 Alt+Tab，仍会发送到 B。工具栏已有连接身份 key，本轮给 `_SpecialKeysButton._open` 增加返回时的 `context.mounted` 检查，拒绝来自已卸载工具栏的菜单结果，包括快捷键编辑入口。

## Flutter 回归

新增 `app/test/session_special_keys_test.dart`，实际 SessionPage、隔离偏好和 mocked 原生通道。逐项记录实际 `sendInput` 方法参数、连接序号及 `releaseInput`，注入延迟和失败回执，不调用系统输入。

- 初始有效基线 **4 PASS / 11 FAIL**：四种正常组合通过，延迟状态查询五项、发送到一半切换三项、false/PlatformException/MissingPluginException 三项失败。`build/special-keys-before-clean-20261128.log`。首次夹具误将 bridge 的发送方法名写为 `sendKey`，已按真实 `sendInput` 通道修正后、未改产品时取得此基线；初始日志仅供诊断。
- 首批修复 **15/15 PASS**，`build/special-keys-fixed-20261128.log`。
- 补充两组合并发拒绝、旧完成不影响新操作、保留已持有修饰键、SAS 当前/旧提示后，相关八文件 **107/107 PASS**，`build/special-keys-final-tests-20261128.log`。analyze 无问题，`build/special-keys-final-analyze-20261128.log`。
- 实际菜单打开后换目标新增 **1 PASS / 1 FAIL**，旧菜单向 B 发送四事件，`build/special-menu-before-20261128.log`。该结果推动工具栏 mounted 修复。
- 菜单修复后特殊键专项 **22/22**，连同工具栏回归 **66/66 PASS**，`build/special-keys-menu-final-tests-20261128.log`；最终 analyze 无问题，Go API vet 与 PowerShell 语法检查通过。

## 实际窗口验收入口

新增 `tools/native-flutter-special-keys.ps1`，使用父输入夹具定位的实际工具栏控制开关及 DPI，点击特殊按键菜单四项。只用鼠标选择菜单，不向本机注入 Alt+F4 等组合。每项保留前后截图、主机 trace 区间和按键次序，检查四组 HID usage、down/up 及低 8 位修饰键；Caps/Num/Scroll 锁定位与组合独立，不改系统锁定键状态。

`tools/test-native-runtime.ps1` 新增显式 `-SpecialKeys`，要求 Flutter 多窗口输入模式，保存/恢复对应进程环境变量。Go 的 `native_special_keys_windows_test.go` 从原始主机 trace 重新计算序列，检查四项完整性、边界合法、顺序及额外 Legacy 输入，不只信任脚本 passed 标记。

```powershell
tools/test-native-runtime.ps1 -BuildDirectory build\root -Flutter -MultiWindow -MultiWindowInput -SpecialKeys -LocalIme -SendText
```

首轮 Release 构建通过（Flutter 33.0 秒），组合整体 **38.24 秒 FAIL**：`build/native-runtime-20261128-094959-f37248f1/run-389535666/`。本地输入法 12 场景及状态恢复通过，随后原有 `Test-HeaderTabShortcuts` 在 UIA 聚焦“新建连接”时失败，尚未执行特殊按键专项。诊断记录 expected host=1771000，foreground=expected focus=2295358，actual focus=2295240；即前台句柄变成目标按钮而不是宿主，来源仍未定位。保留严格前台检查，并增加前台/目标的 root HWND 诊断；不据此改动产品标签焦点或宣称已修复此前同类失焦异常。

最终产品源码的下一轮 `build/native-runtime-20261128-095318-f6f7f1f7/run-2638862508/` 实际窗口四种组合、输入法、发送文本和多标签输入隔离均完成，四组原始 HID 序列准确；但 Go 新校验器直接解析 PowerShell 写出的带 BOM JSON，报 `invalid character '\ufeff'`，整体 **53.78 秒 FAIL**。校验器现按既有发送文本验收的方式剥除 UTF-8 BOM。新增 Go 回归 **1 项/9 子项 PASS**，验证有/无 BOM 正常输入，并拒绝重复 down、错误修饰键、额外 Legacy、重叠/负数/越界区间和截断 trace；日志 `build/special-keys-evidence-tests-20261128.log`，API vet 通过。此轮失败不计为组合总验收通过，原始证据保留。

最终正式入口 **53.84 秒 PASS**：`build/native-runtime-20261128-095617-25cd80a4/acceptance.log`，产物 `run-1855478973/`。主机/探针及 Flutter Release 构建通过（最新增量 Flutter 8.2 秒；相同产品源码前轮完整重建 33.0 秒）。Win、Alt+Tab、Alt+F4、Ctrl+Shift+Esc 四组主机 HID 按下/松开顺序和修饰位均经 Go 独立校验；输入法 12 场景及布局/IME 恢复、发送文本预览/取消与确认、标签导航/持键释放/后台输入拒绝和录制隔离同次通过。

本轮实际窗口证明正常菜单操作和发送链路；延迟回执、失败、连接/权限/焦点替换仍由 widget 故障注入覆盖。此前 UIA 按钮前台异常本轮未复现，根因仍未定位，未修改其产品路径。

## 边界

当前验收只涉及本机隔离测试和 loopback 主机 dry-run，不执行远端 OS 输入，不安装服务，不修改 ProgramData、防火墙、系统安全标签或用户剪贴板。双机目标应用最终效果、真实设备及全量发布门禁仍待。H01/账号安全治理和标签关闭路径未改；本轮未提交/推送。
