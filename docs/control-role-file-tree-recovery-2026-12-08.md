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

续接时补多列表替换、撤权和后台发布回调仍在运行时的用例，验证会话仍在线时每代树的独立清理。`ControlCleanupAdmission::retry()` 目前在会话进入退役后才处理原 owner 的清理。还需核对恢复阶段的 barrier 是否只等待其所属列表的成员，以及多列表下的聚合证据和日志容量。默认原生虚拟文件路径和真实系统剪贴板均待验收。原事务最终裁决、签名回执和归档状态见[当前未完成清单](unfinished-work-2026-12-07.md#当前修复主线s04)。

## 尚未完成

receiver/barrier proof 目前覆盖已确认完整摘要/native publication 和精确确认的未发布取消，不等同于真实剪贴板公开可见性、所有不同列表、撤权及后台发送路径的完整 receiver 生命周期验收。未知 native effect、效果确认丢失但无法重建的对象、外部占用和身份不明仍保持 blocked/unknown。borrow predecessor terminal proof 已在受控 successor fixture 中验证；原 root 最终裁决/全部 session 退役/claim 关闭/归档压缩仍未完成。

participant 全部完成后，原事务仍缺少最终 disposition、全部 session/producer 退役、recovery claim 关闭、unknown effect 最终协调、签名回执确认后的归档和压缩约束。输入、BlockInput、壁纸、电源、媒体、录制、helper、显示和连接等资源也没有接入同等完整的 participant recovery。

真实 Windows 服务验收仍待执行：SYSTEM worker、SCM 启动/重启、worker 崩溃接管、跨 logon SID、注销/登录、会话切换、writer lock、客户端断线后的持久查询、另一 SID 接管拒绝、容量和日志增长。H01 缺正式发布证书和签名构建，不能用测试签名替代；H02 精确显示恢复和 C03 历史查看端退出继续后置。

## 后续计划

1. 扩展 receiver/publication 的不同列表/代次、取消、撤权、后台调用与确认丢失场景，补未知效果和 successor 再次崩溃测试。
2. 在所有 ClipboardStaging participant 终态成立后，实现原 root 的最终 disposition、participant/session 退役、claim 关闭及来源归档前的持久确认约束。
3. 将同一恢复模型扩展到其他 Windows native resources，并为每类资源保留独立身份核对、Intent/Result/unknown effect 和 terminal proof。
4. 在 Windows service worker 上完成 SYSTEM/SCM、跨 SID、重启、会话切换、容量和长时运行验收，再评估是否开放默认生产持久恢复入口。
5. 接入签名回执、服务端幂等确认、绑定/UI 和离线重试；之后推进 H02 精确重建及全部源事务归档，C03 最后处理。

结论：本轮完成了 ClipboardStaging/file tree participant recovery 的可验证阶段，但 S04 整体、正式 Windows 验收和产品发布仍未完成。
