# S04：ClipboardStaging/file tree participant recovery

日期：2026-12-08；范围限定 Windows。基线为 `b63eaa1` `feat(control): connect worker recovery adjudication` 加本轮工作区修改。本记录描述 recovery claim 之后的 participant 阶段性交付，不把 participant 完成解释为原事务完成。

## 本轮交付

`ControlCleanupFileTreeRecovery` 从一份已经密封且仍然 current 的 `ControlCleanupRecoveryLineage` 发现 ClipboardStaging 的完整文件树。它识别 payload、sidecar、目录、receiver、目录 parent borrow 和 lifetime barrier，并将每个逻辑资源映射到稳定的 participant resource ID。ID 输入是原 session、原 resource 和 participant role，能够在 worker 重启或 successor claim 中重新计算；adjudication claim 自身的 resource `64` 被保留，source session 中合法的 barrier resource `64` 不会被错误跳过。

native file/directory participant 使用自己的持久 preparation、Intent、Result 和 terminal proof。实际操作只使用新打开的相对句柄，先核对保存的父目录身份、文件身份、名称、链接数和 namespace 状态，再按子到父顺序执行必要的 Delete/Close。旧日志中的 numeric HANDLE 只作为来源证据，不能被恢复进程采用。已发布的文件、替换对象、多链接对象、外部持有对象和身份不明对象继续保持可审计的 pending/ambiguous 状态。

participant preparation 绑定原始 resource preparation 和来源记录摘要，避免把完整历史复制到一个 CCJ frame。若 predecessor participant 已有匹配的 Verified terminal proof，successor 直接重建已完成 participant，不重新 pin 已经被前 worker 删除的父目录，也不重复 Delete。若 predecessor 有未确认的 native Intent/Result，则 successor 保持 blocked/unknown，等待独立裁决，不能把未知效果解释成 NotSubmitted 或成功。

HostServer 在 recovery claim 发布后启动 file tree coordinator，worker retry 队列继续协调 pending participant。participant coordinator 的状态只表示各 participant 的独立状态；即使所有 native participant 已完成，也不能因此关闭原 root、结束全部 producer session 或归档来源日志。

## 验证证据

Windows Release 构建通过：

```text
cmake --build build/root --config Release --target chast-control-cleanup-receive-recovery-test chast-service -j 4
```

定向回归 `chast-control-cleanup-receive-recovery-test.exe --file-adjudication-tests` 通过，覆盖：

- payload、sidecar、root/subdirectory、receiver、borrow 和 barrier 的 participant discovery；
- native participant 的 child-to-parent 顺序和 barrier pending；
- 同一 claim 重建时复用 durable preparation；
- 前 worker 创建并处理 claim 后退出，successor worker 重建 participant；
- successor 不重复 native Delete，也不使用 predecessor 的 HANDLE；
- replacement、hard link、外部句柄、权限撤销、Intent/Result/Close/Verify 确认丢失和 CFO6 source recovery。

CTest 最终结果：`control_cleanup_adjudication` 与 `control_cleanup_file_adjudication` **2/2 通过，80.10 秒**。构建保留工程已有的 MSVC `LNK4098` 默认库冲突警告；本轮没有新增编译错误。测试输出保存在本地 `test-temp/file-tree-recovery-full-final2-20261208.log`，该目录是本地证据，不作为提交内容。

## 本轮续接：receiver 与 barrier 终态

随后继续补齐原 receiver 和 lifetime barrier 的恢复终态。新的 `CTRE4` receiver proof 绑定原 receive/checkpoint history、原 producer 的精确 process-exit observation，以及 payload/sidecar 各自完成的 native participant proof；producer 仍存活、原调用来源不匹配、final digest 未确认、native effect 未知或 native participant 未完成时均不签发该 proof。旧 `CTRE3` 只在重新计算出的完整旧格式 proof 完全匹配时兼容读取。

