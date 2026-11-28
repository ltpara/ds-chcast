# C04 发送文本：会话边界修复与本机验收

日期：2026-11-28；分支：`codex/complete-workspace-2026-11-20`，当前未提交工作区。

## 已修复的问题

发送文本对话框原先在确认时直接调用 `ViewerBridge.sendText()`。对话框打开后关闭本地控制、主机撤销输入权限或页面更换连接时，旧草稿仍会调用原生发送接口。新增页面级回归在修复前为 **1 PASS / 3 FAIL**，后三种情况均能观察到错误的调用。

现在打开入口和确认时都会检查页面存活、关闭/重连状态及输入权限；草稿还绑定打开时的页面连接代次和轮询代次。同一主机重连也会改变轮询代次，因此重新开启控制后仍不能确认上一次连接的草稿。拒绝时保留草稿并显示发送失败，避免用户丢失输入。

Windows 原生桥改用 `SharedViewerSession::SendText()`，复用会话代次、窗口焦点、流归属和主机输入权限检查，并先释放已有远端持键；隐藏标签及正在退出的 bridge 不发送。原生门禁与 Dart 页面检查共同约束发送范围。

## 验证结果

| 层级 | 本轮证据 | 范围 |
| --- | --- | --- |
| Flutter 页面回归 | `session_send_text_test.dart` 6/6 PASS | 正常 Unicode/空白、控制关闭时入口拒绝、草稿期间关闭控制、主机撤权、更换连接、同主机重连 |
| 受影响 Flutter 回归 | 三个测试文件合计 **17/17 PASS** | 页面发送边界、对话框读取剪贴板/编辑行为及启动轮询；原生通道与剪贴板平台接口使用 mock |
| 静态检查 | `flutter analyze --no-pub`、`go vet ./internal/api` PASS | 当前工作区；不等于全量发布门禁 |
| 首次实际对话框验收 | **40.56 秒 PASS** | 真实 Flutter Windows → QUIC → 主机 dry-run；合成草稿预览、取消和确认 |
| 正式 `-SendText` 入口复验 | **36.96 秒 PASS** | PowerShell 场景检查，加 Go 独立核对原始主机 INPUT trace；同时通过标签导航输入隔离、持键释放、后台鼠标拒绝和录制隔离 |

复跑命令（Flutter 命令在 `app` 目录，Go 命令在 `server` 目录）：

```powershell
flutter test --no-pub test/session_send_text_test.dart test/send_text_dialog_test.dart test/session_start_polling_test.dart
flutter analyze --no-pub
go vet ./internal/api
```

仓库根目录的实际窗口专项：

```powershell
.\tools\test-native-runtime.ps1 -BuildDirectory build\root -Flutter -MultiWindow -MultiWindowInput -SendText
```

`-SendText` 必须搭配上述三个 Flutter 多窗口输入参数。脚本保存/恢复 `CHAST_NATIVE_SEND_TEXT`，未指定开关时不启用专项。主机始终 `--input-dry-run`，不安装服务，不修改 ProgramData、防火墙或系统输入法配置。

专项以本地合成 Unicode 按键填写两次草稿：第一行前置两个空格及 `你好🙂`，第二行 `Z` 后置两个空格。第一次预览后 Escape 取消；第二次通过 Tab 导航到“发送”后确认。预览、焦点导航及取消阶段不能产生主机键盘事件；确认后逐项比对 UTF-16 单元的 down/up，emoji 使用代理对，换行对应 Return down/up；禁止额外物理/Legacy 键及重复发送。

Go 使用 JSON 中的事件区间重新读取 `input-events.jsonl`，独立生成期望字符序列，不仅依赖脚本的 `passed` 标记。正式复验的预览/取消区间无新增事件，确认区间新增 24 项：4 项释放控制阶段记录及 20 项键盘 INPUT，内容和顺序均正确。

证据目录：

- 首次：`build/native-runtime-20261128-084524-f7a6a4ab/run-3680947610/`。
- 正式入口：`build/native-runtime-20261128-085030-d96a1651/run-2708357222/`；上级目录有构建及 `acceptance.log`。
- `flutter-send-text.json` 保存区间、预期和实际序列；`flutter-send-text-*.png` 保存草稿预览、确认前及确认后的窗口截图。

## 剩余范围

实际窗口专项没有读取或修改用户系统剪贴板，仅验证合成草稿到主机 dry-run INPUT 的链路。剪贴板按钮的读取/编辑并发由 widget mock 覆盖，真实剪贴板提供方、应用间 SVG 粘贴和双机目标应用的最终效果仍待验收。未执行真实主机 OS 输入注入；物理触控板、其他输入法/候选窗口、物理显示和音频场景继续按原计划推进。

本轮未修改标签关闭路径或 H01/安全治理工作包，未提交/推送，也未重跑全量发布门禁。此前本地输入法专项后偶发前台丢失的根因仍未知，本次通过不能将其标为已修复。
