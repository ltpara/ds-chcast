# S04：输入注入线程与残留效果清理

日期：2026-12-05；基线 `d47d584` 加当前未提交工作区，账号 schema 保持 v35。承接 [剪贴板与输入阻塞清理](control-role-resource-cleanup-2026-12-05.md)。本阶段将输入注入线程停止、残留状态和未知结果接入原生清理账本。全部资源清理、持久恢复与签名回执仍未完成。

## 输入结果的证明边界

`InputCleanupStatus` 区分线程实际 join、API/observer 结果是否可信、残留 HID/legacy 键、鼠标按钮、触摸 contact、笔和 fallback pointer，以及切换桌面时被放弃的旧状态。只有线程已经 join、结果可信、所有残留为零且没有未核实的旧桌面状态，才返回 complete。

输入 API 明确失败时，现有 held 状态继续保留；停止过程在原线程、原桌面上下文中最多执行三轮释放，两轮之间最多等待 50 毫秒。后续成功可以完成清理，但失败次数保留。持续失败时线程仍会结束，清理结果保持未完成。不会把线程退出当作所有键已抬起。

observer prepare/result 丢失或异常后维持既有永久失败关闭规则，不能为了清理而绕过尚未解决的 journal 边界再次注入。实际桌面切换时放弃的旧状态单独计数；它不能用新桌面当前无 held 状态来证明已恢复。旧状态按桌面名保留，只在注入重新回到该桌面时释放（见下文复审修复）；释放成功才从 `abandoned_desktop_states` 移到 `recovered_desktop_states`。

`stop()` 的并发调用串行等待同一次实际 join。只有 join 完成才发布 thread_joined；第二个调用者不能因为 stopping 已置位就提前返回成功。清理快照与统计使用同一统计锁保护，不从其他线程直接读取 injector 内部 held 容器。

这些是 API 及本机状态证据，不表示已经验收物理键盘、IME、UAC/安全桌面或设备切换行为。

## QUIC 结束与下一次连接

`finish_server()` 先关闭本连接的权限入口，再结束传输、停止并 join 注入器，最后由主机读取最终输入统计和清理结果。结束统计包含最终释放尝试，不再依赖后续析构才发生的输入清理。即使传输 shutdown 返回失败，输入停止仍会执行。

顺序服务的同一 listener 在已完成清理后重建注入器，下一次连接继续有独立、可工作的输入线程。未完成清理或无法建立替代注入器时，不把已停止的旧注入器继续作为可用输入管线。

`HostServer::resource_cleanup()` 增加 input_pending 及详细状态，并与已有 clipboard_pending/block_input_pending 合并到同一个连接 ID、票据 subject/角色修订记录中。旧 worker 离开不会清除失败记录，其他资源的成功清理也不能覆盖它。存在已知 input_pending 时，新的桌面会话准入以明确原因拒绝；不会因此主动关闭其他已经运行的账号会话。文件、终端、摄像头和端口转发会话没有输入面，仍可准入，且不授予输入与阻止输入权限。

账本目前仍是进程内证据。进程重启后的旧输入效果、正式恢复/退役及解除未完成状态必须依赖后续持久恢复协议，不能以重启后内存为空宣称旧效果已经清理。

## 验证要求

原生用例直接调用真实注入器的 dry-run API 边界，覆盖短暂失败重试成功、持续 HID/鼠标/触摸/笔释放失败、未知结果不得变成 complete、重复 stop 与两个并发 stop 调用。没有物理输入注入。

真实 host/viewer loopback 验证键盘输入到注入器、断开后最终统计等待 join、持续失败记录在 listener 中保留、新准入明确因旧输入清理未完成拒绝，以及正常重试后顺序 listener 的新注入器继续工作。角色完整链路仍需独立复验；文件会话的成功不能代替输入清理用例。

最终原生六项 **6/6 通过，320.79 秒**：`protocol`、`keyboard`、`host_parity`、`host_control`、`clipboard_async`、`host_ticket_lease`。没有失败或跳过；完整日志 `input-cleanup-final-native-tests.log`，完整断言 `input-cleanup-final-native-assertions.log`。其中 host/helper 关联回归 259.78 秒，输入 host loopback 21.11 秒。第一轮同六项为 315.49 秒，最终轮补并发 stop 与权限入口关闭时点后复验，不累加为十二个不同项目。

最终产品源码的完整 HTTP 签票/角色编辑→编译后的 agent→原生 tray/QUIC 文件会话测试 **5.06 秒通过**，日志 `input-cleanup-full-role-pipeline.log`，产物 `build/native-input-cleanup-20261205/role-event-1157392027/`。保留角色账号隔离、未使用旧票据拒绝、恢复后新票据准入及 journal 保留时重启修复的断言。该文件会话测试不等于完整角色绑定的桌面输入清理链路；输入清理证据来自本阶段独立的真实本机认证桌面会话和 dry-run 注入器用例。

