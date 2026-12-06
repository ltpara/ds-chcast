# S04：新所有者申领与实际接收前缀核对

后续已进入 [独立授权与可写接续阶段](control-role-receive-resume-2026-12-07.md)：恢复只读源采用 CFO7/CFE7，与普通 source CFO6 区分；以下验证和边界保留此前只读组件阶段的记录，新可写组件单独验证。

日期：2026-12-07；基线 `61760d8` 加累计未提交工作区。承接 [原检查点证据重建](control-role-receive-history-2026-12-07.md)。本阶段实现实际原 producer 退出观察、新所有者独立权限验证、唯一持久申领和实际只读核对组件。S04/H02 总体继续推进。

## 原 producer 与新权限

`ControlCleanupProducerExit` 私有构造、不可复制。它要求观察者实际进程 SID/创建时间/OS session 及无线程模拟令牌；只接受 native `STATUS_INVALID_CID` 所证明的 PID 不存在、实际创建时间不同所证明的 PID 复用，或原创建时间匹配且进程已 signaled、实际退出时间可查询的退出。访问拒绝、超时或查询失败不表示退出。原进程不能观察自己的退出；查询句柄由原观察者保留，旧数字 HANDLE 不采用，也不终止产品进程。

`HostSecurity::authorize_receive_recovery()` 真正执行票据验签、v2 角色、持有证明、未过期及本地无人值守认证。原 host/store/account 必须一致，新 PID/创建时间/SID/OS session 必须来自实际进程，新 runtime/session/generation 必须独立，原大小、摘要和最终名称不得改变。Clipboard 暂存树要求 FileTransfer 与 Clipboard 两位权限。RequireApproval、v1、权限缺项、复用票据、错误持有证明和伪造 owner/offer/revision/serial 均拒绝。

修复首次测试发现的指纹大小写误拒绝：日志保留小写 64 位十六进制，安全配置保留规范大写，使用现有 `fingerprint_matches()` 核对同一身份，无效指纹仍拒绝。凭据绑定实际安全实例；配置与 seal 在求值前一起捕获，配置替换会使旧凭据失效。每次操作再检查票据、角色和本地权限；另一账号的 serial 前进不使原账号未变的 revision 失效。

## 唯一持久申领

`ControlCleanupJournal::claim_receive_recovery()` 在固定原进程 writer 队列中再次检查权限和原 history 链点，一条 CCJ1 opcode 13 帧原子建立新 session/resource，并给原 receiver/body/sidecar 保存永久 `recovery_session` fence。CRQ1 保存 CRV1、原 CCP1、本次完整签名票据和实际 CPE1 退出观察；日志仍预留新资源及原事务的清理额度。旧版本不认识 opcode 13 会拒绝读取，不静默降级。

并发只能一个新所有者成功。Staged/Written/Flushed 失败不发布最终帧，可在原链不变时重试同一凭据；Published 确认丢失不给新 owner 对象，保留记录并要求协调。原锁下 reconcile 或重新打开均重建 fence，不能再用另一新票据认领，不能凭旧数字句柄接管。该确认丢失后的继续执行/裁决路径尚未实现，默认生产持久入口仍关闭。

申领后的私有 owner seal 与原单资源快照分别核对。新 owner 自己追加记录不会使原 checkpoint 被误判过时；原 context、准备、效果/返回、清理额度、disposition、父/借用/barrier 或结束状态变化仍关闭新操作。普通旧 owner 不能修改已被申领的三个资源。申领绝不把原数据/树义务标为已清理，也不绕过普通 coordinator 准入。

## 实际只读核对与独立清理

`ControlCleanupReceiveVerification` 保留原实例，新 claim 只能分配一个核对 owner。两个独立 source journal 使用新的 nonce/原进程身份和新句柄，以 CFO7/CFE7 关联原 claim。逐级 no-follow 固定父目录、核对原父身份，再相对 FILE_OPEN 只读打开原 leaf；新 FileId/卷/创建时间必须匹配原文件，拒绝 reparse、目录、替换或多硬链接。源句柄阻止并发写入/删除，始终不采用旧 HANDLE。

实际 sidecar 长度与 CRM1 完整字节必须吻合；正文长度必须覆盖原已确认 offset 且不超原 offer。逐次实际 Read 的原返回先写盘，再提交数据到独立 SHA-256 上下文；Init/Update/Final/Clear 各有 CRH1/CRJ1 意图和原结果。只哈希已确认前缀，实际 SHA-256 匹配后仍需 CRS1/CRT1 持久确认才对外提供 CRF1。未确认的后缀只记录实际长度，保留原字节，不截断。

