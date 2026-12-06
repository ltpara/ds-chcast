# S04：完整原事务来源与 producer 集合

日期：2026-12-07；基线 `61760d8` 加累计未提交工作区。承接 [第二次及后续接收恢复](control-role-receive-restart-2026-12-07.md)。这一阶段补最终裁决所需的完整来源读取，覆盖原 session、全部资源和所有恢复参加者；没有把来源读取当成实际处置、终态回执或源事务归档。S04/H02 整体未完成，默认生产持久入口仍关闭。

## 完整来源

`ControlCleanupJournal::store_history()` 在原进程固定 writer 线程上只重放一次完整磁盘链，核对它与当前已确认 sequence/head 一致，并返回不可构造、不可复制的 `ControlCleanupJournalHistory`。包含每个 session 的完整资源状态，以及每条记录的原始 CCJ1 帧、所属 session、全局位置、前序摘要、帧摘要和申领 metadata。原始 Begin/claim 上下文同样在帧里，不以推导出的摘要替代未来归档需要的源字节。

字节预算计算完整帧，包括上下文和封装。超出预算拒绝整个结果，不返回截断的树；即使已经超限也继续核对后续链，不能借小预算绕过末尾损坏。预算不足不污染有效 writer，完整链损坏或与已确认链点不一致则保留证据并拒绝后续使用。Published ACK 丢失须先由原 writer 明确 reconcile，读取不会自动采用未确认状态。

读取与其他 mutation 走同一原 writer 队列，拒绝同步重入；磁盘读取期间仍可取得已确认的内存快照。一个新的 append 会使旧完整来源过时。另一 writer 即使读到逐字节相同的文件，也不能采用旧实例的私有 seal；公开记录/帧的副本不携带这个 seal。

## 整个事务和恢复参加者

`ControlCleanupRecoveryLineage` 只能从上述实际完整快照建立。以原事务为根，迭代收集 claim 的原 session → 新 owner 关系，同时核对 predecessor、账户、host/store 和每个 resource fence 所指的参加者。根不能替换成一个后来的参加者，不能漏掉仍持有 fence 的 owner。其他独立 session 留在完整来源中，但不混入这个事务的处置范围。

范围包含所有十三种资源类型及动态资源，不要求某个接收检查点或完整的新 offer 绑定。prepared、Intent、Result、NotSubmitted、退休/放弃证据、cleanup reservation、fence 和 End 原样保留；未确认的原效果不会变成 NotSubmitted，已放弃的未知效果不会变成 Verified。已有所有参加者 verified 与每个 producer 实际退出是两个独立事实。

紧凑 `CSL1` 来源证据绑定原 session、完整 source sequence/head、session/resource/record 数量、规范化完整状态摘要和范围内原始帧摘要。状态摘要包括完整 context、每个资源的类型/处置/序号/剩余容量/fence，以及各原 payload 的长度和 SHA-256；完整源字节仍保留在快照和磁盘。它不包含可重新采用的 HANDLE 或当前授权。

`ControlCleanupRecoveryProducerSet` 独立观察范围内每个 session 的实际 producer，保存各自不可构造的 CPE1 观察和 `CSX1` 关联。相同 process 的多个 session 也逐 context 关联；权限拒绝、查询失败、仍存活进程不冒充退出。这是全部 producer 已退出的恢复分支；仍活着的参加者需要原实例的独立清理协议，不能由历史 End 或清理标志代替实际退出。完整 producer 集合依旧只是证据，不能绕过后续 fresh role、机器恢复准入或原生身份重核。

## 验证与证据

证据目录：`test-temp/review-61760d8-20261207/recovery-lineage/`。新增 CTest `control_cleanup_store_history` 和 `control_cleanup_recovery_lineage`，明确 reviewed non-destructive allowlist 为 **130 项**。各批次分别保留输入和日志，不合并为一次全量验证。

首次 `build-01.log` 在旧 CRQ2 复制测试夹具中失败：unique_ptr journal 传给了 shared_ptr 读取接口，输入为 `build-inputs-01.json`，没有执行新测试。修正夹具所有权后，`build-02.log` 的 Release 主机及相关测试构建成功；`tests-02.log`/`native-output-02.log` 为 **1/2（17.79 秒）**：完整帧项通过，lineage 六个组合断言遗漏了原 `begin_application()` 留下的 11 个 CSI1 application scope Intent。

产品正确保留了这 11 个 pending，未改产品逻辑；夹具改为逐 kind、resource id、sequence 和原 CSI1 字节核对，另外要求 native unknown 使用动态资源 id。`build-03.log` 只重建该测试并成功；`tested-inputs-03.json` 冻结当前源码和七个二进制。新增两项 `tests-03.log`/`native-output-03.log` **2/2（17.75 秒）**通过；同一输入的七项日志/历史/后续恢复联动 `final-tests.log`/`final-native-output.log` **7/7（131.43 秒）**通过，无失败/跳过。各批次独立保留，不合并计数/耗时。

本阶段新的 `tested-workspace.json` 记录最终源码/文档、七二进制、各独立输入/日志及五个保留产物的 SHA-256，并校验非文档输入与 tested-inputs-03 一致；此前阶段 manifest 保持原样。130 项 allowlist 和 Go/Flutter 全量未重跑。

用例覆盖十三种资源、完整帧/上下文/链位置、明确 NotSubmitted、放弃的 pending、独立已完成 session、精确字节预算、超限后仍检查损坏、原 writer reentry/队列边界、ACK 丢失与明确 reconcile、另一 writer/公开副本不能采用旧 seal。

实际受控子进程覆盖原事务和 verifier/writable 参加者退出、无原检查点、未知原生 Intent、CRQ1 发布而 ACK 丢失但尚未分配 native owner、旧 CRQ2 缺完整新绑定、无关 live session，以及仍存活参加者独立 cleanup/End 不能伪造全体退出。旧 CRQ2 只在隔离受信任复制目录转换并重建有效外层链，不改写原事务。

测试只操作隔离日志/文件和受控进程，使用实际 process/token 查询及已有 synthetic provider。不运行真实 SetThreadToken、SCM/UAC、安装/部署/打包/正式签名、重启、驱动/显示、物理输入/BlockInput、真实剪贴板/OLE、壁纸或电源修改。五个先前保留产物继续保持。上一阶段一次清理后释放组合断言失败尚未复现/定位，原日志保留，本阶段不会将其改写为已修复。

## 接续工作

下一步在完整来源及实际参加者状态上建立恢复专用准入和唯一持久处置 claim，再逐原生对象重核/执行实际处置。未知发布需要独立核对最终名称和身份，不能重复 Rename；无检查点、旧 CRQ2 和 claim ACK 丢失不得丢弃原资源或补造结果。原树的父子次序、寿命/barrier、逐列表、token/source/hash 等实际义务必须分别收尾。

原事务的终态、退役和归档仍待；只有设备签名回执及服务端确认均持久化后才能压缩对应历史。完整 ClipboardStaging、机器 producer/受限 broker、其余资源/跨 SID/容量、签名回执/服务端确认、绑定/UI 与 H02 精确重建和全部源事务归档范围保持。C03 最后；H01 缺真实发布证书/签名构建，不用测试签名代替。累计修改未提交、未推送。
