# 2026-12-05 代码审核问题修复

最新阶段已将输入线程实际 join、残留输入、有限释放重试与未知结果接入原生清理账本；已知清理失败阻止新准入，正常清理后下一连接使用新注入器。最终原生六项 6/6（320.79 秒）、完整 HTTP→编译后的 agent→原生角色链路（5.06 秒）及 Windows Release 通过。当前候选为 `build/offline-candidate-controlrole-input-cleanup-20261205/`。范围和证据见 [输入清理阶段记录](control-role-input-cleanup-2026-12-05.md)。下文按阶段保留历史状态、产物和失败证据。

本次修复对应同日审核的 R01、R02、R03，以及后续功能核对发现的 R04，基于 `d47d584`。修改安装器、查看端及服务端源码，补充故障及并发回归；没有执行真实驱动安装、机器服务写入或重新签名发布安装包。

## R01：驱动效果与文件回滚的边界

安装顺序调整为：文件替换与安装器复制 → 驱动输入预检 → 注册信息和服务安装 → 原服务恢复启动 → 虚拟显示驱动调用 → 完成安装。

驱动输入预检只检查随包 host、驱动目录及日志路径，发生在登记和服务安装之前。登记或服务失败时，驱动尚未调用，仍使用既有文件和登记回滚。

驱动调用是独立进程，会提交持久设备、所有权及显示数量状态，也可能在返回失败前提交部分效果。安装器无法仅凭退出码证明应自动卸载哪一个设备、或安全恢复哪一份布局。因此该调用失败后不执行会删除管理程序的普通回滚，而是：

- 返回可通过 `errors.Is` 识别的 `ErrInstallRecoveryRequired`，安装器仍以失败退出，不记录“install completed”。
- 保留本次完整的管理程序、随包驱动工具、登记信息，以及已有版本的文件和快捷方式备份。
- 在安装根创建 `.chast-install-recovery-*.json`。其中保存旧文件的原路径/备份路径映射、原先不存在的文件、修改集合、原注册表值的类型与原始字节、子键及快捷方式备份映射。
- 在错误及安装日志中给出管理程序路径、`--vdisplay status` 检查命令、驱动日志和恢复记录位置，供后续受控恢复使用。

成功的驱动调用仍正常启用请求的显示数量并完成安装；没有禁用虚拟显示功能。需要审批的设备/布局补偿继续使用既有 C++ 恢复流程，安装器没有通过盲目卸载来推断部分失败的系统效果。

代码：`server/internal/setup/setup.go`、`platform_windows.go`、`recovery.go`、`registration_windows.go`。

回归覆盖服务失败、登记失败、驱动输入缺失、首次安装和升级中的驱动部分失败、管理工具/旧版本备份/恢复映射保留，以及成功提交顺序。使用隔离路径、Windows 测试接口和假驱动调用，不触碰真实 SCM 或驱动。

## R03：共享登记的事务互斥

安装和卸载现在同时持有安装根锁及共享登记锁。共享锁使用 Windows 全局对象命名空间：

- 用户安装按当前用户 SID 互斥，同一用户的不同安装根和不同 AppID 也互斥，覆盖共同使用的协议项和开始菜单快捷方式。
- 机器安装使用独立的机器级共享锁，覆盖 HKLM、公共快捷方式、全局服务及机器驱动操作。
- 用户和机器登记范围相互独立；相同物理安装根继续由原先的规范化路径锁保护。

锁在预检前取得，贯穿快照、文件替换、登记、提交或回滚。部分锁取得失败会释放已取得的根锁；进程退出也会释放对象。

卸载的登记、服务和驱动清理仍在主进程同步完成。后台 PowerShell 只删除安装树，因此只继承根锁，防止同一根的重新安装被迟到删除覆盖；主进程结束后，另一安装根可以重新管理已完成清理的共享登记。

清理进程的隐藏窗口由 Win32 创建设置保证，移除了会在该启动方式下阻止 PowerShell 就绪的重复 `-WindowStyle Hidden` 参数。

回归覆盖两个不同根使用相同 AppID 时的“第一份登记后暂停 → 第二份尝试 → 第一份失败回滚 → 第二份重试成功”，跨 AppID 的共享锁、用户/机器隔离、跨进程安装和卸载竞争、锁取得失败后的释放、进程退出释放，以及延迟清理的根锁继承。

