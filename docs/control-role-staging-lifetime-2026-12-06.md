# S04：暂存文件寿命与原调用退出屏障

日期：2026-12-06；基线 `61760d8` 加未提交工作区。承接 [树与借用阶段](control-role-tree-lineage-2026-12-06.md) 和 [原文件阶段](control-role-file-object-cleanup-2026-12-06.md)。本阶段实现原暂存文件发布后删除的寿命、日志内的退出屏障及 admission 协调。真实隔离文件和受控 ClipboardWorker 后台发布已验证；HostServer 完整持久暂存树、命名子目录及 receiver/reader 接线继续待完成。

## 暂存文件与正常发布文件

新增 `FileObjectMode::Staging`，仅用于 ClipboardStaging 原 scope，必须同时有原父目录借用和原 lifetime barrier。仍相对原 HANDLE 原子创建随机临时文件，原对象先保留再准备；逐 Write/Flush/Publish/Delete/Close/Probe 的原结果继续分别保存。

正常 Temporary 发布后保留最终文件。Staging 发布后关闭普通 IO，继续持有同一原文件句柄；原退出证明持久确认后才 Delete/Close，并核查最终名称处的原对象确实消失。不能仅检查已被改名移走的临时路径。Staging 不允许 `replace=true`，不能替换或据此删除别人的最终文件。

失败 Publish 仍保存原失败返回和错误。原句柄名称查询若独立证明已经到达最终位置，后续暂存删除/探查使用该最终叶名；失败不能被改成成功。原 API 已执行但没有返回时，即使 lifetime barrier 已验证，也不能制造 NotSubmitted、名称核实或原 native 清理终态。

## 原 lifetime barrier

`ControlCleanupBarrierJournal` 是独立逻辑资源，没有虚构的 Windows API 返回值。准备绑定原 journal/context、scope、资源 ID/nonce 和本代 generation。原 context 已包含 host/runtime/session/subject/revision/serial、PID/创建时间/SID/Windows session；相同 generation 数字不能取代不同 nonce 的原寿命。

每个原目录/文件先以自己的 ID、nonce、种类登记，登记意图和结果全部确认后才允许其 backend 准备或 native 创建。未确认的原登记保留同一缓存，重试不替换成员；无实际 factory 的原计划分别退役。登记和终态确认丢失都必须先重读协调。

seal 关闭新成员入口。证明读取器必须持有原接收、读取和发布观察，在原普通入口关闭、原调用确实退出后返回非空证据。证明读取在 barrier 锁外进行；一旦观察到完整原结果，保存不可变缓存，后续只确认同一证据，不重新使用新代次状态。Retire 仅在 Open 时写入，已 Retiring 继续 Verify，已 Verified 逐字节比较终态。

原目录/文件的 typed journal 在准备中绑定该原 barrier，并独立阻止未验证时的 native 清理。直接调用 backend.cleanup 或 journal observer 也不能绕过。父目录仍等待各 child native 终态、逻辑借用确认及实际归还；原 aggregate 屏障也必须成立。

## 持久格式

- `CBP1`：原 barrier ID/nonce、generation、scope 准备，预留十六条清理记录。
- `CBI1`/`CBR1`：原成员 ID/nonce/种类的逻辑登记意图及确认。
- `CBT1`：原 barrier 和 generation、成员数量/逐成员编码 SHA-256、原实际退出证据。成员列表已由登记记录持久保存，终态摘要避免大目录树超过单帧容量。
- `CDA3`/`CFO3`：原目录/文件准备增加 barrier 引用和是否借用；借用时继续保存完整原父 HANDLE 绑定。无 barrier 的旧格式保持。
- `CDE3`/`CFE3`：原 native 终态加入原 barrier 引用及已验证证据的 SHA-256，继续保存原句柄、文件系统处置和借用关联。
- `CTT2`：原 scope 分别列目录、文件、borrow、barrier 的 ID/nonce，再关联原 aggregate 退出证据。另一代次、另一个 admission 或另一 scope 的成功不能覆盖旧义务。

## 验证证据

日志位于 `test-temp/review-61760d8-20261206/`，实际批次分别记录，重叠回归不累加。

