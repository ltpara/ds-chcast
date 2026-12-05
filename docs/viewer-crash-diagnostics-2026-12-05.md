# C03 查看端进程外异常取证

日期：2026-12-05。目标是补齐退出码之外的异常、模块及转储证据，定位 2026-11-22 标签关闭后的历史退出。历史根因尚未确认，本次不改查看端标签关闭实现，也不把未复现写成修复。

## 当前实现

新增 `server/internal/processdiag` 和命令 `server/cmd/chast-diagnose`。诊断器附加到一个明确的 Windows x64 PID；附加前用 `IsWow64Process2`（旧系统回退 `IsWow64Process`）检查目标，32 位 WOW64 目标在创建证据目录和附加之前即以 unsupported 错误拒绝，因为事件解码、CONTEXT 与转储代码只适用于 x64。已有原生验收仍直接启动查看端，所有 UI 操作继续使用查看端真实 PID。观察器不更改命令行，也不调试查看端的 tunnel/server 子进程。

诊断记录包含程序名称/文件 SHA-256、PID、Windows 创建时间、附加/结束时间、退出状态、异常时间/线程/代码/地址、模块名称和模块偏移。不记录命令行、环境、stdin、异常参数数组或调试字符串。SHA-256 读取附加时磁盘映像，用于关联当前构建输入，不声称能证明映像在启动后从未被替换。

只处理调试器自己创建的 `DbgUiRemoteBreakin` 线程中的 `DbgBreakPoint` 附加断点；应用程序异常和断点以 `DBG_EXCEPTION_NOT_HANDLED` 继续，让目标原有异常处理器运行。已处理 first-chance 异常与未处理 second-chance 异常分别记账；first-chance 最多保留 128 条，超过上限累计丢弃数，避免日志无界增长。

调试通知不计入异常记录：first-chance 的 MSVC 线程命名异常 `0x406D1388` 以 `DBG_EXCEPTION_NOT_HANDLED` 原样交回目标自己的处理器，`DBG_PRINTEXCEPTION_C`/`DBG_PRINTEXCEPTION_WIDE_C`（`0x40010006`/`0x4001000A`）以 `DBG_CONTINUE` 继续；三者只累加 `suppressed_debug_notifications`，不写盘、不占 128 条额度。此前真实 Flutter 联测 `build/native-runtime-20261205-133935-b10e10ca/` 的 28 条 first-chance 中 16 条是 `0x406D1388`，其余 12 条是 C++ 异常 `0xE06D7363`。当前 Windows 对 `WaitForDebugEvent` 调试器已把两种调试字符串转换为 `OUTPUT_DEBUG_STRING_EVENT`（回归中实测 0 次以异常形式出现），过滤它们只是防御。未改用 `WaitForDebugEventEx`：它只改变 Unicode 调试字符串的报告方式，线程命名仍以异常到达，按代码过滤对所有 Windows 版本一致。second-chance 的同类代码仍视为真实未处理异常记录。

`processdiag`/`chast-diagnose` 默认只有异常元数据。观察器附加期间 Windows 不调用 WER、LocalDumps，也不调用目标自己的 `SetUnhandledExceptionFilter` 处理器：second-chance 异常直接交给调试器，继续后进程终止。因此没有 dump 时崩溃只留下异常代码、地址和模块偏移，不会另有 WER 报告；`chast-diagnose` 未加 `--dump` 时会在启动时警告。显式启用 dump 后，second-chance 异常才生成 `MiniDumpNormal | MiniDumpWithThreadInfo` 本地转储，保存目标线程的寄存器上下文及异常流，不启用 full-memory。即使小型转储也可能包含栈中的秘密，因此目录创建时就设置受保护 ACL，只允许当前用户、SYSTEM 和 Administrators；没有外发或自动上传。

