# 当前项目功能审核（2026-12-04）

> **修复跟进：** F01–F05 已在后续源码修改中修复并通过回归测试，详情见 [功能问题修复记录](functional-fixes-2026-12-04.md)。下文的缺陷描述和优先级是修复前快照；当前待办以本报告末尾的边界表为准。隔离探针用于复现旧问题，不能代替修复后的生产回归。

> **补充复核与修复：** F05（P1）曾隔离复现一个失败安装的回滚覆盖另一成功安装。现已加入安装/卸载共用锁、物理路径归一化及延迟清理句柄继承，并通过回归；下文 F05 保留发现时的证据。

## 审核结论

当前项目已实现 Windows 远程控制的主要功能链：C++ 主机和原生查看引擎、Flutter 查看端、Go 注册/连接服务及企业管理台。会话、权限、音视频、文件、剪贴板、录制和管理能力已有较完整的自动化覆盖。

**本轮发现 4 项需要修复的功能缺陷：2 项 P1，2 项 P2。主要风险集中在安装失败恢复、用户级与机器级卸载隔离，以及管理员验收结果的准确性。当前不建议将项目标记为发布验收完成。**

审核基线为分支 `codex/complete-workspace-2026-11-20`、HEAD `9773926`，包含开始审核时已有的工作区修改和未跟踪的 H01 验收脚本。本轮新增本报告和位于忽略目录 `build/functional-audit-2026-12-04/` 的隔离探针/日志；未修改生产代码或原有工作区文件。

本轮结果来自源码审阅、现有自动化回归及隔离复现。真实管理员安装、驱动/显示设备操作、双机跨网和生产数据库未在本轮执行。

## 功能缺陷

### F01 / P1：用户级卸载会调用机器级服务卸载

位置：[platform_windows.go](../server/internal/setup/platform_windows.go:203)、[service.cc](../host/service.cc:1123)。

触发条件：同一台机器存在全局 `chast-host` 服务，同时存在默认的用户级安装；卸载用户级安装。

`platformUninstall` 只检查当前安装目录下是否存在 `chast-service.exe`，以及全局同名服务是否存在，便运行该文件的 `--uninstall`。该分支不检查 `opts.Machine`，也不核对 SCM 中服务的映像路径是否属于当前安装。默认发布 payload 包含 `chast-service.exe`，因此用户级安装也满足文件条件。C++ 卸载入口按固定服务名打开并删除服务，没有补充安装归属校验。

实际影响：普通用户执行时会因服务卸载要求管理员权限而中断整个用户级卸载；提升后执行则会停止、删除另一个机器级安装的服务，并清理它的防火墙规则。

验证：隔离探针用假 `sc.exe` 表示全局服务存在，用假 `chast-service.exe` 捕获卸载调用并立即返回错误。在 `Machine=false` 下仍捕获到 `--uninstall`。测试在后续清理前退出，没有访问真实 SCM、修改防火墙或删除真实快捷方式/注册表。

建议：用户级卸载完全跳过机器级服务操作；机器级卸载在操作 SCM 前核对服务映像的规范路径、安装根及预期参数。增加“机器级服务存在时用户级卸载”和“服务属于另一安装根”两个回归场景。

### F02 / P1：升级失败会留下混合版本

位置：[setup.go](../server/internal/setup/setup.go:210)、[setup.go](../server/internal/setup/setup.go:372)、[setup.go](../server/internal/setup/setup.go:543)。

触发条件：已有安装升级过程中，部分文件已替换，随后某个文件替换、安装器复制、注册或服务启动失败。

安装器逐个替换 payload 文件。失败分支调用 `snapshotServiceBinaries` 的备份恢复，但备份只覆盖 `chast-host.exe`、`chast-service.exe` 和两份 host 发布清单。查看端、`chast-tunnel.exe`、Flutter DLL/资源以及 `chast-setup.exe` 都不在恢复范围内；已完成的注册操作也不在该恢复范围内。

