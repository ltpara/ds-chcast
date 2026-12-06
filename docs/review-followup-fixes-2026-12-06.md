# 61760d8 审核后续：恢复证据与会话清理

最新原进程日志写入线程阶段（2026-12-07）：机器日志的打开、写入、重放和关闭已移至固定原进程线程，核对真实 SID/进程及线程创建身份与无线程模拟令牌；磁盘操作不持有快照锁，确认丢失在保留原锁下重放，同步重入有限拒绝，关闭等待真实线程退出。Release 主机及受影响测试重建成功；清理联动 **22/22（691.22 秒）**通过，无失败/跳过，首批 3/3 单独保留不累加。当前 allowlist **120 项**。真实跨 SID 与 producer/broker、可信检查点接续、逐列表/完整暂存树及其余资源、跨进程恢复/裁决、签名回执/服务端确认、绑定/UI 和 H02 仍待；默认生产持久路径未启用，S04/H02 整体未完成，修改未提交。详见 [原进程日志线程阶段](control-role-store-writer-2026-12-07.md)。

此前原文件源读取器阶段（2026-12-07）：原 transfer/generation、读取器、native 文件、访问作用域和寿命屏障已关联；操作者传入令牌和查看端默认 process 两条 HostServer 路径保留同一文件句柄完成预检查、哈希、resume 与发送。原结果确认丢失不返回字节/摘要、不重放读取，CSQ1 独立证明原调用、worker join、读取器哈希/引用和本地访问快照退出，native Close 另行确认。已修复逻辑否决序号、终态查询竞态、替代读取器误退役和超限文件无法清理。Release 最终重建成功；七项联动 **7/7（150.57 秒）**早于最后超限大小修改，最后读取器/持久主机 **2/2（62.07 秒）**通过，各批次不累加，普通 file_transfer 三条符号链接子检查跳过，最后两项无失败/跳过。当时 allowlist **119 项**。真实跨 SID 的受保护账本写入仍需可信 producer/broker 与实机验证；可信续传、逐列表退出/退役、完整持久树与其余资源、跨进程恢复/裁决、签名回执/服务端确认、绑定/UI 和 H02 仍待。默认生产持久路径未启用，S04/H02 整体未完成，代码/文档未提交。详见 [原源读取器与主机接线阶段](control-role-source-reader-2026-12-07.md)。

此前原线程文件访问作用域阶段：作用域和独立恢复资源已关联原 native borrow、原线程与调用 barrier；实际 run 入口获取先前上下文，SetTarget 前再次核对目标身份，恢复 Intent 在任何身份修改/回调前确认。写盘确认丢失仍由原线程恢复，后台只协调原结果；scope 证明完成前不能归还借用或 Close token。已修复创建时快照过时、重入/替代线程等待原回调的问题，并收紧不可变私有调用凭据和在途 token 查询时的非阻塞 readiness。最终 Release 主机及三项直接受影响测试重建成功，最后串行 **3/3（77.81 秒）**通过；此前九项联动 **9/9（256.89 秒）**早于最后凭据/readiness 修改，各批次不合并计数/耗时，均无失败/跳过。当前明确 allowlist **116 项**；线程身份修改测试均用合成 provider。reader/source/hash/access 共同关联及实际 HostServer 发送接线、可信续传、逐列表退出/退役、完整持久树及其余资源、producer/broker、跨进程恢复/裁决、签名回执/绑定/UI 与 H02 仍待，默认生产持久路径未启用，S04/H02 整体未完成，代码/文档未提交。详见 [原线程作用域阶段](control-role-file-access-scope-2026-12-06.md)。

此前原文件访问令牌阶段：原 token 获取/身份/Close/引用释放及 admission 独立 runner 已继续补原调用借用、借用前 TokenId/ModifiedId 等统计身份复核、独立原调用 barrier 成员及归还确认。身份变化/查询失败不创建可用借用；退役立即关闭准入，所有原调用退出和归还结果确认后才 Close，另一调用或源聚合证明不能代替它。原结果确认丢失只协调原观察，晚到查询不能开放借用。Release 主机与三项受影响测试重建成功，最后串行 **3/3（124.20 秒）**通过，无失败/跳过；此前九项联动为 **8/9（160.65 秒）**，暂存寿命项触及 90 秒超时，首次结果保留，未合并批次计数。当前明确 allowlist **115 项**。原线程模拟身份/恢复及再次使用前复核、reader/source/hash/access 共同关联和生产发送路径仍待；可信续传、逐列表独立退出/退役、实际 ClipboardStaging/HostServer 持久树及后续 producer/broker、恢复/裁决、签名回执/绑定/UI 与 H02 范围保持，S04/H02 整体未完成，代码/文档未提交。详细验证及已修正的最大退出证据长度边界见 [令牌 owner 阶段](control-role-file-access-owner-2026-12-06.md)。