诊断器先调用 `DbgUiConnectToDbg` 创建本线程的调试对象，并在 `DebugActiveProcess` 之前对它执行 `DebugSetProcessKillOnExit(FALSE)`；`DebugActiveProcess` 复用已有调试对象，所以不存在“已附加但仍带 `DEBUG_KILL_ON_CLOSE`”的时间窗。回归在 `DebugActiveProcess` 返回后立即结束整个诊断进程：旧顺序下目标以 `0xC0000354` 被杀死，新顺序下目标存活并可再次附加。取消或超时执行 detach 并继续目标，不终止查看端；整个诊断进程直接退出也不杀死目标。

`debugger.json` 以临时文件 + 替换写入。其他进程不带 `FILE_SHARE_DELETE` 打开该文件时（编辑器、索引、杀毒），替换会遇到共享/拒绝访问错误：中间保存按指数退避重试约 0.2 秒，仍失败则记录 `save_failures`/`last_save_error` 并继续观察，不再 detach；第一次保存（附加前验证目录可写）仍然失败即退出；结束时的最终保存一定执行，重试约 4 秒，失败才使会话返回错误。DbgHelp 写入是同步 API，转储耗时可能超出观察轮询间隔；观察器只能在 API 返回后继续处理事件。转储失败在 JSON 明确记录，并最终使诊断会话返回失败，不伪造成功证据。

Windows 自动在目标线程/进程退出事件被继续后关闭调试 hThread/hProcess，观察器只显式关闭调试事件的 hFile；另行 OpenProcess/OpenThread 得到的句柄由自身释放。这个区别经线程退出与句柄复用回归核验。

## 使用方式

先构建工具：

```powershell
go -C server build -trimpath -o ..\build\code-review-2026-12-05\chast-diagnose.exe ./cmd/chast-diagnose
```

已有查看端运行时，以准确 PID 附加：

```powershell
.\build\code-review-2026-12-05\chast-diagnose.exe --pid <viewer-PID> --out .\build\viewer-diagnostics --timeout 30m
```

需要本地异常转储时显式增加 `--dump`；为捕获罕见崩溃而附加时应加上，否则附加期间崩溃只有代码与地址。不要将账号令牌、连接密码或完整命令行传给诊断工具。当前版本支持 Windows x64 目标；32 位 WOW64 目标明确拒绝，其他平台明确返回 unsupported。

原生单机验收：

```powershell
.\tools\test-native-runtime.ps1 -Flutter -MultiWindow -MultiWindowCloseFailure -ViewerCrashDiagnostics
```

`-ViewerCrashDiagnostics` 启用观察器，并同时启用 second-chance 本地小型转储：附加期间不会有 WER 报告，没有 dump 的崩溃只剩代码和地址。`-ViewerCrashDumps` 保留为同义开关。只要元数据时直接运行 Go 验收并设置 `CHAST_NATIVE_VIEWER_CRASH_DUMPS=0`。未传这两个参数时保持原先验收方式。启用诊断时查看端以 `CREATE_SUSPENDED` 创建，观察器附加后才恢复其初始线程，启动阶段的异常也能捕获；附加失败时直接结束这个从未运行的查看端。目标在附加前启动时，加载器会在进程初始化时报告一次断点，观察器把它原样交回且不记为应用断点（`loader_breakpoint: true`）。诊断目录位于该轮原生验收目录的 `process-diagnostics-<random>/`，与既有 lifecycle trace 和逐进程退出 JSON 共同定位；观察器附加期间崩溃不会产生 WER 元数据，`viewer-failure-diagnostics.json` 中缺少 WER 记录是预期结果，不能据此判断没有崩溃。

## 故障验证

运行 `tools/test-process-diagnostics.ps1`，仅启动新的 `chast-crash-fixture`，不操作 SCM、驱动、注册表或用户配置。

