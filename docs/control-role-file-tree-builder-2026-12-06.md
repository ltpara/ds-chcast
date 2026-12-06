# S04：原文件树对象表与实际接收

日期：2026-12-06；基线 `61760d8` 加未提交工作区。承接 [原接收器阶段](control-role-observed-receiver-2026-12-06.md)。本阶段实现原文件树构建组件，仍未切换实际 ClipboardStaging/HostServer 的生产路径。

后续 [原 sidecar 阶段](control-role-receive-sidecar-2026-12-06.md) 已补不可变元数据身份与正文准入；本页关于 sidecar 待办和验证批次按对象表阶段的历史范围理解。

## 本代原对象表

`ControlCleanupFileTree` 在原 admission 与已登记的 lifetime barrier 下创建原 nonce 根目录，并为各个嵌套路径登记原目录计划、原 native owner 和原父借用。调用 `ensure_directory()` 时，只有这张表中的原对象可以复用；路径大小写别名复用同一原对象，不能以磁盘上的同名条目补齐归属。

每个名称在 native factory 前交给原 typed journal；每个缺失的子目录仍采用原父 HANDLE 下的 `FILE_CREATE`。UTF-8 目录必须通过现有协议路径清理且保持原样，原路径中需要改写的组件、非法 UTF-8、路径逃逸和保留名均拒绝。Unicode、有效代理对及空目录有实际创建证据。原目录表最多 32768 项，并保留原协议目录深度限制。

原准备或 native Create 的确认失败时，表中保留该原节点；后续同一路径查找不能重放 Create 或打开磁盘路径来替换它。节点未就绪时也不能创建它的后代。已有外部文件或目录发生冲突时保持原样，不能借给本代作为父对象。持久清理只处理逐项登记的原对象，发现未知子条目时原根目录仍待处理；没有枚举删除未知条目的权限。

每棵原树有独立 generation nonce。实际 `receive()` 从表中查原父对象，再调用原接收计划和 `FileReceiver::create_observed()`；同一 transfer ID 在两棵不同代次的树中有独立的 receiver/file 关联，同代重复传输仍被拒绝。options 必须指向原根目录；取消及不支持的 overwrite/resume 请求在文件计划前拒绝。取消 callback 和接收 factory 在表锁外执行，callback 可以查询树的就绪状态。

`ready()` 使用非阻塞观察，原目录 Create 未返回时不会等它；准入退役关闭原父/子入口后，原调用的实际返回仍由原 owner 协调，但不能继续建晚到的后代。树本身没有额外的删除线程，原 native 操作与退役仍使用 admission 既有的保留 runner。

## 持久边界

本阶段没有新增或替换持久格式，继续使用命名目录的 `CDA4`/`CDE4`、原借用归还、receiver 的 `CRP1`/`CRT1`、文件的 `CFO4`/`CFE4` 及 scope 的 `CTT3`。对象表负责选择原对象，durable journal 仍保存逐资源准备、原 API 意图/返回和最终证明。

caller 必须提供本代实际调用/读取/发布的原 lifetime barrier。receiver 退出与 producer HANDLE 关闭继续分开证明，不能把受保护文件的关闭作为放行自身删除的条件。组件阶段没有提供每个 ClipboardStaging 列表的独立退役接线，也没有完成跨进程重建。

## 验证记录

日志位于 `test-temp/review-61760d8-20261206/`，仅操作自有隔离日志、文件/目录、合成平台 callback 和本地 QUIC，没有真实剪贴板、设备或系统恢复操作。

- `original-file-tree-first-build.log`：首次配置因新增明确 allowlist 项后计数仍为 111 而失败，没有编译或执行测试。显式计数更新为 112，保留原保护和失败日志。
- `original-file-tree-second-build.log`：Release 主机与新文件树测试构建成功。
- `original-file-tree-first-tests.log` / `original-file-tree-first-full-output.log`：新文件树项 **1/1（25.08 秒，单项 25.05 秒）**通过，没有失败或跳过。
- 随后完善非阻塞就绪观察、把取消检查/接收准备移到表锁外并补充在途 Create 测试。`original-file-tree-final-build.log` 的 Release 主机及十二项相关测试可执行文件重建成功；`original-file-tree-final-tests.log` / `original-file-tree-final-full-output.log` 的目录、文件、父子树、原对象表、暂存寿命、receiver、admission、clipboard_staging、display_subscriptions、host_control、host_ticket_lease、普通 file_transfer **12/12（222.71 秒，两个独立测试并行）**通过；新对象表单项 30.12 秒。完整输出没有失败，普通 file_transfer 的三条符号链接依赖子检查因本机不能创建链接而跳过，其余项没有跳过。此前单项为中间证据，重叠批次不累加。

用例覆盖大小写别名复用、Unicode/代理对目录和空文件夹、实际 receiver 写入/发布及 Windows CopyFileW、同代重复传输、不同树代次中的相同 transfer ID、保留同名文件和外部目录、未知子条目阻塞原根清理、非法路径/根替换/不支持的请求、Written/Published 下原 Create 结果确认丢失后的原节点保留和不重放，以及 receiver 已退出但原发布寿命仍在时保留两棵树。最终补充取消 callback 重入就绪查询和在途 Create：观察/退役入口不等待原调用，原调用返回后不能继续创建后代，原资源仍正常退役。

当前明确 CTest allowlist 为 **112 项**，没有执行整个集合。接收器阶段此前十一项联动 **11/11（224.60 秒）**通过，普通 file_transfer 的三条符号链接依赖子检查跳过；该批次早于本阶段实现，只作为接收器历史证据，详见 [接收器记录](control-role-observed-receiver-2026-12-06.md)。

`original-file-tree-static-checks.log`：57 个新增文本文件、15 份变更文档的 142 条本地链接检查通过，五个原探针/测试产物 SHA-256 未变，`git diff --check` 通过。五份权威台账已更新，命名目录及接收器批次明确作为此前阶段保留。

## 继续推进的范围

原目录表及实际 receiver 组件已有实现；下一步补断点/sidecar、读取/发送源/哈希/访问 token 的原资源关联，接每个原暂存列表的独立退出/退役，再完成实际 ClipboardStaging/HostServer 持久文件树。overwrite 和 legacy resume 当前仍拒绝，这属于未完成的组件阶段边界，不是最终产品取舍。

S04 的其余逐资源持久效果/身份、机器 producer/受限 broker、跨进程可信恢复/授权裁决、签名回执/服务端确认与压缩、绑定/UI，以及 H02 的精确重建和所有源事务最终归档继续待完成。总体功能范围保持，C03 最后处理；H01 缺真实发布证书及签名构建，不使用测试签名替代。全部工作区修改尚未提交或推送，没有新打包、签名、安装或部署。