新的 `CTE4` barrier proof 绑定 canonical registration history、全部原 producer 的退出证据和每个 child/borrow participant 的独立 terminal proof。只要原 barrier 注册记录完整，恢复 worker 可在原 barrier 尚未写入 `CBT1` terminal 的崩溃窗口后，依据独立退出观察和所有 child proof 形成新的恢复 terminal；注册未完成、producer 观察不完整或任何子 participant 未终态时仍 pending。coordinator 顺序固定为 file/receive、directory、borrow、最后 barrier，避免 barrier 先于 borrow 检查而多轮等待。已存在的 receive、barrier 和 borrow Verified participant 都必须与从当前 sealed source 重算的精确 proof 一致。

新增真实 Windows receiver fixture：原 worker 已确认完整 digest 并执行 publication，但在原 receiver/barrier 写入终态前直接退出；successor worker 观察原 producer 退出、核对实际 publication history，独立完成 payload/sidecar/目录 participant，再验证 receiver 和 barrier terminal。barrier 测试还覆盖原 barrier terminal 缺失、PID Absent/PID Reused，以及同一 claim 重建时的 exact proof 复用。

Windows Release 构建 `chast-control-cleanup-receive-recovery-test` 与 `chast-service` 成功。后续定向 CTest 分批通过：`control_cleanup_adjudication` **1/1（29.18 秒）**；`control_cleanup_file_adjudication` **1/1（69.07 秒）**。两批不合并为全量验收。MSVC `LNK4098` 默认库冲突警告仍存在，没有新增编译错误。

## 多 receiver 代次回归

后续增加同一 source lineage 内两个不同 transfer ID 与 staging generation 的 receiver 回归：第一个 receiver 完成 publication 并在原 producer 中确认 terminal，第二个已 publication 但 producer 在 receiver/barrier terminal 前退出。successor 必须从 sealed lineage 分别重建两段 history，证明恰有一个原 receiver 已 terminal，并在同一 claim 下为两代分别产生精确 `CTRE4` participant proof，随后以两份 child proof 终态化共享 lifetime barrier。该测试不模拟不同系统剪贴板列表，也不替代 HostServer 后台路径或真实公开可见性验收。

Windows Release 定向验证：重建 `chast-control-cleanup-receive-recovery-test` 成功；`control_cleanup_adjudication` **1/1（32.60 秒）**与 `control_cleanup_file_adjudication` **1/1（70.00 秒）**分别通过。此为两项独立定向结果，不是全量 CTest。构建仍有既有 MSVC `LNK4098` 警告。

## Borrow predecessor terminal proof

parent-borrow participant 改用 `CBE3` proof，在原 `CLP1` preparation 和每个相关 child native proof 外加入从 sealed source records 重算的来源摘要。后继 claim 重新发现前代相同 participant ID 时，必须先验证 durable preparation 和 terminal proof 与当前 sealed lineage、child evidence 一致；冲突、Abandoned、Effect 或 Retiring 的前代 participant 阻止 successor 终态化。有效 proof 在 successor 代次重发为相同字节，不重复原生 Delete。只对精确匹配的旧 `CBE2` 证明保留兼容核验。

新增跨 worker successor 回归：前一 worker 完成两个 receiver generation 的整棵 file tree 后退出，后继 worker从包含前代 claim 的 lineage 再次申领；验证所有 borrow `CBE3` proof 字节完全复用，file-tree recovery 完成，native Delete 数不增加。Windows Release 重建成功；单独的 `control_cleanup_adjudication` **1/1（44.85 秒）**通过。另一个独立联测批次执行 `control_cleanup_receive_history`、`control_cleanup_adjudication`、`control_cleanup_file_adjudication` **3/3（120.71 秒）**通过；其中 adjudication 是在该批次内再次运行，不与前一批次合并计数或耗时。

## Successor logical terminal validation

后续审查发现 receive/barrier predecessor 终态也必须经过与 borrow 相同的来源核验。首版 successor 比较放宽了 `CTRE4`/`CTE4` 中退出状态/摘要字段；复审后关闭该兼容路径：旧 `CTRE4`/`CTE4` 只允许逐字节精确复用，不能在字段不同的情况下跳过退出证据。