代码：`server/internal/setup/install_lock_windows.go`、`setup.go`、`platform_windows.go`。

## R02：录制分段身份与完成记录

编号分段的幂等 ID 由录制意图 ID 和规范化分段文件名确定性派生，并持久化在恢复意图的可选 `segment_ids` 字段中。读取旧队列时，若该分段已有随机任务 ID，则采用并持久化旧 ID，保留已有断点上传 ID。

上传成功后，worker 使用 `completeUploaded` 先持久化意图的 `completed_segment_ids`，再删除队列条目。恢复时跳过已完成分段，并清理在两次写入之间因进程退出而残留的队列条目。最后一个分段仍未封口时，前面的分段也不会再次上传；不依赖旧服务端是否提供幂等接口。

如果上传已在服务端完成，但进程在本地完成记录写入前退出，稳定的分段幂等 ID 仍可让支持幂等上传的服务端返回已有结果。旧服务端的非幂等接口无法提供这一崩溃窗口内的严格去重保证。

意图 JSON 的版本保持兼容，可选字段缺失时按旧格式读取。本地 MP4 保留行为及未封口分段的恢复行为保持既有语义。

回归覆盖上传删除任务后的多次恢复、重建 store 后的 ID 稳定性、不同分段 ID 独立、旧随机 ID 和断点 ID 的采用、完成记录先写入但队列条目残留的恢复，以及真实 worker 重启后仅上传最后新封口的分段。

代码：`app/lib/recording_upload_queue.dart`、`recording_upload_worker.dart`。

## R04：权限空交集不能解释为无上限

现有数据库的账号/设备 `permission_ceiling=0` 表示移除该层上限，但两个非零上限的交集也可能为零。旧 `mintAccessTicket` 只在计算结果非零时裁剪请求，导致账号上限 3、设备上限 4 时，对全权限请求签出 `0xFFFFFFFF`。

`DeviceAdmission` 增加内部 `PermissionCeilingSet`，表示至少一层限制生效。签票在该标记为真或掩码非零时都取交集，因此空交集得到零权限。数据库、API 的“设零移除上限”语义不变；手工构造的既有非零 admission（包括应急访问）仍裁剪。

回归同时验证签名票据中的实际权限、仅设备限制和移除上限后的恢复。通过 Go overlay 仅还原旧签票条件，同一回归明确失败：`disjoint ceilings widened signed permissions = 0xffffffff, want 0`；修复源码通过。没有把仅有中间掩码的断言当作签票验证。

代码：`server/internal/account/device_policy.go`、`server/internal/api/access_tickets.go`。证据：`build/code-review-2026-12-05/permission-before-proof.log`、`permission-intersection-tests.log`。

## C03：持久退出证据

原生进程验收现在对每个托管进程记录启动快照，并在 wait 完成后原子替换为退出快照。字段包含真实目标 PID、程序名称/SHA-256、UTC 起止时间、32 位 unsigned/signed/hex 退出码及 `cleanup_requested`。不序列化命令行、环境、stdin 或原始 wait 错误，避免把凭据写入新诊断文件。

回归验证正常退出、显式非零退出、`0xC0000005` 形状的显式退出码、清理请求及凭据排除。异常形状的退出码不等于异常已发生，cleanup_requested 也不证明清理是唯一原因。该修改只涉及验收 harness，没有修改产品标签关闭路径或安装崩溃处理器，也未生成内存转储。2026-11-22 历史退出仍未定位。

代码：`server/internal/api/native_process_diagnostics_windows_test.go` 和 `native_runtime_windows_test.go`。定向证据为 `build/code-review-2026-12-05/process-diagnostics-tests.log`。

## 自动化验证

以下为最终源码及测试夹具的验证结果。

| 检查 | 结果 |
| --- | --- |
| `go test ./... -count=1` | 通过；后续跨平台测试夹具调整已定向复核 |
| `go vet ./...` | 通过 |
| `flutter test --no-pub --concurrency=4` | 1158/1158 通过 |
| `flutter analyze --no-pub` | 通过，0 issues |
| Windows 安装器构建 | 通过，生成本地验证二进制 |
| 安装器 Linux 分支交叉编译 | 通过；不表示安装器支持 Linux 安装 |

