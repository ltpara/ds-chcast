# 多标签与独立屏幕窗口的全屏状态

日期：2026-11-28；分支：`codex/complete-workspace-2026-11-20`；工作区未提交/推送。

## 已修复的问题

会话页已经嵌入原生标签容器，但旧 `ViewerBridge::SetFullscreen()` 仍直接改内部 `WS_CHILD` 窗口，并在每个 bridge 保存全屏状态。点击全屏因此没有让外层标签容器填满显示器；切换标签后，另一页也不知道容器的状态。独立屏幕窗口的按钮始终提示“全屏”，没有从 native status 同步实际状态，且原生异常和重复点击没有对应处理。

新增 `app/windows/runner/window_fullscreen.h`，由每个 runner 窗口保存自己的样式和窗口位置。bridge 的设置/查询通过 `GA_ROOT` 路由到实际顶层窗口，`Win32Window::MessageHandler` 接收两种消息。两个嵌入标签因此共享容器状态；独立屏幕窗口虽然有 owner，其根窗口仍是自己，状态不与标签容器混用。全屏保留标签栏，支持在另一标签退出；内部子窗口的样式和 parent 保持不变。

退出时先恢复普通框架样式，再由 `SetWindowPlacement` 执行最大化/最小化状态转换，避免提前设置 `WS_MAXIMIZE` 导致系统跳过尺寸恢复。正常位置与最大化位置都有真实 HWND 回归。直接向 child 调用状态对象会拒绝操作；空窗口不会报告全屏；重复进入不覆盖最初保存的位置。

`DisplayWindowPage` 轮询实际全屏状态，更新图标和“全屏/退出全屏”提示；切换期间禁用重复请求，按 native 返回的实际状态更新，处理异常并允许重试，页面释放后忽略迟到结果。

本轮不改会话/标签/独立窗口关闭处理，也未改 H01 或账号安全治理。

## 失败基线

- 旧 Release 二进制的实际双标签基线：`build/fullscreen-before-msaa-tree-20261128.log`，**22.79 秒失败**。MSAA 找到并触发工具栏全屏按钮后，外层窗口仍为 `style=14CF0000`、`(100,80)-(1300,860)`，未达到显示器全屏尺寸。截图和 UI 结果在 `build/fullscreen-before-msaa-tree-20261128/flutter-display-window-2612944797/`。该次使用修改前的已构建程序，尚未重建新产品代码。
- Flutter 新增四个场景在旧页面上 **1 通过、3 失败**：已有全屏状态未同步、异常未处理、重复点击提交两次。日志 `build/fullscreen-widget-before-20261128.log`。
- 新原生实现首次专项暴露“退出恢复最大化尺寸”失败，其余窗口关系断言通过；修正样式/placement 顺序后通过。修正后的专项日志 `build/fullscreen-native-maximize-fix-20261128.log`，最终五项批次见下文。

前期多个窗口尝试分别卡在 tooltip 前台遮挡、UIA 只暴露 `FLUTTERVIEW`、Windows PowerShell 读取无 BOM 中文导致内嵌 C# 编译失败，以及 MSAA 子节点没有继续展开。这些属于自动化前置失败，不计作全屏产品失败基线。

脚本现确认 tooltip 检查时容器处于前台；全屏按钮优先走 MSAA，兼容 `AccessibleChildren` 返回对象或 child ID，后者通过 `get_accChild` 继续访问。中文匹配采用 Unicode 转义兼容 Windows PowerShell，保留 UIA 后备路径及失败时的树名称/窗口尺寸证据。实际窗口断言仍检查样式、显示器边界、跨标签按钮状态和恢复位置，没有用自动化查询结果代替窗口验收。

## 最终验证

| 验证 | 结果 | 证据 |
| --- | --- | --- |
| `window_fullscreen`、`window_focus`、`session_tab_model`、`session_tab_visibility`、`display_window_access` | **5/5 PASS，0.59 秒** | `build/fullscreen-native-final-20261128.log` |
| 全屏、独立窗口偏好、媒体边界、主会话独立屏幕 Flutter 回归 | **23/23 PASS** | `build/fullscreen-widget-final-20261128.log` |
| Flutter analyze | 无问题 | `build/fullscreen-analyze-20261128.log` |
| Windows Release | **72.1 秒通过**，保留已有 LNK4098/LNK4199 告警 | `build/native-runtime-20261128-125732-a21416cf/flutter-build.log` |
| `-Flutter -MultiWindowDisplay` 实际窗口联动 | **17.34 秒 PASS** | `build/fullscreen-window-after-20261128.log` |
| 差异空白检查及 Go 格式检查 | 通过 | `git -c core.whitespace=cr-at-eol diff --check`；`gofmt -d` 无差异 |

原生专项用本进程真实 HWND 验证两标签共享状态、子窗口样式/parent 不变、跨标签退出、owned display 与容器同时全屏且独立退出、重复进入、正常/最大化恢复及无效窗口。它会短暂显示测试窗口，不进入既有 `reviewed_non_destructive` 自动门禁；CTest 注册数 **117**，该 allowlist 仍为 **74**。本轮只运行列出的定向检查，未跑全量发布门禁。

实际 Release 联动证据：

`build/native-runtime-20261128-125732-a21416cf/flutter-display-window-4272384690/flutter-display-window-lifecycle.json`

四个全屏字段均为 true：容器填满显示器、跨标签识别退出状态、退出恢复容器位置、独立屏幕全屏不影响容器。原有的独立窗口随父标签显示/隐藏、A 断开只关闭 A 屏幕窗口、B 继续可见和解码同时通过；B 解码帧计数 **20→279**。`fullscreen-tab-host.png` 已检查，2560×1440 全屏且标签栏保留。合成双屏共用一个只读本机捕获源，因此画面会出现自身窗口的递归影像。

复跑：

```powershell
cmake --build build/root --config Release --target chast-window-fullscreen-test -j 4
ctest --test-dir build/root -C Release -R '^(window_fullscreen|window_focus|session_tab_model|session_tab_visibility|display_window_access)$' --output-on-failure
# 在 app 目录执行：
flutter test test/display_fullscreen_test.dart test/display_window_preferences_test.dart test/display_media_boundaries_test.dart test/session_display_streams_test.dart
# 回到仓库根目录执行，进程 PATH 需包含 Flutter：
.\tools\test-native-runtime.ps1 -BuildDirectory build/root -Flutter -MultiWindowDisplay
```

## 后续与边界

本项完成固定显示拓扑下的全屏目标、状态同步和位置恢复。全屏期间物理屏幕热插拔、跨 DPI/工作区变化、显示配置恢复仍需专门验收；现有独立屏幕关闭回调保存当前窗口矩形，全屏关闭后的下次位置恢复仍待检查，本轮遵守关闭路径暂不改动的约束。历史“关闭标签导致退出”也没有因本次父连接断开测试而视为已解决。

下一项先在独立回归中检查 C02 显示拓扑/DPI 变化与窗口位置恢复，真实物理操作继续后置。C03 真实音质/设备热插拔、C04 真实应用互通、NVDA 阻塞项、双机、正式服务和生产验收仍待。本轮未安装服务、修改 ProgramData/防火墙/系统安全设置，未向远端 OS 注入输入。