- `staging-lifetime-first-build.log`：Release 主机、目录、文件、树和 admission 构建成功。
- `staging-lifetime-test-build.log` 构建成功；`staging-lifetime-first-tests.log` / `staging-lifetime-first-full-output.log`：暂存寿命项 **1/1（23.47 秒）**通过。
- `staging-lifetime-boundary-build.log` 构建成功；`staging-lifetime-boundary-tests.log` / `staging-lifetime-boundary-full-output.log`：扩展边界项 **1/1（70.30 秒）**通过，没有失败或跳过。
- 最后追加 typed observer 独立拒绝 Delete、另一 generation 有效 ref 替换原 factory ref 的检查后，`staging-lifetime-final-build.log` 的 Release 主机和九个相关测试可执行文件重建成功；`staging-lifetime-final-tests.log` / `staging-lifetime-final-full-output.log`：display_subscriptions、host_control、clipboard_staging、目录、文件、树、暂存寿命、admission、host_ticket_lease **9/9（277.86 秒）**通过，完整输出没有失败或跳过。
- `staging-copy-share-probe.log`：自有隔离文件使用同样原访问/共享权限时，Windows CopyFileW 在 producer 句柄仍打开时成功。再把实际标准复制与字节检查加入原暂存组件用例；`staging-lifetime-copy-final-build.log` 重建成功，`staging-lifetime-copy-final-tests.log` / `staging-lifetime-copy-final-full-output.log`：补验 **1/1（72.44 秒，单项 72.40 秒）**通过，无失败或跳过。产品实现未再修改，已通过的另外八项不重复运行。

覆盖原 barrier 准备、成员登记意图/结果、Retire/Verify 的 Written/Published 故障；发布、删除、关闭、最终路径探查共十六个意图/结果故障组合核对原调用次数。成功原返回只补存，不重放。原未提交 Publish 不在 cleanup 时自动重试。

受控 ClipboardWorker 的真实后台回调通过独立共享读句柄打开并读取暂存字节，随后保持阻塞。取消并销毁原 worker、退役 admission 后，原 token 尚未完成时文件与父目录保留；读句柄实际关闭、回调退出及 barrier 写盘确认后才删除。标准复制另使用自有隔离源/目标，没有 OLE 或系统剪贴板写入，也没有据此声称系统剪贴板、任意第三方读者或完整客户端已验收。

实际 DuplicateHandle 保持原文件占用，Delete/Close 被接受但路径仍未解决；只有该额外句柄真的关闭后，原最终路径 Probe 才能完成。探查前由夹具创建另一身份的最终文件时，保留它，父目录因非空保持 pending，直到夹具独立删除其自己的替代文件。

隔离子进程真的相对原父 HANDLE 完成改名，随后丢失返回并退出。重读保留原进程、已验证原 drain、未知 native 发布及未归还 lineage；新 coordinator 拒绝接管，实际最终字节保留。退出只能释放测试进程的句柄，不能代替持久 native 证明。

## 后续范围

还须将命名子目录、接收器、断点/sidecar/生成号/传输 ID、源/哈希/访问 token 的逐原资源身份，以及实际 ClipboardStaging/HostServer 的完整持久树接入。本阶段的退出证明接口和受控实际调用，不能单独宣称上述产品链路已完成。生产证明要区分接收调用退出与仍由暂存 owner 持有的文件 HANDLE，避免把等待自身文件关闭做成循环依赖。

其余资源持久身份、机器 producer/受限 broker、跨进程效果恢复和授权异常裁决、签名回执/服务端确认与压缩、绑定/UI、H02 精确重建及最终归档继续待完成。默认生产持久路径仍未启用，C03 保持最后。

当前明确 CTest allowlist 为 **110 项**，没有执行全部集合；仅操作自有隔离文件/目录、合成平台 callback 和本地 QUIC，不触碰实际驱动、物理输入、壁纸、电源、UAC/SCM 或重启。原五个探针/测试产物保留。源码和文档未提交、未推送，没有新打包、签名、安装或部署。

本阶段静态检查 `staging-lifetime-static-checks.log`：47 个新增文本文件、12 份变更文档的 116 条本地链接、五个原产物 SHA-256 和 `git diff --check` 均通过；110 项明确 allowlist 枚举确认。该结果早于后续命名阶段。

后续 [命名子目录阶段](control-role-named-tree-2026-12-06.md) 已补原目录/admission 的指定名称创建与 `CDA4`/`CDE4`，实际 receiver/reader 和 HostServer 持久树继续待接线。
