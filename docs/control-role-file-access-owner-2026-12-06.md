# S04：原文件访问令牌 owner

后续 [2026-12-07 原源读取器与主机接线阶段](control-role-source-reader-2026-12-07.md) 已关联原文件/hash/read/access，并接入传入令牌与默认 process 两条主机发送路径。最后读取器/持久主机 **2/2（62.07 秒）**通过；本页下方实现范围和测试证据保留为当时阶段记录。真实跨 SID 的受保护账本写入、默认生产持久启用及 S04/H02 整体仍待，代码/文档未提交。

后续 [原线程作用域阶段](control-role-file-access-scope-2026-12-06.md) 已实现原线程进入/恢复、实际调用前目标复核、独立恢复 Intent 和 scope/barrier/token 联动；本页下方获取/借用描述及测试数量按原阶段理解。最新 Release 主机和直接受影响三项重建、串行 **3/3（77.81 秒）**通过，此前九项联动 **9/9（256.89 秒）**早于最后调用凭据/readiness 修改；allowlist 为 116 项。生产 reader/source/hash 接线及 S04/H02 整体仍待，代码/文档未提交。

日期：2026-12-06；基线 `61760d8` 加未提交工作区。承接 [原接收检查点](control-role-receive-checkpoint-2026-12-06.md)，继续原 reader/source/hash/access token 的持久关联。读取器接线前发现现有 `FileSendAccess` 只保存共享引用计数，原文件 owner 又拒绝未建模的线程模拟身份，因此先补令牌的原 owner 和实际清理证据；本阶段没有把无令牌路径作为完整发送功能。

## 原对象、身份与持久边界

原 `IObservedFileAccess` 在准备和实际获取前交给 admission 保留。传入令牌的原共享引用持续保存，原复制采用 `DUPLICATE_SAME_ACCESS` 且不继承；没有传入令牌时只以 `TOKEN_QUERY` 打开原进程令牌。该组件观察获取与持有，不执行线程模拟身份，也不提供将令牌移交给新 source 的接口。

每次 OpenProcessToken / DuplicateHandle、TokenStatistics、TokenUser、TokenSessionId 和 CloseHandle 都在原意图确认后执行，实际返回及原结果确认完成后才能继续。TokenUser 的询问缓冲大小、填充及 SID 转换分别记录执行位、返回值、错误和长度。帧只保存身份和观察，没有令牌内容或凭据。

身份包含原 TokenId、AuthenticationId、ModifiedId、过期字段、令牌类型/模拟等级、组/权限数量、用户 SID 和 OS 会话。AuthenticationId 是此原对象的观察字段，不用它比较受限/提升令牌的恢复上下文。默认原进程获取还核对原进程 SID/会话和 primary 类型；传入对象保留其实际身份，不声称它已获 source 的模拟身份授权。

原 HANDLE 关闭与原传入共享引用释放是两个独立义务。共享引用释放记录是原内存持有者的逻辑观察，不伪造 CloseHandle 返回值；调用者的其他引用可以继续存在。准备失败或实际查询失败时不能取得令牌权限，但已取得的原句柄仍可在原清理路径有限关闭。

## 原结果协调与聚合

每个实际 owner 保留原意图、结果、序号和确切句柄。写盘确认丢失后，普通准入关闭；协调器只重记这些原观察，不重开、不重复复制或查询。实际 Close 成功但结果未确认时不能再次 Close 旧句柄数值，避免该数值已被别的对象复用。已确认的失败 Close 可以生成新的原清理尝试，仍使用原持有的句柄。

准备记录未发布时没有实际获取；原引用仍由该 owner 释放。准备记录已经发布但确认丢失时，恢复只允许原清理记录，不重新开放普通 API。所有关闭/释放结果和终态证明完成后，源应用 scope 才能退役。

admission 配置路径已有独立 access runner；一个原查询在途时，其清理观察不等待 kernel callback 返回，也不能声称结束。不同 subject 的 owner 保持独立，另一位用户的成功退出不能完成该原 token。原源 scope 的聚合证明同时检查目录/文件及逐个 access ID/nonce/退役结果，内存任务列表为空不能取代原 native 证明。

## 原调用借用（作用域前阶段）

