# S04：原生资源清理记账第一阶段

最新原生文件裁决阶段（2026-12-07）：CFH1 从同一密封完整来源派生原文件、全部父目录身份和相关恢复发布名称；无检查点、原未知效果及申领 ACK 丢失保持可读，Source/Resume 原多链接事实保留。CFX1 新实际 owner 逐级钉住父链，只用自己的新相对句柄核对文件身份/名称；暂存文件经新 Delete/Close 和实际 namespace 探测处置，已发布 Temporary/普通 Source 保留，替换/多链接/身份不明对象拒绝删除。每个实际 API 的 Intent/返回值单独持久记录，丢失确认由同一 retained owner 协调；Delete Intent 确认后再次核对当前权限，撤权仍可独立 Close/NotSubmitted。AFE1 只证明新 owner 清理，全部原资源/上下文/End 与未知效果保留。Release 主机和相关测试最终构建通过；首次辅助函数名称遮蔽导致的编译失败独立保留，修正后四项 **4/4（86.66 秒）**、强化完整来源不变断言后的十一项联动 **11/11（334.25 秒）**通过，无失败/跳过，批次不合并，allowlist **132 项**。CFO6 原 reader/source/access 重建、目录父子顺序/barrier/逐列表和其他原生义务、原事务终态/退役/签名回执/服务端确认/归档、完整 ClipboardStaging、producer/broker、绑定/UI 与 H02 仍待，S04/H02 整体未完成，默认生产持久入口关闭，累计修改未提交、未推送。详见 [原生文件裁决阶段](control-role-native-file-adjudication-2026-12-07.md)。此前一次释放组合断言失败仍未定位，历史证据保持。

此前完整事务裁决申领阶段（2026-12-07）：CAG1 由实际新进程/全 producer 退出、当前 v2 签票/持有证明、角色及本地认证建立，保留实际持有证明消息和客户端签名；CJA1/新增 AdjudicationClaim 单帧核对完整来源链点及所有恢复参加者，原子锁定原事务全部 session。旧资源准备/Intent/Result/未知效果/接收 fence/End 原样保留，原 owner 不能新增资源、补造结果、退役或 End。此前裁决者再次崩溃及申领 ACK 丢失后，另一实际新进程须确认全参加者退出并取得独立新授权，才能接替整事务 fence。Release 主机和相关测试构建通过；初次 CMake allowlist count 未同步的配置失败独立保留，随后两项 **2/2（27.48 秒）**通过；补原持有证明/容量/语义重放后两项 **2/2（30.38 秒）**、十项联动 **10/10（284.60 秒）**通过，无失败/跳过，各批次不合并，allowlist **131 项**。逐原生对象实际重核/清理、原树终态/退役/归档、完整 ClipboardStaging、机器 producer/broker、其余资源、回执/绑定/UI 与 H02 仍待；S04/H02 整体未完成，默认生产持久入口关闭，累计修改未提交、未推送。详见 [恢复裁决申领阶段](control-role-adjudication-claim-2026-12-07.md)。此前一次清理后释放组合断言失败仍未复现/定位，历史证据保持。

此前完整恢复来源阶段（2026-12-07）：原 writer 一次重放完整日志链，保留全部 session/resource、完整 CCJ1 帧和 Begin/claim 上下文；完整帧预算超限后仍验证尾部，不返回截断结果。CSL1 关联原事务及全部恢复参加者、十三种资源、未知效果和 fence；CSX1 分别关联所有 producer 的实际退出。无原检查点、旧 CRQ2、claim ACK 丢失均可保留完整来源；读取不授予原生权限或证明清理完成。Release 构建通过；首次构建夹具类型错误、首次 lineage 断言遗漏 11 个 CSI1 application scope Intent 均保留独立失败日志，后者仅修正测试并逐 scope 核对，产品完整保留 pending 的行为未改。最终新增两项 **2/2（17.75 秒）**、七项联动 **7/7（131.43 秒）**通过，无失败/跳过，批次不合并，allowlist **130 项**。恢复专用当前授权/唯一持久裁决申领、逐原生对象实际重核/清理、原树终态/退役/归档、完整 ClipboardStaging、机器 producer/broker、其余资源、回执/绑定/UI 与 H02 仍待；S04/H02 整体未完成，默认生产持久入口关闭，累计修改未提交、未推送。详见 [完整恢复来源阶段](control-role-recovery-source-2026-12-07.md)。此前一次清理后释放组合断言失败仍未复现/定位，保留原证据。

