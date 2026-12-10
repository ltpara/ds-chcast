# 未完成工作记录与继续推进顺序

更新日期：2026-12-10。范围限定 Windows；分支 `codex/s04-recovery-receipts-2026-12-07`，本轮起始基于 `8bec9ca`。最新 broker 与恢复裁决接线见[受保护 broker 验证记录](control-role-broker-2026-12-08.md)，只读扫描阶段见[worker 恢复扫描记录](control-role-recovery-scan-2026-12-08.md)。当前 S04 投资决策见[暂停当前范围的决策记录](s04-investment-decision-2026-12-10.md)。

**2026-12-10 决策更新：S04 暂停新增投入。**下文的 S04 技术待办和阶段日志是冻结的工作记录，不是当前开发顺序。生产持久恢复入口继续受限；仅已部署路径上的安全/数据完整性缺陷可独立立项。若未来复启，再依据[五项技术状态与复启验收标准](s04-closure-acceptance-standards-2026-12-09.md)评估，不自动恢复整张清单。

**S04/H02 技术上仍有未完成项，当前不继续按原计划推进。**生产持久恢复入口仍按启动角色和可信 producer 条件限制。分支已有机器 producer、只读扫描、原子 recovery claim、部分 ClipboardStaging/file tree 与 CFO6 successor proof，以及跨 session Wallpaper baseline lineage/fence/finalization replay；未知效果继续 pending。真实 baseline 桌面恢复、其他 native 资源、跨 SID 服务验收、确认后的 journal 归档及完整 UI/真实环境验收仍未完成；设备回执上报确认、管理台和 Flutter 状态入口已有实现。本清单依据分支阶段测试日志和[总体功能台账](remaining-features-and-plan-2026-12-05.md)记录实现边界；不把实现规模或历史测试作为继续投入的依据。

**2026-12-09 本轮恢复推进：**修复 worker coordinator 将带签名尾部的 ticket 直接交给 envelope decoder、从而拒绝真实签名 v2 ticket 的问题；签名完整字节仍交给 HostSecurity 验证。原事务协调器现在在 file-tree 与 CFO6 source 两阶段均 complete 后尝试原子 finalization。新增 `CNP1/CNE1` 退出 participant：仅认可精确 `CIP1/CIP2/CSP1` 格式、effect sequence/intent/result 全为零且原 producer 的 `CPE1` 退出观察精确匹配的资源；有任何未决 Input intent 的来源保持原样并阻止结案。Release `chast-service` 与恢复测试构建成功；CTest `control_cleanup_adjudication`、`control_cleanup_file_adjudication` **2/2（198.66 秒）**通过，覆盖 finalization 日志重放和未知 Input 结果保留。该结果只关闭这组受支持的无副作用/树/source 场景，其他 native resource、真实 SYSTEM/SCM 与跨 SID、签名回执/服务端确认/归档及 UI 仍未完成。

**2026-12-09 更正与后续收窄：**撤回“生产 `CPL1`、`CBL1`、`CWL1`、`CWS1` preparation 可凭 producer 退出观察直接结案”的结论。Preparation 本身只证明对象已登记。后续仅对带持久 `CIV1` NotSubmitted 结果、序号为 1、原 producer 退出证据精确匹配，且 intent/preparation 身份与同 session 应用 scope parent 一致的首个操作开放独立 participant：Power `Create`、BlockInput `block=true`、Wallpaper `Capture`。普通 preparation 即使 effect intent/result 都为空仍 pending；已提交、结果未知、序号大于 1 或身份不匹配也 pending。此证明只结算对应首操作资源；Wallpaper `CWS1` 共享 lease 与 Power/BlockInput/Wallpaper 应用 scope parent 仍 pending，因此不能据此完成整事务。原先的正向 preparation 结案 fixture 不构成真实 native API 验收。

本轮修订验证：Windows Release `chast-service` 与 `chast-control-cleanup-receive-recovery-test` 构建成功；CTest `control_cleanup_adjudication` **1/1（89.42 秒）通过**，子进程回归覆盖精确首操作 `CIV1` participant、ID 错配、非首序号、缺少 scope parent 时拒绝 participant、Wallpaper lease/app scope parent pending 和 finalization 被阻止；普通真实格式 preparation 无 intent 仍 pending，已提交但无结果的 API intent 仍保持原样。`control_cleanup_power`、`control_cleanup_block_input`、`control_cleanup_wallpaper`、`control_cleanup_wallpaper_host` **4/4（56.82 秒）通过**；注入 API provider 的边界用例验证未获持久授权时不调用 provider、结果未知时不重放。`git diff --check` 退出码 **0**。这些测试没有调用真实 native API，也未覆盖 successor 对真实 Power/BlockInput/Wallpaper 状态的恢复；CWS1 与 scope parent 仍未闭环。PostgreSQL 实测按要求跳过。

**2026-12-09 状态续记：**Flutter 回执解析/UI 联测与完整测试记录见五项闭环标准。回执链路新增 CRA1 binary handoff：agent 仅在服务端字段匹配后生成设备签名 ACK；native 已有 canonical decode、当前设备 key 绑定和签名验签实现，Go/native golden vector 与 Release 定向测试通过。handoff 的 native 消费、cleanup journal source/ACK 事件、重启幂等 replay 及归档仍未接入；生产恢复入口保持受限。Debug 测试目标链接仍因该环境没有 `vpld.lib` 失败，Release 目标通过。

