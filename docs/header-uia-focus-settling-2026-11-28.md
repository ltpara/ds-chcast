# 原生标签 UIA 焦点等待修正

日期：2026-11-28；分支：`codex/complete-workspace-2026-11-20`。

本轮修正验收脚本在 UIA `SetFocus()` 返回后立即判断前台的竞态，没有修改产品的焦点或标签关闭逻辑，也没有提交/推送。

## 复现证据

此前 `083651-9d13a8fd/run-3577327392` 和 `094959-f37248f1/run-389535666` 两轮在新建连接按钮获焦时报告前台异常。新增窗口 HWND、父窗口、根窗口、进程、线程、类名、样式和焦点采样后，再次复现于：

`build/native-runtime-20261128-100308-c02e8bbf/run-1331695886/flutter-header-input-isolation.json`

该轮组合 **34.69 秒 FAIL**：第二轮新建按钮正向快捷键准备阶段，前台 HWND 短暂等于按钮 `3671634`，根窗口仍是宿主 `4064842`，实际焦点暂留标签 `2885198`。首次后续采样已经恢复为宿主前台、按钮焦点，随后 12 次约 25 毫秒间隔的采样保持正常。整个观察过程没有恢复前台或重新设置焦点，失败记录仍保留为 FAIL。

这证明本次失败的立即断言读到了 UIA 调用后的过渡状态。它不证明 Windows/UIA 内部为何产生该状态，也不等同于修复所有产品失焦情形。

## 修改与门禁

- `tools/native-flutter-input.ps1` 增加窗口结构描述，不采集非测试窗口标题。
- `tools/native-flutter-header-input.ps1` 封装 UIA 获焦：调用前要求宿主已在前台；调用后最多等待 500 毫秒，只允许**被请求的同进程、同线程、同宿主直接子控件**暂时成为前台，且必须具有 `WS_CHILD` 样式。
- 成功必须连续两次采样均为宿主前台和精确目标焦点，间隔 25 毫秒；没有恢复前台、重试 `SetFocus` 或发送补偿按键。其他进程、同进程兄弟窗口及错误父窗口立即失败；焦点或子控件前台不恢复则超时失败。
- 普通键盘导航、持键期间和快捷键完成后的检查保持严格，不启用 UIA 过渡容忍。
- 新增 `CHAST_NATIVE_HEADER_FOCUS_REPETITIONS=1..8`，默认 1。每轮保留标签/新建按钮两入口、正反两方向的选中项、唯一可见会话、焦点及零主机按键断言；不改变 Go 原有 60 秒 UI 脚本超时。

## 验证结果

`tools/test-native-header-focus.ps1` 直接加载实际等待函数，用模拟状态验证恢复、延迟过渡、他进程/兄弟窗口/错误父窗口/非子窗口拒绝、超时和普通检查，**11/11 PASS**。该测试不创建窗口、不改变焦点、不注入输入。日志：`build/header-focus-wait-tests-20261128.log`。

实际窗口 `-Flutter -MultiWindow -MultiWindowInput -LocalIme`，重复数 8，**47.73 秒 PASS**：

- 32 次本地栏快捷键切换均通过，主机新增按键均为 0。
- 再次实际捕获一次按钮前台瞬态：按钮 `3737170`、宿主 `6358510`、同线程 `9740`、样式 `5001000B`，随后稳定恢复。证据在 `focus_settling`，不是仅凭“未复现”判定成功。
- 三模式远端快捷键 6 项、物理/Legacy 持键提前释放 2 项、本地导航及远端 Tab 保留、输入法 12 场景和状态恢复、后台输入拒绝及录制隔离同次通过。
- 主机/探针和 Flutter Windows Release 构建成功（Flutter 增量 7.9 秒）。

最终证据：`build/native-runtime-20261128-100601-fcb6e8b8/acceptance.log` 与其 `run-4037183737/` 下 `flutter-header-input-isolation.json`、`flutter-local-ime.json`、`input-events.jsonl`、`flutter-tab-recording-isolation.json`。

复跑时临时设置上述环境变量为 `8`，执行既有 `tools/test-native-runtime.ps1 -BuildDirectory build/root -Flutter -MultiWindow -MultiWindowInput -LocalIme`，并在 finally 中恢复环境变量。主机保持输入 dry-run；没有安装服务、修改防火墙/ProgramData 或执行真实远端系统输入。

## 保留范围

本轮没有重跑特殊组合键/发送文本专项或全量发布门禁，其最近结果见各专题。真实屏幕阅读器、物理设备/实际应用互通、双机，以及 11-22 历史标签关闭退出根因仍未完成；H01/账号安全治理由另一电脑推进。
