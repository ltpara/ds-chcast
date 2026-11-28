# 独立屏幕窗口的工作区落点与离屏恢复

日期：2026-11-28；分支：`codex/complete-workspace-2026-11-20`；工作区未提交/推送。

承接[全屏拓扑恢复](fullscreen-topology-recovery-2026-11-28.md)。本轮针对普通独立屏幕窗口；未改标签、会话或独立窗口的关闭处理，H01/账号安全治理保持原分工。

## 问题与实现

旧自动布局把远程显示器映射到本机虚拟桌面的外接矩形，只检查映射矩形尺寸是否合法。本地显示器斜向排列或中间有间隙时，合法矩形可能完全落在没有显示器的区域。旧“可见”判断只要求有 320×240 内容与某台显示器相交；窗口标题栏在屏幕上方，仍会被视为无需恢复。

现在通过 `LocalDisplayArea` 同时采集 `rcMonitor` 和 `rcWork`。多屏仍先做按比例映射，再用 `FitDisplayBoundsToWorkAreas()` 检查落点。正常窗口必须在同一工作区有足够内容与可到达的顶部；已满足条件的跨屏位置保持不变。不可操作的位置优先移回与原窗口重叠最多的工作区，无重叠时选择移动距离更小的位置；完全平局按坐标排序，避免显示器枚举顺序改变结果。原尺寸能放下则保留，否则收缩至目标工作区；过小映射增至最小可用尺寸。所有坐标差使用宽整数，距离计算不使用容易溢出的 32 位平方。

单远程显示器自动布局直接以本机主屏工作区为映射范围，避开顶部/底部任务栏，并保持映射比例。多屏修正以可操作性为先，必要时窗口框架尺寸会调整，画面仍由既有查看器缩放逻辑处理。

旧保存位置在加载时会就近恢复，尽量保留用户尺寸；读取不写回文件。按设备和显示索引的隔离保持不变。自动布局和保存位置都不可用时，默认位置也先经过工作区恢复；无法查询到可用工作区则返回打开失败，不盲目创建一个不可操作的窗口。

运行中收到 `WM_DISPLAYCHANGE` 或 `WM_SETTINGCHANGE/SPI_SETWORKAREA` 时，独立窗口先检查当前位置，再按同一规则恢复。全屏沿用上一切片的完整显示器边界；最小化/最大化窗口交给 Windows 保持其状态，不把其特殊外框坐标当成普通离屏窗口。正常恢复保留 owner、可见性与激活状态，不影响标签容器。

主要代码：`app/windows/runner/display_layout.{h,cc}`、`main.cpp` 的创建/拓扑回调、`flutter_window.cpp` 的工作区消息入口。

## 失败基线

- 新几何用例在旧判断和未实现恢复的接口上出现 **9 条断言失败**：标题栏离屏、顶端任务栏、虚拟桌面空洞、负坐标、过大/过小窗口、无效显示器、自动映射空洞和主屏工作区。日志 `build/display-workarea-before-20261128.log`。
- 修改前 Release 实际窗口在 `WM_DISPLAYCHANGE` 后仍停在 `(20,-100)-(660,380)`，标题栏不可见，**27.08 秒失败**。旧全屏检查已通过，该次确实执行到新断言。日志 `build/display-workarea-before-window-20261128.log`，产物 `build/display-workarea-before-window-20261128/flutter-display-window-2033720860/`。
- 第一轮修改后，两个工作区恢复字段均 true，但最大化→最小化→还原的测试立即连续发送两次还原命令，最终位置断言失败，**19.17 秒**。脚本改为分别等待最大化、最小化、恢复及普通状态后，同一产品构建 **19.47 秒通过**；没有为此修改产品恢复逻辑。日志分别为 `build/display-workarea-window-final-20261128.log`、`display-workarea-window-state-20261128.log`。
- 后续补充单屏自动布局的任务栏/比例用例，首次 **2 条失败**；改为映射主屏工作区后通过。日志 `build/display-workarea-taskbar-before-20261128.log`。这包括对早期顶部任务栏断言的比例要求加强，不将两批断言数简单相加为独立问题数。

## 最终验证

原生定向 **6/6 PASS，0.76 秒**：`display_layout`、`window_fullscreen`、`window_focus`、`session_tab_model`、`session_tab_visibility`、`display_window_access`。日志 `build/display-workarea-final-build-20261128.log`、`display-workarea-final-tests-20261128.log`。

`display_layout` 除上述场景，还检查合法跨屏位置不移动、无拓扑/过小工作区拒绝、正负极值坐标、失效保存位置迁回且不写偏好、设备/显示索引隔离，以及 **861 个几何组合**的可达性、重复应用不变和枚举顺序无关。真实本机监视器 API 只作查询；文件测试在独立临时目录进行。

最终 Windows Release **13.5 秒通过**，保留已有 LNK4098/LNK4199 告警。实际 `-Flutter -MultiWindowDisplay` **20.34 秒 PASS**，证据：

`build/native-runtime-20261128-132938-67c81e7e/flutter-display-window-3072504607/flutter-display-window-lifecycle.json`

新增字段全部 true：

- `normal_display_workarea_recovered`：通过模拟显示变化，让可见内容足够但标题栏离屏的 640×480 窗口恢复到可用工作区，保留尺寸，标签容器位置不变。
- `normal_display_workarea_notification_recovered`：工作区变化通知也完成相同恢复。
- `normal_display_window_state_preserved`：最大化/最小化时的工作区通知不改变对应状态，最终还原保持原普通位置。

此前八项全屏/拓扑/DPI 字段，以及窗口跟随父标签、A 断开仅关闭 A 子窗口、B 持续可见和解码均继续通过；B 解码计数 **20→326**。日志 `build/display-workarea-taskbar-window-final-20261128.log`，Release 日志在上述 native-runtime 目录。

`git -c core.whitespace=cr-at-eol diff --check` 及 Go 格式检查通过。CTest 注册数 **117**、已审核非破坏性 allowlist **74**，未新增测试注册项。未改 Dart，未重复 widget/analyze；未执行全量发布门禁。

复跑：

```powershell
cmake --build build/root --config Release --target chast-display-layout-test -j 4
ctest --test-dir build/root -C Release -R '^(display_layout|window_fullscreen|window_focus|session_tab_model|session_tab_visibility|display_window_access)$' --output-on-failure
.\tools\test-native-runtime.ps1 -BuildDirectory build/root -Flutter -MultiWindowDisplay
```

## 待办范围

本轮的斜向/空洞/负坐标与任务栏布局由可控几何输入验证；实际 Release 在当前本机显示器上接收局部模拟消息，没有移动系统任务栏或改变显示器配置。真实混合 DPI、旋转、热插拔、最小化期间物理拓扑变化后的恢复、系统工作区长期查询失败仍待硬件验收。全屏关闭后的持久化位置和历史标签关闭退出问题保持原待办。

后续继续核对 C02 显示控制操作的状态一致性与失败恢复，再推进可在本机完成的回归；真实设备、双机、正式服务和生产验收仍后置。本轮未安装服务、修改 ProgramData/防火墙/系统安全设置，未向远端 OS 注入输入。