此前第二次及后续接收恢复阶段（2026-12-07）：最近恢复参加者与原 producer 的实际退出、新签票/持有证明/当前角色/本地认证、最新检查点密封 cursor、CRQ4 唯一申领及原三资源/前代 64/65/66 的 fence 已接线。新只读句柄独立核对父目录/正文/CRM1/较新前缀，Intent 确认后再次复核权限；另一新授权的 writable owner 重核后才能截断和接续。CRQ3/CRQ4/CRQ5 多代历史迭代重建，本代授权退出摘要严格关联前驱输入，原未知效果及树义务保留。Release 构建成功；首轮九项 **8/9（349.19 秒）**保留清理后释放组合断言一次失败，诊断恢复项 **1/1 连续三次通过（总计 111.29 秒）**，首次差异尚未复现/定位；最后关联/多代恢复 **2/2（135.57 秒）**、接续/发布/主机入口 **3/3（165.81 秒）**通过，各批次不合并，allowlist **128 项**。原树最终裁决/退役/归档、发布不确定状态、旧 CRQ2/无新检查点及 claim ACK 丢失路径、完整 ClipboardStaging、机器 producer/broker、其余资源、回执/绑定/UI 和 H02 继续待办；默认生产持久入口关闭，S04/H02 整体未完成，累计修改未提交、未推送。详见 [后续接收恢复阶段](control-role-receive-restart-2026-12-07.md)。

此前新接收检查点重建阶段（2026-12-07）：修复 CRQ2 缺完整新授权/offer 绑定的持久化缺口，新申领采用 CRQ3 保存六项输入，历史 CRQ2 保留并明确拒绝猜测绑定；完整回放的 claim metadata 只归属逻辑资源。新密封只读历史关联原检查点/sidecar/父借用/barrier、实际前驱确认/终态、CFO8、原 Read/Write/哈希/Truncate/Query/Flush、CRK2、完整摘要及发布，分别保留确认前缀、尾部观察、未知效果和发布状态。Release 主机及相关测试构建成功；实际两代进程和语义篡改场景通过，最终八项定向回归 **8/8（259.78 秒）**通过，无失败/跳过，批次不合并，allowlist **127 项**。第二次恢复的独立当前授权/唯一申领/实际文件前缀重核、未知效果与旧 CRQ2/无新检查点裁决、原树最终退役/归档、完整 ClipboardStaging 与机器 producer/broker 恢复准入、其余资源、回执/绑定/UI 和 H02 仍待；默认生产持久入口关闭，S04/H02 整体未完成，累计修改未提交、未推送。详见 [新接收检查点持久重建](control-role-receive-resume-history-2026-12-07.md)。

此前恢复发布与主机接线阶段（2026-12-07）：实际 Rename 的 CRN1 与独立 CRF3 已确认后才返回成功路径；密封 FileReceiver 接续、CRE3 独立清理、Intent 确认后的取消/权限复核、Retire 首帧确认丢失重试和父目录末尾分隔符修复已有实现。可配置 HostServer hook 核对实际持久准入与独立恢复会话，逐上传 chunk 确认新检查点；身份/权限/工厂拒绝不回落 legacy。Release 主机和受影响测试构建成功；实际主机入口 **1/1（13.97 秒）**、七项联动 **7/7（264.96 秒）**通过，普通 file_transfer 三条符号链接子检查跳过。最后补剩余磁盘空间与 64 MiB 下限后，发布/主机 **2/2（61.98 秒）**通过，无失败/跳过，各批次不合并，allowlist **126 项**。新检查点重建/再次恢复、原树裁决与完整 ClipboardStaging 树、机器恢复准入及 producer/broker、申领确认丢失/未知效果、其余资源、回执/绑定/UI 与 H02 仍待；默认生产持久入口关闭，S04/H02 整体未完成，修改未提交。详见 [恢复接收器发布与主机入口](control-role-receive-publication-2026-12-07.md)。