验证过程中同时修正了测试夹具：三个安装日志用例隔离本机待重启状态；会合测试独立分配 TCP 临时端口，避免 UDP/TCP 端口空间冲突；录制测试观察新的完成接口，并在 worker 释放 OS 锁后刷新后续微任务，再推进模拟重试时钟；显示录制测试等待异步命令完成，避免固定 100 毫秒时序假设。仅 Windows 支持的安装成功用例在其他平台跳过，通用测试改用跨平台路径判定。这些调整没有放宽产品权限校验或失败断言。

本次最终全量日志为 `build/code-review-2026-12-05/go-fixes-final.log` 和 `flutter-fixes-verified.log`。原审核探针也保存在该目录；原探针中的“通过”表示复现旧缺陷，不能用它代替修复后的源码回归测试。真实管理员/驱动、双机和正式发布包验收仍需按既有流程进行。

后续 R04/诊断源码的 `go test ./... -count=1` 与 `go vet ./...` 已通过，日志分别为 `go-followup-full.log` 和 `go-followup-vet.log`。本轮未再修改 Dart 源码，前述 Flutter 1158/1158 是同一 Dart 修复工作区的测试证据。

后续构建与原生联测结果：

| 检查 | 结果与证据 |
| --- | --- |
| Release 主机/服务 | 构建通过，`release-configure.log`、`release-build.log` |
| Flutter Windows Release | 构建通过，579.0 秒，`viewer-release-build.log` |
| `test-native-runtime.ps1 -Flutter -MultiWindow -MultiWindowCloseFailure` | 真实 Flutter 单机联测通过，84.82 秒；`c03-diagnostics-acceptance.log` 与 `build/native-runtime-20261205-125433-2d64603c/` |
| 开发候选封装 | 通过；运行安装器 `--list`，并核对 18 个嵌入文件的 CRC 和 SHA-256，全部与当前 Release 输入一致；未执行实际安装 |

原生联测保留了 `run-1013733310/flutter-target-process-exit.json` 与 `host-1-process-exit.json`。两者最终 `0x00000001` 且 `cleanup_requested=true`，来自验收结束时请求的进程清理，不能作为本轮复现历史退出的证据。生命周期及关闭失败注入断言均通过。

## 发布状态核对

检查时实际 `build/CMakeCache.txt` 的发布公钥/key id 为空，`dist/chast-0.1.0-setup.exe` 不存在，故 12-04 文档中的配置/发布包描述只能作为历史记录。现已将既有公开身份 `90ac8e6837028857` / `6R6irdomMXUFSCSC6xgN3l6H9PbCd0uG1ywlDvJdEY4` 配置到当前 CMake 缓存，重建 Release 主机/服务通过。没有生成新的发布身份。

已另构建 `build/code-review-2026-12-05/chast-server-fixed.exe`，包含本轮签票修复；Windows 客户端安装包不包含 `chast-server`，服务端修复需要单独部署。原发布私钥路径尚未取得，正式签名包和发行记录仍待；未把临时密钥或允许 unsigned 的开发包当作正式包。

已生成 `build/offline-candidate-20261205/chast-0.1.0-setup.exe`，大小 49,170,412 字节，SHA-256 `d80883396ed2f69dc6b2e48c6fbfe41a7cb74464bb9164a08221cd6d31ba43bd`。它是显式 `-AllowUnsignedInstaller` 的开发候选；普通安装仍需签名验证，开发安装须额外显式选择 unsigned flag。候选没有 H01 release manifest，也未包含可选 USBMMIDD 驱动，不能用来证明 H01 提权/虚拟显示链路或正式发行验收通过。

逐文件哈希、构建身份及限制记录在 `build/offline-candidate-20261205/candidate-evidence.json`。服务端验证二进制 SHA-256 为 `7654dbba1e1eae03aa91e389d2c30f087aba73e899cece769097f191c479de15`。

功能缺口与设计交付见 [当前推进台账](remaining-features-and-plan-2026-12-05.md)。

## 后续 C03 取证与 S04 实现推进