实际影响：安装返回失败后，磁盘上仍可能保留旧主机、新查看端/隧道助手，以及部分新旧依赖混合的目录。若失败发生在依赖替换中途，原有可用安装也可能失去可启动性；若已写入注册信息，界面所示版本还可能与恢复后的文件不一致。

验证：隔离目录中放置 6 个旧版本文件，执行生产备份函数，再将全部文件改为新版本并调用生产恢复函数。结果如下：

| 文件 | 恢复后内容 |
| --- | --- |
| `chast-host.exe` | 旧版 |
| `chast-service.exe` | 旧版 |
| `chast_viewer.exe` | 新版 |
| `chast-tunnel.exe` | 新版 |
| `flutter_windows.dll` | 新版 |
| `chast-setup.exe` | 新版 |

另外调用完整生产 `Install` 流程，在隔离目录里保持一个 DLL 的禁止删除句柄，使第三个文件替换失败：安装返回文件占用错误后，`chast-host.exe` 为旧版、`chast_viewer.exe` 为新版、被占用 DLL 为旧版。该复现确认问题会发生在实际安装失败分支中。

建议：先完整暂存和校验新版本，再记录每个实际替换文件的旧内容/原先不存在状态，失败时恢复整个版本及已经修改的注册状态。验收应覆盖提取中途失败、复制安装器失败、注册失败和新服务无法启动，并验证原版本仍可用。

### F03 / P2：自定义 AppID 未传给系统卸载命令

位置：[platform_windows.go](../server/internal/setup/platform_windows.go:914)、[main.go](../server/cmd/chast-setup/main.go:40)。

触发条件：使用 `--app-id chast-custom` 安装，之后通过 Windows“已安装的应用”执行卸载。

卸载注册表项按 `opts.AppID` 创建，但生成的 `UninstallString` 和 `QuietUninstallString` 只携带 `--uninstall`、`--root` 和可选 `--machine`，没有 `--app-id`。启动后的卸载器重新使用默认 AppID `chast`。

实际影响：自定义的卸载注册表项残留；若同一注册表 hive 内还存在默认 `chast` 条目，卸载器会尝试移除默认条目，导致另一安装的系统登记信息丢失。

验证：隔离探针用假 `reg.exe` 捕获生产 `writeUninstallEntry` 的所有命令。自定义 AppID 的条目存在于目标注册表路径中，但生成的卸载命令不包含 `--app-id`；没有修改真实注册表。

建议：两个卸载命令均传回安装时的 AppID，并增加从已登记的卸载命令重新解析参数的回归测试。

### F04 / P2：H01 清理验收未确认安装目录已消失

位置：[h01-admin-acceptance.ps1](../tools/h01-admin-acceptance.ps1:748)、[platform_windows.go](../server/internal/setup/platform_windows.go:244)。

触发条件：卸载器退出成功，服务和产品工作进程已消失，但延迟目录删除仍在进行或最终失败。

安装器卸载自身时，通过后台 PowerShell 在当前进程退出后尝试删除目录；成功启动后台任务即可返回。H01 脚本随后只等待服务和工作进程消失，核对防火墙、staging 和机器设置。`Get-InstallState` 已返回 `InstallRootExists`，但后置清理分支没有检查这个字段，也没有等待安装目录消失，就把 `UninstallCleanup` 设为 `true`。

实际影响：残留 `chast-setup.exe`、空安装目录或延迟删除失败时，仍可能产出 `Result=PASS` / `UninstallCleanup=true`。当前验收结果不足以证明其声明的卸载目录清理完成。

验证：从当前脚本 AST 提取原始后置清理代码，以假卸载器返回 0、模拟服务/进程已退出和真实隔离目录仍存在为输入执行。结果同时为 `UninstallCleanup=True`、`Cleanup.Passed=True`、`FinalState.InstallRootExists=True`。该探针验证清理判断的误报，没有执行真实机器级安装/卸载或真实 SCM/防火墙操作。