此前原接收检查点阶段：必需 sidecar 的实际 receiver 已增加原已刷盘前缀检查点，绑定原正文身份/完整准备、原 Flush 序号、接收偏移和复制原哈希所得的前缀 SHA-256。同一已确认偏移不重复 Flush 或记账，多次检查点后的完整摘要使用下一原序号。native/逻辑确认丢失时不返回检查点并关闭后续接收，由原观察协调，不重放 Flush；原正文 Read/Seek 的未授权游标变化被 native 拒绝。Release 主机及十四项相关可执行文件重建成功，补充原 Flush 明确失败与 CRT3 Retire/Verify 故障后测试再次构建成功；十三项联动 **13/13（310.44 秒）**通过，另安全 allowlist 中的实际持久主机入口 `control_cleanup_host`（`--durable-admission`）补验 **1/1（59.51 秒）**通过；普通 `host_control` 入口未运行，各批次不累加耗时。普通 file_transfer 三条符号链接子检查因本机不能创建链接而跳过，其余无失败/跳过，当前明确 allowlist **114 项**。检查点可信重建/接续、原 reader/source/hash/access token、逐列表独立退出/退役和实际 ClipboardStaging/HostServer 持久树仍待；producer/broker、可信恢复/裁决、签名回执/绑定/UI 与 H02 范围保持，S04/H02 整体未完成，代码/文档未提交。证据见 [原检查点阶段](control-role-receive-checkpoint-2026-12-06.md)。

此前不可变 sidecar 阶段：实际树接收器已关联原正文身份、完整准备摘要与独立元数据对象；原元数据 Write/Flush 及 receiver 持久确认后才允许正文 Write/Flush。元数据位于原私有暂存根，交付目录只含用户正文。原结果确认丢失后协调原观察，不重放初始化；正文和元数据分别等待原寿命屏障及独立关闭。Release 主机及十三项相关可执行文件重建成功；最终受影响三项 **3/3（109.71 秒）**通过，无失败或跳过。此前十三项联动 **13/13（283.28 秒）**早于最后 Flush/位置修正，其中普通 file_transfer 三条符号链接子检查因本机不能创建链接而跳过，批次不累加。当前明确 allowlist **113 项**。可恢复偏移/前缀检查点、可信续传、原 reader/source/hash/access token、逐列表独立退出/退役与实际 ClipboardStaging/HostServer 持久树仍待；producer/broker、可信恢复/裁决、签名回执/绑定/UI 和 H02 范围保持，S04/H02 整体未完成，代码/文档未提交。证据见 [sidecar 阶段](control-role-receive-sidecar-2026-12-06.md)。

此前原文件树对象表阶段：本代原目录表、大小写复用、Unicode/空目录、拒绝磁盘同名接管和实际 receiver 已实现；原 Create 确认丢失不重放，在途 Create 的查询/退役不阻塞，返回后不建晚到后代。Release 主机及十二项联动 **12/12（222.71 秒）**通过；普通 file_transfer 三条符号链接子检查因本机不能创建链接而跳过，其余项无失败/跳过。当前明确 allowlist **112 项**。断点/sidecar、原 reader/source/hash/access token、逐列表独立退出/退役与实际 ClipboardStaging/HostServer 持久树仍待；生产 broker、可信恢复/裁决、签名回执/绑定/UI 及 H02 范围保持，S04/H02 整体未完成，代码/文档未提交。证据见 [原对象表阶段](control-role-file-tree-builder-2026-12-06.md)，下方为各此前阶段记录。