新增 Windows x64 进程外观察器 `server/internal/processdiag` 与 `chast-diagnose`，`chast-diagnose` 默认只记元数据，小型转储需显式 `--dump`；原生验收的 `-ViewerCrashDiagnostics` 在附加期间默认写 second-chance 小型转储（附加时 Windows 不运行 WER/LocalDumps），`-ViewerCrashDumps` 保留为同义开关。故障回归覆盖未处理异常/访问违例、fail-fast、已处理异常、应用断点、风暴限额、子进程隔离、detach/诊断进程退出后目标存活，以及线程退出不损坏观察器句柄。转储解析确认异常码、线程 ID、上下文/RIP 和线程流，且不启用 full-memory。

实现期间发现并修正 DbgHelp pack(4) 布局及调试 hThread/hProcess 生命周期问题；真实联测的一轮 tooltip 时序失败也完整保留。最终故障验证目录 `build/process-diagnostics-20261205-133845-26625243/`；当前源码真实 Flutter 附加联测 **76.34 秒通过**，目录 `build/native-runtime-20261205-133935-b10e10ca/`。该轮 28 条 first-chance、0 条 second-chance，末尾 exit=1 且 cleanup_requested=true；历史 C03 根因仍未知。使用方式和失败/修正证据见 [C03 取证专题](viewer-crash-diagnostics-2026-12-05.md)。

新增 `server/internal/controlrole`：现有 15 项权限目录、严格三态解析、父链/环/深度验证、跨绑定禁用优先、显式硬性上限及同意掩码、确定性来源/摘要。首批测试验证无法扩权、空上限、继承冲突、incarnation/父 revision 变化及与原生协议权限位一致。当前模块未接入生产授权，数据库/绑定/API/主机撤权/管理台仍待；不能标记 S04 完整交付。

最终 `go test ./... -count=1`、`go vet ./...` 通过，日志为 `go-c03-controlrole-full.log` / `go-c03-controlrole-vet.log`。生成 Windows `build/code-review-2026-12-05/chast-diagnose.exe`；unsupported 分支 Linux 交叉构建通过。PowerShell 解析、Go 格式及 `git diff --check` 通过。产品 Flutter/C++ 关闭路径未修改，未重跑已通过且源码不变的 Flutter 全量测试。

## S04 存储/API 阶段与实库告警修复

账号 schema 推进至 v34，SQLite/PostgreSQL 共用角色、账号/设备绑定及事务序号存储。角色图、绑定与 CAS 写入经数据库锁串行，失败事务完整回滚；读取使用一致快照，作用域摘要绑定相关账号、设备、角色/绑定修订，不随无关定义变化。已开放角色定义 CRUD API，新管理权限与 Admin Role、设备令牌范围独立；绑定激活、生产签票/主机执行/撤权及完整管理台仍待接线。

新增权限不自动扩展旧自定义 Admin Role 权限列表，且保持旧治理角色的最后管理者保护。内置 admin 目录在迁移时同步新键并刷新实际变化的修订。角色定义变更使用独立审计动作及 `control_role_definition_changed` 告警，避免被误标为 Admin Role 权限或主机实际能力已改变。

较广 PostgreSQL 验收发现旧告警主机筛选的大小写差异：重写层移除 `COLLATE NOCASE`，普通 TEXT 列变成区分大小写。改为 ASCII 主机 ID 的显式 `LOWER(host_id)=LOWER(?)`；双后端回归覆盖精确过滤、大小写、空白及原拼写保留。

| 验证 | 结果与范围 |
| --- | --- |
| Go 全量与 vet | `go-controlrole-storage-verified-full.log` / `go-controlrole-storage-verified-vet.log` 通过；最终作用域摘要调整又完成定向回归及 vet |
| 完整隔离 PostgreSQL/HTTP 权限 | 33 顶层通过，0 失败/跳过/残留 schema；`build/postgres-console-20261205-141630-7e6d9f2f/` |
| 最终 PostgreSQL 定向复核 | 8 顶层通过，0 失败/跳过/残留；`build/postgres-console-20261205-142109-7af51d18/`，不是额外 8 个不同验收项 |
| v33→v34、并发与备份恢复 | SQLite/PostgreSQL 回归通过；真实 pg_dump/pg_restore 恢复角色/绑定/修订/快照，并验证恢复后可编辑与解绑 |
| 管理台既有脚本 | Node 53/53、JavaScript 语法检查通过；只补新权限名称，没有交付 S04 编辑/激活界面 |
| 最终源码定向回归 | `controlrole-current-regressions.log` / `controlrole-current-vet.log` 通过 |

