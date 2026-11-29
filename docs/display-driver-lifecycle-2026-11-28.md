# 虚拟显示安装卸载的监督与失败顺序

2026-11-29 最新进展：新增 **CRI1 桌面事务持久身份**，为后续未完成事务协调提供原始依据。新模式/拓扑日志先持久写入事务 ID、类型、BootId/SID/会话/登录，之后才保存快照及发起动作；守护接班和磁盘活动恢复拒绝不同启动/登录或损坏身份。旧日志保持无身份，完整 Terminal 仍可只归档历史结果。身份 **40/40 PASS**，最终关联 **9/9 PASS，214.05 秒**；Release host/service/display-guard 及六个测试目标构建成功，前轮归档协调 **25/25**、命令 **34/34** 保持通过。尚未将新身份与 CDL3/CDC3 建立持久依赖，恢复顺序、排他交接、已删输出精确重建和图形批准仍待。主机/服务/helper 必须配套更新；真实管理员/驱动/ACL/跨登录/重启/断电仍待验收。详见[持久身份与上下文](display-uninstall-compensation-design-2026-11-29.md#2026-11-29-桌面事务持久身份与恢复上下文)。下文为历史阶段，本轮未提交/推送。

日期：2026-11-28；分支：`codex/complete-workspace-2026-11-20`；基线 HEAD：`971f841`；未提交/推送。

承接[拓扑守护接班](display-topology-guardian-replacement-2026-11-28.md)。原安装/卸载使用只等待主进程的 `run_process`，超时仅终止主进程；卸载忽略 `stop` 的返回值和退出码，继续调用 `remove`。

## 本次修改

- install/stop/remove 使用已有 `run_display_installer`：启动时放入 Job，独立监督进程继承包文件锁及显示拓扑占用，直到进程树结束。调用方超时或退出不会立即释放仍在执行的安装器使用的包文件。
- stop 必须完成进程树退出和监督释放确认，且退出码为 0，才能执行 remove。启动失败、超时、监督失败、非零退出均停止后续命令并报告失败步骤。remove 失败同样返回失败，保留已有安装记录和错误路径。
- 命令成功后仍通过完整设备扫描等待原有安装/移除后置条件；退出码 0 不替代设备效果确认。
- provider 的 install/uninstall 接受显式拓扑凭证；直接调用自行申请占用，CLI 共享已有占用，模式凭证不能授权机器级驱动命令。所有命令间继续持有同一个包锁与本登录会话拓扑凭证。
- 网络、共享内存版本不变：**v84 / CVD5 / CDG1 / CPM1**。主机/服务/helper 配套构建。

## 验证

生产命令顺序逻辑配合内存 runner 检查各步骤退出、未确认完成和设备效果失败；既有安装器测试扩展 install/uninstall 进程场景，以测试自身为模拟安装器，使用临时包文件和真实 Job/父/监督进程，不运行任何驱动工具。

- 首轮专项 **3/3 PASS，5.28 秒**：`virtual_display`、`virtual_display_probe`、`display_installer`。日志 `build/display-driver-lifecycle-first-tests-20261128.log`、`build/display-driver-lifecycle-first-detail-20261128.log`。
- 安装器进程场景由 19 增至 **28/28 PASS**：新增卸载成功、stop 非零退出、stop 超时、stop 子进程延迟退出、调用方退出、监督进程失效、helper 缺失，以及安装成功/超时。确认失败后无 remove、无成功后置查询；调用方退出/超时后包锁和显示占用继续保持，模拟进程树结束后释放。
- 命令顺序 **13 个逻辑场景**通过，包含 remove 失败和最后设备确认失败；设备扫描 **172 条断言**通过（新增显式共享拓扑凭证的无操作卸载、拒绝借用其他所有者的占用）。真实 provider 的模式占用/错误凭证拒绝也已覆盖。
- 主机/服务/helper 与相关测试构建通过：`build/display-driver-lifecycle-build-20261128.log`、`build/display-driver-lifecycle-integration-build-20261128.log`。Windows Release **112.3 秒通过**：`build/display-driver-lifecycle-flutter-release-20261128.log`，保留原有 LNK4098/LNK4199、UNICODE 重定义和 getenv 警告。这次没有 Dart 修改，未重复 Flutter 单测/analyze。
- 最终关联 **5/5 PASS，114.22 秒**：主机模式恢复、主机拓扑恢复、持久模式、隐私、拓扑进程恢复；拓扑仍 **62/62**，持久模式 **33/33**。日志 `build/display-driver-lifecycle-integration-tests-20261128.log`、`build/display-driver-lifecycle-integration-detail-20261128.log`。与首轮三项合为八个不同 CTest 项全部通过，无 skip；没有重复完整 host_parity，也未运行全量发布门禁或真实窗口验收。

测试使用生产顺序函数与生产启动器，但将实际安装器替换为测试进程；真实驱动包校验后完整 install/stop/remove 仍待可回滚环境验证。未新增 CTest 注册，清单/非破坏性 allowlist 保持 **131/88**，不表示已执行全部清单。

收尾检查：相关测试/守护进程无残留，差异空白检查通过；暂存区为空，HEAD 仍为 `971f841`。本轮未执行提交或推送，工作区保留累计修改。

## 仍未完成

后续已把 install/stop/remove 的迟到设备观察交给独立 helper，并补充 CDE1 共享日志及效果 pending 标记；见[设备效果交接](display-driver-effects-2026-11-28.md)。下面所述持久化、归属、回滚和跨会话范围仍未完成，不能把进程内存日志当作落盘事务。

1. 进程树结束之后迟到的 install/stop/remove 驱动效果尚未交接给持久事务；跨登录会话机器级协调也尚未实现。当前占用仍是 Local 范围，不能描述为全机器互斥。
2. stop 已生效但 remove 失败时不会自动启动驱动或恢复原显示；不能据此宣称卸载回滚完成。停止失败即中断是保守顺序，真实工具对已停止设备的退出码仍待可回滚环境验收。
3. 现有 install 归属记录仍根据前后观察判定，未覆盖父端崩溃后的安装归属交接或外部同时安装的精确判定；`enableidd 0` 的迟到移除、精确设备和布局重建也仍待。
4. 真实驱动、服务桌面、无头、热插拔和双机测试后置。本轮只做非破坏性测试，不安装/卸载服务或驱动，不修改真实显示、ProgramData、防火墙或安全设置。

C02/H02 尚未整体完成。H01/账号安全与原生标签/关闭路径按既定分工保持不动；当前修改未提交/推送。

## 2026-11-29 后续：部分卸载状态诊断

生命周期策略现在区分“安装器返回失败”和“命令效果已确认/仍未知”。stop 未确认时会指出 remove 没有执行且适配器状态可能变化；stop 已确认但工具返回非零时也明确报告可能处于“已停止、未卸载”。如果 stop 已确认而 remove 效果仍未知，则报告部分卸载，要求保留任何 pending，并在 pending 尚存时不要启动第二个生命周期。若 remove 效果已确认但工具返回非零，也会明确表示卸载效果已发生；最终复核失败则报告当前状态可能已变化。没有自动执行 start/重装/拓扑写回：当前没有足够证据证明这些补偿对所有 usbmmidd 状态安全，因此**完整回滚仍未实现**。

验证：Windows Release 重建 `chast-virtual-display-test` 与 `chast-display-installer-test` 成功；CTest `virtual_display`、`display_installer` **2/2 PASS，16.95 秒**。策略测试覆盖 stop/remove 失败及非零退出但效果已确认。新增进程故障注入先确认 stop、让 remove 超时，再确认 `.last` 中 stop 结果与 pending 中 remove 意图并存；杀死 remove helper 后由两个全新进程恢复，状态仍为“已停止但仍安装”时保持 pending，只有完整移除观察通过才退休日志，并验证恢复没有重放命令。未运行真实 deviceinstaller、驱动或显示写入。`git diff --check` 对当前差异通过。

**边界仍在：** 现有实现仍是每条 deviceinstaller 命令各自落盘，stop 与 remove 没有共同的 operation ID/单一生命周期记录；stop 完成后其 pending 会短暂退休为 `.last`，下一条 remove 才创建新的 pending。上面的测试证明两阶段日志在 remove pending 期间可供恢复，不证明 stop→remove 间有跨登录会话的全局排他，也不证明卸载可自动回滚。后续应先把生命周期 ID、两阶段日志及跨阶段占用统一，再设计任何补偿。

## 2026-11-29 后续：卸载共同事务与跨阶段恢复

以上一节记录的是共同生命周期日志实现前的边界；本节更新其进展。新增受保护的 **CDL1** 卸载生命周期日志，以单一 operation ID 串联 `StopIntent → StopConfirmed → RemoveIntent → RemoveConfirmed`，部分/未执行状态只能在稳定扫描后通过显式 `--vdisplay recover --acknowledge-abandoned-uninstall` 放弃，并记录决策 ID、操作者 SID 与 UTC 时间。普通显示/驱动入口在生命周期 pending 存在时 fail-closed；专用 stop/remove 只接受匹配的生命周期句柄、操作 ID 和阶段，并由独立 helper 继承该句柄。

为消除两个 pending 文件创建时的检查竞态，命令日志与生命周期日志现通过同一个受保护的 `display-driver.transaction-gate` 文件短时独占协调：两类事务标记在 gate 内检查另一标记并创建自身记录；恢复也持 gate，避免并行退役。生命周期 pending 跨 stop/remove 保留；每条命令仍保留原有独立效果日志。恢复只做完整设备观察，不会重放 stop/remove、启动驱动或改写显示拓扑。若观察到 RemoveIntent 且两次扫描都确认驱动完全不存在，可自动确认并退役；其他部分状态保持 pending，须管理员显式审核。

验证：Windows Release 重建 `chast-display-installer-test`、`chast-virtual-display-test` 成功；CTest `display_installer`、`virtual_display` **2/2 PASS，16.15 秒**。覆盖生命周期与命令 pending 互斥、匹配能力授权、stop→remove 持久阶段、超时后 helper/父端退出、先恢复命令日志再恢复共同生命周期、稳定完全移除才退役、未运行命令须显式审计放弃，以及失败/不完整扫描保持阻塞。测试使用隔离目录、真实文件句柄/进程监督和替身设备清单，不运行真实 deviceinstaller、驱动或显示写入；未验收服务桌面、系统重启、真实 ProgramData ACL 或硬件。

**仍未关闭：** 这实现了本机驱动事务的机器级持久互斥与跨阶段恢复代码，不等于自动回滚。stop 成功后 remove 失败时不会 start/重装或还原显示。若单条命令自己的 `display-driver.pending` 仍是无法证明执行结果的未知状态，恢复会先保留该日志并停止，生命周期级放弃选项不能绕过它；当前没有未知 stop/remove 命令的管理员裁决接口，也不能靠删除文件解除阻塞，必须先定义安全的人审/人工修复流程。驱动/服务的真实 PnP 时序、系统掉电/重启及 ACL/管理员 CLI 端到端验收仍待可回滚专用环境。当前未提交或推送。

## 2026-11-29 后续：未知 stop/remove 命令的审计裁决

本节更新上段“未知命令没有裁决接口”的历史状态。CDP3 增加审计类型 2：仅允许未知 stop/remove 命令在 CDL1 生命周期阶段与捕获设备身份相符、且两次完整设备扫描一致时，由管理员显式确认当前结果并清除该命令 pending。裁决记录随机决策 ID、操作者 SID 和 UTC 时间；不会重放驱动命令，也不会自动 start、重装或恢复拓扑。生命周期仍需单独确认完成或显式放弃，避免命令级确认替代整个卸载事务的决定。

`--vdisplay recover --acknowledge-abandoned-uninstall` 先尝试普通证据恢复；只有命令结果仍未知时才走该审计路径，之后再按 CDL1 规则处理生命周期。若审计记录已持久写入而 `.last` 退役改名失败，重试会沿用原决策，不重新扫描或生成第二份裁决。测试覆盖 stop/remove × execution intent/drained 两种状态、错误/不稳定观察拒绝，以及改名失败后使用原决策重试。

验证：Windows Release 构建 `chast-display-installer-test`、`chast-virtual-display-test`、`chast-host` 成功；最终重建显示安装器测试后，CTest `display_installer`、`virtual_display` **2/2 PASS，23.79 秒**。首次定向运行暴露了测试夹具未按生产状态机写入 intent→drained 的问题，已修正后重跑通过。测试使用隔离状态文件和替身清单，未运行真实 deviceinstaller/驱动或显示写入。

本轮完成此前待办的持久绑定：驱动命令格式升为 **CDP4**，每条 stop/remove 日志帧保存 CDL1 operation ID，校验和覆盖该字段；命令创建要求匹配的生命周期句柄/ID，命令追加、普通恢复及管理员裁决均重新验证持久 ID、设备阶段和当前 CDL1 pending。非卸载命令不得带生命周期 ID，新建的 durable stop/remove 也不能脱离共同事务创建。CDP1/CDP2/CDP3 仍按各自字节格式读取/追加旧式普通结果；旧 CDP3 未知卸载命令没有 operation ID，遇到 CDL1 pending 时会 fail-closed，不猜测绑定关系，也不允许用新 CDP4 裁决直接退役。

验证：Release 构建 `chast-display-installer-test`、`chast-virtual-display-test`、`chast-host` 成功；CTest `display_installer`、`virtual_display` **2/2 PASS，17.17 秒**。覆盖实际 CDP4 ID 落盘、错 ID/无生命周期创建拒绝、恢复绑定校验、CDP3 安装审计的格式兼容、旧 CDP3 未知 stop 遇到当前生命周期时 fail-closed，以及 durable stop 保持部分卸载阻塞、durable remove 完成后退役；另覆盖未知 stop/remove 的阶段/设备身份与裁决退役重试。测试均为隔离文件、进程和替身设备清单，未运行真实 deviceinstaller、驱动或显示写入。`git diff --check` 通过。

下一步是在可回滚专用环境验收真实 PnP/服务、ACL、系统重启和跨登录会话行为，并设计 stop 成功而 remove 失败时的安全补偿；后者仍未定义，当前不宣称自动回滚完成。未提交/推送。

## 2026-11-29 关联构建与回归收尾

当前工作区基线 HEAD 为 `7398695`（2026-11-29 06:58:51 +08:00），分支仍为 `codex/complete-workspace-2026-11-20`；本节描述其上的未提交修改，文首 `971f841` 为此前阶段基线。

关联构建发现 `chast.dxgi` 的显示占用层反向调用 `chast.host` 的生命周期校验，导致 `chast-display-mode-guard-test` 链接失败。已将生命周期句柄、operation ID 和阶段校验保留在上层 `display_installer`，通过校验后才调用专用拓扑共享入口；lease 层只负责资源共享与命令 pending 检查。指定 Release 目标随后构建通过，未放宽安装器入口的生命周期校验。原有 LNK4098/LNK4199 和 `getenv` 等警告仍在。

最终七项定向 CTest **7/7 PASS，99.85 秒**：`display_mode_guard`（2.20 秒）、`persistent_display_mode`（7.66 秒）、`display_installer`（16.93 秒）、`virtual_display_probe`（0.09 秒）、`virtual_display`（0.44 秒）、`display_topology_recovery`（72.45 秒）、`display_topology_store`（0.05 秒）。运行于 2026-11-29 15:36–15:38（北京时间），证据保存在 `build/display-driver-lifecycle-related-tests-20261129.log`。测试使用隔离状态文件、替身清单和测试进程，没有运行真实驱动安装/卸载或显示写入。

此前九项关联运行中，`host_display_mode_recovery` 和 `host_display_topology_recovery` 超时；另五项因测试程序尚未构建而 Not Run。缺失目标随后已构建，五项也均包含在上述七项通过结果中。**两个主机集成测试未在最终七项中重跑，其超时仍未关闭**；历史失败索引保存在 `build/display-driver-lifecycle-prior-failures-20261129.log`，索引本身不包含超时根因。不能将 7/7 写成九项关联测试或全量发布门禁全部通过，也不能使用此前其他切片的 Flutter/Go 全量结果替代本轮验证。

下一步先定位这两个主机集成测试的超时，在原有超时门槛内验证恢复/退出路径，再补齐受影响回归。真实 PnP/服务、ProgramData ACL、系统重启及跨登录会话验收仍需可回滚环境；stop 成功、remove 失败时的安全补偿仍待设计。当前只保证不确定结果保留 pending，不宣称自动回滚完成。未提交/推送。

## 2026-11-29 host 专项超时复核与参数边界

本节关闭上一节两个 host 专项的超时待办。检查发现 `build/Release/chast-host-parity-test.exe` 最后修改于 2026-11-27 06:19:16，而 `--display-modes` 和 `--topology-recovery` 专项入口随 `7398695` 于 2026-11-29 06:58:51 +08:00 提交；其父提交源码没有这两个入口。原测试 main 对未知参数会继续运行默认全量套件，旧产物因此无法按新 CTest 清单选择这两个专项。按当前工作区重建测试目标后，两项分别在 26.78 秒、21.28 秒通过，合计 **2/2 PASS，48.07 秒**。构建和测试日志：`build/display-driver-host-integration-build-20261129.log`、`build/display-driver-host-integration-tests-20261129.log`。

为避免后续未知选项或多余参数误跑整套测试，`tests/host_parity_test.cc` 现在只有无参数调用才进入默认全量套件；无法匹配已知入口时输出诊断并返回错误码 2。既有专项和内部子进程入口保持原有分派。实际调用未知选项、`--display-modes unexpected`、`--topology-recovery unexpected`，均在 97–112 ms 内返回 2，输出只有参数诊断，没有启动测试场景。记录：`build/display-driver-host-selector-tests-20261129.json`。

最终 Release 重建后再次运行两项专项：`host_display_mode_recovery` **27.41 秒 PASS**，`host_display_topology_recovery` **21.99 秒 PASS**，合计 **2/2 PASS，49.43 秒**。原有 60/90 秒超时门槛不变；未新增 CTest 注册，未修改产品恢复逻辑。日志：`build/display-driver-host-selector-build-20261129.log`、`build/display-driver-host-integration-final-tests-20261129.log`、`build/display-driver-host-integration-final-detail-20261129.log`。原有 LNK4098 警告保留。

与此前七项通过结果合并，原九项关联测试已分批取得通过证据；初次超时/Not Run 历史保留，不作为本次失败结果，也不改写成从未失败。本轮没有运行完整 host_parity、Flutter/Go 全量或 W5 发布门禁。验证仍限隔离目录、合成媒体、替身显示后端与真实 QUIC loopback，未运行真实驱动/显示写入、服务安装或 ProgramData 操作。

下一项转入 stop 成功、remove 失败的安全补偿设计，先明确设备身份与安装归属、部分移除分类以及补偿自身失败/崩溃后的持久记录与恢复责任。现有管理员审计放弃不等于设备恢复；自动 start/重装/拓扑还原尚未实现。真实 PnP/服务、ACL、重启和跨登录会话验证继续后置，当前修改未提交/推送。

## 2026-11-29 补偿前置：确认适配器确实停止

补偿设计核查发现生命周期恢复与单命令效果确认的证据不一致：前者只凭零输出和适配器/服务身份不变就可能将 StopIntent 推进为 StopConfirmed。仍运行但无输出的适配器也满足这些清单条件。现要求先完整扫描，再查询原适配器 devnode 是否停止，最后完整扫描验证身份与清单未变，才持久写入停止确认。状态读取失败、原设备替换、前后清单不一致或扫描失败时保留原阶段。显式管理员放弃可直接记录 Abandoned，不把放弃决定写成停止成功；补偿动作仍未启用。

新增回归先在旧逻辑上失败，再在修正后通过；九个新场景覆盖运行中/无输出、状态不可读、检查后的替换/不完整扫描、初次扫描不完整、外部设备、原先无输出、输出仍在及显式放弃只保留两帧审计记录。既有正向恢复也验证 devnode 查询位于两次完整扫描之间。生命周期 **13/13 PASS**、安装器监督 **29/29 PASS**、效果进程 **23/23 PASS**；CTest `display_installer`、`virtual_display` **2/2 PASS，19.86 秒**。Windows Release 安装器测试、虚拟显示测试、host 及依赖的 display-guard 构建成功；原有 LNK4098/LNK4199 警告仍在。日志前缀为 `build/display-lifecycle-stop-evidence-`，完整断言保存在 `build/display-lifecycle-stop-evidence-detail-20261129.log`。

新增[部分卸载补偿设计](display-uninstall-compensation-design-2026-11-29.md)，明确逐适配器运行前态、安装归属/包摘要、输出/布局关联、精确实例恢复和补偿自身崩溃恢复的要求。当前 CDL1 缺少这些恢复依据，不能推断或自动升级为可补偿事务；下一项先补持久快照与只读分类。没有运行真实驱动/显示/服务或 ProgramData 写入，没有重跑完整 host_parity、Flutter/Go 或发布门禁；自动回滚及真实环境验收仍未完成，未提交/推送。

## 2026-11-29 CDL2 卸载前快照与只读分类

生产卸载现于 stop 前保存原适配器的运行状态/问题码、安装归属规范 JSON 和经验证包摘要，要求两次状态/归属读取与前后完整清单一致；缺字段、非 owned、安装事务 ID 或包摘要不符会在驱动命令前拒绝。共同日志升级为 **CDL2**，快照字段纳入校验和且不能跨阶段变化；**CDL1** 继续按原字节格式读取/追加/退役，不自动补造恢复依据。CDP4 创建命令时再检查对应阶段设备清单，避免正确 operation ID 掩盖设备变化。卸载失败的错误记录写回也改为先与原归属记录对账，避免覆盖已经替换的记录。

新增无副作用的补偿分类，区分未知命令、缺依据、身份冲突、部分/完整移除、原先运行的适配器仍停止、输出恢复与布局复核；原先停止的适配器不被列为启动候选，问题状态单列为依据不足。此快照切片完成时分类尚未接入生产诊断；后续接线见下一节，执行器仍未实现，没有驱动启动、重装或拓扑写回。

Release 三个定向测试目标与 host/display-guard 构建通过；最终 `display_installer`、`virtual_display_probe`、`virtual_display` **3/3 PASS，19.97 秒**，探测 **188 条断言**。覆盖混合运行状态、原先停止、部分读取失败、归属变更、CDL2 快照持久化/损坏/跨帧篡改、短写/Flush 失败、CDL1 兼容及恢复分类。日志 `build/display-uninstall-baseline-verified-build-20261129.log`、`build/display-uninstall-baseline-verified-tests-20261129.log`、`build/display-uninstall-baseline-detail-20261129.log`。原有 LNK4098/LNK4199 及探测替身 C4312/C4459 警告仍在。

当时下一项为只读恢复诊断、输出/拓扑事务关联、包重新校验/锁定和补偿授权，再进入精确实例恢复及补偿接班。旧安装记录无事务 ID 时的新卸载拒绝是明确边界，审计升级流程仍待；完整回滚、真实驱动/服务、ACL、重启与跨会话验收尚未完成。详细状态见[补偿方案](display-uninstall-compensation-design-2026-11-29.md)。未提交/推送。

## 2026-11-29 恢复失败分类诊断接线

`--vdisplay recover` 在命令/卸载生命周期仍失败时输出只读诊断，保留失败退出码。诊断以只读权限打开既有受信任 gate 和生命周期日志、排除活跃写入者；CDL2 符合阶段时重新验包并持锁，重复核对完整清单、运行状态和归属，再报告分类、原先运行而当前停止的数量和 `compensation_authorized=false`。命令 pending、缺 gate、坏日志、外部修改或证据不足均不生成恢复许可。诊断函数不创建/追加/退役日志，也不写设备；整个 `recover` 仍保留既有日志观察确认与审计行为，不能称为只读命令。

新增隔离诊断 **22/22** 场景；首轮 `display_installer`、`virtual_display_probe`、`virtual_display` **3/3 PASS，20.35 秒**，host/service/display-guard 及测试 Release 构建成功。逐字节核对日志不变、缺失 gate 不重建、pending 未退役；随后补充持锁期间拒绝并发写入的断言。完整日志、最终复测及诊断边界见[补偿方案](display-uninstall-compensation-design-2026-11-29.md#2026-11-29-生产恢复失败只读诊断)。快照切片的 service 构建也已确认成功，证据 `build/display-uninstall-baseline-service-build-20261129.log`。

收尾重建通过；最终三项定向 **3/3 PASS，20.13 秒**，诊断 **22/22 PASS**，新增并发写入拒绝断言通过。证据为 `build/display-uninstall-diagnostics-verified-build-20261129.log`、`build/display-uninstall-diagnostics-verified-tests-20261129.log`、`build/display-uninstall-diagnostics-detail-20261129.log`。

下一步为原输出/拓扑事务关联、补偿授权与执行期包锁交接，再完成精确恢复后端、效果确认和补偿日志/helper 接班。本轮未执行真实驱动/显示/服务或真实 ProgramData 写入，未跑完整 host_parity、Flutter/Go 全量或 W5 门禁，未提交/推送。

## 2026-11-29 CDL3 原桌面快照绑定

卸载生命周期新格式 **CDL3** 在既有运行状态/归属/包摘要之外嵌入 CUT1：原活动 CCD 路径/模式、每条输出经 SetupAPI 解析的接口/PnP 身份、SID/会话号/登录标识。物理与虚拟活动输出一同保存，绑定共同 operation ID；不依赖当前登录用户目录中其他操作的 CVD6 快照。生产卸载在 stop 前采集两次原桌面，要求与运行状态/归属及完整设备清单一起稳定，任何失败均不发布部分快照。空桌面只接受成功返回的空路径/空模式，不能把访问失败当无头。旧 CDL1/CDL2 按原字节格式继续追加和退役，缺失原桌面不能自动升级。

新增桌面快照 **14/14 PASS**，涵盖物理/虚拟混合、无头、第二身份失败、登录变化、无效/重复/越界字段、规范化与保留字节；增加跨帧修改原桌面但重算校验和仍拒绝、CDL2 字节兼容和输出解析失败清理。最终 `display_installer`、`virtual_display_probe`、`virtual_display`、`display_topology_recovery` **4/4 PASS，96.93 秒**；探测 **197 条断言**，拓扑进程 **66 场景**通过，host/service/display-guard 及相关测试 Release 构建成功。日志前缀 `build/display-uninstall-topology-`，完整证据 `build/display-uninstall-topology-detail-20261129.log`；详见[补偿方案](display-uninstall-compensation-design-2026-11-29.md#2026-11-29-原桌面与卸载操作关联)。无测试/守护残留，空白检查通过，未提交/推送。

下一步补偿授权、恢复时会话/外部修改核验、执行期包锁交接和 CVD6/CPM1 恢复顺序协调，再实现精确设备/输出恢复、效果确认及崩溃接班。原桌面快照不是恢复完成证明，不授予跨重启/跨登录写回许可，不能替代已删输出的精确重建能力；自动回滚和真实环境验收仍待。

## 2026-11-29 补偿前桌面及恢复事务预检

恢复失败诊断现比较当前桌面与 CDL3 原 CUT1：SID/会话/登录改变、存活输出的接口/PnP/CCD 身份或位置/分辨率/旋转/缩放/刷新率/信号时序改变、物理屏缺席或出现新输出时，清空适配器恢复候选并报告冲突。只允许原虚拟输出缺席；CCD 活动却不在当前完整 PnP 清单中也拒绝。模式数组重排和等价有理数刷新率按语义比较通过；本轮精确布局恢复已修正路径重排判断，存活活动路径的相对优先级变化必须拒绝。旧事务缺原桌面时不读取当前用户桌面来补造历史证据。

采集前后各检查一次本用户拓扑/持久模式恢复日志，存在、不可读或采集中出现时报 `pending-desktop-recovery`，不自动重放另一事务。生产日志增加桌面核验类别与缺失原活动虚拟输出数量，仍明确 `compensation_authorized=false`。此检查是诊断时的观察，不是执行能力；跨重启绑定、管理员补偿决定、动作日志、执行期包锁/显示占用和多事务协调还需实现。

桌面比较 **27/27 PASS**、诊断累计 **36/36 PASS**；最终 `display_installer`、`virtual_display` **2/2 PASS，21.53 秒**，host/service/display-guard 与测试 Release 构建成功。证据 `build/display-uninstall-preflight-verified-build-20261129.log`、`build/display-uninstall-preflight-verified-tests-20261129.log`、`build/display-uninstall-preflight-detail-20261129.log`，详细边界见[补偿方案](display-uninstall-compensation-design-2026-11-29.md#2026-11-29-会话外部布局及其他恢复事务预检)。无测试/守护残留，空白检查通过。本轮未重跑上一轮四项全关联或完整发布门禁，未执行真实驱动/显示/服务或真实 ProgramData 写入，未提交/推送。

## 2026-11-29 内部补偿授权和持久动作日志

独立 CDC1 固定绑定 CDL3 operation ID/最后一帧、原适配器计划和管理员决定。适配器、输出、布局分别记录 Intent、Drained、Confirmed；最终 RollbackVerified 仍保留 pending，待与卸载生命周期共同终结。原先停用设备不能进入启动计划，未知意图不能重放，执行结束不能替代独立效果确认；已确认设备/输出消失后必须停止推进。日志损坏、源事务版本变化、短写/Flush 失败或并发所有者均保留阻塞。

补偿 pending 纳入普通显示操作、新安装/卸载、旧恢复/审计、生命周期退役和占用凭证共享检查；普通 `recover` 对孤立补偿标记也明确报告未完成。该层尚未连接 CLI 批准或真实执行，调用方观察不等同于已取得启动周期/会话、包锁和显示占用证明；helper 接班、精确修复后端与共同终结仍待。

新增 **42/42** 持久化场景通过，最终 `display_installer`、`virtual_display_probe`、`virtual_display`、`display_topology_recovery` **4/4 PASS，97.49 秒**。host/service/display-guard 及测试 Release 构建成功，日志见 `build/display-uninstall-compensation-final-build-20261129.log` 和 `build/display-uninstall-compensation-final-tests-20261129.log`。测试仅隔离文件/模拟授权和设备/监督进程，未操作真实驱动、显示、SCM 或真实 ProgramData；真实 ACL/重启/跨登录、完整 host_parity 与发布门禁仍待，未提交/推送。

## 2026-11-29 CUT2 与补偿的当前启动/登录边界

新桌面快照 CUT2 保存 Windows 文档化的成功启动计数 BootId，并在进程 token/桌面采集前后检查其稳定性。CDC1 的授权、重开、追加动作也在记录校验前后读取当前进程 BootId/SID/session/authentication ID，与原快照比较；匹配的旧设备观察不能绕过当前上下文变化或读取失败。CUT1 原格式仍可读取，旧记录缺启动依据时诊断直接报告依据不足，补偿写入拒绝且不补造；只读历史加载不等于恢复执行许可。

最终定向 `display_installer`、`virtual_display` **2/2 PASS，24.63 秒**；上下文 **20/20**、CDC1 **43/43**、快照 **16/16**、桌面比较 **29/29**、诊断 **40/40**，本机实际 BootId/token 两次只读采集通过。host/service/display-guard 及测试 Release 构建成功，证据 `build/display-uninstall-boot-context-verified-build-20261129.log`、`build/display-uninstall-boot-context-verified-tests-20261129.log`。该边界不保证交互桌面持续活跃或持有包锁/显示占用，真实重启/快速启动/休眠和跨登录没有验收；执行器及共同终结仍待。未进行注册表写入、真实驱动/显示/SCM 或真实 ProgramData 写入；未提交/推送。

## 2026-11-29 补偿准备和实时采集

新增准备对象独占原生命周期/已有 CDC1，取得补偿专用私有显示占用并验证/锁住默认驱动包；其他命令、模式/拓扑 owner 及 CVD6/CPM1 恢复仍排斥。持锁期间双次采集设备/运行/归属/桌面，原启动登录与交互桌面前后复核。准备不自动授权；记录管理员决定前重新采集，已有决定不能替换。已确认效果退化、输出消失或计划外启动拒绝，未知动作的迟到效果只读观察。

交互桌面检查要求原进程 session 活跃、明确解锁、WinSta0/Default 且输入桌面为 Default，错误/未知/断开/安全桌面均拒绝。测试覆盖原句柄竞争、临时包真实文件锁、稳定/变化/失败证据、授权前变化、线程误用、Flush 失败、进度退化和 Win32 查询返回值；无真实显示操作。准备 **45/45**、交互桌面 **20/20**，最终定向 **2/2 PASS，25.39 秒**；此前关联 **3/3 PASS，100.44 秒**含原拓扑恢复 66 场景。host/service/display-guard 和测试 Release 构建通过，证据见 `build/display-uninstall-preparation-final-build-20261129.log`、`build/display-uninstall-preparation-final-tests-20261129.log` 及 `build/display-uninstall-preparation-verified-tests-20261129.log`。

准备对象尚未交给独立 helper，产品批准入口、恢复动作及共同终结仍待；本项目占用不锁定外部 OS 状态，副作用前必须重验。真实包/驱动/ACL/重启/跨登录、完整 host_parity 与发布门禁未验收，未提交/推送。

## 2026-11-29 恢复日志引用绑定进度

已新增内部 CDB1，把 CRR1 的用户恢复事务前缀引用绑定到原 CDL3/CDC3 operation 与管理员 decision。记录重开、重复绑定、合法追加、错误身份/类型、损坏及跨事务替换检查通过；相关基线回归 9/9（220.63 秒）。随后补充冲突矩阵与活跃日志阻塞回归：两个已绑定活动日志仍无法通过 Terminal-only 协调，六份 fixture 证据不变；`display_compensation_run` 1/1 PASS（8.92 秒）。证据与边界见[补偿设计记录](display-uninstall-compensation-design-2026-11-29.md#2026-11-30-多事务依赖语义与冲突矩阵)。这仍不是活动依赖语义、执行排序或资源交接，产品 CLI/UI 未接入，完整多事务补偿和实机验收仍待。