原 `borrow_call` 已增加独立借用 nonce、原 owner/令牌身份和原调用 barrier 的关联。每次借用前，在原意图确认后重新查询同一原句柄的 TokenStatistics，逐字段核对原 TokenId、ModifiedId 等统计观察；身份变化或查询失败关闭普通准入，既不替换原身份，也不创建可用借用。该检查属于借用取得边界，不声称它可以永久授权后续使用。

原 admission 只接受自己保留的 token backend 和同一 session/context 的 FileSource barrier。该 barrier 独立登记原 Access 成员，token journal 再核验原成员、原准备及开放状态。登记在重新查询前为每次可能的退出预留清理记录；当前每个原 owner 保留最多 64 个调用历史，超过时拒绝新借用，生产接线需要安排整个传输的调用范围及后续归档。

Borrow/ReturnBorrow 是原内存持有者的逻辑操作，记录不伪造 Windows 令牌 API 返回。普通成功归还可以保持原 owner 开放，再借用一个新的原调用；原调用没有已确认的 barrier 退出证据时不能归还。两个借用分别归还，一个调用的退出不能释放另一调用。调用者丢弃 lease 也不会自动移除该原义务。

退役立即关闭借用准入，原 token 等待所有实际借用的原退出证明和归还确认后才 Close。重新查询在途时，清理观察保持非阻塞；晚到查询结果不能再创建可用借用。借用/归还确认丢失后使用原缓存结果协调，不重新查询或重复已成功的逻辑归还。该组件仍没有令牌使用/线程模拟身份接口；原线程的进入、恢复及实际调用退出证明尚待接入。

## 持久格式

- `CAO1`：原 owner nonce、原进程 PID/创建时间/OS 会话/SID、是否传入原令牌及原共享引用的句柄数值。
- `CAI1` / `CAR1`：原 API/清理分类、序号和确切句柄，以及原执行位、实际返回/错误、缓冲长度和身份字段。
- `CAT1`：原准备摘要、最终序号、逐项身份是否被观察、实际初始化结果、原身份、原引用释放及最后原 intent/result 摘要。
- `CST1`：源 scope 的目录/文件与独立 access ID/nonce 关联，仍要求 scope 自身的原工作退出证明；不把某个 token 关闭当作整个发送完成。
- `CAB1`：原调用借用 nonce、原 token owner、原调用 barrier、确切原句柄及原身份；借用操作使用 `CAI2`/`CAR2` 关联该原记录，归还包含确切原 barrier 退出证据。
- `CAT2`：原 owner 终态增加各原调用/借用摘要、重新查询是否一致、逻辑归还是否完成及原退出证据摘要；没有借用记录的 owner 保持 `CAT1`。

## 获取/关闭阶段验证（借用前历史）

证据目录为 `test-temp/review-61760d8-20261206/`。`source-access-first-build.log` 和 `source-access-boundary-build.log` 构建通过；`source-access-final-build.log` 的 Release 主机和八项相关测试可执行文件重建通过。

- 首次 `source-access-first-tests.log` 为 **1/2（43.43 秒）**，令牌测试两处修复断言失败：故障夹具在缓存结果回调时反复开启同一 ReleaseResult 故障，修复写盘一直被拒绝。产品代码没有因此修改；夹具改为一次性触发，原失败完整输出保留。
- 修复夹具后的 `source-access-repaired-tests.log` 为 **1/1（8.37 秒）**。此后加入源 Read 与 token 独立清理的混合用例并重建最终目标。
- 最终 `source-access-final-tests.log` 和 `source-access-final-full-output.log` 为 **8/8（147.33 秒）**，无失败或跳过，覆盖 file_access、admission、journal、file、tree、file_tree、host_ticket_lease 和安全 allowlist 中的实际 `control_cleanup_host`（`--durable-admission`）。allowlist 为 **115 项**，没有运行完整集合；这些批次不合并耗时或覆盖数。

覆盖 Written/Published 两种故障位置 × 13 个准备/意图/结果边界、实际当前进程 token、原传入 token 的独立复制及引用释放、实际失败获取/查询/Close 重试、同一数值 HANDLE 被未命名事件复用时的原 Close 协调、Alice/Bob 独立 owner、持有的原 Session 查询和源 Read。token 已关闭而源 Read 仍在途时 CST1 保持未完成，原 Read 返回并退役后才结束该原源 scope。