v28 告警迁移测试夹具原先标记 v28，却未包含该版本应已有的 v24 角色表/v26 修订；补齐夹具后通过，没有跳过迁移或放宽断言。所有数据库都在新建 loopback 集群与独立测试 schema 内，结束已停止；没有安装 PostgreSQL 系统服务或操作生产数据库。

生成 `build/code-review-2026-12-05/chast-server-controlrole-v34.exe`，SHA-256 `59ba9acdd500dbf6ca098f0bc5a0550b91edb071698fca381c935233075496f2`。未部署或正式签名。完整阶段记录见 [S04 存储/API](control-role-storage-api-2026-12-05.md)；S04、C03 根因、正式发布包及其他路线仍不标记完成。

## S04 实际签票与原生校验阶段

账号 schema 保持 v34。普通账号签票现在从同一数据库快照读取准入、账号/设备上限及角色/绑定，用作用域修订生成 access-ticket v2。enable 不能增加原请求或越过任何硬性上限；无绑定账号保持 v1 固定字节和签名域。未受管设备的绑定配置拒绝签票/lookup，应急路径保持既有独立鉴权。HTTP 回复中的实际权限和修订是元数据，授权仍以签名票据为准。

Go/C++ 新增独立签名域的 CRP1 完整策略快照及固定跨语言向量。主机验签、核对 subject 修订，拒绝缺失/无效策略、旧修订、v1 绕过和已知 subject 的省略；准入、续票、本机审批后及启动工作前都检查。主机策略通知只接受已持久化的同一份签名状态，并只请求关闭修订变化的账号会话；返回成功还不是资源清理完成或后台签名回执。

真实双账号 QUIC 文件夹具直接签名/写文件并调用原生主机接口，证明 Bob 变化时 Alice 保持、旧 Bob 修订新连接因角色拒绝、Alice 自身变化后才关闭。另有真实异步审批回归：在审批回调内暂停、只写新撤权快照、返回同意，主机独立重读后拒绝，成功会话计数为零。尚未经过服务端→agent 自动投递，不把这些结果表示为完整 S04 已应用。

| 验证 | 结果与证据 |
| --- | --- |
| Go ACL/实际 HTTP 角色签票、全量与 vet | 通过，`controlrole-wire-go.log`、`controlrole-ticket-integration-go.log`、`go-controlrole-ticket-full.log` / `go-controlrole-ticket-vet.log` |
| 隔离 PostgreSQL 实际 v2 签票 | 9 顶层通过，0 失败/跳过/残留 schema；`build/postgres-console-20261205-152620-dfb08293/` |
| 原生角色相关 | 4/4，26.55 秒；`controlrole-native-runtime-verified-tests.log` |
| 新增审批期间撤权后复核 | 同一 `host_ticket_lease` 项 1/1，18.01 秒；完整双账号/审批断言 `controlrole-approval-assertions.log` |
| Release 主机/服务、查看端 | 构建通过；`controlrole-product-host-build.log` / `controlrole-client-build.log`，Flutter 288.0 秒 |
| 默认 v1 Flutter 双标签兼容 | 71.13 秒通过；`controlrole-legacy-client-msaa-verified.log`，产物 `build/native-runtime-controlrole-msaa-verified-20261205/run-3262396657/` |

兼容联测前一轮 104.37 秒失败，截图确认脚本提交的是截断令牌，主机报令牌无效；首次 UIA 字段方案因 Flutter 使用 MSAA 在提交前失败（9.95 秒）。最终脚本直接向正确 HWND 输入，通过 MSAA 等待焦点和每个精确前缀，完整值确认后才提交，新增 JSON 仅记录长度和匹配结果。原有三轮关闭/重连、兄弟标签存活、关闭失败回滚、快捷键、辅助功能及精确连接断开断言均保留并通过。前两轮日志保留，没有修改产品关闭路径，也没有证明历史 C03 根因已解决。该轮有附加诊断器，不能当作无诊断器时序证据。

## 当前离线开发候选

