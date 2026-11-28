# 键盘 Legacy 模式（协议 v63）

2026-11-28 原生钩子发送缺口修复：真实 Flutter Release loopback 发现，切入 Legacy 后普通 B down/up 没有到达主机。`KeyboardState` 已产生 `LegacyKey`，但 `KeyboardCapture::Handle` 的发送条件只包含 `InputKind::Key`，因此虚拟键事件在钩子层被跳过；现两类事件共用发送回调与发送失败释放路径。既有状态机/注入器单测未覆盖实际钩子调用该回调，不能据这些单测认定旧产品路径可用。

修复前证据：`build/native-runtime-20261128-081438-1d0a65d9/run-184722742/`。目标会话 `viewer-keyboard-mode` trace 确认模式为 1，B down/up 等待超时，综合 **30.31 秒 FAIL**。修复后 `-Flutter -MultiWindow -MultiWindowInput` 首轮 **28.69 秒 PASS**（`build/native-runtime-20261128-081546-dd33d0c8`）；补强持键失焦释放后最终 **30.68 秒 PASS**（`build/native-runtime-20261128-081915-c115cd1b/run-1536460433/`）。Release 键盘目标重建及 `keyboard` CTest **1/1 PASS**。

已纳入常规输入验收：隔离 profile 激活模式并核对原生生效 trace；Legacy B 精确 down/up，不混发物理 HID 事件；physical/legacy/local × Ctrl+Tab/Ctrl+Shift+Tab 六项保持本地选中标签不变、主机收到对应 HID/VK 及正确 Ctrl/Shift 位图。Legacy B 的主机 dry-run 注入记录为 `wVk=66`、`wScan=0`，与虚拟键语义一致。物理/Legacy 模式另按住 B 后通过 UIA 将焦点移到原生标签，确认主机在本机 key-up 前收到 release 并生成对应 B-up，之后本机松键不泄漏远端按键；最后恢复原偏好，物理 B、原持键 A 切标签释放、隐藏鼠标拒绝及兄弟录制隔离仍通过。具体证据为最终目录中的 `flutter-header-input-isolation.json`、`input-events.jsonl` 和 `flutter-input-results.json`。

发送分支修复后，可配置快捷键专项 `-Flutter -KeyboardShortcuts` **10.29 秒 PASS**：Ctrl+F7 开关控制、捕获期间 Ctrl+F8 切换本地统计、关闭控制后拒绝 A、关闭捕获后的 Ctrl+F8 Flutter 回退及功能键不送往主机均通过。证据：`build/native-runtime-20261128-082028-289af188/run-4282986086/flutter-input-results.json` 与上级 `acceptance.log`；结果七项快捷键字段全为 true。

上述为实际查看端/QUIC/主机 dry-run 链路，不向远端 OS 注入；不替代双机应用最终字符、非 US 布局、AltGr/死键、实际输入法或安全桌面验收。以下为功能引入时的历史设计和测试范围。

2026-11-10。查看端新增第三种键盘模式“传统按键”（Legacy），与已有“物理按键”（Map 方向）和“本地输入法”（Translate 方向）并列。协议升到 v63，两端需要同时升级。

## 使用行为

- **物理按键**：发送 HID usage，按物理位置映射，远端布局决定字符（原有默认）。
- **传统按键**：发送本机低级键盘钩子报告的 Windows 虚拟键码（VK），主机用 `SendInput` 注入同名按键，由主机布局和输入法解释。适合远端布局与本机一致、但希望远端输入法/死键/AltGr 直接参与的场景；本机不翻译字符。
- **本地输入法**：本机组合、候选窗口和 Unicode 提交，主机按文字注入（见 [本机键盘布局与输入法](local-keyboard-ime-2026-11-09.md)）。
- 三种模式互斥。切换或停止控制前先释放已按住的远端按键；模式按设备保存，显示器子窗口独立选择。
- 锁定键（Caps/Num/Scroll）仍留在本机切换，主机按位图差异补一次敲击同步；修饰键按各自的模式记录和释放，避免切模式后卡键。
- 菜单标题为“传统按键”，副标题说明“发送虚拟键码，由远端布局和输入法解释”。

## 实现

- 协议：`InputKind::LegacyKey = 6`，复用固定 24 字节 `InputEvent` 的按键槽位承载虚拟键码，动作仍为 Down/Up；解析拒绝 0、超过 `0xFF`、非法动作和非按键字段非零，注入层另外拒绝 `VK_PACKET`/`VK_PROCESSKEY`。见 `include/chast/protocol.h`、`src/net/protocol.cc`。
- 主机：`make_legacy_keyboard_input` 只设置 `wVk`，不设 `KEYEVENTF_SCANCODE`；扩展键补 `KEYEVENTF_EXTENDEDKEY`。`apply_legacy_key` 维护独立的按住表，`sync_modifiers` 逐键按原模式释放/按下，锁定键用 `lock_bit_for_vk` 对齐。注入仍带本进程标记，回环过滤不变。见 `include/chast/input.h`、`src/win/input.cc`。
- 查看端：`KeyboardCapture::SetLegacy` 让钩子改发 `LegacyKey`，重复按下去抖、AltGr 合成 Ctrl 过滤、快捷键逃逸和锁定键本地处理沿用原有逻辑。`ViewerBridge::SetKeyboardMode` 接受 `physical`/`legacy`/`local`，切换前排空远端输入并在失败时回退物理模式。见 `app/windows/viewer/keyboard_capture.{h,cc}`、`app/windows/viewer/viewer_bridge.{h,cc}`。
- Flutter：`ViewerKeyboardMode` 枚举、按设备偏好（`legacy` 持久化，未知值回退 `physical`）、主会话与显示器子窗口菜单和中英文文案。见 `app/lib/viewer_bridge.dart`、`app/lib/view_prefs.dart`、`app/lib/widgets/keyboard_mode_button.dart`。

## 验证

- 自动化通过：`chast-protocol-test` 覆盖 Legacy 往返与零 VK/越界 VK/非法动作/非按键字段拒绝；`chast-keyboard-test` 覆盖虚拟键注入参数（含扩展键）、按住/释放、重复过滤、修饰键与锁定键同步、锁定键敲击不误释放编号相同的 Legacy 按住键、切回 Map 后行为恢复、dry-run 注入序列不出现扫描码；Flutter `view_prefs_test` 覆盖 `legacy` 持久化与未知值回退，`flutter analyze` 无问题，完整 `flutter test` 通过。
- 已构建：主机库与测试、`chast-viewer-probe`、Windows 查看器 Release bundle；Release 全量 ctest **69/69** 通过（914.66 秒，无并发负载）。
- 待人工验证：真实双机非 US 布局、AltGr、死键、远端输入法、快捷键混合（Ctrl/Alt/Win 组合）、远程桌面嵌套和安全桌面输入；当前自动化只证明协议与注入参数，不证明目标应用的最终字符。
- 边界：虚拟键码是 Windows 概念，非 Windows 查看端不能产生该模式；本模式不替代本地输入法的 Unicode 提交，也不改默认的物理按键行为。
