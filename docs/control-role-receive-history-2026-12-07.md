# S04：日志历史与原检查点证据重建

后续原 producer 退出、新权限/唯一申领和实际只读前缀核对的当前状态见 [新 owner 阶段](control-role-receive-recovery-2026-12-07.md)。本页保留历史/证据重建阶段当时的格式与验证范围；后续 opcode 13、CFO6 等扩展以新阶段为准。

日期：2026-12-07；基线 `61760d8` 加累计未提交工作区。承接 [原进程日志线程](control-role-store-writer-2026-12-07.md) 和 [原接收检查点](control-role-receive-checkpoint-2026-12-06.md)。本阶段完成受保护日志的资源历史读取及原检查点证据重建，整体 S04/H02 目标继续推进。

## 完整链读取

`ControlCleanupJournal::resource_history()` 在保留原字节锁的固定原进程线程上重放整个磁盘链，检查每个帧、规范编码、状态转换及清理额度；只收集指定原资源的记录和其所属会话的 Begin/End。磁盘链必须与最后已确认的内存序号/摘要一致。损坏即使出现在未选中的资源，或发生在读取预算已经超限之后，仍然使读取失败并关闭写入准入；保留原文件与旧快照，不截断、不采用部分历史。

结果没有公共构造或复制入口，保留原 writer 实例的私有 seal，并仅提供不可变访问。另一根目录或重新打开的 writer 即使拥有相同上下文和链摘要，也不能接受此前实例缓存的 history。`history_current()` 仅说明此 writer 在该次检查时仍处于这个已确认链位置，不承诺后续不再追加，也不认证任意调用方为 native backend。

读取预算拒绝整个输出，继续验证磁盘链；健康日志不会因预算不足被标为损坏。已处于确认不明状态的 writer 需要显式 reconcile，历史读取不会暗中采用尚未确认的发布记录。读取期间快照可用，同步重入立即拒绝。CCJ1 原有 opcode/格式保持，新增公开枚举仅命名既有值。

## 原检查点及独立关联

`ControlCleanupReceiveHistory::read()` 从同一 writer、同一完整链位置重建指定 ordinal，0 表示最后一条已确认检查点。它核对完整原 context、CRP2/CRB2 offer 与 receiver/body/barrier 标识、CFO4 正文准备、唯一 CFO5 sidecar、CRM1 正文准备摘要和文件身份。受限长度解码后重新编码并逐字节比较，不接受尾部数据、替代布尔值、未知格式或非规范 UTF-16。

正文和 sidecar 的 CFI1/CFR1 保留各自原 Create、身份查询、读写范围、实际返回及 Flush。重建实际初始化数据阶段，重新计算原 CPF1/CSF1，核对 sidecar Write 的完整 CRM1 摘要、原文件身份、成功 Flush 和位置。正文数据必须晚于原 sidecar 确认，检查点对应的 Flush 之后、逻辑确认之前不能插入另一正文效果；原准备、返回或前缀关联不匹配时不输出证明。

原 CLP1/CLN1 借用不是仅从正文准备中相信：读取独立借用历史和父目录 CDA/CDI/CDR 历史，核对实际创建返回的原 root HANDLE 位模式、原身份查询、原 process、父路径、child/ref 及时序；沿借用递归到原根，限制 64 层并拒绝循环。父目录和两个文件还需在原 CBP1 屏障中具有先于准备的独立 CBI1/CBR1 成员确认；检查成员范围、重复项及完整返回。这些旧句柄位模式仅在解码/比对中使用，不调用 Windows API、不暴露为新 owner 可采用的句柄。

CCI1/CCR1 必须与实际 CRK1/CPF1、递增 ordinal/offset/native sequence 和前一 checkpoint result 摘要吻合。重建的 CCP1 与原 receiver 返回的证明逐字节一致。后续完整摘要、Retire/Verify 和 native 清理不覆盖早期证明；独立 NotSubmitted 可在没有最终 Intent 的情况下保留为未执行观察，绝不被解释为 native 返回。较晚的未决 Intent 保留未知标志，不生成其 checkpoint；已确认的较早证明仍可作为证据读取。

结果不暴露单资源的伪“完整会话已验证”对象。未知标志仅覆盖 receiver/body/sidecar 及本次检查的父目录/借用/barrier；完整 session 清理、其他资源和父对象最终寿命仍有各自义务。跨多次读取出现链位置变化时拒绝整份重建，调用方可重新读取；不能拼接不同链位置的记录。