此前原接收器阶段：原 transfer/generation/长度/摘要/最终名称关联、效果前摘要确认、CRP1/CRT1、CFO4/CFE4、CTT3 及 receiver/native 寿命分离已有实现；修复 native 发布/写入权限否决后无法退役的问题。定向 **1/1（70.86 秒）**及十一项联动 **11/11（224.60 秒）**通过，普通 file_transfer 三条符号链接子检查跳过；allowlist 当时为 111 项。该批次早于对象表实现，不累加为当前证据；首次两处失败保留在 [接收器阶段](control-role-observed-receiver-2026-12-06.md)。

此前命名目录阶段：原父 HANDLE 下的指定名称原子创建、Unicode 名称、拒绝冲突接管及 `CDA4`/`CDE4` 证明已接入目录/admission；factory 不能替换原请求名称，空目录也等待本代 lifetime barrier。定向树项 **1/1（54.59 秒）**通过；最后完善原证明封装和摘要断言后，Release 主机及九项联动 **9/9（178.23 秒）**通过，无失败或跳过，当前 allowlist **110 项**。实际树构建器、receiver/reader、断点/sidecar/生成号/传输关联和 ClipboardStaging/HostServer 持久树仍待；生产 broker、恢复/回执/UI 及 H02 范围保持，S04/H02 整体未完成，修改未提交。证据见 [命名目录阶段](control-role-named-tree-2026-12-06.md)，下方为各此前阶段的证据。

此前暂存寿命阶段：Staging 原文件在发布后继续归属原 owner，只有原调用退出的独立 barrier 持久确认后才 Delete/Close，并探查最终名称；正常 Temporary 发布仍保留。原成员登记、`CDA3`/`CFO3`、`CDE3`/`CFE3` 和 `CTT2` 均已接入 typed journal/admission，直接 cleanup 和另一代次的 ref 不能绕过。Release 主机及九项联动 **9/9（277.86 秒）**通过，最后追加 Windows 实际复制用例补验 **1/1（72.44 秒）**通过；当前 allowlist **110 项**。命名子目录、receiver/reader、断点/sidecar/生成号/传输关联及 ClipboardStaging/HostServer 完整持久树仍待，默认生产路径未启用，S04/H02 整体未完成，代码/文档未提交。证据见 [暂存寿命阶段](control-role-staging-lifetime-2026-12-06.md)，下方树及更早记录为当时范围。

此前树修复见 [树与借用阶段](control-role-tree-lineage-2026-12-06.md)：父子对象借用原 HANDLE 并分别持久确认归还，父目录等待实际 child 和原计划；修复 Published lease 退役确认丢失后重复 Retire、忙碌状态误报子关闭及父句柄/身份归属检查缺口。Release 主机构建通过，受影响八项联动 **8/8（206.72 秒）**通过；最后追加父根重复句柄身份用例后，树项 **1/1（33.17 秒）**补验通过，产品代码未再改，当前 allowlist **109 项**。完整暂存发布寿命/读取屏障、HostServer 持久树与后续恢复、回执/UI、H02 仍待，修改未提交；下方文件及更早记录为对应阶段历史。

最新文件修复见 [文件阶段](control-role-file-object-cleanup-2026-12-06.md)：修复真实发布错误 87，保留原 NTSTATUS 和失败文本；失败后独立核实原文件名称，避免误删已经改名的文件。原 Temporary/Source、逐 API 日志和混合目录/文件 scope 已实现。Release 主机重建成功；联动 **11/12（267.97 秒）**，文件夹具读取共享规则修正后补验 **1/1（23.87 秒）**通过，产品实现未再改；当前 allowlist **108 项**。完整父子对象/传输/发布屏障及 HostServer 持久树仍待，代码/文档未提交，下方目录阶段为历史证据。

此前目录修复与接线见 [目录阶段](control-role-directory-cleanup-2026-12-06.md)：legacy Create 成功后 Open/身份失败保留原 pending 对象；原目录根已有逐操作持久结果、原 owner 协调和独立 runner，Probe 关闭失败不再提前提交父锚点关闭。目录/admission 定向 **2/2（46.54 秒）**通过，当前 allowlist 107 项。完整暂存树、逐文件证据及 HostServer 持久树接线仍待，生产路径未启用，源码与文档未提交。

