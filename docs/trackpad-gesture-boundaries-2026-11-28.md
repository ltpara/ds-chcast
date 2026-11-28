# C04 触控板手势生命周期与方向设置

日期：2026-11-28；分支：`codex/complete-workspace-2026-11-20`，未提交工作区。

## 本轮修复

`RemoteView` 原来只在失去远程控制权限时取消双指手势。窗口失活、显示纹理/源尺寸变化或切换标注模式时，指针 ID、缩放累计值及小数滚动余量仍保留，迟到更新可能继续发往恢复后的窗口或新的显示源。

现把手势绑定到开始时的活动窗口、显示表面和交互模式。窗口失活、纹理/源尺寸/视频尺寸/视图缩放变化、控制或标注模式变化会清除手势；在后台收到的开始/更新事件也不能建立可在返回前台后继续的旧手势。恢复后只有新的手势开始事件才能发送。后台悬停不会重新启动边缘滚动，重新进入前台并收到新悬停后可正常平移。

另修复“反转滚轮”只影响普通滚轮、不影响双指平移的问题。主会话、独立显示视图和显示子窗口的双指平移现在使用已有 `MouseMapping` 反转两个轴，捏合缩放不反转。设备偏好存储格式和默认方向未改，速度倍率仍只作用于平移。

对照依据来自 D 盘 RustDesk 本地源码，HEAD 为 `55786aaa5709ac0a450aabcf06f9d1fee3119908`。`src/ui_session_interface.rs` 的 `send_mouse()` 同时对 `MOUSE_TYPE_WHEEL` 与 `MOUSE_TYPE_TRACKPAD` 应用 `get_scroll_xy()`；这仅用于确认该设置的交互语义，不代表已完成两个程序的物理设备 A/B 验收。

## 验证证据

- 生命周期修复前：原有 9 项通过，新增 5 项失败，分别为窗口失活、后台开始后返回、纹理更换、源尺寸变化和标注切换。日志 `build/gesture-boundary-before-20261128.log`。
- 生命周期修复后及后台悬停补测：与坐标、标注、主/子显示窗口和偏好回归合计 **58/58 PASS**。日志 `build/gesture-boundary-integration-20261128.log`。
- 方向修复前：主窗口及子窗口的现有集成用例增加方向断言后 **2 PASS / 2 FAIL**，均明确观察到开启反转时仍发出原方向。日志 `build/trackpad-direction-before-20261128.log`。
- 两项修复后的最终回归：**58/58 PASS**，含主会话、独立显示纹理、显示子窗口的默认/反向平移及缩放不变；子窗口恢复焦点后读取新的 300% 速度值。日志 `build/trackpad-final-tests-20261128.log`。
- `flutter analyze --no-pub` 无问题，日志 `build/trackpad-final-analyze-20261128.log`。
- 最终 Windows Release 产品构建 **33.2 秒 PASS**，日志 `build/trackpad-final-build-20261128.log`。较早仅含生命周期修复的构建 132.0 秒通过，最终结论以上述构建为准。

相关测试命令，在 `app` 目录运行：

```powershell
flutter test --no-pub test/remote_gesture_test.dart test/remote_view_scale_test.dart test/remote_view_draw_test.dart test/remote_pointer_test.dart test/display_window_preferences_test.dart test/session_display_streams_test.dart test/view_prefs_test.dart
flutter analyze --no-pub
flutter build windows --release
```

## 验收边界

手势及窗口状态由 Flutter 测试注入，页面原生通道为 mock。本轮证明事件取消、偏好和传出参数，不证明 Windows 物理精确触控板、驱动惯性/灵敏度、真实混合 DPI/热插拔或双机应用的最终表现。此前发送文本/本地 IME 的实际窗口 dry-run 证据仍按其原记录成立，未在本轮重复运行。

H01/安全治理及标签关闭路径保持原工作包。本轮未安装服务、修改防火墙/ProgramData 或执行真实远端 OS 输入注入，未提交/推送，未运行全量发布门禁。