新格式 `CTRE5`/`CTE5` 保存 `CPE1` 退出观察中稳定的原进程 PID/创建时间/OS session、NTSTATUS、查询到的创建/退出时间及 wait 结果（不包含会随观察者变化的字段）。successor 解析旧 proof 的每项观察，要求原身份匹配 sealed lineage，退出结局及 OS 查询结果组合符合 Exited/PID-reused/Absent 语义，并逐字节核验剩余 source/history/child proof；barrier 中旧退出 session 必须是当前 source exit 列表的有序前缀。只有这些校验成功才逐字节复用 predecessor proof。`CTRE3`/`CTE3` 也只在 proof 本身精确一致时兼容。

新增真实 departed-worker 回归：验证前代 receive、barrier 和 borrow proof 可在 successor 中逐字节复用，且不重复 Delete；另外分别构造 receive/barrier preparation 冲突，以及 preparation 正确但 CPE1 退出状态组合伪造的前代，后继必须保持 blocked/pending。Release `chast-control-cleanup-receive-recovery-test` 与 `chast-service` 构建成功，`--adjudication-tests` 全部通过；CTRE5/CTE5 代码迭代的 CTest `control_cleanup_file_adjudication` **1/1（69.28 秒）**通过。MSVC `LNK4098` 默认库冲突警告仍存在；本次未执行全量 CTest、Go/Flutter、真实 SYSTEM/SCM 或物理剪贴板验收。

## 已确认取消恢复

receiver history 现在可识别一种可安全终态化的取消：原 producer 已为 receiver 写入精确 Verified terminal、checkpoint/sidecar 链完整、没有 unresolved effect，且 payload 没有任何 Publish intent；digest 尚未确认或明确不匹配时，只能先由新 native participant 独立收尾实际 payload/sidecar，之后才产生 `CTRE4` receiver proof。成功回执绑定原 terminal/history、真实 producer exit 与两个 child proof。缺少原 receiver terminal、存在 Publish intent、unknown native effect、身份或权限不匹配仍拒绝完成；仅凭进程退出不把取消推断为成功。

新增 Windows 回归覆盖已确认的半文件取消后 successor 删除实际未发布 partial 并终态化 receiver/barrier，以及 producer 在 receiver terminal 落盘前崩溃时保持 pending。恢复前还从同一 sealed journal 检查 ReceiveResume/Restart claim：若旧 receiver 已有后来代次，取消 proof 不得越过后继写入。最新 Release 构建 `chast-control-cleanup-receive-recovery-test` 成功；当前代码版本的 `control_cleanup_receive_restart` **1/1（117.47 秒）**通过；另一批 `control_cleanup_receive_history`、`control_cleanup_receive_publication`、`control_cleanup_adjudication`、`control_cleanup_file_adjudication` **4/4（159.08 秒）**通过。此前另一批 `control_cleanup_receive_recovery`、`control_cleanup_receive_resume`、`control_cleanup_receive_resume_history` 也通过，分别记录，不合并为全量验收。该阶段不覆盖撤权期间的真实 SYSTEM worker、HostServer 后台接收或所有多个剪贴板列表。

## HostServer 暂存树接线与验证

受 `ControlCleanupAdmission` 管理的 HostServer 在配置文件列表路径写入回调时，为每个传入列表建立独立的 `ControlCleanupFileTree` 和 `CBP1` 寿命屏障。空目录、文件接收和 sidecar 归属该列表。持久接收从偏移 0 开始，依赖原树中的对象身份。列表退出时保留剪贴板发布取消观察，屏障等待发布回调结束及接收调用和哈希状态释放。当前源码已将撤权检查扩展到持久树，并将屏障实证压缩为接收绑定的 SHA-256 摘要，以满足屏障记录大小上限。

补上撤权检查和定长证据后，Windows Release 的 `chast-host-control-test` 与 `chast-service` 重建通过。`control_cleanup_host`（67.45 秒）和 `control_cleanup_clipboard_tree_host`（3.66 秒）定向回归 **2/2** 通过。专项覆盖实际 loopback QUIC 单列表上传、模拟剪贴板回调收到已发布的文件路径，以及会话结束后暂存资源进入 `Verified`。先前主机接线缺少 transfer ID 绑定，测试夹具也漏发 `finish_file_upload`，修正后将剪贴板用例移入独立测试。独立测试保留在定向 CTest 中，现有 `reviewed_non_destructive` allowlist 为 132 项。