此前壁纸阶段推进：原基线/API、各共享租约逐原 context 的持久获取/释放已接入可配置 HostServer/coordinator，查看者/listener 离开后仍保留原 owner。准备/结果失败、末位恢复、工厂身份和旧备份边界分别验证；旧备份存在或无法检查时不创建新基线。默认 producer/broker 未配置、生产持久路径继续未启用，失败迭代与验证见 [持久阶段记录](control-role-durable-journal-2026-12-06.md)。

日期：2026-12-06。审核基线为 `61760d8`，分支 `codex/complete-workspace-2026-11-20`；本页描述后续工作区修改。用户采纳的顺序保持：先修复已复现缺陷，继续 S04 的持久清理、签名回执和绑定/UI，再推进 H02 的精确身份重建及最终归档。

两处已复现缺陷已修复；同时继续完成剪贴板暂存目录与后台发布的进程内协同清理。S04 整体、H02 整体和正式发行均未完成，当前没有开放绑定激活接口。

后续已新增持久日志和输入实际边界，修复共享创建器 ACL 顺序、补齐验签 serial；随后接入可配置可信准入、13 类 scope、原 owner 后台收尾与统一 native runtime/session。本轮增加原所有者输入保存失败恢复、释放预留和文本残留，随后加入电源逐实际对象/API、原返回值与准备/结果确认丢失后的原 owner 协调。BlockInput 又增加原线程/桌面身份、逐次 API、退役门槛及原线程释放/join 的持久证明。当前范围、失败记录和生产启用边界见 [持久阶段](control-role-durable-journal-2026-12-06.md)；默认 producer/broker 尚未配置，完整恢复与签名回执继续待完成，下方剪贴板阶段验证按当时范围理解。

## 普通重装不能裁决旧驱动恢复

旧代码在文件和登记安装成功后清除上一轮恢复 JSON 和备份，即使本轮 `VirtualDisplay=false`、根本没有调用驱动。隔离探针复现：首次驱动返回不确定失败，随后普通重装使恢复记录和备份都变为零。

现在安装前分别保存既有恢复记录和既有孤立备份的存在状态。文件重装可以更新管理程序；未运行驱动 finalization 时，保留旧映射和旧备份，返回 `ErrInstallRecoveryRequired`，日志明确说明文件已经更新、驱动恢复仍待处理，不记录 `install completed`。本轮新建备份自身清理失败，不会被误判为已有驱动恢复需求。

实际驱动 finalization 成功之后，才沿原有归属验证清理旧恢复数据。新增回归连续进行两次普通重装，逐字节核对旧恢复 JSON 和原 host 备份未变、驱动调用次数未增加；之后成功的驱动重试可以退役旧记录。此处不是 H02 的精确驱动补偿，也不证明此前设备实例或显示布局已经重建。

## 输入阻塞保留原线程，并阻止新桌面准入

旧代码只检查 `input_pending`，漏掉 `block_input_pending`。真实 QUIC 加合成平台 backend 的探针，在 `max_viewers=1` 和 `2` 两种模式均复现：旧会话解除阻塞持续失败时，新的桌面会话仍能进入。

新增每会话 `BlockInputOwner`，所有 block/unblock 都在同一个独立线程执行。失败的解除每秒在原线程重试，viewer worker 离开后由共享清理账本继续保留它；listener stop 不抹去义务。成功之前拒绝新桌面会话，控制类文件会话仍可使用。恢复成功以实际 backend 结果为依据；线程退出或新会话进入不能代替证明。

账本动态读取 owner 的状态。解除阻塞成功、但同一旧连接仍有剪贴板调用待返回时，不再误拒新桌面，也不删除剪贴板义务。在线会话的后台解除成功会更新统计并通知查看端，后续再次请求阻塞会真正调用 backend，不沿用旧 active 标记。

回归覆盖两种 listener 模式、短暂/持续失败、文件会话、新准入拒绝及恢复、同一原线程、在线状态发布、再次阻塞，以及停止 listener 后的恢复。平台调用是合成 backend，没有实际阻塞物理键鼠。

## 剪贴板暂存目录与实际后台调用协同清理

旧 `reset_clipboard_incoming()` 取消发布之后立刻 `remove_all()`，忽略删除错误并丢弃路径。现在每个列表使用随机独立目录和 `ClipboardStaging` 所有者：