**2026-12-09 回执链路补充：**主机生成的规范快照由设备密钥签名并由 agent 离线重试；agent 现在核验服务端响应回显的回执摘要和完整来源身份，只有匹配的持久确认才消费本地快照。测试覆盖离线、伪造/不匹配 200 响应、正确确认及幂等重放。Windows publisher 配额现在包含遗留 `.tmp` 在内的全部常规文件，防止崩溃 staging 绕过 4,096 文件/64 MiB 上限。Go agent/tunnel 全包测试及 Windows Release 恢复测试构建、`--adjudication-tests`、`git diff --check` 均通过。journal 确认后的归档/压缩、跨 SID SYSTEM/SCM 实机验收、其他资源恢复和完整 UI/真实环境验收仍待完成；账号自助回执读取和管理台回执历史已有入口。protected-directory publisher 写入未在当前非提升测试令牌下冒充验收。

**2026-12-08 继续推进：**恢复 barrier 现在依据原 `CBI1` 登记构造逐代 `CTE6` proof，parent borrow 用 `CBE4` 只绑定原 `CLP1` 指定的 child；新增“第一代 receiver 未决、第二代含子目录仍独立终态”的真实 producer 退出回归。Release 定向 `control_cleanup_file_adjudication` **1/1（85.70 秒）**、`control_cleanup_adjudication` **1/1（75.19 秒）**及 `control_cleanup_file_tree` **1/1（33.44 秒）**通过，`chast-service` 重建成功。participant/source root 的最终 disposition、其他资源、真实 SYSTEM/SCM、跨 SID、签名回执/服务端/UI 与真实剪贴板路径仍未完成。

## 2026-12-08 暂停交接

本次 HostServer 暂存树接线、回归测试与进度记录基于 `6482595`，交付分支为 `codex/s04-recovery-receipts-2026-12-07`。

