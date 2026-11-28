# C04 剪贴板写入准备失败保护

日期：2026-11-28；分支：`codex/complete-workspace-2026-11-20`，未提交工作区。

## 问题与修改

在继续检查实际剪贴板互通前，发现 `write_clipboard()` 与其原有“先准备全部格式，失败时保留旧内容”的约定不符。混合项包含 Text、RTF、PNG 和 SVG 时，任一格式的 `GlobalAlloc`、`GlobalLock`、文本转换或格式注册失败，旧实现会跳过该格式，继续 `EmptyClipboard()` 并发布其余格式，最终报告成功。因此本地准备失败也会覆盖旧内容，并丢失远端项的一部分。

现改为：任一应发布的原生表示无法准备，就释放本轮已分配的句柄并返回失败，不打开或清空剪贴板。PNG 的 `PNG` 与 `image/png` 两个别名分别准备独立句柄；两个都必须准备成功。FileList 沿用专用文件写入路径。清空之后 `SetClipboardData()` 被系统拒绝的情况仍保留其他已接受格式，不宣称系统发布阶段具有事务回滚能力。

## 回归与结果

新增 `tests/clipboard_write_test.cc` 编译真实 `clipboard_win.cc` 实现，仅替换 Win32 边界。内容校验、文本转换、HGLOBAL 内容及写入/释放逻辑仍使用产品代码；剪贴板所有权由进程内 fake 提供，测试不会读取或覆盖用户剪贴板，也不需要私有窗口站权限。

覆盖五次分配/锁定的每一个失败位置（SVG、两个 PNG 别名、RTF、Unicode 文本）、两次文本转换失败、格式注册失败、剪贴板被占用、清空失败，以及正常多格式发布。验证拒绝结果、错误原因、旧内容不变、全部暂存句柄回收；成功场景独立核对 Unicode/emoji/换行/空白、终止字符、文本最后发布、PNG 别名字节完整及不同句柄。系统拒绝单一 PNG 格式时验证其句柄释放和其他格式保留。

- 修复前：`clipboard_write` 与 `clipboard_write_registration` **2/2 FAIL**。分别 48/4 个断言失败；同次正常发布、占用和系统拒绝对照场景通过。日志：`build/clipboard-write-before-20261128.log`。
- 修复后：上述两项及真实 QUIC 的 `clipboard_async` **3 项实际 PASS**，共 16.36 秒；`viewer_clipboard_native` **1 项 Skipped**，当前 token 创建私有窗口站返回 Win32 错误 5。日志：`build/clipboard-write-fixed-tests-20261128.log`。
- CMake Release `chast-clipboard-write-test`、`chast-clipboard-async-test`、`chast-viewer-probe`、`chast-host` 构建通过。日志：`build/clipboard-write-fixed-build-20261128.log`。
- Flutter Windows Release 构建通过，14.1 秒。日志：`build/clipboard-write-flutter-build-20261128.log`；保留已有 LNK4098/LNK4199 警告。
- 两项新 CTest 加入 reviewed non-destructive allowlist，注册总数由 108→110，该列表由 72→74；本轮没有运行全部 74 项或全量发布门禁。

复跑：

```powershell
cmake --build build/root --config Release --target chast-clipboard-write-test chast-clipboard-async-test chast-viewer-probe chast-host -j 4
ctest --test-dir build/root -C Release -R '^(clipboard_write|clipboard_write_registration|clipboard_async|viewer_clipboard_native)$' --output-on-failure
```

## 剩余验收

本次证明产品写入器在准备失败时保护旧剪贴板，以及既有 QUIC 剪贴板往返不回归；fake 所有权检查不替代真实 Windows 应用复制/粘贴。实际剪贴板提供方、应用间 SVG、剪贴板按钮到双机目标应用的最终键入仍待可用环境。当前权限限制没有被绕过，也未修改完整性标签、系统设置、服务、防火墙或 ProgramData。H01/安全治理和标签关闭路径未修改；本轮未提交/推送。