此前可写接续阶段（2026-12-07）：已完成前驱核对清理后的新 v2 签票/角色/本地认证、单帧唯一后继申领，以及同一新可写句柄的实际身份/CRM1/前缀重核、后缀截断、连续 Write/哈希接续、新检查点的实际 Query/Flush 关联、完整摘要和新 owner 独立持久清理。恢复源 CFO7 与普通 source CFO6 分开，新接续采用 CFO8/CFE8；只读证据不能授予写权限，原文件/树义务继续 outstanding。Release 主机及相关测试重建成功；首批相关回归 **13/14（530.84 秒）**，保留多硬链接拒绝后新 owner 关闭失败；修复后最终接续/文件 **2/2（122.10 秒）**通过，无失败/跳过。批次不合并，allowlist **124 项**。可信 FileReceiver/ClipboardStaging/HostServer 接线、新检查点重建/再次恢复、发布及原树最终裁决、申领确认丢失/未知原效果处理、其余资源、producer/broker、回执/绑定/UI 与 H02 仍待；默认生产持久入口关闭，修改未提交。详见 [独立授权与可写接续](control-role-receive-resume-2026-12-07.md)。

此前原 producer 退出、新所有者申领及实际前缀核对阶段（2026-12-07）：实际进程查询证明原 producer 退出/PID 复用/不存在；HostSecurity 验证新的 v2 签票、持有证明、角色与本地认证，单帧日志原子建立新恢复资源并锁定原 receiver/body/sidecar。新只读句柄核对原父目录/文件身份、实际 CRM1 字节与原前缀 SHA-256，新哈希、文件及父锚点独立持久收尾；并发/确认丢失不能产生第二所有者。Release 主机及受影响测试重建成功，首批相关回归 **12/13（425.11 秒）**，保留准入测试一次异步观察竞态失败；修正等待完整条件后最后准入 **1/1（34.86 秒）**通过。批次不合并，当前 allowlist **123 项**。这一步仅完成可信申领和只读核对组件；后缀截断/接收器与哈希接续、申领确认丢失及未知原效果的后续裁决、逐列表/完整树及其余资源、producer/broker、跨进程恢复、签名回执/服务端确认、绑定/UI 和 H02 仍待。默认生产持久路径未启用，S04/H02 整体未完成，修改未提交。详见 [新所有者申领与实际前缀核对](control-role-receive-recovery-2026-12-07.md)。

此前日志历史与原检查点证据重建阶段（2026-12-07）：原进程固定线程校验完整磁盘链，返回不可变单资源历史并检查原 writer/链位置；重建原 receiver/body/sidecar、实际初始化 Write/Flush、前缀链、独立父目录/借用与 barrier 成员记录，保留早期 CCP1、未知效果及独立 NotSubmitted，不采用旧数字句柄。Release 构建通过，核心历史清理联动 **23/23（713.30 秒）**、最后检查点重建补验 **1/1（13.93 秒）**通过，无失败/跳过，批次不累加。当前 allowlist **122 项**。新 owner 的独立授权/持久 claim、实际 sidecar/前缀重核、可信接续、逐列表/完整树及其余资源、producer/broker、跨进程恢复/裁决、签名回执/服务端确认、绑定/UI 和 H02 仍待；默认生产持久路径未启用，S04/H02 整体未完成，修改未提交。详见 [原日志历史与检查点证据重建](control-role-receive-history-2026-12-07.md)。

后续 [文件阶段](control-role-file-object-cleanup-2026-12-06.md) 已补原 Temporary/Source、逐 API 日志、发布后处置核实及独立 runner；含文件的 `CFT1` 同时要求目录、文件和原 aggregate 证明。原父子句柄/lineage、断点/传输/发布屏障及完整 HostServer 持久树仍待，下方保留进程内阶段范围。

后续原目录根的持久身份、逐操作原结果和 admission 独立 runner 已实现，整体 scope 还须核对原文件/发布退出证明。legacy 创建后 Open/身份失败也保留原未知义务，详见 [目录阶段](control-role-directory-cleanup-2026-12-06.md)。完整暂存树及 HostServer 持久接线、跨进程恢复仍待；下方保留原进程内阶段范围。

后续壁纸原基线/API 和共享租约逐原 context 的持久记录已接入可配置主机准入；原身份/路径、原返回值、独立清理额度和保存失败协调均保留，末位成员释放后才恢复基线。旧备份和错误工厂边界见 [持久阶段记录](control-role-durable-journal-2026-12-06.md)。默认 producer/broker 未配置、生产持久路径未启用，下方仍保留原进程内阶段范围。