建议：在限定超时内轮询规范化后的安装根是否消失；超时将清理判为失败，并在 JSON 中保留最终目录状态。增加延迟删除成功和最终残留两种模拟执行测试。

### F05 / P1：并发安装的回滚会覆盖另一成功安装

位置：[setup.go](../server/internal/setup/setup.go:183)、[platform_windows.go](../server/internal/setup/platform_windows.go:415)。

触发条件：两份安装器同时针对同一安装根执行，其中一份随后失败。当前流程没有覆盖预检、备份、文件替换、登记及提交/回滚的跨进程锁。运行进程预检只检查映像位于安装根内的进程，因此位于下载目录中的两份安装器不能由该预检可靠互斥。

实际影响：安装 A 保存旧版本并替换主机后暂停；安装 B 继续并成功完成新主机/查看端安装；A 随后因 DLL 被占用失败，将 B 已提交的主机覆盖回旧版，查看端则仍为 B 的新版。B 即使返回成功，其安装也会被另一事务破坏。

验证：在隔离目录调用两份生产 `Install` 流程，使用受控暂停和仅在该目录内生效的 DLL 占用句柄。探针确认 B 先成功，随后 A 回滚，最终为 `host=old release`、`viewer=new release`，用时 0.06 秒。未操作真实 SCM、机器级注册表、驱动或防火墙。探针与日志位于 `build/functional-audit-2026-12-04/concurrent_install_probe_test.go` 和 `concurrent-install-probe.log`。

建议：为规范化后的安装根建立跨进程互斥，从预检前持有到提交/回滚完成；卸载也取得同一把锁。增加并发安装、安装与卸载竞争，以及前一进程退出后锁释放的回归测试。该补充复核只报告问题，没有修改生产代码。

后续修复：上述互斥与回归现已完成，并额外覆盖卸载延迟清理的句柄继承。完整实现及验证范围见 [修复记录](functional-fixes-2026-12-04.md)。

## 功能覆盖与当前边界

| 功能域 | 当前审核判断 | 仍需补足的证据 |
| --- | --- | --- |
| 连接与传输 | 主机、Go agent、直连/中继及 TCP/WebSocket 载体均有实现和自动化 | 双机跨 NAT、真实代理/IPv6、长时间断线恢复和容量 |
| 会话与显示交互 | 多标签、兄弟会话隔离、显示请求关联、输入和媒体状态有大量回归 | C03 2026-11-22 历史退出仍未定位；本次关闭失败注入复验通过但未重现该事件；真实混合 DPI、多屏热插拔和 IME |
| 访问控制 | 账号鉴权、短期票据、设备准入、权限上限、角色与资源范围已实现 | 正式部署下的策略撤销、离线/重启和多节点一致性 |
| 文件与剪贴板 | 文件校验、路径限制、断点/冲突处理、剪贴板方向和异步处理有实现 | 双机大目录、真实系统剪贴板、磁盘满/只读及长时间传输 |
| 音视频与录制 | 编解码、音频处理、设备恢复、会话隔离、录制授权及归档队列已实现 | 真实设备长期稳定性、音质、同条件性能测量 |
| 账号与管理台 | 账号/组、策略、活动连接定向断开、审计、录制管理及浏览器状态契约有实现 | 生产 PostgreSQL、多实例、完整浏览器与辅助技术验收 |
| 安装与发布 | F01–F05 源码修复及回归通过；自管 Ed25519 发布链可验证 | `dist/chast-0.1.0-setup.exe` 仍是修复前旧包；真实管理员安装/升级/卸载矩阵和修复版重新签名打包 |
| H01 高权限 helper | 正式发布公钥已配置，helper 回归及 H01 清理判断修复通过 | 专用管理员机上的真实 UAC 接受/拒绝、staging、SCM/SYSTEM、ProgramData ACL 和安全桌面验收 |
| H02 虚拟显示恢复 | 已有获批布局和 runtime/saved mode 恢复执行器、监督 helper 和持久回执 | adapter/PnP 写入仍不支持；精确重建已删除输出、新 LUID 身份映射、源事务归档和实机重启 |