当前正在处理可信准入下的剪贴板文件列表。HostServer 配置文件列表路径写入回调时，每个列表使用独立的持久目录树和寿命屏障。补上撤权分支和定长屏障证据后，Windows Release 重建通过，主机定向回归 **2/2** 通过，覆盖单列表的 QUIC 上传、路径发布和会话结束后清理。[实现与验证记录](control-role-file-tree-recovery-2026-12-08.md#hostserver-暂存树接线与验证)

晚间继续验证同一会话内列表替换、撤权和后台发布时的逐列表收尾。逐代次退役已接入 HostServer，并新增持久 QUIC 回归覆盖撤权及回调仍运行时替换列表；当前会话保持在线，旧树等原 callback 退出后才删除。恢复阶段多代 barrier 成员归属已在后续 fixture 中核实；本轮又为完成代次释放活动 retry/backend 引用，并在 HostServer 中保留精确只读终态快照。默认 journal 对全机资源/记录数分别有 4,096/65,536 的硬上限；有限配额和连续 16 代回归已核验，生产长期容量和归档策略仍待设计。

**2026-12-08 补充：列表替换的逐代次退役已实现并验证。**`ControlCleanupAdmission::retire_staging_tree()` 按寿命屏障独立退役一代暂存树，`retry()` 增加代次驱动路径且不发布 owner 的最终处置，两条路径由 `drive_mutex` 串行化。HostServer 在替换列表时即退役上一代，聚合观察进入既有每秒重试队列，未完成代次数限制仍有效。第一代的 payload 与整棵树在会话仍在线时删除，第二代保留自己的 payload 和未验证屏障。持久 HostServer 回归覆盖发布 callback 阻塞期间接收下一代、callback 返回后才删除旧树、在线撤权和恢复权限后的新列表；`generation_status()` 也不再在 barrier 未终态时谎报调用已排空。本轮新增完成代次的 retry-index/backend 释放和精确终态快照，并验证 16 代连续在线退役及 journal 达到资源上限后的失败关闭。最新 Windows Release 定向 `control_cleanup_file_tree` **1/1（38.94 秒）**、`control_cleanup_journal` **1/1（2.19 秒）**和 `control_cleanup_clipboard_tree_host` **1/1（10.35 秒）**通过。受控 journal 的硬上限不替代生产长期容量/归档设计；HostServer 持久恢复与默认原生 OLE sink 尚未端到端联测。另有生产 `VirtualClipboard` 私有 station OLE 验收，见[后续验证记录](control-role-file-tree-recovery-2026-12-08.md#2026-12-09-默认虚拟文件-generation-取消回归)。

**2026-12-08 补充：受控虚拟文件 generation 取消路径已验证。**`ClipboardFileChannel` 和 QUIC 现在按最高已取消 generation 清理旧待读请求/迟到响应，并在取消观察中等待实际运行的本地 backend read 结束。新增持久 HostServer/QUIC 回归覆盖 generation 1 的延迟读取、generation 2 替换、旧读取消、迟到旧响应忽略和新代读取成功；该虚拟路径不建立本地 staging tree。Release 构建五个相关目标成功，定向 CTest `display_subscriptions`、`control_cleanup_journal`、`control_cleanup_file_tree`、`control_cleanup_admission`、`control_cleanup_clipboard_tree_host`、`control_cleanup_clipboard_virtual_host`、`clipboard_async` 通过；更新代码后的最新整组复验为 **7/7（114.07 秒）**。真实 HostServer+journal+原生 OLE sink 端到端和第三方应用互通仍未验收，详见[验证记录](control-role-file-tree-recovery-2026-12-08.md#2026-12-09-默认虚拟文件-generation-取消回归)。

**2026-12-09 补充：顺序连接剪贴板隔离及原生组件回归。**HostServer 在每个 viewer 连接收尾后释放其 `ClipboardFileChannel`，未结束的 backend 仍按原观察 token 等待；下一 viewer 从 generation 1 开始时不会继承旧连接的取消 cutoff。新增同一顺序监听器双 viewer QUIC 回归，旧 generation 2 退役后第二个 viewer 的 generation 1 仍能读取正确字节。另分批通过 `clipboard_staging`、`clipboard_write`、`clipboard_oledata`（3/3）、clipboard listener/registration/startup 与 viewer clipboard files 往返（5/5）；随后 `control_cleanup_clipboard_virtual_host` **1/1（3.23 秒）**通过。之后 `clipboard_oledata` 扩展并通过 **1/1**，覆盖生产 native `IDataObject` 的 descriptor、惰性 `IStream`、seek 和 cancel；`viewer_clipboard_native` **1/1（0.68 秒）**在私有 window station 通过 `VirtualClipboard::Publish`、`OleGetClipboard` 与延迟流读取。真实第三方应用互通及 HostServer 持久恢复与默认原生 sink 的端到端组合仍待验收。S04 的原事务最终处置、其他资源恢复、SYSTEM/SCM 跨 SID、签名回执与 UI 仍未完成。

**2026-12-09 补充：HostServer 默认 OLE sink 持久会话联测。**新增私有 window station 上的 `control_cleanup_clipboard_ole_host`，使用真实 loopback QUIC、生产 `ClipboardWorker` 默认 `VirtualClipboard` sink、`OleGetClipboard`、`IDataObject` descriptor 和延迟 `IStream`；覆盖 generation 1 在读取中被 generation 2 替换、取消旧 stream、忽略迟到响应、读取新 generation 准确字节，以及 viewer 退出后持久 session journal Verified。该流式虚拟文件路径不建立 ClipboardStaging tree；path-based staging 持久 fixture 仍使用受控 publication callback，第三方应用互通仍待验收。默认 OLE sink 现保留桌面/COM/OLE 发布失败原因，HostServer 重试耗尽日志输出该原因。联测构建 `chast-host-control-test`、`chast-clipboard-oledata-test`、`chast-viewer-probe` 成功；OLE Host 与虚拟 Host 各 **3/3**，`clipboard_oledata` 修复 detached reader 的堆对象生命周期后 **8/8**，`viewer_clipboard_native` **3/3** 通过。`git diff --check` 通过；没有运行完整 CTest allowlist、Go/Flutter 全量或真实 SYSTEM/SCM。详细范围见[HostServer + OLE 联测记录](control-role-file-tree-recovery-2026-12-08.md#2026-12-09-hostserver-持久会话与默认-ole-sink-联测)。

**2026-12-09 补充：路径式 ClipboardStaging 与系统 CF_HDROP 联测。**新增 `control_cleanup_clipboard_staging_host`，覆盖真实 loopback HostServer/QUIC 上传、持久暂存目录及 payload participant、Windows 系统 CF_HDROP 发布，并通过剪贴板返回的宽字符路径用 `CreateFileW`/`ReadFile` 核对准确上传字节。测试使用受控 publisher callback 调用生产 `write_clipboard_files`，清空系统剪贴板后再等待原 producer/暂存树收尾，并确认所有 ClipboardStaging participants 独立 Verified。原 `std::ifstream` 打开断言未通过；改用 Windows 原生路径 API 后成功，失败时保留 Win32 错误码和文件属性诊断。Release `chast-host-control-test` 构建成功；`control_cleanup_file_adjudication`、`control_cleanup_source_host`、`control_cleanup_clipboard_staging_host` **3/3（115.26 秒）**通过，`git diff --check` 通过。第三方应用互通、外部程序长期占用、真实 SYSTEM/SCM/跨 SID、原事务最终处置和服务端归档仍待验证。

**2026-12-09 补充：CFO6 原文件读取丢失确认后的原 owner 闭环。**强化 `control_cleanup_source_host` 对持久 source fixture 的断言：真实 HostServer/QUIC 文件传输中注入 native `Read` 结果日志确认丢失后，同一原 owner 使用缓存结果协调，不重放 Read；随后关闭原句柄、终态化 FileSource participants，销毁 HostServer 后 journal 仍为 `Ended + Verified`，且所有 effect 均已结算。Release `chast-host-control-test` 构建成功，CTest `control_cleanup_source_host` **1/1（15.27 秒）**通过。该证据覆盖活着的原 coordinator 在 service/host 关闭前完成对账，不覆盖原 worker 在对账前崩溃后的 successor recovery、未知 native effect 的完整跨资源处置或设备/服务端签名回执。

**2026-12-09 补充：CFO6 successor 来源恢复。**新增 `ControlCleanupFileSourceRecovery`，从 sealed lineage 重建来源组，使用新 worker 的实际 owner 核验/关闭文件，并按稳定 participant ID 保存 native 与逻辑来源 terminal proof。两个连续 successor worker 可逐前代证明恢复；第二个 worker不重复 `AFI1` 检查/文件操作。已确认来源进入 `Verified`；含未知 `Read` 效果的来源保留 `Abandoned`/pending，不重放读取或伪造结果。Release 构建恢复测试与 `chast-service` 成功，专项 `--source-successor-tests` 两场景通过；`control_cleanup_file_adjudication` 与 `control_cleanup_source_host` **2/2（112.79 秒）**通过。完整 source namespace/effect 全局裁决、原事务最终处置、签名回执/服务端确认和真实服务验收仍待，详见[CFO6 successor 恢复记录](control-role-file-source-recovery-2026-12-09.md)。

## 最新已完成范围

原文件来源读取、完整父目录身份核查、记录过的恢复发布名称核对、新实际文件 owner 的暂存文件处置与独立句柄清理已有实现。已发布 Temporary 和普通 Source 保留，替换、多链接或身份不明对象拒绝删除；日志确认丢失由原实际 owner 协调，Delete 确认后再次核对权限。全部原来源会话的资源、上下文、End 和未知效果保持不变。

本阶段 Release 主机与相关测试构建成功。四项定向测试 **4/4（86.66 秒）**通过；强化全部来源不变断言后的十一项联动 **11/11（334.25 秒）**通过，无失败或跳过。两批结果独立记录，不能合并为当前全量验收。安全测试 allowlist 当前为 134 项，本阶段未运行全量 allowlist 或 Go/Flutter 全量。

阶段细节见[原生文件裁决记录](control-role-native-file-adjudication-2026-12-07.md)。证据保存在仓库本地 `test-temp/review-61760d8-20261207/native-file-adjudication/`，包括独立构建日志、测试日志、输入快照和最终工作区清单。`test-temp` 为本地证据目录，随 Git 提交文档不代表这些文件也已上传。

**文件处置成功或新 owner 的 AFE1 Verified，只证明该新 owner 的独立收尾，不能替代原事务的最终裁决、退役或归档。**

2026-12-08 更新：CFO6 来源读取、文件/目录 native participant、ClipboardStaging participant discovery 和 successor claim 的阶段组件已经实现。coordinator 能从同一 sealed lineage 发现 payload、sidecar、目录、receiver、borrow 和 barrier；已确认的 predecessor terminal proof 可以在 successor worker 中重建，未确认 native effect 则继续 blocked/unknown。续接修复后，完整摘要和实际发布已确认、但原 worker 在 receiver/barrier terminal 前退出的场景可由 successor 依据精确 producer exit 与 child proof 终态化；新增同一 source lineage 两个 transfer ID/generation（一代已 terminal、一代已发布未 terminal）、已确认半文件取消/未确认取消拒绝终态化，以及双 successor worker完整 file tree 后复用 borrow `CBE3` proof 的回归。恢复别名和 successor claim 会阻止旧取消被误判为最终状态。旧记录中 `control_cleanup_adjudication` **1/1（44.85 秒）**是单独批次；另一次联测批次实际包含 `control_cleanup_receive_history`、`control_cleanup_adjudication`、`control_cleanup_file_adjudication` **3/3（120.71 秒）**，其中 adjudication 是重复运行，两个批次不合并计数。后续修复 receive/barrier successor 核验；复审再关闭旧 `CTRE4`/`CTE4` 的差异宽松兼容，仅保留精确字节复用，并升级 `CTRE5`/`CTE5` 保存和核验稳定 `CPE1` 原生退出观察字段。新格式下 source/preparation/child proof 与 OS 退出结果必须一致，旧 proof 的退出 session 必须匹配当前 lineage 的有序前缀；伪造 terminal 与无效状态组合保持 pending。Release recovery-test 构建及 `--adjudication-tests` 全部通过；上一轮 CTest `control_cleanup_file_adjudication` **1/1（69.72 秒）**通过，旧批次保持独立，不视为本格式迭代的全量验收。详细范围与限制见[ClipboardStaging/file tree participant recovery](control-role-file-tree-recovery-2026-12-08.md)。

## 当前修复主线：S04（已冻结，仅供复启评审）

以下是暂停时的技术待办快照，均尚未形成完整产品闭环；表中顺序仅在未来通过复启评审后作为依赖参考，不代表当前排期。

| 复启依赖顺序 | 冻结的未完成工作 | 若复启时需评估的交付 |
| --- | --- | --- |
| 1 | CFO6 原 reader/source/hash/access 的生产闭环 | 真实 HostServer/QUIC 生命周期、offset resume、原 owner 的确认丢失对账及两个连续 successor 的阶段恢复已有 fixture；第二个 successor 复用前代 proof，不重复 native 文件操作。未知 `Read` 保持 `Abandoned`/pending。原事务最终化协议现已落地，但未知 `Read` 仍会阻止它；仍待 source namespace/effect 全局裁决、所有来源资源的最终 disposition，以及签名回执/服务端确认后的完整闭环。不采用日志里的旧数值 HANDLE |
| 2 | 原目录树、父子次序、借用与寿命屏障 | coordinator 已覆盖 native 文件/目录、子到父顺序及 borrow-before-barrier；已确认摘要/发布后的 receiver、缺少原 barrier terminal 的 successor exit proof，以及 borrow `CBE3` proof 的跨 successor 字节复用已完成受控阶段验证。2026-12-08 新增按精确 `CBI1` generation 成员重建的 `CTE6` barrier proof 和只绑定精确 child 的 `CBE4` proof；独立 generation 可在另一代 receiver 未决时终态化，并有 root/subdirectory fixture。逐列表在线退役已有持久 HostServer fixture，完成代次现在释放 retry/backend 引用且保留精确终态快照；16 代回归与 4,096 resource/65,536 record 硬配额拒绝已验证。生产长期运行容量、服务端归档设计和原事务最终处置仍未完成。身份不明、外部占用或残留对象必须保留明确状态 |
| 3 | 其余资源的持久恢复与最终裁决 | 继续覆盖输入/BlockInput、壁纸、电源、媒体、录制、helper、显示及连接等资源的原身份、实际效果与独立恢复义务。已有进程内清理结果和 producer 退出证据不能统一解释为系统状态已恢复 |
| 4 | 完整 ClipboardStaging 与 HostServer 持久树 | 恢复 participant、双 transfer generation、已确认取消和按精确登记成员隔离的多代 barrier 已有阶段验证。可信 HostServer 文件列表接收已接入持久树；持久 fixture 已覆盖同会话列表替换、callback 运行时替换、在线撤权及恢复后续传；受控虚拟文件 QUIC 读取覆盖旧 generation 取消、迟到响应忽略和新 generation 成功。私有 window station 的 loopback 联测覆盖 HostServer 持久 session journal + 默认原生 `VirtualClipboard`/`IDataObject` OLE sink；新增 path-based fixture 覆盖持久 staging、真实系统 CF_HDROP 发布和通过剪贴板宽字符路径读回上传字节。仍待第三方应用互通、外部程序长期占用文件、服务端长期日志容量/归档策略和完整原事务最终处置。未确认效果保持 pending |
| 5 | 机器 producer、受限 broker 与边界覆盖 | 已完成 service worker 固定机器根、目录 provisioning、实际 identity factory、只读恢复扫描、完整 lineage/producer 退出重建、当前授权核验和原子 recovery claim；另有跨 worker successor fixture。仍需真实 SYSTEM/SCM、跨 SID 接管、broker 撤销/持久操作查询、长期运行、容量预留、日志增长及恢复再次崩溃验证 |
| 6 | 未知原效果及异常恢复的整事务处置 | 现有代码已能保留无检查点、历史 CRQ2、申领 ACK 丢失和相关发布名称；`AdjudicationFinalize` 会拒绝未知或未证明的资源。仍需解决全部资源义务及最终裁决。发布不确定时不能重复 Rename；旧备份或全部可信状态回退时需要明确协调路径 |
| 7 | 原事务及全部恢复参加者的终态与退役 | `AdjudicationFinalize` 已持久化 `CJF1` 全 lineage 证明并通过重放验证；`CJR1` 将特定源资源绑定到独立终态 participant。协调器在 file-tree、CFO6 source recovery 与 Wallpaper baseline successor recovery 后自动尝试结案。精确 `CIP1/CIP2`、匹配 kind 的零效果 `CSP1` 可按 producer exit 结算；另有严格的首操作 `CIV1` 证明，仅覆盖 Power `Create`、BlockInput `block=true`、Wallpaper `Capture`（序号 1、身份/intent/preparation 与同 session app scope parent 精确匹配）。Role 16 `CSP2/CSE2` scope participant 要求完整、按 ID 排序的同 kind 子资源 inventory 中每个 child 都有直接 proof 或经验证 `CJR1` resolution。CWS1 lease 的 sequence 1 acquisition 与结果已知的 sequence 2 release 可由 `CWP2/CWE2` 结算；未知 sequence 2 release 的原始 source 仍 pending，但若 producer exit 且同一 claim 已有 role 18 baseline proof，role 19 `CWP4/CWE4` 可只结算进程内 lease owner，replay 核验完整历史与 baseline 证书绑定。跨 session `CWL1` baseline 与全部共享 lease owner 已进入 lineage/fence/replay 闭包；完整且结果已知的 Capture/Remove baseline 历史可经桌面查询与受限恢复生成 role 18 `CWP3/CWE3`，未知 query/setter 仍 pending。仍缺 sequence 3+、未知 baseline/query/setter 的处理边界、重叠 claim/subject 边界额外负例、真实桌面验收及完整 resource/effect 矩阵。普通 preparation、未结算的未知结果、未支持的后续计数序列及错配身份继续阻止 finalization；随后推进完整事务归档。不得补造成功或 NotSubmitted |
| 8 | 设备签名回执与服务端持久确认 | 服务端验签、持久化和按序幂等 endpoint、主机规范快照、设备签名、断网重试及匹配回执摘要/来源身份后的确认消费已实现；管理台新增按设备/subject 查询最近确认回执、当前策略匹配状态及资源明细。2026-12-09 新增 v39 迁移，将回执幂等键扩展到 serial/revision，保留旧行并允许同一 journal sequence 的不同策略版本并存。仍缺服务端确认与原 journal 的原子关联、确认后的受控归档/压缩及 SYSTEM publisher 文件 ACL 实机验收 |
| 9 | 绑定激活、求值来源与管理台/客户端 UI | 指定账号×设备及账号组×设备绑定、账号组成员变化时同事务更新 subject 历史和主机策略、绑定 CRUD API 与管理台角色/绑定/回执页已实现；Flutter 已提供仅针对当前登录账号的设备回执状态读取与展示。账号组 binding 在 v38 引入，成员加入/移除和组删除时均刷新完整策略，策略刷新失败会回滚整项变更。管理台回执查询校验登录身份、读取权限和请求代次；登出、同账号撤权以及撤权后重新授权时，旧请求不能恢复或覆盖回执面板。仍缺管理台真实浏览器端到端操作验收，以及 UI/回执与原 journal 归档闭环的联测。 |

**2026-12-09 Wallpaper lease 阶段更新**：CWS1 lease 现在只在 acquisition 从未提交，或精确首个 `CWA1` acquisition 已持久记为 sequence 1 / `CIV1` NotSubmitted、身份与原 baseline/session 一致且 producer 确认退出时，才获得独立 participant。成功 acquisition、未知 acquisition/release、后续计数效果仍 pending；该阶段尚无 scope 聚合证明，因此不能结案整事务。Windows Release `chast-control-cleanup-receive-recovery-test` 构建成功，CTest `control_cleanup_adjudication` **1/1（92.19 秒）通过**，覆盖两种正例、source certificate 重放及 scope parent 保持 pending。没有调用真实 Wallpaper API。下一步为 scope parent 建立基于完整子资源清单的可重放聚合 proof；然后再处理已成功 acquisition、真实 baseline successor 查询/恢复和其他 native 资源。

**2026-12-09 application scope 续记**：scope parent 已有独立 role 16 聚合退出证明，child 清单涵盖同 session 所有同 kind resource（不按 ID 阈值漏项），并按 ID 排序后绑定到 `CSP2/CSE2` 与 `CJR1`。11 类 scope 的干净子项正例可重放并 finalization；未知 Power child 阻止其 scope，而 BlockInput/Wallpaper 在所有 child 均有 proof 时可以分别得到 scope certificate。重放允许不同 successor claim 各自保留有效 `CJR1`，scope child 证据必须绑定到生成该 scope participant 的 adjudication session。树 finalization 回归在前代 claim 前注入真实未决 `CIN1`，确认多个代次证书不掩盖该 Input source 的阻塞。最新 Release CTest `control_cleanup_adjudication` **1/1（98.01 秒）通过**；低 ID child fixture、单项 `--application-scope-tests` 及 `--adjudication-finalization-tests` 均通过。下一步转向成功 Wallpaper lease 的计数/释放重放、baseline successor 查询/恢复及其余 native resource；未知或未证明状态仍阻止 finalization。

**2026-12-10 Wallpaper sequence 2 历史证明续记**：新增 `CWP2/CWE2`，source adjudication 与 finalization replay 共用完整 history 校验；仅精确 sequence 1 acquire `0→1`、sequence 2 release 递减及连续六条 journal 记录可生成 lease certificate。正例在 journal reconcile 和 finalization 尝试中验证 participant/certificate 重建，事务明确因 Wallpaper `CSP1` scope 未决而保持原样；错误 release count 负例继续 pending。定向 lease history **4/4**，Release `control_cleanup_adjudication` **1/1（104.89 秒）通过**。lease terminal 不会结算 Wallpaper scope 或 `CWL1` baseline；sequence 3+、未知 release reconciliation、baseline 当前状态查询/恢复与跨 session baseline fence 仍待。

**2026-12-10 跨 session baseline 回归续记**：新增另一个 journal session 中的合成 `CWL1`，让 root `CWS1` lease 引用它。验证外部 baseline 不在 root claim lineage/fence 中且保持 Open，root lease 不获 participant/certificate，回执仍 `cleanup_pending`，finalization 被拒绝且 journal sequence 不变。Wallpaper lease history **5/5**；Release `control_cleanup_adjudication` **1/1（117.40 秒）通过**；测试目标构建及 `git diff --check` 通过。该项只确立当前实现的 fail-closed 行为；完整跨 session 依赖/claim fence 仍需覆盖同一共享 baseline 的全部 `CWS1` leases、重叠 claim 和 subject/授权边界；baseline successor 查询与恢复、sequence 3+ 和未知 release reconciliation 仍未完成。未调用真实 Wallpaper API，PostgreSQL 实测按要求跳过。

**2026-12-10 跨 session baseline 依赖闭包续记**：后续实现已把 `CWL1` owner 与引用同一 baseline 的所有 `CWS1` lease owner 纳入统一 lineage、claim source list、fence 与 finalization replay；依赖 session 保留原 `recovery_root`，并要求 store/subject/root/claim 边界一致。兼容重放允许旧 transaction-only claim，但动态 claim-current 与 finalization 会因遗漏或未 fence 的依赖而拒绝。新的双 lease owner fixture 验证外部 baseline 和两个 lease owner 均 fenced；其中一个未获取 lease 可独立取得 producer-exit terminal，baseline/Wallpaper scope 仍 pending，finalization 不推进 journal。Malformed `CWS1` inventory 拒绝建立依赖 claim。Release `chast-control-cleanup-receive-recovery-test` 与 `chast-service` 构建成功；Wallpaper lease history **5/5**，最新 `control_cleanup_adjudication` **1/1（105.26 秒）通过**，`git diff --check` 通过。未调用真实 Wallpaper API；PostgreSQL 实测按要求跳过。未完成项仍包括 baseline successor 查询/恢复、sequence 3+、未知 release 对账、重叠 claim/subject 边界额外负例及真实桌面验收。

**2026-12-09 回执缺陷回归证据**：SQLite v38→v39 迁移测试验证旧数据保留、同一 journal identity 下不同 serial/revision 并存、同版本重复键仍冲突及迁移重试保留数据；回执持久化测试验证同 sequence 的旧/新策略记录均可查询且 current 标记和排序正确。`node --test internal/webadmin/app_session_test.cjs` **57 项通过**，覆盖登出迟到响应、权限撤销、撤权后重新授权时丢弃旧响应及同账号查询乱序；`go test ./...` 全量通过。PostgreSQL 测试已添加，但本机未设置 `CHAST_TEST_POSTGRES_DSN`，因此该次运行跳过 PostgreSQL 实际迁移验证。该修复不构成浏览器 E2E、journal ACK/归档或生产 ACL 验收证据。

**2026-12-10 Wallpaper baseline successor 更新**：完整且结果已知的 Capture/Remove 历史由 coordinator 在最终化重试中触发 fenced successor 查询；已是 baseline 时确认完成，当前壁纸为空时恢复并查询验证，其他非空壁纸保持不动。仅 Capture 成功且 Remove 持久记录为 NotSubmitted 时可免 API 结算。`CWO1` 保存 successor API intent/result，role 18 `CWP3/CWE3` 绑定原历史、桌面身份、producer exit 与全部操作尝试；已知结果 replay 可重建，已知 NotSubmitted 可在 replay 后以新 intent 重试，未知 query/setter 继续 pending 且不会重放 setter。合成 provider 定向测试 baseline **10/10**、lease history **5/5**；当前源码 Release CTest `control_cleanup_adjudication` **1/1（105.52 秒通过）**，`chast-service` 与 recovery test 构建成功。没有调用真实 Wallpaper API，真实桌面/session 验收未完成；PostgreSQL 实测按要求跳过。仍待 sequence 3+、未知 baseline/query/setter 边界、重叠 claim/subject 负例及其余资源矩阵。

**2026-12-10 未知 Wallpaper release owner 结算**：新增 role 19 `CWP4/CWE4`，只在精确 `CWS1` 有完整 acquisition 与 sequence 2 pending release intent、producer exit 已验证、且同一 claim 中 baseline 已通过 role 18 `CWP3/CWE3` 并有匹配 `CJR1` 时，结算进程内 lease owner。原 `CWS1` sequence 2 intent 保持 pending、结果为空，receipt 仍报告 pending；没有将 release 改写为成功或 `NotSubmitted`。Role 19 replay 重算 source/history digest、exit、baseline terminal digest 和 role 18 certificate 绑定。另放宽 role 16 scope 编码，使带独立 `CJR1` 证明的未决 child 可列入完整 inventory，直接 terminal child 仍须自身无 pending effect。负例让 baseline Remove 结果未知，确认不生成 role 18/19、不会调用 Wallpaper API，finalization 不推进。Release recovery test 构建成功，`--wallpaper-lease-history-tests` **8/8** 通过；完整 CTest `control_cleanup_adjudication` **1/1（111.18 秒通过）**。Wallpaper API 始终使用合成 provider；真实桌面/session 验收未完成，PostgreSQL 实测按要求跳过。

**2026-12-10 OLE 虚拟文件实机验收**：真实 Windows Explorer 最初拒绝粘贴；检查发现生产 `IDataObject::EnumFormatEtc` 将按文件索引读取的 `FileContents` 枚举为 `lindex=-1`。依据 Shell 格式约定改为零起始索引 `0`，并在 `clipboard_oledata_test` 增加枚举回归。Release `chast-clipboard-oledata-test` 与临时发布器构建成功，CTest `clipboard_oledata` **1/1** 通过；修复后 Explorer 在空测试目录粘贴 3 个合成文件，逐个 SHA-256 与来源一致。路径式 CF_HDROP 也已由 Explorer 粘贴并通过 3 个文件哈希核对。修复后尚未完成 7-Zip/WinRAR 的 OLE 虚拟文件互通复测，不能据修复前结果判定其互通。临时发布器的清理日志显示未能恢复测试前的系统剪贴板对象（`previous_clipboard_restored=0`）；该结果属于临时验收夹具，生产剪贴板恢复能力未由此证明，后续真实应用测试前需先修复夹具恢复逻辑。

**2026-12-10 临时发布器恢复与 WinRAR CF_HDROP 复测**：修复临时验收发布器，使其在发布前保存剪贴板格式，仅在测试结束时剪贴板仍为空才恢复；快照失败会拒绝发布。Release 构建通过，路径式实测保存 6 种格式/1,291 字节（`HRESULT=0`、无失败格式），结束时恢复 6 种格式（`previous_clipboard_restored=1`、`restore_error=0`）。WinRAR 的“添加文件”对话框列出了 CF_HDROP 中的 3 个合成文件路径，证明它读取到了文件列表；本轮未完成创建归档、提取和哈希核对，因此不记为端到端互通通过。该恢复结果只验证临时验收夹具，不代表生产剪贴板恢复能力。Explorer 仍是目前唯一完成 OLE 与 CF_HDROP 文件哈希往返验证的第三方应用；7-Zip/WinRAR 的 OLE 结果不足以区分应用不支持与格式问题，不据此扩大测试矩阵。S04 维持暂停，不新增开发范围。

## 随后推进：H02 与历史异常

| 项目 | 尚未完成 | 完成条件 |
| --- | --- | --- |
| H02 虚拟显示精确恢复 | 已删除 PnP 输出的精确重建、新 adapter LUID 唯一映射、所有源事务最终处置与归档 | 用持久来源证明恢复了原输出及布局，并处理全部来源事务；USBMMIDD 数量恢复不能证明原实例恢复。真实驱动重启与系统重启仍需后续验收 |
| C03 历史查看端退出 | 2026-11-22 标签关闭后异常退出的根因尚未定位 | 保留现有退出 JSON/进程外转储和失败证据，取得同类异常证据后定位修复。现有故障夹具或附加联测通过不能证明历史问题已修复；按既有顺序最后处理 |
| 前阶段恢复清理断言差异 | 一次清理后句柄计数/owner 释放组合断言失败尚未复现或定位 | 保留原失败日志和三次诊断复验记录，继续定位时序与实际引用寿命；本阶段十一项通过不将该历史差异标为已修复 |

## 其他产品缺口

这些事项沿用总体台账，尚未在本次修复中完成。

| 项目 | 剩余工作及依赖 |
| --- | --- |
| A01 密码同步设计 | 确认“全部可信设备及恢复包丢失后服务器不能恢复”的产品取舍，完成实现库选择与安全评审 |
| A02 独立命名共享地址簿 | 多本独立命名簿、稳定 book_id、成员与所有权转移、旧簿迁移、API 及查看端入口 |
| A03 个人/共享密码同步 | 设备密钥、加密信封、配对/恢复包、共享包装、轮换撤权、跨设备同步及冲突 UI；依赖 A01/A02 |
| H01 便携提权 helper | 受支持输入能力、物理输入冲突与紧急释放、hang 处置，以及真实 UAC/SCM/SYSTEM/ACL/安全桌面验收。当前缺真实发布证书 SHA-256 thumbprint 和签名构建，正式签名正向验收受外部条件阻塞；不以测试签名代替 |
| H03 录制归档 | 确定成功上传后主机源 MP4 的保留/清理策略，补长时录制、配额联动、多实例和部署验收；已有服务端留存功能不重复列为未实现 |
| S05 安全告警 | 事件目录、跨事件聚合/风暴控制、SMTP 与数据库回写失败后的重复投递语义、生产留存值 |
| O01 多实例协调 | 共享普通/登录限流、录制租约与存储 fencing、两实例故障接管及活动连接路由/指令投递验证 |
| O02 部署与灾备 | 生产拓扑、容量/RPO/RTO、数据库与 MP4 一致备份恢复、切换、滚动升级和监控演练；依赖 O01 |
| O03 受限网络 API 回退 | 普通 API 的回退覆盖、等价鉴权、限流与恢复流程 |
| O04 定制客户端运营 | 品牌/配置管理、客户与构建关联、审批和下载交付流程 |
| 当前版本正式发布 | 按既有发布身份重新构建、签名、打包和验证。原开发候选不含后续累计修改；原发布私钥位置尚未取得，不能将开发候选视为正式发行 |

## 已有功能的后续验收

这部分主要是验证缺口，不能与尚未实现的产品功能合并计算“完成百分比”。

- 当前版本的双机、跨 NAT/IPv6/代理/CDN、断网重启与撤权、长时稳定性、生产容量和接管；双机验收继续按既有决定后置。
- 真实混合 DPI、旋转、全屏、多屏热插拔、窗口可见恢复，以及同硬件同条件的 RustDesk 性能对照。
- 真实电源行为、物理键盘/IME/触控板、触摸/笔、异常桌面、剪贴板/OLE 与应用互通。
- 当前版本的 WASAPI、真实音频/麦克风、语音可懂度、AEC/降噪及物理设备变化。
- S01/S02/S03 管理主干的完整当前链路，S06 邀请/邮箱验证/设备登记及丢失设备恢复的真实 SMTP/部署浏览器验收。
- 本阶段未运行的 134 项完整安全 allowlist 和 Go/Flutter 全量；后续按实际改动范围补验证，保留独立输入与失败批次。

## 交付状态与范围约定

本次暂停时的分支和验证结果见文首。真实服务、跨 SID 和物理桌面验收仍待执行。

跨平台完整客户端、官方 RustDesk 无修改协议兼容、远程打印、Switch Sides、软件 VP8/AV1、AV1 4:4:4、MaxMind 自动选路及 LDAP 组同步沿用原规划的条件或范围外状态；在线自动更新仍暂停，不列为本轮修复阻断项。

**当前没有 S04 后续开发顺序。**2026-12-10 的暂停决策取代此前“S04 全闭环后继续 H02”的安排。若有证据触发复启，再限定场景、预算和退出条件；已有 participant terminal proof 只证明其列明的测试场景，不表示原事务完整处置、生产恢复或真实服务验收已经完成。其他产品事项按[总体规划](remaining-features-and-plan-2026-12-05.md)的独立优先级评估。