读取/哈希意图或返回确认丢失时，不重复操作、不公开字节或可用前缀证明；原实例保留已返回/未提交的证据协调。清理使用独立预留，权限过期/撤销仍允许原新 owner 清理自己的资源。实际哈希清零、两个文件与全部新父锚点 Close 后，各自核对终态并保存 CRE1。清理失败时保留同一 owner，调用者释放也不丢失，成功后才释放保留。新核对 session 可 verified，原 session/data/tree 继续 outstanding。

本组件没有 truncate/rename/write/receiver resume 入口。CRF1 是已确认的只读核对证据，不能作为这些操作的权限；普通 observed receiver 仍拒绝 legacy allow_resume/overwrite。原未知效果、退役/最终摘要以及未确定原 producer 退出不进入这条有限候选路径，后续裁决需求继续保留。

## 验证与证据

证据目录：`test-temp/review-61760d8-20261207/recovery-grant/`。Release 主机及相关测试重建见 `regression-build.log`；首批相关回归 **12/13（425.11 秒）**，`regression-tests.log` / `regression-native-output.log` 保留一次准入等待条件失败，无跳过。包含 journal/store_writer/history/receive_history/receive_recovery/file/receive/sidecar/checkpoint/source/admission/host_security/host_ticket_lease；选中命令和各自隔离 TEMP/TMP 见 `reviewed-tests.json`。

首批准入测试等待目录 proof 后立即检查 coordinator retained count，而 Bob 的 proof 可先于后台 prune 公开，两个异步步骤之间存在观察竞态。只修改测试为在原六秒界限内同时等待目录 proof 与 retained count，保留原删除次数和 staging publication 断言，没有放宽产品清理条件。重建 `admission-observation-build.log` 成功；最后独立准入 **1/1（34.86 秒）**通过，完整输出 `admission-final-tests.log` / `admission-final-native-output.log` 无失败/跳过。首批与补验不合并计数/耗时，不能宣称一次 13/13 全通过。

新安全用例使用实际自有 producer 子进程，在实际 13 字节前缀 Flush/检查点确认后退出；新进程重开原受保护日志。覆盖实际 live/退出/复用/不存在、全部授权拒绝、并发唯一 claim、四个发布检查点、丢确认后的重新开 writer、实际 prefix/CRM1/长度/文件/父替换、硬链接、缺失 sidecar、保留未确认后缀，以及 Read/Hash/确认/Close 结果丢确认、caller 释放后原 owner 保留和实际 handle count 回归。过期发生于分配与首次 native 打开之间时，没有新增文件/父句柄。

`first-tests.log` / `first-native-output.log` 保留首次指纹大小写误拒绝；`tests-build.log` 保留初始 nonce 数组调用错误。修复后的授权单项 `canonical-tests.log` 为 **1/1（2.01 秒）**；初始 claim/核对 `verification-first-tests.log` 为 **1/1（7.62 秒）**；首轮较完整故障覆盖 `fault-tests.log` 为 **1/1（32.76 秒）**，早于最后新增重新开 writer/两个 hash Intent 及过期用例。上述早期批次不累计，不代替首批相关回归与最后准入补验。`claim-build.log` / `verification-build.log` / `fault-build.log` 保留各阶段构建。

测试票据来自公开测试 Ed25519 种子，仅写自有 policy marker/控制策略，并非 H01/发行签名。没有实际 SetThreadToken、SCM/UAC、重启、驱动/显示、物理输入、剪贴板/OLE、壁纸/电源变更，没有打包、正式签名、安装、部署或 GitHub 发布。当前明确 allowlist 为 **123 项**，没有运行完整 allowlist 或 Go/Flutter 全量。最终静态核对及当前源文件/二进制/五个保留产物摘要见 `final-static-checks.log` / `tested-workspace.json`。

## 下一步

继续带独立当前权限、Intent/实际返回/独立清理的后缀截断、重新打开可写文件及 receiver/hash 接续；核对后关闭了只读句柄，后续写入不能依赖过时的读证明，必须再次确认实际稳定对象。随后补唯一申领确认丢失/原未知结果的裁决、逐暂存列表寿命与 ClipboardStaging/HostServer 完整持久树、其他资源、机器 producer/受限 broker、真实跨 SID 和容量，签名回执/服务端确认、绑定/UI，最后推进 H02 全部精确重建/归档。C03 仍最后处理；H01 缺真实发布证书/签名构建，不以测试签名代替。

代码与文档未提交、未推送；S04、可信续传、H02 和总体目标尚未完成。
