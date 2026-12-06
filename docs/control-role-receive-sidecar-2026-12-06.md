# S04：原 sidecar 身份与正文准入

日期：2026-12-06；基线 `61760d8` 加未提交工作区。承接 [原文件树对象表](control-role-file-tree-builder-2026-12-06.md)。本阶段补齐实际树接收器的不可变 sidecar 身份及效果前确认；可恢复偏移/前缀检查点、断点接续和生产 ClipboardStaging/HostServer 接线仍未完成。

后续 [原接收检查点阶段](control-role-receive-checkpoint-2026-12-06.md) 已补同一原 receiver 的刷盘前缀证据；本页检查点待办与测试批次按 sidecar 阶段的历史范围理解，可信接续仍待。

## 实际接收顺序

原接收器先保留调用观察，再原子创建正文临时文件并持久确认原 HANDLE 的文件身份。随后从原 typed journal 派生 sidecar：原 transfer/generation、长度和 SHA-256、receiver/file/barrier ID/nonce、正文文件的 Windows 身份、原父路径及完整正文准备帧的摘要。仅有同名 `.part` 或同一 offer 不能取得这份原身份。

树接收器为 sidecar 分配独立 native 文件及原父借用，使用原 nonce 名称和 `FILE_CREATE`，逐 Open/身份查询/Write/Flush 保存原意图和实际返回。sidecar 的原 Write/Flush 确认完成后，receiver 再保存其逻辑确认，native 正文 Write 才获得权限。完整正文摘要确认仍先于正文 Flush/Publish。

sidecar 放在原暂存根的内部位置，正文仍放在用户目录；元数据独立借用原暂存根 HANDLE，不把内部文件放进将要交付的文件夹。其绑定仍保存正文的原父路径和完整准备摘要，两个不同父 HANDLE 不以相同路径推断归属。要求 sidecar 的准备接口必须显式提供原元数据父目录。

native 日志独立限制 sidecar 只能在原空文件上写入完整且精确的元数据：长度和原字节摘要都必须匹配。首次写入后，即使 seek 到开头、写入相同字节，也不能覆盖；实际写入部分结果或确认丢失后同样不会再次执行初始化。sidecar 不可 Publish/改名，不替换磁盘上已有条目。其 Read 仍使用原 owner，并在保存实际返回及原字节摘要后才向 caller 提供内容。

sidecar 只允许原入口开放时执行一次成功 Flush，不能用第二次 Flush 改写已确认的原序号。正文 Flush 也独立要求 sidecar 的原持久证明；包装回调声称元数据成功，仍不能越过这个 native 条件。

一个回调声称“sidecar 已成功”不能授权正文。native 正文检查原 sidecar 的实际证明、原 receiver 关联及持久确认；缺少这些信息时，原 Write 被记为 `NotSubmitted`，最终可以退役。第二个 native 元数据对象即使写入同样正确的内容，也不能替换第一份原 sidecar 权限。

## 原生关闭与逻辑退出

sidecar 和正文各有独立的原 native 清理义务。receiver 的调用/哈希退出证明不等待其保护的两份 native HANDLE 关闭，原 lifetime barrier 仍覆盖实际发布/读取寿命；只有原退出确认和 barrier 都满足后，两个 native owner 才各自 Delete/Close。文件树的聚合证明仍检查两份原资源 ID/nonce 及原借用归还。

接收器的完整清理观察同时检查正文及实际分配的 sidecar；正文先关闭不能掩盖 sidecar 未关闭。sidecar 准备失败、未执行 factory 或原结果确认丢失时，保留原未用计划/实际结果，确认恢复后只协调这些原观察，不重放 Open、Write、Flush 或发布，也不为从未创建的元数据伪造关闭。

## 持久格式

- `CRB2`：原 `CRB1` 字段加必需 sidecar 标志；不要求 sidecar 的旧直接接收计划继续使用 `CRB1`。
- `CRM1`：实际 sidecar 元数据，包含带长度的完整 receive binding、正文原文件身份/父路径和正文准备帧 SHA-256。正文临时名称由原文件 nonce 确定。
- `CFO5`：原 Staging 文件准备及完整 `CRM1`，与正文 `CFO4` 分开；`CFE5` 封装带长度的原 native `CFE3` 证明和完整 sidecar 准备帧摘要。原借用读取器独立识别这两类文件及终态。
- `CSF1`：原 sidecar 的资源/nonce、准备帧摘要、原文件身份及被确认的原 Flush 序号；它由实际 typed owner 生成。
- `CRP2`/`CRS1`/`CRA1`：必需 sidecar 的 receiver 准备及原 sidecar 逻辑确认。逻辑确认不伪造 Windows 返回值。正文摘要随后仍使用 `CRI1`/`CRR1`，序号接在原 sidecar 确认之后。
- `CRT2`：原 receiver 退出，并关联 sidecar 是否被观察/确认及原证据摘要。未成功创建 sidecar 的失败初始化也能有限收尾。