## 验证

验证证据保存在 `test-temp/review-61760d8-20261207/history/`。本批次使用自有受保护日志、实际隔离 Windows 文件、进程/线程/token 查询、自己的句柄与受控 loopback；身份修改、电源/壁纸/输入等平台效果均为合成 provider。未执行真实 SetThreadToken、SCM/UAC、驱动/显示、物理输入、剪贴板/OLE、壁纸或电源变更，未打包、签名、安装或部署。

原日志/写入线程/历史首批 **3/3（5.02 秒）**通过，日志为 `first-tests.log` / `first-native-output.log`。历史用例覆盖完整 chronological intent/result、未选中帧损坏及超限后继续验证、链预算、实例 seal、确认丢失、持有读取时快照/独立根进展、同步重入和真实自有 producer 退出；实际 receiver 在完整摘要之后仍能读出早期 CCP1。

核心历史读取相关 Release 主机及全部受影响测试重建成功（`regression-build.log`）；较广的清理联动 **23/23（713.30 秒）**通过，无失败或跳过，日志为 `regression-tests.log` / `regression-native-output.log`，选中命令/隔离 TEMP/TMP 见 `reviewed-tests.json`。覆盖所有已实现清理模型、receiver/checkpoint/sidecar、原 access/scope/source、两种 HostServer source 路径、准入及主机/壁纸清理。该批测试验证原 journal/history 变更，开始时尚未加入独立 receiver 重建项；最后新模块以其专门测试单独验证，各批次不累加。

检查点最终 Release 主机及测试重建成功（`checkpoint-final-build.log`）；`checkpoint-final-tests.log` / `checkpoint-final-native-output.log` 为 **1/1（13.93 秒，单项 13.89 秒）**通过。覆盖真实空/多次前缀、早期/最后 ordinal、完整摘要后的原证明、原清理后读取、无 native 效果/无日志写入、独立实例、独立 NotSubmitted、较晚未知 Intent、十二类内部替换及 Flush 后插入另一 native 效果。十二类替换由隔离测试自行重写外层有效 CCJ1 链，检查内层 receiver/native/metadata/parent/borrow/barrier 的独立关联，而非只触发外层 checksum 失败。

原 `reconstruction-first-build.log`、`reconstruction-tests-build.log` 与 `reconstruction-first-tests.log` 保留最初的名称查找、allowlist 数量和 CFR1 解码顺序错误；已按既有写入格式修正。`lineage-tests.log` 保留测试读取临时 sessions 子对象导致复制记录无效的失败，改为保留局部 sessions 快照；`lineage-final-build.log` 保留局部变量遮蔽 helper 的编译失败。`final-tests.log` 的 **4/4（14.85 秒）**早于独立 parent/barrier 和最后 native 时序检查；`lineage-final-tests.log` 的 **1/1（16.77 秒）**早于最后时序检查，均不代替上述最终检查点结果，不累加计数/耗时。

当前安全 allowlist 为 **122 项**，本阶段没有运行其完整集合，也没有重新运行 Go/Flutter 全量。最终静态及当前工作区/测试二进制摘要分别保存在 `final-static-checks.log` 和 `tested-workspace.json`；五个已有保留产物摘要保持，检查点重建仅是本批源码的开发验证，不是正式签名/发布记录。

最终全工作区静态核对为 **89 个新文本文件、23 份变更文档、208 个本地链接**，零错误；`git diff --check` 通过，五个保留产物 SHA-256 未变。

## 后续仍须完成

本阶段证明的是原持久记录彼此一致，尚未认证新 owner 或验证当前磁盘前缀。新进程不能采用旧数字句柄；仍需机器 producer/受限 broker、原 producer 的退出/恢复裁决、新 context 的独立授权和持久 claim、重新固定父/文件身份、读取实际 sidecar/前缀并核对 SHA-256，以及带独立 Intent/实际结果的后缀截断和接收器/hash 接续。现有 observed 接收入口仍拒绝 legacy `allow_resume`/overwrite，默认生产持久路径未启用。

随后继续逐暂存列表独立退出/退役、实际 ClipboardStaging/HostServer 完整持久树、其余资源、跨进程恢复/异常裁决与容量、签名回执/服务端确认、绑定/UI，再推进 H02 精确重建和全部源事务最终归档。C03 仍最后处理，H01 缺真实发布证书/签名构建且不以测试签名替代。代码和文档均未提交或推送；不标记 S04、可信续传或总体目标完成。