此前在独立批次中重建了 `chast-control-cleanup-file-tree-test` 与 `chast-control-cleanup-receive-recovery-test`。当前分支上的 `control_cleanup_adjudication`（63.94 秒）、`control_cleanup_file_adjudication`（69.36 秒）和 `control_cleanup_file_tree`（25.20 秒）均通过。

同会话列表替换时的逐代次退役已通过真实 loopback QUIC HostServer 流程验证。补充的持久路径测试覆盖撤权和发布回调仍在运行时替换列表，确认回调返回前旧树保持存在、session 在线时新一代仍可接收，回调退出后才退役旧树。恢复阶段 barrier 按原始成员登记做逐代归属；受控回归已验证不同代互相隔离，journal 的资源/记录硬上限也有拒绝回归。长期容量与归档策略仍待设计。受控 HostServer 虚拟文件回归覆盖 QUIC 延迟读取、替换取消旧 generation、忽略迟到响应并读取新 generation；`viewer_clipboard_native` 另在私有 window station 验证 `VirtualClipboard::Publish`、`OleGetClipboard` 和延迟 `IStream` 读取。HostServer 持久恢复与默认原生 OLE sink 尚未在同一端到端 fixture 中联测，真实第三方应用互通仍待验收。原事务最终裁决、签名回执和归档状态见[当前未完成清单](unfinished-work-2026-12-07.md#当前修复主线s04)。

## 逐列表退役：会话在线时的独立清理

此前 `ControlCleanupAdmission::retry()` 只在会话进入退役后才处理原 owner 的清理，被替换的列表树必须等到会话结束才删除。长会话里每次替换都会在临时目录留下一个暂存树，累计到 `HostServer::begin_clipboard_incoming` 的 64 项待清理上限后，新的文件列表会被直接拒绝。

新增 `ControlCleanupAdmission::retire_staging_tree()`：按寿命屏障定位该代次的 receiver、目录和文件，先关闭原适配器再逐个 `begin_retirement`，不改变 owner 的 `retiring` 标志。`retry()` 因此分成两条路径：会话退役仍按原顺序处理全部资源并发布最终处置；`retiring_trees` 中的代次由 `drive()` 单独驱动，顺序固定为寿命屏障 → receiver → 目录 → 文件，并且只在本代次自己的成员上工作。`observe_staging_tree()` 给出该代次的聚合观察，`complete()` 要求屏障和全部 receiver/目录/文件各自 Verified，处置为 `Removed`。

两条路径都受 `drive_mutex` 约束：owner 自己的协调器线程（`ControlCleanupCoordinator::retry()`）和代次读取者会同时调用 `retry()`。代次路径取不到锁就让出，留给下一次周期；全会话路径才阻塞等待，且等待期间对方只做 poll 和派生单对象 runner，因此有界。

HostServer 在 `reset_clipboard_incoming()` 中先写入发布取消观察、封装屏障，然后退役该代次，并把这份聚合观察交给既有的每秒重试队列。同一条队列也是 64 项上限的计数来源，因此完成的代次会正常退出该计数，替换不再随会话长度累积。

新增回归覆盖同会话内的列表替换：第一代发布后被替换，其 payload 与整棵树在会话仍在线时删除、拒绝后续路径扩展；第二代继续接收、保留自己的 payload 与未验证屏障；会话结束后两代都进入 Verified。

Windows Release 定向结果（独立批次，不合并为全量验收）：

```text
control_cleanup_file_tree                 Passed  35.85 sec
control_cleanup_clipboard_tree_host       Passed   4.98 sec
control_cleanup_host                      Passed  68.17 sec
control_cleanup_admission                 Passed  47.46 sec
```

`control_cleanup_file_tree` 与 `control_cleanup_clipboard_tree_host` 另分别独立运行 5 次和 12 次，全部通过。

补充修复首次逐资源 `begin_retirement` checkpoint 失败时的重试接线：HostServer 现在只要 Admission 已登记该代次，就会把聚合观察放入重试队列，即使首次退役调用返回失败。Host 集成回归在替换期间注入一次已发布 checkpoint 故障，确认旧树仍在会话在线时删除。Windows Release 重建 `chast-host-control-test` 成功；`control_cleanup_clipboard_tree_host` **1/1（5.25 秒）**通过。

## 在线撤权与发布回调中的持久逐代退役

复用持久 HostServer/QUIC fixture 增加了连续 generation 回归：一个 generation 的发布回调被阻塞时，仍允许同一在线 session 收到并暂存新列表；被替换 generation 的原目录在回调返回前保持存在，回调退出后才删除，后继 generation 的发布路径继续有效。随后撤销 Clipboard 权限，当前 generation 的暂存树在 viewer 仍在线时进入清理；原 session root 不会因此被标记为最终完成。恢复权限后，新一代文件列表仍可上传和发布。

同时修正 `generation_status()` 的聚合状态：`calls_drained` 现在由 lifetime barrier 的真实终态驱动，`worker_joined` 还要求 receive participant 终态；文件、hash 和 access 状态分别取决于相应 participants 的 durable proof。后台回调仍运行时，观察结果不再提前报告调用已排空。`control_cleanup_file_tree` 的代次测试也显式验证 pending 状态期间文件和树保持存在。

Windows Release 构建通过：

```text
cmake --build build --config Release --target chast-host-control-test chast-control-cleanup-file-tree-test -j 4
```

最终定向验证 `control_cleanup_file_tree` **1/1（34.10 秒）**、`control_cleanup_clipboard_tree_host` **1/1（8.78 秒）**通过。HostServer 异步场景用 `--repeat until-fail:3` 再跑三次，分别 **6.63、8.89、7.87 秒**通过；记录见本地 `test-temp/s04-clipboard-host-repeat-20261208.log`。另行运行 `control_cleanup_file_adjudication` **1/1（90.70 秒）**通过，覆盖 successor 恢复与未知效果拒绝终态化；记录见本地 `test-temp/s04-file-adjudication-20261208.log`。首次组合测试中的一条断言误要求 HostServer 在在线期间实时发布会话聚合 cleanup stats，调整为直接检查回调阻塞和目录生命周期后通过；它不是实现失败。构建有工程既有的 `LNK4098` 与 `LNK4199` 链接警告，没有新增编译警告。

限制：持久树测试使用 HostServer 的真实 QUIC 接收和 journal，但剪贴板写入 backend 是受控夹具。`control_cleanup_clipboard_virtual_host` 同样通过真实 HostServer/QUIC pump 和虚拟文件 `Read`，sink 为受控回调。独立的 `viewer_clipboard_native` 私有 window station 测试验证生产 `VirtualClipboard` 经 `OleSetClipboard` 发布、`OleGetClipboard` 取回、延迟 `IStream` 读取和被替换后的取消；它不验证与第三方应用互通，也没有与 HostServer 持久 journal 合并成端到端用例。SYSTEM/SCM 和跨 SID 服务验收仍未覆盖。多 generation barrier 成员隔离及受控 journal 硬配额拒绝已有回归，生产长时容量与归档策略仍待设计。`control_cleanup_staging_lifetime` 单独运行 74–86 秒，接近其 90 秒 CTest 上限；本轮没有修改该超时。

## 完成代次的内存与容量边界

完成的 staging generation 现在会从 Admission 的活动重试索引退出；后续查询可从原 barrier 和 durable participant owner 重建只读观察，因此索引不保留每代重复的 receiver/directory/file 指针。participant journal 达到 Verified 后，Admission 释放其原生 backend 引用。HostServer 仍保留每代精确的 `FileCleanupStatus` 供原事务 proof 和最终统计使用，但已完成观察会转换为不再捕获 Admission、journal 或 native owner graph 的只读快照；未完成观察仍保留重试能力。

该历史列表的上限来自同一可信 journal 的硬配额：生产选项默认最多 **4,096 个资源**和 **65,536 条记录**，选项验证也不允许高于这两个上限；clipboard staging 重复申请在资源配额耗尽时失败关闭。在线清理 ledger 继续把同一 session 未完成的 staging observation 限制在 64 个，完成项会退出待清理计数。journal 已为清理预留终态记录，容量耗尽不会伪造 participant 或 session 完成。该配额为整台机器共享，不是 staging 专属；长期运行下的服务运维容量、历史归档/压缩策略仍需后续设计，不能将硬上限视为无限期容量方案。

新增 16 个连续 generation 的在线退役回归，验证每代到达 Removed 后仍能从原 barrier 读回相同终态，并且原 session 能在所有代次完成后正常终结。另扩展 journal 容量测试，确认资源上限拒绝新的 ClipboardStaging preparation 时序列和保留资源数不增长。Windows Release 构建 `chast-control-cleanup-file-tree-test`、`chast-control-cleanup-journal-test`、`chast-host-control-test` 通过；CTest `control_cleanup_file_tree` **1/1（38.94 秒）**、`control_cleanup_journal` **1/1（2.19 秒）**、`control_cleanup_clipboard_tree_host` **1/1（10.35 秒）**通过。测试证明受控 journal 上限和受控 HostServer 路径，不替代生产长时服务、磁盘容量和归档演练。

## 2026-12-08 多代 barrier 成员归属修复

复审发现恢复 coordinator 原先把所有 ClipboardStaging receiver、目录、文件和 borrow 汇总进每个 barrier terminal proof。一个 generation 的未知 receiver 因此会阻止同一原 session 内另一个独立 generation 终态化，且 proof 没有直接表达原 barrier 的确切成员集合。

恢复现在逐项解析 sealed `CBI1` 注册，并要求每个 Directory/File 成员精确映射到同一 source resource 和原 object nonce。Receiver 通过原 `CRP2/CRB2` 的 barrier reference 归属；父目录 borrow 通过规范 `CLP1/CLN1` 的 parent resource/object 归属。缺失、重复、类型不符或不可解码的注册保持 pending/blocked。Barrier `CTE6` proof 只摘要该 barrier 自己登记的 native members 与对应 receiver/borrow terminal proof，同时绑定完整有序 producer exit observations。原 `CTE5` proof 仅在重新核验后逐字节复用。

同一 source fixture 创建两代不同 barrier：第一代带未确认的半文件 receiver，第二代有独立 root 和子目录。恢复结果要求第一代 receiver/barrier 保持 pending，同时第二代 root、子目录、borrow 与 barrier 可依据自己的原始成员证明终态化。Borrow proof 升级为 `CBE4`，只绑定其 `CLP1` 指定的精确 child participant；未曾发布 child preparation 时绑定 sealed source 中的缺席事实。未知或未终结 child 仍阻止 borrow。旧 `CBE3/CBE2` 只做精确前代 proof 比较，不放宽字段兼容。

验证：Release 构建 `chast-control-cleanup-receive-recovery-test` 与 `chast-service` 成功；串行 `control_cleanup_file_adjudication` **1/1（85.70 秒）**和 `control_cleanup_adjudication` **1/1（75.19 秒）**通过，另 `control_cleanup_file_tree` **1/1（33.44 秒）**通过。覆盖不同代 barrier、root/subdirectory borrow 及 predecessor proof 复用。真实剪贴板/OLE、SYSTEM/SCM 和跨 SID 验收仍未完成。构建保留既有 MSVC `LNK4098` 警告。

## 尚未完成

receiver/barrier proof 目前覆盖已确认完整摘要/native publication 和精确确认的未发布取消。路径式 ClipboardStaging 的 HostServer 持久接收与系统 CF_HDROP 发布现有端到端 fixture，且测试按剪贴板提供的宽字符路径重新打开文件并核对上传字节；这仍不等同于第三方应用互通、外部进程长期持有文件时的生命周期，以及所有不同列表、撤权和后台发送路径的完整 receiver 生命周期验收。未知 native effect、效果确认丢失但无法重建的对象、外部占用和身份不明仍保持 blocked/unknown。borrow predecessor terminal proof 已在受控 successor fixture 中验证；原 root 最终裁决/全部 session 退役/claim 关闭/归档压缩仍未完成。

participant 全部完成后，原事务仍缺少最终 disposition、全部 session/producer 退役、recovery claim 关闭、unknown effect 最终协调、签名回执确认后的归档和压缩约束。输入、BlockInput、壁纸、电源、媒体、录制、helper、显示和连接等资源也没有接入同等完整的 participant recovery。

真实 Windows 服务验收仍待执行：SYSTEM worker、SCM 启动/重启、worker 崩溃接管、跨 logon SID、注销/登录、会话切换、writer lock、客户端断线后的持久查询、另一 SID 接管拒绝、容量和日志增长。H01 缺正式发布证书和签名构建，不能用测试签名替代；H02 精确显示恢复和 C03 历史查看端退出继续后置。

## 2026-12-09 默认虚拟文件 generation 取消回归

`ClipboardFileChannel` 现把 QUIC 侧待处理读请求和迟到响应按单调 generation cutoff 清除；当连续替换多个列表时，合并到最高已取消 generation，保留更新 generation 的在途读。取消观察同时跟踪本地文件 backend 中已经开始的读取，只有这些实际调用返回后才报告 complete，后续 generation 的读取不会重新打开旧观察。

新增 `control_cleanup_clipboard_virtual_host`：loopback HostServer 收到 generation 1 文件列表后，虚拟 sink 通过生产 QUIC pump 发起精确范围读取；generation 2 替换后第一代 Read 被取消，模拟迟到的 generation 1 响应被忽略，generation 2 则成功返回字节。随后同一顺序监听 HostServer 接入第二个 viewer，验证其重新从 generation 1 开始时，前一连接的 cancellation cutoff 不会删掉新请求。连接结束时释放该连接的 `ClipboardFileChannel`；未完成的旧 backend 仍由它的共享 worker state 和取消观察持有，后续连接使用新 channel。该分支没有创建本地 staging tree/barrier，验证的是受控虚拟文件读取/取消路径，不声称 OLE callback 已安装到系统剪贴板。

Release 构建 `chast-host-control-test`、`chast-control-cleanup-file-tree-test`、`chast-control-cleanup-journal-test`、`chast-display-subscription-test`、`chast-clipboard-async-test` 成功。首轮发现并修复本地 in-flight backend 被取消时观察 token 过早完成；之后串行定向 CTest `display_subscriptions`、`control_cleanup_journal`、`control_cleanup_file_tree`、`control_cleanup_admission`、`control_cleanup_clipboard_tree_host`、`control_cleanup_clipboard_virtual_host`、`clipboard_async` **7/7** 通过（最新整组复验 114.07 秒）。另行分批运行 `clipboard_staging`/`clipboard_write`/`clipboard_oledata` **3/3**（3.89 秒），`clipboard_listener`/`clipboard_write_registration`/`clipboard_listener_startup`/`viewer_clipboard_files`/`viewer_clipboard_files_up` **5/5**（11.06 秒），通过。顺序连接扩展后重新构建 `chast-host-control-test`，`control_cleanup_clipboard_virtual_host` 单项 **1/1**（3.23 秒）通过。之后扩展 `clipboard_oledata`，直接验证生产 `make_virtual_file_data_object()` 导出的 descriptor、惰性 `IStream`/seek 和取消，**1/1** 通过；`viewer_clipboard_native` 私有 station 的原生 `OleSetClipboard`/`OleGetClipboard`/`IStream` 集成也 **1/1（0.68 秒）**通过。所有结果为独立批次，不合并为全量验收。真实第三方应用互通和 HostServer 持久 journal 与原生 OLE sink 的端到端组合仍未覆盖。构建保留工程已有 MSVC/第三方库 warning。

## 2026-12-09 HostServer 持久会话与默认 OLE sink 联测

新增 `control_cleanup_clipboard_ole_host`，在隔离的私有 window station / `Default` desktop 中启动带持久 cleanup journal 的真实 HostServer 和 loopback QUIC viewer。测试不设置 clipboard writer callback，因此 HostServer 使用 `ClipboardWorker` 的默认生产 `VirtualClipboard` sink；测试从 `OleGetClipboard` 取回生产 `IDataObject`，检查 `FileGroupDescriptorW`，通过延迟 `IStream::Read` 发起 QUIC 文件读取。generation 1 读取中被 generation 2 替换后，旧 stream 失败，迟到旧响应不会复活旧 offer；新 generation 的 stream 读取返回准确字节。viewer 退出后原持久 session journal 进入 Verified。该虚拟文件流路径不创建本地 ClipboardStaging tree，因此它补上的是 HostServer 持久 session + 默认 OLE sink 的组合验收，不覆盖 path-based staging callback 与第三方应用互通。

为诊断默认 sink 的失败，HostServer 现在把 clipboard worker 返回的本地错误附在第十次重试日志上，`VirtualClipboard::Publish` 也保留桌面打开/切换、OLE 初始化、data object 创建及 `OleSetClipboard` 的失败原因。测试夹具使用私有 station 的 `Default` desktop；首次用不同桌面名时，HostServer 后台线程未能打开其继承桌面（Windows error 87），修正后真实 OLE 路径通过。重复测试同时发现 `clipboard_oledata` fixture 的 detached COM reader 偶尔在进程退出时释放栈上 `IDataObject`；测试现使用引用计数的堆对象，并等待 reader 释放来源后再结束。

Release 构建 `chast-host-control-test`、`chast-clipboard-oledata-test` 和 `chast-viewer-probe` 成功。`control_cleanup_clipboard_ole_host` 与既有 `control_cleanup_clipboard_virtual_host` 各 **3/3** 通过；修复 fixture 后 `clipboard_oledata` **8/8** 通过，`viewer_clipboard_native` **3/3** 通过。`git diff --check` 通过。构建仍报告既有 MSVC `LNK4098` 与 FFmpeg 头文件转换 warning。没有运行完整 CTest allowlist、Go/Flutter 全量、第三方应用互通或真实 SYSTEM/SCM。

## 2026-12-09 路径式 ClipboardStaging 与系统 CF_HDROP 联测

新增 `control_cleanup_clipboard_staging_host`，通过真实 loopback HostServer/QUIC 接收文件，将持久 ClipboardStaging 目录和 payload participant 写入 journal，再将实际暂存路径发布到 Windows 系统 CF_HDROP。测试从 `DragQueryFileW` 取得系统剪贴板返回的宽字符路径，以 `CreateFileW`/`ReadFile` 重新打开并读取内容，逐字节核对 QUIC 上传；随后清空 CF_HDROP，等待原 producer 与暂存树收尾，并确认每个 ClipboardStaging participant 都有独立的 `Verified` 终态。该测试使用受控的 HostServer 写入回调，但回调调用生产 `write_clipboard_files` 写入真实系统剪贴板。

Windows Release 重建 `chast-host-control-test` 成功；CTest `control_cleanup_file_adjudication`、`control_cleanup_source_host` 与 `control_cleanup_clipboard_staging_host` **3/3（115.26 秒）**通过，`git diff --check` 通过。原测试用 `std::ifstream` 读取 CF_HDROP 路径未能打开；改为 Windows 原生宽字符文件 API 后，文件可打开且实际字节完全匹配。测试失败时会保留 Win32 open error 与文件属性诊断。既有 MSVC `LNK4098` 警告仍存在。此验证没有覆盖第三方剪贴板应用互通、外部应用长期占用文件、SYSTEM/SCM 或跨 SID；它也不代表原 root session 已最终裁决或可归档。

## 后续计划

1. 扩展 receiver/publication 的不同列表/代次、取消、撤权、后台调用与确认丢失场景，补未知效果和 successor 再次崩溃测试。
2. 在所有 ClipboardStaging participant 终态成立后，实现原 root 的最终 disposition、participant/session 退役、claim 关闭及来源归档前的持久确认约束。
3. 将同一恢复模型扩展到其他 Windows native resources，并为每类资源保留独立身份核对、Intent/Result/unknown effect 和 terminal proof。
4. 在 Windows service worker 上完成 SYSTEM/SCM、跨 SID、重启、会话切换、容量和长时运行验收，再评估是否开放默认生产持久恢复入口。
5. 接入签名回执、服务端幂等确认、绑定/UI 和离线重试；之后推进 H02 精确重建及全部源事务归档，C03 最后处理。

结论：本轮完成了 ClipboardStaging/file tree participant recovery 的可验证阶段，但 S04 整体、正式 Windows 验收和产品发布仍未完成。