元数据和准备帧继续受 32768 字节 journal payload 上限约束；不能编码或确认的计划不会开始对应 native 创建。原始普通 `FileReceiver::create()` 的 legacy sidecar/断点行为保持。

## 验证

证据目录为 `test-temp/review-61760d8-20261206/`。仅使用自有隔离日志、文件/目录、合成平台 callback 和本地 QUIC，没有实际剪贴板、设备、提权或系统恢复操作。

- `receive-sidecar-first-build.log`：Release 主机、文件树与接收器构建成功；`receive-sidecar-first-tests.log` / `receive-sidecar-first-full-output.log` **2/2（71.83 秒）**通过。这是加入专门故障矩阵前的证据。
- 将同一原 receiver 夹具移入共享测试头，保留此前所有断言，并增加实际 sidecar API 计数。`receive-sidecar-boundary-build.log` 构建成功；`receive-sidecar-boundary-tests.log` / `receive-sidecar-boundary-full-output.log` 的 receiver/sidecar **2/2（84.87 秒，sidecar 单项 84.78 秒）**通过，没有失败或跳过。
- 最后补回调虚报成功的 native 正文权限用例，`receive-sidecar-final-build.log` 的 Release 主机及十三项相关测试可执行文件重建成功；`receive-sidecar-final-tests.log` / `receive-sidecar-final-full-output.log` **13/13（283.28 秒，两个独立测试并行）**通过。普通 file_transfer 的三条符号链接子检查因本机不能创建链接而跳过，其余项没有失败或跳过。该批次早于下面最后的 Flush 和元数据位置修正。
- 复查限制 sidecar 只能确认一次原 Flush、正文 Flush 也必须具备元数据证明，并将 sidecar 移出用户目录，补充真实目录内容检查。`receive-sidecar-verified-build.log` 的 Release 主机及十三项相关可执行文件重建成功；`receive-sidecar-verified-tests.log` / `receive-sidecar-verified-full-output.log` 的 receiver/sidecar/文件树 **3/3（109.71 秒）**通过，无失败或跳过。这是最终代码的定向证据，sidecar 单项 94.34 秒，文件树单项 27.82 秒。当前明确 allowlist 为 **113 项**，没有执行整个集合；重叠批次不累加。

专门用例实际复制并逐字节比较元数据，验证 body 启动前身份确认、正文发布与元数据未发布、原寿命仍在时保留两份文件、独立原关闭、替换身份/另一代 binding 拒绝、不同元数据及重复写入/Flush 否决、原 Read 的实际摘要/返回确认、第二份正确元数据不能接管，以及 Written/Published 下准备、Open Result、Write Intent/Result、Flush Result、逻辑确认 Intent/Result 的十四个确认丢失组合。每个组合都检查实际 native 次数、没有正文写入/发布、最终原清理完成及不重放初始化。最后补回调虚报成功时 native 正文 Write/Flush 都不能执行，以及交付的原 Documents/Reports 目录只包含正文文件、没有 sidecar。

最终静态核对：`receive-sidecar-static-checks.log` 记录 **60 个新文本文件、16 份变更文档、150 个本地链接**检查通过，五个保留构建产物的 SHA-256 均未改变，`git diff --check` 通过，零错误。

## 剩余范围

`CRM1` 目前记录不可变身份与 offer，尚未提供可恢复的已接收偏移、原前缀 SHA-256 检查点、新传输/新连接的可信接续或跨进程恢复。下一项补原正文 Flush/前缀摘要与 checkpoint 的关联，再接原 reader/source/hash/access token；随后提供每个暂存列表的独立退出/退役，完成实际 ClipboardStaging/HostServer 持久树。现有观察入口继续拒绝 legacy resume 和 overwrite，这不代表最终产品取消这些功能。

S04 的其余资源持久效果/身份、机器 producer/受限 broker、可信恢复/授权裁决、签名回执/服务端确认与压缩、绑定/UI，随后 H02 精确重建和所有源事务最终归档，均继续待完成。总体功能范围保持，C03 最后处理；H01 仍缺真实发布证书及签名构建，不使用测试签名替代。修改尚未提交或推送，没有新打包、安装或部署。