2026-12-06 后续已增加机器存储日志、输入实际边界、可配置可信准入和原 owner 后台收尾；本轮增加原所有者输入保存失败恢复、释放容量和文本残留，随后加入电源逐实际对象/API 与准备/结果确认丢失后的原 owner 协调。BlockInput 又增加原线程创建/桌面身份、逐次 API 与原线程释放/join 的持久证明，当前范围见 [持久阶段](control-role-durable-journal-2026-12-06.md)。默认 producer/broker 尚未配置、生产持久路径未启用；跨进程恢复和签名回执仍待，不改变下方进程内记录的原阶段边界。

2026-12-06 审核后，输入阻塞已改用独立的原线程所有者，在 viewer/listener 离开后继续重试，未完成时拒绝新桌面；剪贴板暂存目录也增加独立清理义务。当前实现见 [审核后续记录](review-followup-fixes-2026-12-06.md)，下方保留第一阶段当时的行为和产物。

本页保留剪贴板/输入阻塞阶段的范围和产物。后续已接入输入线程 join、残留 HID/鼠标/触摸/笔状态、有限重试及新准入拒绝；当前产物与验证见 [输入清理阶段](control-role-input-cleanup-2026-12-05.md)。全部资源清理、持久恢复及签名回执仍待。

日期：2026-12-05；基线 `d47d584` 加当前未提交工作区，账号 schema 保持 v35。承接 [角色事件与完整原生链路](control-role-events-native-2026-12-05.md)。本阶段补充两类真实资源证据：取消后的剪贴板后台调用是否已返回，以及本地输入阻塞是否确实释放。签名应用/清理回执、绑定激活与客户端 UI 仍未开放。

## R05：释放失败不能报告为已经解除阻塞

原 `release_block_input` 和退出 guard 在调用平台释放之前使用 `exchange(false)`，即使平台返回失败也清除了内存标记，并通知查看端“已释放”。退出 guard 再调用释放时看到 false，便跳过重试。这既不能证明本地操作员已恢复输入，也不能用作清理成功回执。

现仅在平台返回成功后清除标记。撤权释放失败时，保留实际阻塞状态和失败计数，使用既有 `HostActionCode::Failed` 及失败原因回复查看端，并结束该会话；随后退出 guard 在同一拥有线程上重试。重试成功清除待清理项，仍保留之前的失败计数；持续失败保留待处理记录。没有跨线程猜测释放结果，也没有把线程退出或操作系统可能自动解除阻塞当成已经核实的成功。

原有成功释放、幂等请求、权限撤销和正常退出语义均有回归。新增失败夹具完全使用合成平台 backend，不调用真实 BlockInput、重启或锁屏。

## 剪贴板取消与后台完成

`ClipboardWorker::CancelAndObserve()` 返回按取消 generation 绑定的观察对象。Cancel 清除队列/结果并失效旧 generation；正在执行的 backend 调用可能仍被 Windows 延迟渲染或应用回调阻塞。`complete()` 只有在该旧调用已经返回，或执行器状态已经销毁时才为真。后来新 generation 的工作不能将旧取消重新变成待完成。

观察对象使用弱引用；原执行器在调用期间持有状态，不会因 endpoint 析构误报完成。调用结束后保留观察对象不会延长 callback 所持资源的生命周期。没有 join 不可中断的后台读写，也没有强制终止线程。

这项观察仅证明被取消的 backend 调用已返回。它不保证撤权前已经进入系统的写入效果被撤回，不证明 OLE 发布对象、虚拟文件读取和所有剪贴板文件资源全部恢复。

## 按连接保留的待清理项

`HostServer::resource_cleanup()` 返回当前未完成项，带不可复用的本进程 connection ID、票据 subject/角色修订，以及 `clipboard_pending`、`block_input_pending`。listener 和并发 viewer workers 共用账本。会话内取消/撤权和退出取消都记录旧调用；退出 worker 回收或新的 viewer 接入不会抹去旧记录。成功释放或 backend 返回后移除对应待清理项，正常写入清理记录时也回收已经完成的记录。

该列表是两类资源的局部证据。列表为空不能推导所有资源清理成功，调用策略接口成功、连接断开及事件 serial 都不能替代签名回执。记录目前在进程内；进程重启后不能据此证明旧进程的资源效果已经恢复。

## 回归范围

新增原生回归覆盖：