已生成包含本阶段主机/查看端的 `build/offline-candidate-controlrole-20261205/chast-0.1.0-setup.exe`，49,196,503 字节，SHA-256 `3e7b1bb2da9164890cd78517dd422b8cebf20a3497b73b0dea7a9bbd418e3006`。安装器 `--list` 及 18 个嵌入文件 allowlist、CRC、与当前 Release 输入完整字节比较全部通过；候选证据在同目录 `candidate-evidence.json`，验证日志 `controlrole-candidate-verification.log`。未执行安装。

服务端单独构建为 `build/code-review-2026-12-05/chast-server-controlrole-ticket-v34.exe`，SHA-256 `970cc0fc1ae32914ae693e2ca5b8beab417ef4f880d6e9507c3e455b3c75df12`；客户端包仍不含服务端，未部署。此前 `chast-server-fixed.exe`、`chast-server-controlrole-v34.exe` 及 `build/offline-candidate-20261205/` 是更早阶段的产物，旧哈希不代表当前角色实现。

候选继续使用显式 unsigned 开发模式，普通安装仍须正式签名验证，开发安装须显式 unsigned 参数。既有发布公钥/key id 保持，未创建替代发布身份；原私钥未取得，没有 H01 release manifest，也未包含虚拟显示驱动。S04 自动投递、持久高水位/墓碑、实际释放/回执、绑定激活及完整客户端/UI 仍待，其他缺口继续见 [推进台账](remaining-features-and-plan-2026-12-05.md)。

## S04 v35 持久策略与服务端注册投递

账号 schema 推进 v35，新增不随账号删除清理的角色主体历史及每主机完整策略/serial。角色、绑定、账号 cap/ban/delete 和受管设备策略的写事务在提交前保存对应快照，失败回滚全部变更；无关主机/账号保留原 serial/修订。解绑后的账号保留新的 unbound 上下文并继续签 v2；删除后保留零权限撤销记录，同名新账号不能覆盖旧稳定 ID。cap 降低再恢复或封禁再解封都会更换 incarnation。历史上限整笔拒绝新增绑定，不截断旧记录；缺失必要历史不能被当作普通 v1 账号签票。

服务端 `/v1/hosts` 注册回复现在发送独立签名的完整 CRP1，基础设备策略使用同一持久状态。签名器缺失/撤销拒绝回复；普通续约不改变 serial。票据与策略共用 canonical 修订及最终权限上限，修复“cap 仅包含依赖 input 的动作时，票据仍宣称这些动作可用”的元数据差异；overlay 恢复旧表达式的同一 HTTP 签票回归明确失败，当前源码通过。

SQLite/PostgreSQL 生命周期、迁移、并发、回滚、解绑/删除/重建和实际注册验签回归通过；quota/缺失历史故障注入为 SQLite 回归。完整隔离 PostgreSQL **39 项顶层通过，0 失败/跳过/残留**；最终权限上限修正后的同类定向复核 **10 项通过**，不累加不同验收项。补缺失历史校验后的最终 Go 全量/vet 也通过，日志见 `go-controlrole-policy-final-full.log` / `go-controlrole-policy-final-vet.log`。首次全量发现两份旧迁移夹具缺 v16 列，补齐其标记版本应有结构后复验，保留原断言和失败日志。

当前单独服务端验证二进制为 `build/code-review-2026-12-05/chast-server-controlrole-policy-v35.exe`，31,243,264 字节，SHA-256 `1a5bcfc7f121dec6c573c9c5f9b8848b96d858618635e20a943d5ea75a099da1`，未部署或正式签名。同目录 `server-controlrole-policy-v35-evidence.json` 保留验证范围；此前 v34 二进制属于历史阶段。

本轮尚未修改 agent 的注册解码/策略持久化，新增字段还不会自动保存或通知原生主机。角色事件、可信高水位/重启恢复、旧备份协调、实际资源释放/签名回执、绑定激活与完整客户端/UI 继续待实现。客户端候选仍为前阶段产物且不含服务端；不把该候选或这些 Go 验证当作完整 S04 发布。详细范围见 [v35 策略与投递阶段](control-role-policy-delivery-2026-12-05.md)。

## S04 agent journal 与原生通知阶段

