# S04：原接收器与持久暂存文件关联

日期：2026-12-06；基线 `61760d8` 加未提交工作区。承接 [命名目录阶段](control-role-named-tree-2026-12-06.md)。本阶段将实际 `FileReceiver` 的写入、哈希确认和发布接到原借用文件上；仍未接入默认生产路径或完成 S04/H02。

## 实际行为

接收计划固定原 receiver、native file 和 lifetime barrier 的独立资源 ID/nonce，以及 transfer ID、generation、长度、SHA-256 和最终单组件名称。原接收器调用观察在 native factory 之前保留；factory 必须返回该分配下的原文件，不能替换另一代对象。准备帧或 offer 被替换时，不执行 native Open。相同 transfer/generation 不能分配第二个接收器。

实际 `FileReceiver::create_observed()` 使用原 `IObservedFileObject` 写入。SHA-256 使用 OpenSSL 内存状态，完整长度和计算出的摘要先持久确认，再 Flush/Publish。native journal 独立检查写入范围、摘要确认及最终名称，接收器包装层不能越过这些条件。确认丢失时仅保留原观察，退役期间补存；不重放文件写入、哈希或发布。

原接收器调用退出和原 native 文件关闭分别证明。`CRT1` 只确认原普通入口关闭、调用退出及原哈希释放；staging producer HANDLE 在发布后仍由原 native owner 持有，直到原 lifetime barrier 也持久确认后才删除/关闭。单独完成 receiver 不能结束暂存文件义务。反过来，receiver 的退出证明不等待其保护的 native HANDLE 关闭，避免循环等待。

factory 已实际创建原文件、但没有返回文件对象时，仍保留原 typed creation/cleanup 义务。最终处置由原 native 日志的创建及关闭证明决定，不能将此情况写成 `NoFiles`。接收器析构立即关闭普通入口；可能等待正在执行的调用/哈希的清理由保留 runner 完成。

## 持久关联

- `CRB1` 固定原 receiver/file/barrier 与完整 offer；`CRP1` 保存接收准备并独立预留 16 条清理记录。
- `CRI1`/`CRR1` 保存原计算长度、摘要和是否匹配；不伪造 Windows API 返回值。原摘要观察只能补存相同值。
- `CRT1` 关联原 binding、原摘要观察及原接收器退出证据。
- `CFO4` 在原 `CFO3` 准备中加入完整 receive binding；`CFE4` 封装带长度的原 `CFE3` native 证明及完整准备帧摘要。原父借用读取器区分它与命名目录的 `CDA4`/`CDE4`。
- `CTT3` 在目录、文件、借用和 barrier 的原 ID/nonce 后，关联原 receiver ID/nonce 与 scope 证明。

## 验证及修复

证据目录为 `test-temp/review-61760d8-20261206/`，仅使用自有隔离日志/目录/文件、合成平台 callback 和本地 QUIC，没有实际剪贴板或设备操作。

首次接收器构建成功，`observed-receiver-first-tests.log` / `observed-receiver-first-full-output.log` 单项 **1/1（42.43 秒）**通过；此证据早于最后边界完善。随后扩大 native 独立权限测试，`observed-receiver-boundary-tests.log` / `observed-receiver-boundary-full-output.log` 单项失败（83.48 秒）：两处被拒绝的发布没有执行改名，但退役失败。原 native owner 已记录调用并递增序号，typed journal 却在权限拒绝时未缓存该意图，导致原 `NotSubmitted` 无法协调。

现将 API 身份/顺序验证与 receive 权限判断分开。合法原调用即使权限被否决，typed journal 仍缓存精确意图和序号，保留未执行状态；原 owner 的 `NotSubmitted` 随后持久协调。没有授权 native 调用，也没有伪造成功结果。新增首块超长和末尾越界的 native Write 用例，均要求零越界 Write 且正常退役。

`observed-receiver-veto-build.log` 构建成功；`observed-receiver-veto-tests.log` / `observed-receiver-veto-full-output.log` 单项 **1/1（70.86 秒，单项 70.83 秒）**通过，无失败或跳过。覆盖实际写入/发布/Windows CopyFileW、发布 HANDLE 寿命、在途 Write、摘要不匹配、offer/准备替换、重复原接收器、factory 丢失返回、native 发布和写入否决，以及 Written/Published 下原 Write、摘要 Intent/Result 和 receiver Retire/Verify 确认丢失。失败日志继续保留。

`observed-receiver-final-build.log` 的 Release 主机和十一项相关测试可执行文件重建成功；`observed-receiver-final-tests.log` / `observed-receiver-final-full-output.log` 的目录、文件、树、暂存寿命、receiver、admission、clipboard_staging、display_subscriptions、host_control、host_ticket_lease、普通 file_transfer **11/11（224.60 秒，两个独立测试并行）**通过。普通 `file_transfer` 有三条符号链接依赖子检查因本机不能创建链接而跳过（partial reparse、reparse-point、recursive reparse），不能据此宣称所有子检查已执行；其余完整输出无失败。该批次覆盖接收器阶段，早于随后的文件树对象表实现。该阶段明确 CTest allowlist 为 **111 项**，没有执行整个集合，重叠批次不累加。

## 剩余接线

此入口目前拒绝 overwrite 和 legacy resume/sidecar；现有普通 `create()` 保持既有行为。该限制是组件阶段边界，不代表功能已完成，不能据此提前切换生产路径。

后续本代原目录对象表已实现并通过最终十二项联动，见 [文件树构建阶段](control-role-file-tree-builder-2026-12-06.md)；本页上述十一项为接收器阶段历史。继续补断点/sidecar、reader/source/hash/access token 的原资源关联、逐暂存列表独立退出/退役及实际 ClipboardStaging/HostServer 完整持久树。随后仍需其余资源的持久效果/身份、机器 producer/受限 broker、跨进程可信恢复和授权裁决、签名回执及服务端确认/压缩、绑定与 UI，再推进 H02 精确重建和所有源事务最终归档。总体功能范围保持，C03 最后处理。H01 仍缺真实发布证书及签名构建，不使用测试签名替代；代码/文档尚未提交或推送，没有新打包、安装或部署。