覆盖普通退出、显式非零退出、已处理异常、应用断点、first-chance 风暴、访问违例的元数据/转储两种模式、fail-fast、子进程无 debugger、取消后目标存活与再次附加、整个观察进程在就绪后及 `DebugActiveProcess` 刚返回时退出后的目标存活，以及 128 个目标线程退出时 512 个观察器自有事件句柄不被破坏。新增：200 轮调试字符串与线程命名不占 first-chance 额度（目标为测试二进制自身，线程命名在原生线程上由原生向量处理器恢复，无需重建 C++ 夹具）；`SysWOW64\cmd.exe` 被拒绝且不留证据、不被调试；`CREATE_SUSPENDED` 启动且门事件预先置位时捕获启动阶段的访问违例及转储，加载器断点不入记录；`debugger.json` 被无 `FILE_SHARE_DELETE` 句柄占用时重试成功、持续失败只记账不 detach。

转储检查解析 `MDMP` 头和流目录，核对异常码、目标线程 ID、上下文范围、线程/线程信息流；访问违例还核对保存的 RIP 等于故障指令地址，并拒绝 full-memory 流。C++ 原生 ABI 夹具验证 DEBUG_EVENT、EXCEPTION_RECORD、CONTEXT 及 DbgHelp pack(4) 的大小/偏移，避免仅测试 Go 自己声明的结构。

最终故障证据：`build/process-diagnostics-20261205-133845-26625243/`；汇总 `build/code-review-2026-12-05/debugger-fault-injection-current.log`。测试中的 observer-exit 子进程入口在父进程有意跳过，由独立子进程实际执行，不能把它列为缺失的产品场景。

## 失败记录与真实联测

首轮转储测试发现 `MINIDUMP_EXCEPTION_INFORMATION` 使用 pack(4)，普通 Go 结构的 24 字节布局不正确。现以 16 字节显式编码并通过原生 ABI 与转储内容验证。

首次真实 Flutter 附加发现提前关闭调试 hThread 会引发句柄复用损坏，验收进程出现 `runtime.semawakeup` / invalid handle。修正为 Windows 管理调试进程/线程句柄，并增加线程退出回归。失败目录 `build/native-runtime-20261205-131942-28698d35/` 保留，遗留测试主机通过 PID、映像路径、创建时间和哈希核对后清理，记录在 `run-3067747875/orphan-cleanup.json`。该失败是新增诊断器问题，不能解释 11-22 历史退出。

随后一轮关闭/重连在既有悬停 tooltip 检查失败，目录 `build/native-runtime-20261205-133132-3c32ce07/`；观察器正常记录退出，未捕获 second-chance 异常。保持原断言复验，`build/native-runtime-20261205-133610-03a9fa5d/` 以 71.16 秒通过完整关闭失败注入、三轮关闭/重连及定向断开。前一轮 tooltip 失败仍作为时序不稳定证据保留，不能用复验通过删除失败记录。

进一步将附加断点限定到目标 ntdll 的 break-in 线程/断点偏移后，最终当前源码联测 `build/native-runtime-20261205-133935-b10e10ca/` 以 **76.34 秒通过**。`run-1716874539/process-diagnostics-935121a4aa4baac5f304e5d2e5897c4e/debugger.json` 保留 28 条 first-chance 事件、0 条 second-chance，最终退出码 `0x00000001` 与逐进程记录的 `cleanup_requested=true` 对应，属于验收末尾清理证据，不能视为历史退出复现。

当前源码的 `go test ./... -count=1`、`go vet ./...`、Windows 诊断器构建及 Linux unsupported 分支交叉构建均通过。全量日志为 `build/code-review-2026-12-05/go-c03-controlrole-full.log` 与 `go-c03-controlrole-vet.log`，原生联测汇总为 `c03-debugger-current-acceptance.log`。跨平台构建只证明明确的 unsupported 分支可编译，不表示支持 Linux 调试。

这些结果证明取证链和对应本机流程可运行；观察器会暂停异常事件，可能影响时序。默认未附加和诊断附加两种证据必须区分，且仍需真正历史同类退出的异常、栈或可靠关闭证据才能确认 C03 根因。