测试只用自有隔离日志、当前进程的查询令牌、独立复制/关闭的句柄、未命名测试事件和合成故障 callback；没有线程模拟身份、真实剪贴板、物理输入、驱动、提权、系统恢复、打包、安装或部署。

## 借用阶段验证

证据目录仍为 `test-temp/review-61760d8-20261206/`。

- 首次 `source-access-borrow-first-build.log` 发现新增编码函数放在匿名命名空间内，与公开声明产生重载歧义；修正后 `source-access-borrow-build.log` 又发现测试将两个不同 callback 类型写在同一 auto 声明中。分别修正后 `source-access-borrow-repaired-build.log` 构建通过，两份失败证据保留。
- 首次 `source-access-borrow-first-tests.log` 为 **1/2（44.79 秒）**。admission 通过；令牌测试有一处 CAT2 断言失败，原因是 C++20 测试遍历临时 sessions 快照的子对象，引用已悬空。改为保留原快照，并核对两个原借用摘要；产品代码没有因此更改。`source-access-borrow-proof-tests.log` 专项 **1/1（14.96 秒）**通过。
- `source-access-borrow-final-build.log` 的 Release 主机及九项相关测试可执行文件重建成功。`source-access-borrow-final-tests.log` / `source-access-borrow-final-full-output.log` 为 **8/9（160.65 秒）**，staging_lifetime 达到原 90 秒超时，未输出断言失败；其他八项通过，包括安全的持久化实际主机入口。该轮早于最后退出证据长度修正，首次结果保留。
- 边界核对发现 barrier 支持 8192 字节原调用观察，但其最终证据还包含原上下文/成员封装；借用退出证据原 8192 字节限制会拒绝合法最大记录。限制调整为 16384 字节，仍在 journal 的 32768 字节 payload 上限内，并补原调用观察达到 8192 字节时的完整归还用例。
- `source-access-borrow-envelope-build.log` 的最终 Release 主机及 access/admission/staging_lifetime 测试重建通过。`source-access-borrow-envelope-tests.log` / `source-access-borrow-envelope-full-output.log` 最后串行 **3/3（124.20 秒）**通过，无失败或跳过，沿用原 CTest 超时设置；没有放宽超时或重写首次失败证据。各批次不合并计数/耗时，完整 115 项 allowlist 未运行。

覆盖同一 token 上的独立/顺序原借用、TokenId/ModifiedId 改变和查询失败拒绝、原调用未退出时禁止归还/Close、在途重新查询的非阻塞清理、晚到结果拒绝借用、实际 admission 独立 barrier 和聚合收尾；Written/Published × Revalidate/Borrow/ReturnBorrow 的 intent/result 共 12 个故障边界分别验证原结果协调。借用和归还成功记录按原序号去重，确认丢失不能产生第二次逻辑成功。最大退出记录完整保留屏障封装。测试没有实际线程模拟身份或物理系统效果。

最终静态检查为 **68 个新增文本文件、18 份改动文档、165 个本地链接**；五个原未跟踪产物哈希不变，`git diff --check` 通过，零错误。证据为 `source-access-borrow-static-checks.log`。

## 剩余范围

原令牌借用/调用 barrier、借用前身份复核及 [原线程作用域/恢复边界](control-role-file-access-scope-2026-12-06.md) 已有实现。下一步继续 reader/source/hash/access 的共同关联和生产发送路径，用同一原文件句柄完成哈希、发送和读取结果确认。原文件 owner 当前仍拒绝未建模的模拟身份，HostServer 仍走 legacy ScopedFileAccess，不能直接用此 token 组件绕过；实际线程身份修改还需专用环境验收。

检查点可信重建/接续、新连接/新传输/新代次的明确授权、逐暂存列表独立退出/退役、实际 ClipboardStaging/HostServer 完整持久树，其余 S04 资源、producer/受限 broker、可信跨进程恢复/授权裁决、签名回执/服务端确认与压缩、绑定/UI 仍待。随后继续 H02 精确重建与所有源事务最终归档。C03 保持最后；H01 仍缺真实发布证书及签名构建，不以测试签名替代。代码/文档未提交或推送。