agent 现已接收注册 CRP1，用管理员提供的 access issuer/pins 独立验签，不从回复建立信任。Go guard 拒绝回退、同序列冲突和省略已知主体。跨线程/进程写入串行，先同步/原子写入受保护 journal，再替换主机标记；原生主机独立验核 journal 并在新进程中拒绝更旧或 unmanaged 标记。普通设备策略更新保留角色字段，缺失必要 journal 或不可信状态失败关闭。只有标记保存成功才通知 tray/service worker，主机匹配已保存字节并请求按账号关闭旧会话；尚无角色应用/资源释放签名回执。

Go 全量/vet 通过，追加伪造 journal 用例后的定向复核通过；实际服务端注册→agent 验签/落盘回归通过。原生三项 3/3（30.43 秒），额外 journal 注入后同一安全项 1/1（7.88 秒）；这些原生会话使用直接签名夹具，不等于完整 Go→agent→原生会话已验收。Windows Release 125.2 秒通过，Dart 源码未变化。

无诊断器默认 Flutter 联测第一次在快捷键边界失败（23.19 秒），追踪只有定向重复消息，未记录失败时焦点。脚本加可见所属 HWND 焦点前置观察，保持精确次数/吞键断言后，三轮关闭重连等原断言 71.25 秒通过。失败和复验分别保留为 `controlrole-agent-legacy-default-acceptance.log` / `controlrole-agent-legacy-focus-acceptance.log`，没有修改产品 runner/标签关闭路径，没有定位 C03 历史根因。

当前开发候选为 `build/offline-candidate-controlrole-agent-20261205/chast-0.1.0-setup.exe`，49,244,158 字节，SHA-256 `1f550dfb906ce89f532d232902fa7124330072c9cab90a6d8c7cac5c48aefbaf`；18 个嵌入文件清单/CRC/完整字节验证通过。单独服务端 `chast-server-controlrole-agent-v35.exe`，SHA-256 `91dfc67510696e0ce8fcc1f545325bceb0ece74d3131fdf8807ac301403c13c6`。未安装、部署或正式签名，候选不含 H01 清单/驱动。下一步补事件投递、完整原生会话链路、资源清理回执与受支持主机绑定/UI，详情与证据见 [agent journal 阶段记录](control-role-agent-journal-2026-12-05.md)。

## S04 角色事件与完整原生会话阶段

新增独立 v2 订阅签名域和角色 serial，注册声明能力，agent 使用本机 access pins 协商。服务端读取持久 serial、每两秒补探测并发送完整 CRP1，覆盖不同 HTTP 实例和遗漏本地唤醒；角色定义成功提交后唤醒本实例，普通事件序号保持独立。角色签名/保存失败保留已知状态，重试游标与通知；独立密钥撤销仍处理。

API/agent/identity 定向回归、Go 全量/vet 和隔离 PostgreSQL 11 顶层均通过。真实 tray、编译后的 agent、实际 HTTP 票据和角色编辑、原生 QUIC 文件会话的完整测试 **15.02 秒通过**：Bob 撤权提前关闭而 Alice 存活、未使用旧票据因角色修订拒绝、恢复后新票据连接，以及只回退主标记/保留 journal 后重启继续拒绝旧票据。未安装服务/驱动、未进行物理输入或桌面采集，未证明实际资源清理或签名回执，未复现 C03 历史退出。

Flutter Windows Release **17.6 秒通过**。新候选 `build/offline-candidate-controlrole-events-20261205/chast-0.1.0-setup.exe`，49,250,308 字节，SHA-256 `e0f6c33f201fd43b8f798916f0957c9e8791c9b093904f15eb57c95cd7473b7f`；18 个嵌入文件清单/CRC/完整字节比对通过，包内 agent 与完整链路验收输入相同。独立服务端 `chast-server-controlrole-events-v35.exe`，SHA-256 `435448db7eef28eb65a23f4aeeb058f2b7c7e0a84dee2d38ef8bab1747b6167c`，包内不含服务端。候选仅执行 `--list`，未安装、部署、正式签名或包含 H01 manifest/驱动；打包调用的相对日志路径失败和绝对路径复验日志均保留。

下一步为实际资源清理记账/签名回执、主机激活前置校验、绑定管理和客户端偏好/UI。完整范围、日志、进程产物及发布证据见 [本阶段专题](control-role-events-native-2026-12-05.md)，其余缺口见 [当前功能推进台账](remaining-features-and-plan-2026-12-05.md)。