本阶段没有更改 Go 或 Dart 产品源码，不将前阶段 Go 全量/vet、PostgreSQL 或默认 Flutter 联测记为新执行的结果。日志除另列目录外均位于 `build/code-review-2026-12-05/`。真实物理输入、UAC/SCM/安全桌面与双机验收仍待。

## 当前开发产物

Windows 主机、服务和探针构建通过；Flutter Windows Release **235.4 秒通过**，日志 `input-cleanup-product-build.log` / `input-cleanup-client-build.log`。当前 unsigned 开发候选为 `build/offline-candidate-controlrole-input-cleanup-20261205/chast-0.1.0-setup.exe`，**49,258,543 字节**，SHA-256 `318066df3c4f22f1ee36f19cdcd46f1de49b6f116d043feddc559b4472999b2c`。

安装器仅执行 `--list`；18 个嵌入文件的 allowlist、CRC 与当前 Release 输入完整字节比对通过，包内 agent 与完整角色链路测试输入相同。逐文件及测试二进制哈希、验证范围在同目录 `candidate-evidence.json`，验证日志 `input-cleanup-candidate-verification.log`。

单独服务端 `build/code-review-2026-12-05/chast-server-controlrole-input-cleanup-v35.exe`，SHA-256 `435448db7eef28eb65a23f4aeeb058f2b7c7e0a84dee2d38ef8bab1747b6167c`，与事件/前清理阶段一致，因为 Go 产品源码未变。客户端包不含服务端。未实际安装、部署、正式签名或包含 H01 release manifest/可选驱动；原发布公钥/key id 保持。C03 历史退出未复现，也未定位。

## 复审修复

**桌面切换后的自愈。** 按键或按钮按住时出现 UAC 或锁屏，旧状态原先只计数且永远不能完成，listener 因此拒绝所有新会话直到进程重启。现在注入线程切换桌面时把 held 键、按钮、触摸、笔和 fallback pointer 按桌面名保存；回到同名桌面时恢复为当前 held 状态并在该桌面释放。释放失败的部分作为该桌面的 held 状态继续保留和计数，仍然失败关闭。保存期间注入线程空闲时每秒检查一次输入桌面，不依赖新的输入事件。会话结束时仍未回到原桌面的，账本保留已停止注入器的重试入口；listener 每秒最多一次、以及每次准入前，用短期线程附着到当前输入桌面重试，只在原桌面释放，成功后清除 input_pending。未知 observer 结果、仍在运行的注入器和同一桌面上被 OS 拒绝的抬起不会被重试。桌面名读取失败的状态不会匹配任何桌面，保持未完成。

**注入器替换与回调的竞争。** InputRelease 在 Hello 和权限检查之前由 MsQuic 回调处理。顺序 listener 原先先释放连接槽再替换注入器，新连接的回调可能与替换写入并发。现在注入器只能在锁内读取或替换，调用方持有共享快照；`reset_for_next_client()` 在旧连接关闭之后、释放连接槽之前完成替换。多 viewer `accept()` 在已经活动的连接上安装注入器，也走同一把锁。替换条件不变：清理未完成或无法创建替代注入器时 `wait_for_client()` 拒绝；它在拒绝前会先重试桌面切换留下的状态。

**策略文件共享读取。** agent 用临时文件加 rename 替换 policy state 和 `.control-policy` journal，chast-host 原先用 std::ifstream 读取，不允许删除共享，读取期间任何替换都会失败。现在以 FILE_SHARE_READ|FILE_SHARE_WRITE|FILE_SHARE_DELETE 打开后读取，解析不变。本机实测：读取线程连续读取时，POSIX 语义替换（FileRenameInfoEx，REPLACE_IF_EXISTS|POSIX_SEMANTICS）0/298 失败；旧 ifstream 读取下同一替换 161/200 失败；Go `os.Rename` 使用的普通 MoveFileEx 替换在新读取方式下仍有 88/199 以 ERROR_ACCESS_DENIED 失败，因为目标只要有打开句柄就不能被普通替换。因此 agent 一侧仍需保留重试，或改用 POSIX 语义替换。

验证新增：`keyboard` 覆盖运行中回切释放、停止后重试、回切释放失败仍失败关闭；`host_control` 覆盖真实 loopback 中的拒绝、文件会话准入、回切后自愈及再次准入；`display_subscriptions` 覆盖顺序 listener 重置时立即接入的 peer 的 InputRelease 全部到达替代注入器（回归保护，不能确定性地复现原竞争）；`host_settings` 覆盖并发读取下的原子替换。

## 下一阶段

继续补 QUIC 队列/回调、文件哈希与上传、虚拟剪贴板读取、媒体订阅与录制封口、helper/elevation 及显示恢复的退出结果，再汇总完整 subject/修订/serial 回执，由设备密钥签署并在服务端持久验证。共享资源的清理应退出对应连接的订阅，保留其他账号仍使用的资源。S04 和总体修复目标继续推进。