本轮不把历史文档中已过时的“无发布公钥”或“没有恢复执行器”继续列为当前代码缺口。H01 的发布真实性与真实高权限链路验收需要分别判断；H02 的布局/模式执行能力也不等于精确 PnP 重建已经完成。

现有产品取舍保持其原状态：CPU 软件编码主要为 VP9，远程打印和共享地址簿密码按需求/安全方案决定，Switch Sides 已排除。缺少这些功能本身不构成本轮新发现的缺陷，也不要求购买公共 CA。

## 本轮验证

| 检查 | 结果 |
| --- | --- |
| `go test ./... -count=1` | 通过；未配置 Postgres 和原生 Windows 验收环境变量，相关 opt-in 用例不构成本轮通过证据 |
| `go vet ./...` | 通过 |
| `flutter test --no-pub --reporter expanded` | 1155/1155 通过 |
| `flutter analyze --no-pub` | 通过，0 issues |
| Node 管理台 `app_session_test.cjs` | 53/53 通过，0 skip |
| 安装隔离探针 | 4/4 通过，确认 F01、F02、F03；F02 同时覆盖备份恢复和完整安装流程中的文件占用失败 |
| H01 清理隔离探针 | 通过，执行原始后置清理代码确认 F04 的误报 |
| 正式发行记录 `chast-publish verify-record` | 通过；版本 `0.1.0`，key id `90ac8e6837028857`，安装器 65,358,605 字节 |
| 配置正式发布公钥的 `portable_helper_lifecycle` | 重建后 1/1 通过 |
| H01 验收 helper 测试与 PowerShell 解析 | helper 测试通过，3 份相关脚本解析通过；未执行真实安装链 |
| C++ Release 全量重建 | 通过；保留已有编译/链接警告 |
| C++ 非破坏性 CTest | 重建后 96/96 通过，0 skip，307.03 秒；其中主机综合测试 306.97 秒 |
| 恢复协调器补充 CTest | 8/8 通过，0 skip，9.58 秒；覆盖 planner、verify、execute、helper/mode handoff、Job close、helper timeout 和 crash takeover，使用隔离/模拟状态或提交前拒绝路径 |
| C03 关闭失败注入复验 | Windows Release Flutter loopback 61.0 秒通过；真实 Win32 投递失败正确回滚，3 轮关闭/重连通过；未复现 2026-11-22 历史退出 |
| 真实管理员安装、驱动/显示写入、双机跨网、生产数据库与性能 A/B | 本轮未执行 |

原安装隔离探针位于 `build/functional-audit-2026-12-04/`，通过 Go overlay 增加测试文件，不改动源码树。探针的 PASS 表示成功观察到了修复前缺陷；修复后的回归证据以 [修复记录](functional-fixes-2026-12-04.md) 为准。复跑旧探针命令：

```powershell
cd D:\ds-chcast\server
go build -o ../build/functional-audit-2026-12-04/command-probe.exe ../build/functional-audit-2026-12-04/command_probe.go
go test -overlay ../build/functional-audit-2026-12-04/overlay.json ./internal/setup -run '^TestFunctionalAudit' -v -count=1
& ../build/functional-audit-2026-12-04/h01_cleanup_probe.ps1
```

F01–F05 的代码修复和回归已完成；尚未闭环的是 C03 历史事件取证、H01 专用管理员机验收、H02 精确 PnP 恢复，以及双机/生产环境和发布门禁。C03 本次新 trace 再次确认当前关闭失败回滚路径正常，但 11-22 事件没有退出码或 dump，现有证据不足以归因。H01 手册要求在可快照的专用管理员机执行，且当前 `dist/chast-0.1.0-setup.exe` 是修复前旧包；因此真实机器验收需等修复版按发布流程重新构建签名，并在指定验收机运行，不能由本机 loopback 结果代替。