## R05 与 S04 原生清理记账

原自动输入释放与退出 guard 在平台调用前清除 block 状态，平台失败也发送“已释放”，退出重试因 false 标记被跳过。现只有成功才清除标记；失败保留状态/计数，使用既有 Failed 回复结束会话，退出 guard 在原线程重试。持续失败记录保留在 listener/worker 共享账本，不因 worker 退出或 listener stop 自动当作成功。全部失败调用为合成 backend，没有真实 BlockInput、重启或锁屏。

剪贴板取消现在返回 generation 对应的弱引用观察对象，后台调用返回后才显示完成，endpoint 析构与新 generation 不能伪造结果。按连接 ID、票据 subject/角色修订保留 pending 记录，包含运行时撤权和退出。记录只覆盖后台 callback 与本地输入阻塞，是进程内的局部证据，不能作为全部资源或签名清理回执。

最终原生 `host_control` / `clipboard_async` / `host_ticket_lease` 3/3（51.02 秒）通过；追加连续 750 毫秒的重连归属观察，同一 host_control 项 15.62 秒通过，未复现猜测的跨连接归属错误。最初探测脚本错误期待失败而抛异常，真实测试 PASS 和后续观察均保留。完整角色原生链路 5.30 秒、Flutter Windows Release 107.9 秒通过。Go/Dart 产品源码本阶段未变，前阶段全量/vet、PostgreSQL 或默认 Flutter 联测次数不重复记为本阶段结果。

当前 unsigned 开发候选为 `build/offline-candidate-controlrole-cleanup-20261205/chast-0.1.0-setup.exe`，49,254,659 字节，SHA-256 `56fa74a235fed469a6f0522651ebe54d3ecbf4734a1308612567b23a219dc9bb`。18 文件清单/CRC/完整字节比对通过。单独服务端 `chast-server-controlrole-cleanup-v35.exe` 的 SHA-256 仍为 `435448db7eef28eb65a23f4aeeb058f2b7c7e0a84dee2d38ef8bab1747b6167c`，客户端包不含服务端。未实际安装、部署、正式签名或包含 H01 manifest/驱动。详细证据及下一阶段资源目录见 [原生清理专题](control-role-resource-cleanup-2026-12-05.md)。

## R06 与 S04 输入线程/残留效果清理

此前 stop 的第二个调用者可因 stopping 已置位提前返回，最终 host 输入统计也在注入器析构之前读取。现 stop 串行等待实际 join，发布残留 HID/legacy 键、鼠标按钮、触摸、笔/fallback 和未知结果；停止时在原线程做最多三轮有限释放。仅线程 join 不代表效果已恢复，持续失败或 observer 结果不可信时保留未完成状态。

QUIC 结束时先关闭权限入口、停止传输并 join 注入器，再读最终统计。正常结束后的顺序 listener 重建注入器；已知 input_pending 保留在 listener/worker 共用账本中并明确拒绝新准入。新记录不因剪贴板或输入阻塞清理成功而删除。这里只提供进程内证据，重启后的旧效果与持久恢复仍待。

最终原生六项 6/6、320.79 秒通过，包含真实本机认证桌面 loopback 的 key-down、退出重试、持续失败及新注入器工作验证，全部注入/失败 API 为 dry-run。完整角色文件链路 5.06 秒通过；Flutter Windows Release 235.4 秒通过。Go/Dart 产品源码未变，未将历史 Go/PostgreSQL 或默认 Flutter 联测记成新执行结果。

当前候选 `build/offline-candidate-controlrole-input-cleanup-20261205/chast-0.1.0-setup.exe`，49,258,543 字节，SHA-256 `318066df3c4f22f1ee36f19cdcd46f1de49b6f116d043feddc559b4472999b2c`，18 文件验证通过。独立服务端 `chast-server-controlrole-input-cleanup-v35.exe` 保持同一 Go 哈希，包内不含服务端；未实际安装、部署、正式签名或包含 H01 manifest/驱动。下一步仍为其他资源清理、持久恢复及签名回执，详见 [本阶段记录](control-role-input-cleanup-2026-12-05.md)。