- 真实 host/viewer loopback 的撤权释放首次失败、查看端收到失败和仍阻塞状态、会话关闭及原线程退出重试成功。
- 持续失败时，真实并发 listener 在旧 worker 退出和 listener stop 后仍保存该连接的输入清理记录。
- 会话内剪贴板撤权和退出时，实际阻塞 callback 保持待清理；新查看端正常连接，旧 callback 返回后旧记录完成。
- endpoint 析构不等待阻塞 callback，取消观察仍可跟踪返回；新 generation 不影响旧结果；观察对象不保留已完成的 backend 资源。

最终弱引用/自动回收版本的 `host_control` / `clipboard_async` / `host_ticket_lease` **3/3 通过，51.02 秒**，没有失败或跳过。原生断言 `resource-cleanup-verified-native-assertions.log` 包含持续释放失败、会话内撤权及 backend 生命周期验证。第一轮同三项为 50.81 秒，扩大到全部运行时取消路径后为 51.42 秒；这些是同三项的复验，不累加不同项目。

随后对“重连是否把旧后台调用归给新连接”的疑问追加连续 750 毫秒的归属观察，同一 `host_control` 项 **15.62 秒通过**，记录仍只属于旧连接，日志 `resource-cleanup-ownership-observation-tests.log` / `resource-cleanup-ownership-observation-assertions.log`。单次观察的前一轮也通过，15.70 秒；最初探测脚本因期待失败而抛异常，真实 CTest 结果为 PASS，日志保留为 `resource-cleanup-ownership-before-proof.log`。没有把未复现的疑问写成产品缺陷，也没有为该疑问修改产品逻辑。

完整 HTTP 签票/角色编辑→编译后的 agent→原生 tray/QUIC 文件会话链路在最终产品源码上 **5.30 秒通过**；产物 `build/native-resource-cleanup-verified-20261205/role-event-448408980/`，日志 `resource-cleanup-verified-full-role-pipeline.log`。此前一轮为 5.57 秒，产物 `build/native-resource-cleanup-20261205/role-event-4056163158/`。该文件会话测试覆盖角色隔离和保留 journal 时恢复，不是输入/剪贴板清理或全部资源回执验收。测试拥有的停止/重启不是 C03 历史退出复现。

日志和完整原生断言均在 `build/code-review-2026-12-05/`；原失败日志和前阶段发行产物保留。

## 当前开发产物

最终 Flutter Windows Release **107.9 秒通过**，日志 `resource-cleanup-verified-client-build.log`。本阶段修改 C++ 产品与原生回归，没有更改 Dart 或 Go 产品源码；Go 全量/vet 和 PostgreSQL 验收仍引用前阶段结果，未将它们记成本阶段重新执行。完整 Go→原生角色链路按上文独立复验。

开发候选 `build/offline-candidate-controlrole-cleanup-20261205/chast-0.1.0-setup.exe`，**49,254,659 字节**，SHA-256 `56fa74a235fed469a6f0522651ebe54d3ecbf4734a1308612567b23a219dc9bb`。`--list`、18 个嵌入文件 allowlist/CRC/逐字节当前 Release 比对全部通过，包内 agent 与完整角色链路输入相同；范围和逐文件哈希在同目录 `candidate-evidence.json`。

单独构建的服务端 `build/code-review-2026-12-05/chast-server-controlrole-cleanup-v35.exe`，SHA-256 `435448db7eef28eb65a23f4aeeb058f2b7c7e0a84dee2d38ef8bab1747b6167c`，与事件阶段相同，因为本阶段未改变 Go 产品源码；客户端包仍不包含服务端。候选是显式 unsigned 开发模式，未实际安装、部署或正式签名，未包含 H01 manifest/可选驱动，原发布公钥/key id 保持。前阶段候选按当时产物理解。

## 后续回执必须补齐的证据

继续接入输入注入线程的实际停止/释放结果、QUIC 队列及回调的退出、媒体订阅和采集线程停止、文件哈希/上传/剪贴板文件读取结束、录制封口、helper/elevation 取消以及显示/壁纸恢复结果。共享资源只需撤销该连接的订阅，不能为了 Bob 撤权而结束 Alice 仍使用的资源。

之后建立完整的按 subject/修订/主机策略 serial 关联记录，由 agent 用设备密钥签署并由服务端校验、持久化、处理迟到及重复回执。主机离线、未知或仍有待清理项时，管理端不能显示“已应用且清理完成”。重启恢复需单独的持久证据，不能用本阶段进程内账本替代。S04 及总体修复目标继续处于推进中。
