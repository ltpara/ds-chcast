# S04：原线程文件访问作用域与恢复

后续 [2026-12-07 原源读取器与主机接线阶段](control-role-source-reader-2026-12-07.md) 已关联原文件/hash/read/access，并接入传入令牌与默认 process 两条主机发送路径。最后读取器/持久主机 **2/2（62.07 秒）**通过；本页下方实现范围和测试证据保留为当时阶段记录。真实跨 SID 的受保护账本写入、默认生产持久启用及 S04/H02 整体仍待，代码/文档未提交。

日期：2026-12-06；基线 `61760d8`，分支 `codex/complete-workspace-2026-11-20`，本页描述未提交的工作区。承接 [原令牌与调用借用](control-role-file-access-owner-2026-12-06.md)。原线程作用域、恢复授权、原结果协调和 admission 联动已有实现；生产 reader/source/hash 接线仍待，S04/H02 整体未完成。

## 原调用与身份

`IObservedFileAccessScope` 绑定原进程 PID/创建时间/OS 会话/SID，以及原线程 ID/创建时间，必须在创建它的原线程上执行一次。重复、重入或在另一线程调用 `run()` 会立即拒绝；清理查询不等待持有中的原回调。原借用的 readiness 在同一 token owner 有其他查询在途时也立即拒绝，不等待该查询返回。

创建时只记录作用域准备。原线程的先前令牌在实际 `run()` 入口才通过 OpenThreadToken 获取，再分别观察 TokenStatistics、TokenUser、TokenSessionId；避免创建后线程上下文变化，却恢复到创建时的旧令牌。目标令牌在 SetTarget 前再通过原句柄查询 TokenStatistics，完整核对 TokenId、ModifiedId 等统计身份，变化或查询失败均不能进入回调。

默认 process 模式要求原线程没有先前令牌、目标为 primary token；SetTarget 记录为 no-change，不伪造 Windows 修改。传入令牌模式要求目标为 impersonation token，并保留独立观察到的原先前上下文。

`FileAccessScopeUse` 的有效状态只由原 native 作用域创建，准备及活动检查保存在不可变私有状态中；公开默认构造不具有调用权限。副本只在原回调、原线程、原借用仍开放时有效，回调退出或父 owner 撤权后失效。该状态在任何令牌操作之前准备，分配失败不安装目标身份，也不产生虚构的回调结果。

## 效果前的独立恢复授权

一个原作用域关联两个独立 resource ID/nonce：普通调用及独立恢复。恢复准备与恢复 Intent 必须在 SetTarget 或原回调之前确认。恢复准备包含原作用域准备摘要、原先前 HANDLE/无令牌标志和完整原身份。

恢复是一条固定的预授权链：在原线程 SetThreadToken 到原先前句柄或无令牌状态，然后 OpenThreadToken 核实当前上下文；存在令牌时查询 TokenStatistics，再关闭独立验证句柄。SetTarget 或回调结果确认丢失时，不再申请新的写盘意图，仍由这个原线程完成已授权恢复。后台 runner 只协调原缓存结果并关闭独立句柄，不在替代线程上执行恢复。

`restored` 与 `restoration_verified` 分别表示恢复被接受/原上下文可证明，以及完整原统计身份再次核验；`callback_succeeded` 与 `run_succeeded` 也分别记录回调结果和作用域最终返回。确认丢失、核验失败或父借用撤权时，不能因为回调返回 true 就报告作用域成功。

既未成功恢复、也不能证明原上下文仍在时，原执行路径调用 `std::terminate`，不继续在未知身份下执行。恢复成功而完整复核失败时返回失败，并保留核验观察；清理仍可依据已知恢复结果有限收尾。

原先前 HANDLE 与独立验证 HANDLE 各自关闭，禁止与目标或彼此的活句柄混同。Close 已成功但结果确认丢失时保存原成功观察，协调不再关闭旧数值，避免该数值已经被其他对象复用。

## 准入、退出与聚合

admission 只接受自己实际保留的 native borrow；复制公开身份、句柄和 barrier 字段的接口对象不能替代它。原作用域分别登记到原 FileSource barrier、原 token journal 和原 native borrow。作用域与恢复都有独立 runner/退役证明，原 scope 证明完成前不能归还借用或关闭 token。

`thread_exited` 记录原线程上的这次作用域执行已退出，不声称整个 OS 线程已终止。原调用/worker 的退出仍由外层独立 lifetime barrier 证明；提前宣布外层退出不能替代尚在途的原作用域。另一个 subject 的成功清理也不能完成它。

持有的原回调结束后，即使其调用者或连接已经离开，仍由原线程恢复，再由保留的协调器收尾。源聚合证明同时要求原资源、原 scope/恢复和原调用退出；内存列表为空不能表示完成。

## 持久格式