- 持有真实目录及祖先句柄，阻止路径在清理期间被改名替换；逐项打开时拒绝 reparse point，不遍历它的外部目标。
- 记录本列表的接收器观察和取消 generation；发布 callback、接收器调用及文件/哈希句柄没有实际退出时，不开始删除。
- 删除失败保留路径、错误和尝试次数。独立线程在 viewer 和 listener 停止后仍能重试；只有原目录实际消失，才发布 `Removed`。删除后出现的其他身份替代目录不获得删除权限。
- 主机按原 connection/subject/revision 记录 `clipboard_staging_pending`。新连接和其他资源的成功不能覆盖旧目录义务；终态统计也保留本连接已完成的目录结果。
- 已发布列表在剪贴板撤权、远端新文本/列表替换或会话结束后退役。观察到 64 个未完成目录时拒绝再创建，避免持续失败下无限积累列表。

查询状态不执行磁盘删除，也不等待后台 callback。该实现覆盖 legacy staged-file hooks；默认虚拟文件链路仍沿用已有取消观察。这些结果不证明已进入系统的剪贴板写入效果被撤回，也不覆盖进程崩溃或机器重启后的可信恢复。

## 验证与边界

- 安装器相关定向回归通过：`test-temp/review-61760d8-20261206/final-installer-tests.log`，6.761 秒。`go vet ./internal/setup` 通过：同目录 `final-installer-vet.log`。
- 两处缺陷及在线解除追加回归通过：`final-native-tests.log`，`host_control`、`host_ticket_lease` 2/2，61.61 秒。
- 最终主机 Release 和相关测试构建通过：`final-cleanup-build.log`。追加已发布列表撤权/文本替换及终态统计后，`host_control`、`clipboard_staging`、`clipboard_async`、`block_input`、`host_ticket_lease`、`file_transfer` **6/6 通过，120.02 秒**：`final-cleanup-native-tests.log`。
- 上述批次的 `clipboard_staging` reparse 子用例因符号链接权限不可用跳过，随后改用隔离目录联接并单独复验，**1/1 通过，3.30 秒，全部子用例执行**：`staging-junction-build.log`、`staging-junction-tests.log`。确实验证了拒绝 reparse、保留外部目标及去除联接后的恢复。原 `file_transfer` 中三个需要符号链接的子检查仍跳过，不能将它们报告为已验收。
- 暂存路径修正后的中间五项为 5/5、115.91 秒：`staging-verified-native-tests.log`。该结果早于已发布列表/终态统计追加，不作为最新版的最终证据。新增暂存测试进入明确的隔离 allowlist，数量由 97 改为 98；没有运行全部 98 项。
- 迭代中测试目标缺少协议链接依赖，以及 Windows 扩展路径前缀被当作父目录的错误已修正；失败日志保留为 `staging-build.log`、`staging-native-tests.log`。没有隐藏首轮主机/暂存测试失败。

测试只使用隔离文件、合成平台 callback、真实本机 QUIC 和既有采集链路。没有真实安装、SCM、驱动、重启、BlockInput 或 OLE/物理剪贴板写入。旧安装包不包含本轮修改，未重新打包、签名或部署；原发布身份保持。

最终 `git diff --check` 通过。本轮代码和文档仍为未提交工作区修改，没有新增 GitHub 提交；原有未跟踪探针/测试产物保留。

## 下一交付顺序

1. S04：在效果发生之前持久保存会话/资源意图，绑定受信任 host/runtime/session/subject/revision/serial；异常文件和重启后的未知状态保持隔离，恢复/最终退役使用明确证据。不能把退出后导出内存账本当作持久恢复。
2. 设备密钥签名的清理回执，服务端验签、持久化，以及重复、迟到、离线和部分未完成结果。完成记录和 server ack 必须先持久化，再压缩历史。
3. 绑定激活 API、求值来源、管理台及客户端偏好/UI、账号组绑定。开通前必须有上述可信能力和回执，策略已投递不能显示为清理已完成。
4. H02：唯一 monitor-interface/PnP/CCD adapter 对应关系、删除输出的精确重建、新 LUID 的唯一重绑定，以及所有源事务的最终处置/归档。

其他产品范围继续沿用 [完整功能台账](remaining-features-and-plan-2026-12-05.md)，没有因为本轮修复而移除。H01 正向验收需要的真实发布证书和签名构建目前未取得；不以测试证书代替。C03 历史异常退出按用户决定继续最后处理。
