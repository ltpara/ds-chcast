# 全屏窗口在显示拓扑与 DPI 变化时保持尺寸

日期：2026-11-28；分支：`codex/complete-workspace-2026-11-20`；工作区未提交/推送。

承接[全屏窗口归属](fullscreen-window-ownership-2026-11-28.md)。本轮处理运行中的显示变化，不修改标签/会话/独立窗口的关闭处理，也未触及 H01 或账号安全治理。

## 实现

- `WindowFullscreenState::Refit()` 根据当前显示器边界调整全屏窗口。DPI 建议矩形用于选择目标显示器，窗口尺寸使用该显示器的完整边界，避免套用普通窗口的建议宽高。查询或设置失败保留现有全屏状态和原始普通窗口位置。
- `Win32Window` 接入 `WM_DPICHANGED`、`WM_DISPLAYCHANGE` 及恢复/调整尺寸后的 `WM_SIZE`。暂时查询失败时通过窗口专属计时器每 250 ms 重试，最多 40 次；成功或退出全屏后取消。计时器不广播消息，不改变系统显示设置。
- 重排不携带显示/激活标志，因此隐藏的独立屏幕仍保持隐藏；最小化时暂缓重排，恢复后按当前拓扑填满显示器。普通窗口沿用原有 DPI 调整和显示布局规则。
- 全屏状态类防止同步窗口消息递归修改位置，进入完成后再次核对尺寸；一次重排返回前也检查最终矩形，以发现嵌套回调再次改变尺寸的情况。恢复动作不覆盖进入前保存的普通/最大化位置。
- 独立屏幕的 Flutter 拓扑 hook 在全屏时交给基础 runner 处理，避免普通远程显示布局映射缩小全屏窗口；已排队的普通布局重试也检查全屏状态。
- 标签容器在 `WM_DPICHANGED` 后重新布局并重绘原生栏。全屏像素边界可能未变，所以不能只靠 `WM_SIZE` 更新栏内缩放尺寸。

## 可失败回归与实际窗口证据

1. 新接口尚为空实现时，原生环境变化回归有 **7 条断言失败**；既有窗口归属与最大化恢复检查继续通过。日志 `build/fullscreen-topology-before-20261128.log`，初始接口占位产生的 unused 参数告警随后消除。
2. 修改前 Release 的实际标签容器在测试程序局部缩放后收到 `WM_DISPLAYCHANGE`，仍停留在 **640×480**，全屏窗口断言失败，**16.19 秒**。日志 `build/fullscreen-topology-before-window-20261128.log`，产物同名目录。测试只调整自己的窗口，没有修改物理屏幕配置。
3. 首次接线后的两个窗口尝试停在工具栏辅助功能查找，未到达新增断言。失败截图显示工具栏已经自动收起；脚本现在在请求语义树后确认工具栏展开，等待中按需重新展开，保留 MSAA/UIA 名称与截图证据，不以空树作为通过条件。日志 `fullscreen-topology-window-final-20261128.log`、`fullscreen-topology-window-hover-20261128.log`。
4. 工具栏修正后的一轮仍停在 **640×480**（**18.41 秒失败**），增加临时跟踪后另一轮通过（**19.64 秒**）。未将这次偶然通过作为收尾依据。进一步增加“进入全屏的同步 `WM_SIZE` 回调内再次调整窗口并发出显示变化”用例，确定性复现 **1 条失败**，见 `build/fullscreen-topology-reentrant-before-20261128.log`。进入完成后复核尺寸的修复使该用例通过；最终移除临时跟踪。此用例证明同类重入边界存在，未把它写成对先前每一次时序差异的完整追踪证明。

最终原生定向 **6/6 PASS，0.75 秒**：`window_fullscreen`、`window_focus`、`session_tab_model`、`session_tab_visibility`、`display_window_access`、`display_layout`。日志 `build/fullscreen-topology-native-final-build-20261128.log`、`fullscreen-topology-native-final-20261128.log`。全屏用例用本进程真实 HWND 和可控显示器查询，覆盖几何变化、负坐标目标屏幕、DPI 建议区域、短暂查询失败与后续恢复、隐藏/最小化、普通位置保持、重复进入、最大化恢复和进入阶段重入；不改变系统拓扑。

最终 Windows Release **41.6 秒通过**，保留已有 LNK4098/LNK4199 告警。实际双标签/独立屏幕联动 **20.05 秒 PASS**：

`build/native-runtime-20261128-131643-7cb37aa6/flutter-display-window-4289098639/flutter-display-window-lifecycle.json`

新增四个字段均为 true：`fullscreen_host_topology_recovered`、`fullscreen_display_topology_recovered`、`fullscreen_host_dpi_preserved`、`fullscreen_display_dpi_preserved`。实际程序的 DPI 事件使用当前 DPI 和缩小后的建议矩形，验证消息路由及全屏边界保持；不等同真实跨 DPI 移动。原跨标签全屏/退出/恢复、独立窗口隔离、父连接断开及兄弟持续解码检查同时通过，B 解码 **18→341**。

日志 `build/fullscreen-topology-reentrant-window-final-20261128.log`；Release 构建日志位于上述 native-runtime 目录。针对先前的时序差异，用同一最终构建额外连续复验两轮，分别 **20.43 秒、18.43 秒 PASS**（`go test -count=2` 合计 **39.012 秒**），最终实现累计连续 **3/3 轮通过**。额外证据 `build/fullscreen-topology-window-repeat-20261128.log` 及同名目录下的 `flutter-display-window-2761176137/`、`flutter-display-window-448827363/`。

CTest 注册数仍 **117**、已审核非破坏性 allowlist **74**。本轮未改 Dart，未重复上一切片的 widget/analyze，也未跑全量门禁。`git -c core.whitespace=cr-at-eol diff --check` 与 Go 格式检查通过。

## 范围与后续

本轮证明可控几何/消息变化下的全屏恢复，以及实际 Release 对两类顶层窗口的消息接线。物理热插拔、真实混合 DPI、显示器身份变化、显卡重置和长期失败的系统级恢复仍待验收；计时器的真实驱动失败场景未通过物理故障触发验证。全屏关闭后的持久化位置、历史标签关闭导致退出问题保持原待办。

下一项继续检查普通独立屏幕窗口在不规则本地显示布局中的落点和恢复可见性；先做纯几何与本进程窗口测试，物理设备/双机操作后置。C03 真实音质/热插拔、C04 真实应用互通、NVDA、正式服务与生产验收仍待。本轮未安装服务、修改 ProgramData/防火墙/系统安全设置，未向远端 OS 注入输入。