| 格式 | 原观察与关联 |
| --- | --- |
| `CXS1` | scope/恢复 resource ID 与 nonce、原 borrow、模式和原进程/线程身份 |
| `CXI1` / `CXR1` | 原 API、序号、线程、句柄、执行位及返回/错误；查询嵌入 `CAR1`，no-change 不声明原生执行 |
| `CXP1` | 独立恢复准备，包含完整原先前身份 |
| `CXC1` | 独立恢复准备/意图/结果摘要及恢复观察 |
| `CXT1` | 原 scope 终态、回调/恢复/退出状态、目标核验及 SetTarget/Call 的原意图/结果摘要、完整恢复核验与实际 run 结果 |
| `CAT3` | token owner 终态增加原 scope 证明关联；没有 scope 的旧路径仍使用 `CAT1`/`CAT2` |
| `CST2` | 原源聚合增加 scope 与恢复的独立 ID/nonce；没有 scope 的路径保持 `CST1` |

实现见 [native scope](../src/win/file_access_scope.cc)、[scope journal](../src/host/control_cleanup_file_access_scope.cc)、[准入协调器](../src/host/control_cleanup_admission.cc) 和 [共享查询实现](../src/win/file_access_query.h)。token owner 也使用同一查询实现，保留缓冲分配失败前已经完成的大小询问，并保证 SID 转换内存在字符串分配失败后释放；本轮没有实际内存耗尽注入。

## 验证与证据

证据目录为 `test-temp/review-61760d8-20261206/`。

- 最初 scope 测试构建在 `source-access-scope-test-build.log` 中发现对 `shared_ptr<atomic<bool>>` 错误赋值；改为 `store(true)` 后 `source-access-scope-repaired-build.log` 通过，失败日志保留。
- `source-access-scope-observation-build.log` 的 Release 主机与 scope/access/admission 测试构建通过；初次三项 `source-access-scope-initial-tests.log` 为 **3/3（73.87 秒）**。
- 准入、身份变化及默认模式拒绝的补充用例在 `source-access-scope-integration-tests.log` 为 **1/1（24.44 秒）**；独立 Close 复用与合成恢复失败子进程在 `source-access-scope-terminal-boundary-tests.log` 为 **1/1（26.16 秒）**。完整输出分别保存在同前缀的 `full-output.log` 中。
- 调整实际调用入口的原上下文获取和非阻塞重复调用后，`source-access-scope-nonblocking-build.log` 的 Release 主机及九项相关可执行文件重建通过；`source-access-scope-final-tests.log` / `source-access-scope-final-full-output.log` 为 **9/9（256.89 秒）**。覆盖 journal、file、tree、file_tree、file_access、file_access_scope、admission、host_ticket_lease 及安全 allowlist 内的 `control_cleanup_host`（`--durable-admission`）。没有失败或跳过；普通 `host_control` 入口没有运行。
- 随后调用凭据改为不可变私有状态、准备前置，并补原 token 查询在途时现有 borrow readiness 的非阻塞检查；`source-access-scope-capability-final-build.log` 的最终 Release 主机及三项直接受影响测试重建通过。最后 `source-access-scope-capability-final-tests.log` / `source-access-scope-capability-final-full-output.log` 串行 **3/3（77.81 秒）**通过，覆盖 access/scope/admission，无失败或跳过。此前九项早于这些最后修改，批次不合并计数/耗时。

专项覆盖 Written/Published × 22 个准备/意图/结果边界，共 44 个确认故障场景；原先前/验证 Close 的数值复用另有两种确认位置 × 两类句柄共四例。还覆盖默认 process、合成有/无先前令牌、创建后上下文变化、跨线程/重入/过期调用、回调抛出、持有回调的父撤权、假 borrow 拒绝、独立 subject 及 `CST2` 的确切原关联。

所有 SetTarget/Restore 修改用合成 provider，真实操作仅为本进程/线程查询、独立 DuplicateHandle/Close、未命名自有事件、自有隔离日志和测试文件。恢复失败退出在自有隔离子进程中通过终止处理器验证，没有真实 impersonation、剪贴板/OLE、物理输入、BlockInput、壁纸/电源修改、驱动、UAC/SCM、重启、打包、签名、安装或部署。当前明确 allowlist 为 **116 项**，未执行完整集合；各批次不累加计数或耗时。

最终静态检查为 **75 个新增文本文件、19 份改动文档、177 个本地链接**；五个原未跟踪产物哈希不变，`git diff --check` 通过，零错误。证据为 `source-access-scope-static-checks.log`。最后三项测试以后没有再改产品代码。

## 下一交付

将原 reader/source/hash 与此原访问 scope、传输 ID/代次/offer、独立调用退出共同关联，用同一原文件句柄完成哈希和发送；随后接入实际 HostServer 发送路径。当前 HostServer 仍使用 legacy `ScopedFileAccess` 并按路径重新打开源，原 FileObject 仍拒绝未建模的 impersonation；不能仅接无令牌路径就宣称发送接线完成。

继续检查点可信重建/接续、逐暂存列表独立退出/退役、实际 ClipboardStaging/HostServer 完整持久树，其余 S04 资源、机器 producer/受限 broker、可信跨进程恢复与异常裁决、签名回执/服务端确认与压缩、绑定/UI，再推进 H02 精确重建及所有源事务最终归档。默认生产持久路径未启用；C03 保持最后。H01 仍缺真实发布证书和签名构建，不以测试签名替代。代码/文档尚未提交或推送。
