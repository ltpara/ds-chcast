# S04：持久意图、准入与原所有者清理

最新 Windows 机器 producer 阶段（2026-12-07）：机器日志的打开、写入、重放和关闭已移至固定原进程线程，服务安装/启动会 provision 独立的 `%ProgramData%\\chast\\control-cleanup` 根，SYSTEM session worker 通过实际 host identity factory 打开该根；托盘不直接写机器账本。Release `chast-host`/`chast-service`/HostServer 构建成功，三个持久主机回归 **3/3**通过。受限 broker、真实跨 SID/SCM/SYSTEM 验收、可信检查点接续、逐列表/完整暂存树及其余资源、跨进程恢复/裁决、签名回执/服务端确认、绑定/UI 和 H02 仍待；S04/H02 整体未完成。下方更早段落中的 producer 未接入表述属于对应阶段快照，不代表当前状态。详见 [Windows 机器 producer 接线阶段](control-role-machine-producer-2026-12-07.md) 和 [原进程日志线程阶段](control-role-store-writer-2026-12-07.md)。

此前原文件源读取器阶段（2026-12-07）：原 transfer/generation、读取器、native 文件、访问作用域和寿命屏障已关联；操作者传入令牌和查看端默认 process 两条 HostServer 路径保留同一文件句柄完成预检查、哈希、resume 与发送。原结果确认丢失不返回字节/摘要、不重放读取，CSQ1 独立证明原调用、worker join、读取器哈希/引用和本地访问快照退出，native Close 另行确认。已修复逻辑否决序号、终态查询竞态、替代读取器误退役和超限文件无法清理。Release 最终重建成功；七项联动 **7/7（150.57 秒）**早于最后超限大小修改，最后读取器/持久主机 **2/2（62.07 秒）**通过，各批次不累加，普通 file_transfer 三条符号链接子检查跳过，最后两项无失败/跳过。当时 allowlist **119 项**。真实跨 SID 的受保护账本写入仍需可信 producer/broker 与实机验证；可信续传、逐列表退出/退役、完整持久树与其余资源、跨进程恢复/裁决、签名回执/服务端确认、绑定/UI 和 H02 仍待。默认生产持久路径未启用，S04/H02 整体未完成，代码/文档未提交。详见 [原源读取器与主机接线阶段](control-role-source-reader-2026-12-07.md)。

此前原线程文件访问作用域阶段：作用域和独立恢复资源已关联原 native borrow、原线程与调用 barrier；实际 run 入口获取先前上下文，SetTarget 前再次核对目标身份，恢复 Intent 在任何身份修改/回调前确认。写盘确认丢失仍由原线程恢复，后台只协调原结果；scope 证明完成前不能归还借用或 Close token。已修复创建时快照过时、重入/替代线程等待原回调的问题，并收紧不可变私有调用凭据和在途 token 查询时的非阻塞 readiness。最终 Release 主机及三项直接受影响测试重建成功，最后串行 **3/3（77.81 秒）**通过；此前九项联动 **9/9（256.89 秒）**早于最后凭据/readiness 修改，各批次不合并计数/耗时，均无失败/跳过。当前明确 allowlist **116 项**；线程身份修改测试均用合成 provider。reader/source/hash/access 共同关联及实际 HostServer 发送接线、可信续传、逐列表退出/退役、完整持久树及其余资源、producer/broker、跨进程恢复/裁决、签名回执/绑定/UI 与 H02 仍待，默认生产持久路径未启用，S04/H02 整体未完成，代码/文档未提交。详见 [原线程作用域阶段](control-role-file-access-scope-2026-12-06.md)。

此前原文件访问令牌阶段：原 token 获取/身份/Close/引用释放及 admission 独立 runner 已继续补原调用借用、借用前 TokenId/ModifiedId 等统计身份复核、独立原调用 barrier 成员及归还确认。身份变化/查询失败不创建可用借用；退役立即关闭准入，所有原调用退出和归还结果确认后才 Close，另一调用或源聚合证明不能代替它。原结果确认丢失只协调原观察，晚到查询不能开放借用。Release 主机与三项受影响测试重建成功，最后串行 **3/3（124.20 秒）**通过，无失败/跳过；此前九项联动为 **8/9（160.65 秒）**，暂存寿命项触及 90 秒超时，首次结果保留，未合并批次计数。当前明确 allowlist **115 项**。原线程模拟身份/恢复及再次使用前复核、reader/source/hash/access 共同关联和生产发送路径仍待；可信续传、逐列表独立退出/退役、实际 ClipboardStaging/HostServer 持久树及后续 producer/broker、恢复/裁决、签名回执/绑定/UI 与 H02 范围保持，S04/H02 整体未完成，代码/文档未提交。详细验证及已修正的最大退出证据长度边界见 [令牌 owner 阶段](control-role-file-access-owner-2026-12-06.md)。

日期：2026-12-06；承接 [61760d8 审核后续](review-followup-fixes-2026-12-06.md)，当前为未提交工作区修改。

此前原接收检查点阶段：必需 sidecar 的实际 receiver 已增加原已刷盘前缀检查点，绑定原正文身份/完整准备、原 Flush 序号、接收偏移和复制原哈希所得的前缀 SHA-256。同一已确认偏移不重复 Flush 或记账，多次检查点后的完整摘要使用下一原序号。native/逻辑确认丢失时不返回检查点并关闭后续接收，由原观察协调，不重放 Flush；原正文 Read/Seek 的未授权游标变化被 native 拒绝。Release 主机及十四项相关可执行文件重建成功，补充原 Flush 明确失败与 CRT3 Retire/Verify 故障后测试再次构建成功；十三项联动 **13/13（310.44 秒）**通过，另安全 allowlist 中的实际持久主机入口 `control_cleanup_host`（`--durable-admission`）补验 **1/1（59.51 秒）**通过；普通 `host_control` 入口未运行，各批次不累加耗时。普通 file_transfer 三条符号链接子检查因本机不能创建链接而跳过，其余无失败/跳过，当前明确 allowlist **114 项**。检查点可信重建/接续、原 reader/source/hash/access token、逐列表独立退出/退役和实际 ClipboardStaging/HostServer 持久树仍待；producer/broker、可信恢复/裁决、签名回执/绑定/UI 与 H02 范围保持，S04/H02 整体未完成，代码/文档未提交。证据见 [原检查点阶段](control-role-receive-checkpoint-2026-12-06.md)。

此前不可变 sidecar 阶段：实际树接收器已关联原正文身份、完整准备摘要与独立元数据对象；原元数据 Write/Flush 及 receiver 持久确认后才允许正文 Write/Flush。元数据位于原私有暂存根，交付目录只含用户正文。原结果确认丢失后协调原观察，不重放初始化；正文和元数据分别等待原寿命屏障及独立关闭。Release 主机及十三项相关可执行文件重建成功；最终受影响三项 **3/3（109.71 秒）**通过，无失败或跳过。此前十三项联动 **13/13（283.28 秒）**早于最后 Flush/位置修正，其中普通 file_transfer 三条符号链接子检查因本机不能创建链接而跳过，批次不累加。当前明确 allowlist **113 项**。可恢复偏移/前缀检查点、可信续传、原 reader/source/hash/access token、逐列表独立退出/退役与实际 ClipboardStaging/HostServer 持久树仍待；producer/broker、可信恢复/裁决、签名回执/绑定/UI 和 H02 范围保持，S04/H02 整体未完成，代码/文档未提交。证据见 [sidecar 阶段](control-role-receive-sidecar-2026-12-06.md)。

此前原文件树对象表阶段：本代原目录表、大小写复用、Unicode/空目录、拒绝磁盘同名接管和实际 receiver 已实现；原 Create 确认丢失不重放，在途 Create 的查询/退役不阻塞，返回后不建晚到后代。Release 主机及十二项联动 **12/12（222.71 秒）**通过；普通 file_transfer 三条符号链接子检查因本机不能创建链接而跳过，其余项无失败/跳过。当前明确 allowlist **112 项**。断点/sidecar、原 reader/source/hash/access token、逐列表独立退出/退役与实际 ClipboardStaging/HostServer 持久树仍待；生产 broker、可信恢复/裁决、签名回执/绑定/UI 及 H02 范围保持，S04/H02 整体未完成，代码/文档未提交。证据见 [原对象表阶段](control-role-file-tree-builder-2026-12-06.md)，下方为各此前阶段记录。

此前原接收器阶段：原 transfer/generation/长度/摘要/最终名称关联、效果前摘要确认、CRP1/CRT1、CFO4/CFE4、CTT3 及 receiver/native 寿命分离已有实现；修复 native 发布/写入权限否决后无法退役的问题。定向 **1/1（70.86 秒）**及十一项联动 **11/11（224.60 秒）**通过，普通 file_transfer 三条符号链接子检查跳过；allowlist 当时为 111 项。该批次早于对象表实现，不累加为当前证据；首次两处失败保留在 [接收器阶段](control-role-observed-receiver-2026-12-06.md)。

此前命名目录阶段：原父 HANDLE 下的指定名称原子创建、Unicode 名称、拒绝冲突接管及 `CDA4`/`CDE4` 证明已接入目录/admission；factory 不能替换原请求名称，空目录也等待本代 lifetime barrier。定向树项 **1/1（54.59 秒）**通过；最后完善原证明封装和摘要断言后，Release 主机及九项联动 **9/9（178.23 秒）**通过，无失败或跳过，当前 allowlist **110 项**。实际树构建器、receiver/reader、断点/sidecar/生成号/传输关联和 ClipboardStaging/HostServer 持久树仍待；生产 broker、恢复/回执/UI 及 H02 范围保持，S04/H02 整体未完成，修改未提交。证据见 [命名目录阶段](control-role-named-tree-2026-12-06.md)，下方为各此前阶段的证据。

此前暂存寿命阶段：Staging 原文件在发布后继续归属原 owner，只有原调用退出的独立 barrier 持久确认后才 Delete/Close，并探查最终名称；正常 Temporary 发布仍保留。原成员登记、`CDA3`/`CFO3`、`CDE3`/`CFE3` 和 `CTT2` 均已接入 typed journal/admission，直接 cleanup 和另一代次的 ref 不能绕过。Release 主机及九项联动 **9/9（277.86 秒）**通过，最后追加 Windows 实际复制用例补验 **1/1（72.44 秒）**通过；当前 allowlist **110 项**。命名子目录、receiver/reader、断点/sidecar/生成号/传输关联及 ClipboardStaging/HostServer 完整持久树仍待，默认生产路径未启用，S04/H02 整体未完成，代码/文档未提交。证据见 [暂存寿命阶段](control-role-staging-lifetime-2026-12-06.md)，下方树及更早记录为当时范围。

此前树阶段：原父 HANDLE 的目录/文件借用和独立 `CLP1`/`CLT1` 归还、`CDA2`/`CFO2` 准备与 `CTT1` 聚合已实现；父根等待子对象原 native 证明及借用确认后才 Delete/Close。已修复退役确认丢失重复 Retire、忙碌状态误报和父对象归属边界，Release 主机构建通过，受影响八项联动 **8/8（206.72 秒）**通过；最后追加父根重复句柄身份用例后，树项 **1/1（33.17 秒）**补验通过，产品代码未再改，当前 allowlist **109 项**。暂存发布文件寿命、读取/发布退出屏障与 HostServer 完整持久树仍待；producer/broker、跨进程恢复/裁决、回执/UI 和 H02 未完成。证据见 [树与借用记录](control-role-tree-lineage-2026-12-06.md)，下方为文件及更早阶段历史。

此前文件阶段：Temporary/Source 原对象、逐读写/刷盘/发布/清理 API、原返回值补存及独立 runner 已实现。失败发布以原句柄名称单独核实处置，避免删除已到最终位置的文件；未知原返回保持 pending。目录/文件 `CFT1` 仍要求原 aggregate 退出证据。Release 主机重建成功；联动 **11/12（267.97 秒）**，文件夹具共享 DELETE 规则修正后补验 **1/1（23.87 秒）**通过，产品实现未再改；当前 allowlist **108 项**。原父子句柄/lineage、完整断点/传输关联和 HostServer 持久树继续待完成，详情及首次失败见 [文件专题](control-role-file-object-cleanup-2026-12-06.md)；下方历史证据按对应阶段理解。

此前目录阶段：已补原父锚点/实际创建句柄、逐目录操作意图/原返回值、存储失败协调及 admission 的独立后台 runner；整体 scope 同时等待目录及原 aggregate 退出证据。还修复 legacy 创建成功后 Open 失败丢失义务、Probe 句柄关闭失败后提前关闭父锚点的缺陷。当前明确 allowlist 为 107 项，目录/admission 定向 **2/2（46.54 秒）**通过，详见 [目录阶段](control-role-directory-cleanup-2026-12-06.md)。完整暂存树和 HostServer 持久树接线仍待，默认 producer/broker 与生产持久路径保持未启用；下方各组件验证为当时证据。

目录阶段最终当前 Windows Release 主机和九个测试可执行文件构建成功；受影响回归 **11/11（246.91 秒）**通过，完整输出无 FAIL/SKIP，证据为 `directory-final-build.log`、`directory-final-tests.log` 与 `directory-final-full-output.log`。33 个新增文件的空白和九份文档 84 条本地链接检查通过，原探针/测试产物保留；源码及文档未提交，没有新安装包、签名、安装或部署。

这一阶段新增机器存储的清理日志及 `InputInjector` 持久边界适配器，修复共享临时文件创建器的 ACL 检查顺序。随后又接入 QUIC/HostServer 的可配置可信准入、13 类资源 scope、原所有者后台收尾及统一 runtime/session 身份。本轮继续实现原所有者的输入保存失败恢复、独立释放容量和文本按键残留跟踪，随后增加电源逐实际对象/API 意图、原返回值、准备与结果确认丢失后的原 owner 协调。BlockInput 又增加原线程/桌面身份、逐次调用和原线程释放/join 的持久证据。壁纸原基线/API、共享成员逐原 context 的持久获取/释放及实际主机接线也已有实现。默认托盘和 service worker **尚未配置机器存储 producer/broker，因此持久准入尚未启用**；这不是已经交付生产恢复的声明。受限用户 broker、其余逐资源可重建效果身份、跨进程效果恢复、异常日志授权裁决、签名回执或绑定/UI 仍待。S04 和 H02 继续未完成。

## 已实现的日志契约

`ControlCleanupJournal` 仅打开已经加固、由 SYSTEM/Administrators 管理的独立目录；不创建或迁移调用者传入的目录，不把可写 policy JSON 的父目录作为默认信任锚点。运行期间持有根目录及祖先句柄，拒绝 reparse ancestor，最终记录拒绝 reparse/硬链接或不受信任的 ACL。写入者持有真实文件字节锁，不使用 PID 文件判断原进程是否已结束；句柄不继承给子进程。

每个会话记录原 host ID、证书指纹、用户 SID、runtime/session ID、connection ID、subject、角色修订、已验证策略 serial、Windows session、PID 和进程创建时间。重读保留旧进程身份，不将读者、新登录或新 runtime 的信息覆盖上去。相同 runtime 下的 connection ID 和所有 session ID 均不可复用。角色未绑定的旧票据可以保留零修订；非托管空 subject 不能携带托管 serial。

`CCJ1` 记录逐字段编码，具有全局单调序号、前一帧 SHA-256 和本帧校验。资源准备、效果意图、对应结果、退役、核实、明确放弃和会话结束分别记账。API 成功只记录效果结果，不等于清理完成；断开可以保留待处理资源。放弃记录保留未知效果和证据，永远不返回 `verified()`。

完整帧先写入同目录的随机临时文件，刷盘后按句柄改名，禁止覆盖既有最终文件。锁文件首次创建也从已加固的临时文件发布，避免锁的 ACL 加固中断后留下不可用的最终名称。只有发布成功才推进内存序号；发布后发生不确定失败时，该打开实例拒绝继续写入，必须保持原字节锁执行 `reconcile()`，或关闭原写入者后重新打开并核对落盘状态。`reconcile()` 使用独立临时 replay 状态，成功才替换内存；失败保留原内存和全部字节、标记实例不可写，不释放根/祖先锚点或实际写锁。发布前失败可以重试。真实崩溃留下的临时文件不授权任何效果，不转换成 pending 最终帧，也不在重读时删除。

空、残缺、坏校验、未知编码、错误身份、链缺口和未知最终条目均返回明确错误，保留原字节。当前没有自动修复/截断异常日志；受信任的异常日志裁决还需下一阶段实现，不能把这种拒绝称为完整恢复。

记录、会话、资源和载荷均有硬上限。新效果不能占用当前义务所需的结果及终态记录容量；到达上限仍保留原记录。完成和放弃历史也不压缩，后续必须先有持久签名回执和服务端确认，才设计可信压缩及长期容量管理。

## 输入实际边界

`ControlCleanupInputJournal` 必须绑定已落盘的原会话及新资源 ID，每个 `InputInjector` 实例使用独立所有者。`prepare` 返回 true 之前持久保存确切 API、API 序号、桌面名称和载荷；`complete` 保存原返回值、Windows 错误码及成功标志。重复、错序、不同 API、错误返回数量或未完成意图不允许被后来调用覆盖。

键盘、鼠标、硬件输入、触摸 contact 和 synthetic pen/touch 按实际字段编码，不写 Win32 结构体填充和未使用 union 字节。pointer metadata 中的 HANDLE/HWND 仅编码为原调用的数值，不成为跨进程可复用的恢复句柄。错误的 discriminator、混合 API 向量、未知桌面或超限载荷在效果之前拒绝。SendInput 部分插入保留非零数量及批次失败，按原批次长度核对，不能因数量非零而伪报整批成功。

保存意图失败时真实注入线程不会进入合成 API；API 已返回但保存结果失败时，注入器关闭普通输入，原记录保留待协调状态。退役之前先记录 retirement；只有资源所有者报告 `InputCleanupStatus::complete()`，即线程 join、效果已知、各桌面键鼠/触摸/笔/备用指针残留全部为零，才保存最终核实证据。线程离开不能代替这些条件。

原输入适配器在首次写盘之前缓存合法的确切意图，在保存结果之前缓存已收到的确切 API 返回值。存储失败不再与语义冲突共用一个永久失败标记。原释放线程或 join 后的原 injector 可以在退役状态下保持字节锁重读，核对原 context、资源、意图序号和完整字节：`prepare` 从未返回 true 时，用独立 `NotSubmitted` 记录明确未执行，即使意图已发布；收到合法结果时，只补存同一原返回值。没有收到结果、返回数量/API/序号错误、与磁盘字节冲突或损坏记录均不恢复为已知，也不接受“线程已退出、held set 为空”的核实。退出前后均保持普通输入关闭；恢复只允许已有键鼠、触摸、笔的释放。

`CII2` 意图包含原线程产生的清理用途和所需释放容量；键盘 cleanup 只能抬起，鼠标只能释放按钮，pointer cleanup 不允许新 DOWN。`CCJ1` 增加显式准备预留、增加预留、清理意图和未执行事件；旧 opcode 保留，不将旧日志自动迁移或修补。原 owner 的退役与尚未执行的排队输入竞争时，也记录未执行，不能因此毒化之前已接受输入的清理。

每个实际输入资源初始预留 64 个清理记录。普通 API 前按所有当前/遗留桌面的键盘残留、按钮、触摸最多三次 API 尝试、笔及 fallback 计算三轮释放所需的意图/结果对，加一条 veto 容量；不足时先持久增加预留，增加失败便不调用该 API。正常效果不能消耗这些预留。清理意图仅在退役时消耗一对，`NotSubmitted` 消耗一条；结果和最终核实/结束还各有独立预留。重读保留已消耗额度，禁止序号/额度复用；核实或审计放弃释放未使用额度。此预算保障有界释放尝试，不承诺无限次故障重试；连续已发布失败耗尽额度仍保留 pending，不伪造结果或删除历史。

`InputInjector` 在 SendInput 前取得原始键盘残留的容量，只在实际插入成功后记录原 payload，在成功抬起后移除。Unicode、Tab、Return 的瞬时 DOWN 因此不会在 up 被 veto 后丢失；HID/legacy 的高层 bookkeeping 也有原始 payload 兜底。桌面切换和停止后的重试保留原桌面状态，不能在另一个桌面释放或重放文本。触摸 `ERROR_NOT_READY` 的每次实际 API 重试现在分别写意图和原返回值；结果未保存时不继续下一次调用。协调器和 QUIC 继续保留 `effects_known=false` 的原 injector，存储恢复后可以在 viewer/listener 销毁之后完成原释放。

`HostServerConfig::cleanup_coordinator_factory` 现在可以由可信 producer 提供，收到实际 host ID、证书和进程 SID；不从 viewer 或 policy JSON 选择目录。最终认证/人工批准和连接上限检查之后，`QuicServerConfig::prepare_admission` 在权限 gate 开启之前持久建立会话、传输/输入及其余 11 个独立 scope，替换尚未接受输入的预握手 injector，并传入原 admission 的持久观察器。只有桌面会话拥有新 injector；文件等模式仍记录无输入资源及真实屏障。准备失败也保留原 owner，拒绝/peer 离开、reset、finish 和析构均走同一收尾流程。

## 准入与原所有者后台收尾

`ControlCleanupCoordinator` 共享一个实际机器文件写锁，供 listener 和所有 viewer worker 使用；分配并保留 owner 在首个写入之前。部分准备失败、结果发布不确定或最后退役失败，可以在原锁内重读和幂等重试；输入适配器的原 retirement 状态也与已发布记录核对。新 runtime 不会接管不在本协调器中的旧 obligation；这种旧效果仍需要可信恢复，不自动伪造完成。

`begin_application()` 在 power、wallpaper、media 和会话循环启动前发布其余 scope 的可能使用意图。若它未成功返回，实际应用后端不得运行，已发布的部分 scope 可由原 owner 记录明确的未使用证明，再结合实际输入/传输屏障收尾。已开始的 scope 必须收到原后端的结果；传输关闭不能代替输入、BlockInput、剪贴板、暂存、媒体、录制、接收源/发送源、helper、display、wallpaper 或 power 的独立结果。

HostServer 将实际 observation/cancellation/task 交给原 owner，不查询“内存账本行是否消失”判断完成。后台每秒检查这些原对象并写终态；原 viewer 和 listener 离开后，仍由存活的 producer/coordinator 保留和记账。停止后的输入桌面恢复也保留原 injector 的重试闭包，仍使用原桌面状态。UI `resource_cleanup()` 不承担写盘或恢复效果。

Windows power backend 新增明确的 cleanup 结果：逐项成功清除请求后才关闭原句柄，失败保留该句柄供原 owner 重试；不支持此接口的自定义后端返回 unknown，不能因对象销毁而记 verified。wallpaper/power 是否尝试使用在应用启动时固定，后续设置变更不能把失败尝试改写成“未使用”。电源随后增加逐实际对象及 API 的持久边界，详见下节；这段聚合 cleanup 状态不单独证明原对象已完成。

native runtime 和 admission session ID 使用 16 个 CSPRNG 字节编码为 32 个小写十六进制字符。实时状态使用同一 native runtime，配置了持久准入的 viewer 使用同一 session ID；旧观测映射仍兼容。原 native connection ID 在准入点预分配，普通会话和持久会话使用同一单调分配器；viewer worker 共享 listener runtime/coordinator。拒绝复用已离开的 durable session ID、不同 native runtime 写入和 terminal runtime 复活。托盘在启动 listener 前设置 runtime；worker 也使用该 listener 的原 runtime。

管理票据在准入写盘前后及应用 scope 启动前复查原 subject/revision 和过期时间。写盘期间角色失效返回原 owner 和拒绝结果，不以新的修订覆盖原 context。

目前可配置准入/主机中已接入实际对象/API 边界的是输入、电源、BlockInput 和壁纸，壁纸的共享成员也逐原 context 持久记录；其余 scope 仍是**应用使用/退出的持久边界**，不是每次文件、设备、提权等 API 的逐调用日志，也尚不包含足以跨进程重建所有实际资源的 durable locator。因此目前仍不能作为完整跨进程恢复或签名清理回执使用。

启用默认生产路径前还须解决长期容量：日志上限 65,536 帧、1,024 会话，不能在长时输入后无限追加。原所有者的可信清理恢复和独立释放预留已有实现；跨进程重建、连续故障超预算后的授权处置及签名确认后的压缩仍待。不能把当前可配置准入接线称为生产可用。异常最终文件保持拒绝并保留，授权裁决入口尚未实现。

## 电源实际对象与 API 边界

`ControlCleanupPowerJournal` 在原 Power scope 已发布应用意图后，分配新的实际资源 ID 和 producer 生成的对象 nonce。`CPL1` 保存原父 scope、对象 nonce、是否保持显示器开启及原指针宽度；原会话 context 继续绑定 host/runtime/session、subject/revision、验签 serial、SID、OS 会话及进程创建时间。数值 HANDLE 仅描述原进程中的原对象，不是跨进程可复用的恢复权限。每个对象独立预留 64 个清理记录，普通效果不能消耗它的 Clear/Close 容量。

`create_observed_session_power_request()` 在首个 API 之前把实际 backend 交给原 admission 保留。Create、System/Display Set、Display/System Clear、Close 的确切意图先持久保存；Create 的 reason/context 和原 HANDLE、API 序号、请求类别及清理用途按字段编码，不保存 Win32 填充。收到 API 原返回值后先保留真实句柄/请求状态，再保存 `CPR1` 的原 HANDLE 或原始 BOOL 位、错误码和成功标志。非零 BOOL 不归一化为 1；拒绝错序、错对象、不同原句柄、重复 Set、尚有请求时 Close 和缺失/冲突结果。

结果写盘失败或 completion 回调确认丢失后，普通 Create/Set 关闭。原 backend 保留原返回值；清理时先补交同一结果、在原文件锁内核对 durable intent/result，已保存但确认丢失的同一结果可以幂等确认。只有原序号/API/意图/结果全部一致才接受重复结果；不会重复 Create/Close。API backend 未返回仍是 unknown，不能从空状态推导未执行。准备未授权 API 时，原 backend 保留确切未执行意图，通过独立 `not_submitted` 观察器提供原后端证据，退役时才写明确 `NotSubmitted`。准备回调在调用日志适配器之前失败，或意图已落盘但确认未返回，都能保留并补交该原意图；不能把日志适配器写盘成功当作后端已收到授权。未执行证据的回调自身失败也保留原意图供后续补交；已经有原结果的 API 不能被改写成未执行。有已知句柄时只继续尚未完成的 Clear/Close。

原 observed destructor 不会在持久意图被拒绝后额外调用未记账 CloseHandle。原 backend、适配器和 admission 没有相互强引用环；viewer/listener 离开后，producer/coordinator 继续保留实际对象并后台重试。`CPP2` 终态证明要求原 nonce/最终 API 序号、结果已协调、请求全部释放且原句柄已关闭。聚合成功证明不能核实 ID ≥64 的实际对象；原 Power scope 的 `CPS2` 只能由本 scope 的所有实际对象终态派生。

持久模式仅使用显式 observed factory，或把默认原生 `create_session_power_request` 函数指针桥接到原生 observed backend。自定义旧 factory 缺少观察器时拒绝运行并明确核实原对象未使用，不能悄悄改调用真实 Windows 电源 API。factory 返回非原 admission 注册的对象时保留错误对象和协议失败；即使实际原 backend 成功清理，也不能因此把协议失败结案。未绑定、未调用 API 的准备失败及退役竞争可按原 owner 的 unused 证明收尾。

本阶段不包含旧进程电源对象的类型解码/恢复或 handle adoption，也没有机器 producer/broker、签名回执、确认后压缩和绑定/UI。电源逐对象边界不意味着 S04 已完成或生产持久路径已启用。

## BlockInput 原线程及实际调用边界

`ControlCleanupBlockInputJournal` 在原 BlockInput 应用 scope 已发布意图后分配独立 ID/nonce。原 backend 在创建工作线程之前交给 admission 保留；工作线程读出真实 thread ID、`GetThreadTimes` 创建时间及 window-station/desktop 名称，再用 `CBL1` 持久准备原对象并预留 64 个清理记录。适配器核对真实进程 SID/session/创建时间及当前线程身份，拒绝把另一个进程或复用的线程 ID 当作原所有者。未收到准备授权不执行 BlockInput。

每次真正阻塞/释放之前，`CBI1` 保存原对象、原线程及桌面、独立 API 序号、block 值和清理用途；`CBR1` 保存原始 BOOL 位及错误码。普通在线 block/release 可以继续在同一原对象上形成不同记录。退役和存储失败后关闭普通操作，已有阻塞的释放使用独立清理额度；前序合法结果不能残留在下一条未执行意图的缓存里。预留仅保障有界重试，连续故障耗尽额度仍保留 pending，不能伪造解除或删除日志。原 callback 确认丢失可补交同一结果/未执行证据，不重复原阻塞或已成功释放的 API。API 从未返回仍是 unknown，空闲、空队列或看似已退出不能成为核实。

退役时 admission 先关闭所有已保留原后端的普通入口，包括准备记录尚未发布的线程，然后退役对象记录。原线程在实际 API 前再次检查关闭状态；准备已落盘、但 API 尚未开始的普通阻塞遇到退役时，保存明确 `NotSubmitted`。后续只在原线程/原桌面释放，原桌面身份不匹配时不调用 API，也不把状态改为已释放。worker 完成退出且实际 join 后，`CBP2` 才可核实；只有本 scope 的所有独立对象均核实，才派生 `CBS2` 的原 scope 证明。聚合成功或其他用户的结果不能代替它。

原 viewer/listener 销毁后，coordinator 继续持有该 backend，backend 自己的原线程每秒协调未完成结果/释放。`durable_cleanup()` 主要发送关闭信号并读取当前状态，不在协调器线程调用 BlockInput，也不等待正在运行的设备 API。准备、线程创建前的保留确认失败或线程启动失败，保留“没有启动任何 API”的原 backend；没有实际启动线程时可明确核实未使用，不能伪造线程身份。已启动但仍未知的线程退出不清除待处理证据。

持久 HostServer 路径使用显式 `observed_block_input_api`，或在未配置自定义 `host_control` 时使用原生后端；自定义旧回调缺少持久 API provider 时拒绝运行，不偷偷换成真实 BlockInput。阻塞 API 已返回而结果未持久保存时，主机保留原 active/未知义务并结束普通桌面工作，未解决的原义务拒绝下一桌面；释放完成且结果协调后才解除这一阻断。普通旧后端的既有行为继续保留。

这仍是原进程内的可信协调和实际对象证据，没有跨进程线程接管、异常日志最终裁决、机器 broker 或签名回执。原线程的数字 ID 不能被恢复进程用来重放 BlockInput。

## 壁纸原基线与共享租约的持久边界

新增 `ControlCleanupWallpaperJournal` 与 `IObservedWallpaperRemoval`。原 parent scope、nonce、新资源 ID、PID/创建时间、SID、Windows session、window station 和 desktop 先保存为 `CWL1`；首次严格读取的原 BOOL、错误码和完整 UTF-16 壁纸路径保存于 `CWR1`。只有这些记录成功确认，才允许清空壁纸。原路径存于受保护日志，新组件不创建或删除旧可写备份；未配置持久准入时继续使用旧主机入口和备份格式。

每次 Capture、Remove、QueryCurrent、Restore 分别保存 `CWI1` 意图和 `CWR1` 原返回值。成功 BOOL 保留原数值；查询只用实时 SPI，不以注册表历史替代。对象/桌面、序号、API、路径、UTF-16 和载荷上限在授权前核对。每个对象预留 64 个清理记录，正常效果不能消耗恢复额度；连续已发布失败耗尽额度后保留 pending，不调用未记账 API。路径上限为 15,000 个 UTF-16 单元，超限查询证据拒绝，不允许以它授权后续修改。

Prepare 从未返回授权时，原 backend 保存明确的 NotSubmitted，即使意图已发布；结果确认丢失时只补交同一原返回值。准备、结果、终态发布失败可在原文件锁内协调，不重复 Capture、Remove 或已成功的 Restore。API 没有返回仍是 unknown；可见桌面、析构或内存空闲不能作为核实。保留回调后已退役的原对象不能随后启动读取或修改，新组件没有不经观察器的析构 API。

原生查询缓冲区、输出容量和参数在意图之前准备，准备失败不会留下未执行却无法解释的新 API 序号。原 BOOL/查询输出先移动到原 owner 的确切结果缓存，再应用本地状态，避免状态字符串分配失败丢掉已返回的证据。关闭普通入口和读取 pending 状态不等待正在调用的 API；实际调用之后的返回仍归原 owner，不能把“正在执行”记成已清理。

Remove 返回 FALSE 也可能有部分效果，仍保留恢复义务。恢复只在同一原进程/SID/session/window station/desktop 上查询；其他桌面不执行查询或 setter，原桌面回来后才重试。当前为空才写回原路径；已是原路径不重复写；其他非空壁纸保留并单独记 external_change。setter 成功后还须查询确认，不能把成功返回当作恢复完成。线程 impersonation 不能使用进程 SID 冒充壁纸目标。

共享池新增 `acquire_durable()` 与 `ControlCleanupWallpaperLeaseJournal`。每个原查看者先保留实际 counter owner，再写 `CWS1`，包含自己的 lease nonce 和原基线 locator/full context；基线原 session/subject/revision/serial 不因另一查看者进入而改变。每次获取/释放之前写 `CWA1`，之后写 `CWB1` 的实际 before/after 数量和单调 generation；成员各预留 16 条清理记录。准备未确认、意图被 veto 或普通门在意图发布后关闭时没有 counter 效果，使用明确的 `NotSubmitted` 记录；结果确认丢失后补交原 counter 结果，不重复获取或释放。

首位查看者释放不会恢复或核实仍由其他租约使用的基线，最后一位才调度原 backend 清理。`CWE2` 只完成该成员，末位成员还必须等待原基线 `CWP2` 已核实；`CWT2` 用明确的基线/成员数量、IDs 和 nonces 聚合这些已核实子项，通用 scope 成功不能替代它们。失败保留观察对象和原 owner，并禁止换用未恢复的基线；老 `acquire()` / `acquire_observed()` 不能在 durable pool 中增加无日志成员。初始只读结果未落盘单独记 cleanup_pending，异步清理未完成有明确提示，不能显示成“壁纸已恢复”。保留成员 callback 确认丢失且未获取 counter 时，由独立原基线 runner 收尾；空池只能根据原 backend 已完成且原日志已核实的结果刷新状态，随后才允许新基线。

`HostServerConfig` 提供 observed factory/API 接口；配置持久准入后使用实际原 observer 和 `acquire_durable()`，自定义旧工厂缺少能力时明确拒绝，不能偷偷改用真实 SPI。工厂返回的对象必须等于原 admission 事先保留的 backend；不符对象单独保留为协议失败，既不执行其清理 API，也不由通用证明裁决。各成员必须使用同一个 store、runtime、原进程/创建时间和 OS session；可以共享另一 subject 的原基线，不能跨 runtime 收养它。

持久准入下不执行旧 `restore_abandoned_wallpaper()`。启动及新基线工厂检查旧备份是否存在：存在、reparse 或无法检查时保留文件、记录恢复需求并拒绝新壁纸基线。新会话可按明确的未使用证明收尾，但它不能裁决旧备份；旧备份的可信迁移/恢复/最终裁决仍未实现。默认机器 producer/broker 未配置，生产持久路径继续未启用。

**共享组件已接到可配置 ControlCleanupAdmission/HostServer。** 原基线及各查看者租约的原 context/locator、独立获取/释放和工厂身份分别记录，实际 QUIC 失败后仍保留原 owner。该接线不证明跨进程重建、机器 producer/broker、旧备份/异常日志可信裁决或签名回执；默认生产路径未启用，S04、H02 和总体目标继续未完成。

## 两项依赖修正

- `create_staged_machine_state_file()` 原先在加固前执行完整文件信任检查，Windows 正常新建文件的 DACL 尚未标记为 protected，因而首次写入被拒绝。隔离日志回归复现错误 `the file DACL is not protected from inheritance`。现先验证/加固原独占 no-follow 句柄，再检查完整信任及路径；写内容仍在两项检查之后，没有删除或重建已有最终日志。
- `HostSecurity::Result` 和人工批准检查取得 `ControlPolicyGuard` 内已验签的 serial；同一安全锁覆盖修订授权及 serial 读取。JSON 的非签名 `serial` 字段不能成为依据，授权失败会将 serial 输出清零。这是持久会话后续接线的来源，并不是签名清理回执。

## 验证

全部日志保留在 `test-temp/review-61760d8-20261206/`。以下基础层验证按对应阶段保留，准入/身份接线的最终验证另列，不用旧测试代替新修改：

- `journal-final-build.log`、`journal-final-tests.log`：`keyboard`、`host_security`、`machine_state_security`、驱动补偿 run/finalization、恢复协调器 store/journal/approval、两项新基础层，共 **10/10 通过，48.72 秒**。该批次早于锁文件首次创建的崩溃追加。
- `journal-verified-build.log`、`journal-verified-tests.log`：追加锁文件 staging/publish 后，真实 `host_control` 和两项基础层 **3/3 通过，81.22 秒**。六个真实子进程分别在帧 staged/written/flushed/published、锁 staged/published 边界退出；均验证实际锁释放和重新打开。还覆盖并发写入、原身份保留、旧 obligation 不归给新 runtime、损坏/空/截断/缺链证据保留、容量预留和原线程输入释放。两项基础层与前批次重叠，不累加成 13 个不同测试。
- `journal-batch-build.log`、`journal-batch-tests.log`：追加 SendInput 部分成功语义后，最终 Release 主机重建与 `control_cleanup_input` **1/1 通过，0.31 秒**，原输入边界/保存失败及新增部分批次断言全部执行。此修改未改变其他产品路径，未重复前面整批测试。
- `host_security` 新断言确认 unsigned JSON `serial=999999` 不改变 signed serial 7/8，批准点读取当前验签值，失败输出清零；既有旧票据、更新/回滚、重启和伪造 journal 回归保留。
- 当时两项新基础层测试进入明确的隔离 allowlist，总数从剪贴板阶段的 98 增至 **100**；未运行全部 100 项。后续加入 admission 和实际 host 准入测试，准入阶段为 **102**，电源阶段为 **103**，BlockInput 阶段为 **104**，壁纸原对象阶段为 **105**。共享租约/实际壁纸主机阶段新增 `control_cleanup_wallpaper_host`，当时 allowlist 为 **106**；随后目录阶段增至当前 **107**。各阶段均未运行完整集合。

准入接线阶段已保留的中间验证和失败：

- `admission-first-tests.log`：journal/input/admission **3/3，通过，6.07 秒**，包含原锁内重读、部分准备/应用发布和原 owner 后台完成；早于实际 HostServer 身份修正，不作为最终接线证据。
- `admission-integrated-tests.log`、`admission-id-tests.log`：各为 **6/7 通过**；新增的实际 HostServer 两种 listener 准入失败，首先发现把随机口令当成 durable ID，随后发现 accepted QUIC 子连接缺少父 TLS 配置的真实证书指纹。均已修正；旧单元测试用固定十六进制/指纹，未暴露这两处接线问题。原失败日志完整保留。
- `admission-first-build.log`：编辑过程中第一次完整构建遇到不完整类型的声明错误，已修正。后续 `admission-host-build.log`、`admission-regression-build.log`、`admission-integrated-build.log`、`admission-id-build.log`、`admission-identity-build.log` 按阶段保留。
- `admission-identity-tests.log`：拆出的实际 HostServer 准入 **1/1，通过，2.59 秒**；确认实际输入意图先于 callback、失败的 power 结果保持 pending，以及原 viewer/listener 销毁后后台保存最终证明。之后又追加真实握手准备/应用启动失败与下一连接恢复用例，最终验证另列。
- `admission-final-build.log`：Release 主机及实际 host、live connection、ticket lease、共享 lease 和三项持久基础层目标构建通过。`admission-veto-tests.log`：追加真实写入/应用启动失败后的独立准入用例 **1/1，通过，8.98 秒**；两种 listener 模式均拒绝未提交效果、完成原退役并允许下一文件连接，不依靠恢复测试桩绕过实际 QUIC。
- `admission-final-tests.log`：最终 **8/8，通过，112.19 秒**，包括 `host_control`、`host_live_connection`、`host_ticket_lease`、`reference_counted_lease`、journal/input/admission 和实际 `control_cleanup_host`。实际 host 用例同时验证准入输入先持久记录、原 context/IDs、power 失败独立保留、原 viewer/listener 销毁后最终记账，以及 input prepare/application start 发布失败后的无效果退出和下一连接准入。新 host 媒体、输入、剪贴板、BlockInput 和 power 使用合成后端，不调用真实电源/驱动/SCM API；基础层崩溃用例仍只操作测试拥有的隔离目录。`git diff --check`、新增文件空白检查通过，五个原未跟踪探针/测试产物均保留。未运行完整 102 项 allowlist。

输入清理恢复阶段的验证（包含当时该阶段全部修改）：

- `input-recovery-tests.log`：journal/input/admission **3/3，通过，7.61 秒**。涵盖写入前/发布后 prepare veto、原结果保存失败恢复、缺失及冲突结果拒绝、Unicode/Tab/Return 原桌面残留、正常配额耗尽后的释放/终态预留、额度 replay/不可复用和逐次触摸 API 边界。早于新增实际 host 与退役竞争用例，不作为最终版唯一证据。
- `input-recovery-regression-tests.log`：中间 **8/9，通过，123.05 秒**。实际 host 四个结果写盘故障用例通过；keyboard 旧断言禁止停止后重试当前桌面的键，因本轮扩展原 owner 重试而失败。已补为“重试失败仍保留原键；原 backend 恢复后成功释放”，同时补充退役与排队普通输入竞争的独立测试。
- `input-recovery-final-build.log`：Release 主机及上述九项测试对应目标构建成功。`input-recovery-final-tests.log`：**9/9，通过，124.17 秒**，包括 keyboard、host_control、host_live_connection、host_ticket_lease、reference_counted_lease、journal/input/admission 和实际 control_cleanup_host。两个 listener 模式分别在 Written/Published 边界令原输入结果写入失败，保持磁盘不可写直到 viewer/listener 销毁；协调器继续持有原 injector，存储恢复后补存原返回值、仅释放一次原键并持久核实。未调用真实输入、电源、驱动或 SCM。没有运行完整 102 项 allowlist，物理环境/跨进程恢复不由这些测试替代。
- `input-recovery-build.log` 保留首次编译的 Windows max 宏冲突，使用 `(std::max)` 修正；`input-recovery-verified-build.log`、`input-recovery-regression-build.log`、`input-recovery-host-build.log` 分别保留各阶段成功构建。最终 `git diff --check` 和新增文件空白检查通过，五个原未跟踪探针/测试产物均保留。

电源实际对象阶段的验证与迭代（最终版另列）：

- `power-boundary-build.log`：第一次配置因新增测试后 reviewed CTest 数量仍为 102 而失败，注册和明确 allowlist 已同步为 103。`power-boundary-configured-build.log`：电源、admission 和实际 host 测试目标构建通过。`power-boundary-tests.log`：电源 **1/1，通过，3.27 秒**，涵盖六个 API 的 Written/Published 结果故障、意图 veto、原对象/context/句柄/BOOL 位、未知及冲突结果、部分准备和正常配额耗尽后的清理。
- `power-admission-build.log`、`power-admission-host-tests.log`：admission 与实际 host **2/2，通过，22.00 秒**，包含聚合 scope 不能替代实际对象、viewer 离开后的原 backend 保留、部分 preparation 和退役竞争；实际 host 改为原 Windows backend 加合成电源 provider。该结果早于下一轮确认丢失及原 factory 身份检查。
- `power-native-build.log`：新增实际 host 电源结果失败用例构建通过。随后 `power-recovery-final-build.log`：Release 主机和十项测试对应目标构建通过；`power-recovery-focused-tests.log`：电源/admission/实际 host **3/3，通过，41.08 秒**。新增原 completion 在保存前或保存后丢失确认、错误 factory 对象保留、Alice/Bob 分别清理、拒绝没有观察器的自定义旧 power factory。两种 listener × Create/Close × Written/Published 共八种实际 QUIC 结果失败，持续故障直到 viewer/listener 销毁后才解除，均只调用一次 Create/Close 并核实各自原对象与 scope。
- `power-prepare-ack-repro-build.log`、`power-prepare-ack-repro-tests.log`：随后新增的准备确认丢失回归 **1/1 失败，3.68 秒**，四条断言复现 Create/Close 在日志适配器之前失败或意图已保存但确认丢失时无法收尾；被 veto 的 API 均没有运行。已增加原 backend 的确切未执行意图及 `not_submitted` 证据回调，回调自身失败时仍保留原意图供后续补交。
- `power-prepare-ack-fixed-build.log`：上述修复目标构建通过。`power-ack-verified-build.log`：追加拒绝已返回 API 被改写为未执行的测试时，两个不同 `std::function` 共用 `auto` 声明产生 C3538 编译失败，已改为独立声明。`power-ack-corrected-build.log`、`power-ack-corrected-tests.log`：修正后构建与电源边界 **1/1 通过**，同时覆盖未执行证据回调丢失、相同原结果幂等确认及冲突重复结果拒绝；最终全范围验证另列，失败日志保留。

电源阶段最终验证：

- `power-final-verified-build.log`：最终 Release 主机与受影响十项测试对应目标构建成功。`power-final-verified-tests.log`：keyboard、host_control、host_live_connection、host_ticket_lease、reference_counted_lease、journal/input/power/admission 和实际 control_cleanup_host **10/10 通过，144.09 秒**。该批次覆盖上述准备/结果确认丢失、逐对象记录及当前原 owner 接线；没有运行完整 103 项 allowlist。
- 随后仅将“冲突重复结果拒绝”和“已返回 API 不得改写为未执行”拆成两个独立 fixture，避免前一个拒绝导致后一个断言只验证已失败状态；产品代码未改。`power-independent-proof-build.log`、`power-independent-proof-tests.log`：最新电源测试构建成功，**1/1 通过，4.08 秒**。这是对同一电源测试的补验，不累加为 11 项不同测试。
- `git diff --check`、18 个新增源码/文档的尾部空白检查及七份当前文档的本地链接检查通过；五个原未跟踪探针/测试产物保留。电源 API、输入、媒体及平台控制均使用合成 provider/callback，真实 QUIC 只在本机 loopback；没有真实电源、BlockInput、驱动、SCM 或物理输入操作。实际电源硬件行为、跨进程重建、机器 broker 和签名回执不由这些测试代替。

BlockInput 阶段迭代与定位证据（最终版另列）：

- `block-boundary-build.log`：新增原线程后端、typed journal、admission 和实际 host 目标构建通过，独立原线程测试进入明确 allowlist，总数为 104。`block-boundary-tests.log`：三项 **2/3 通过，50.63 秒**；BlockInput 的“原桌面恢复后收尾”用例失败，发现新 veto 在日志适配器之前发生时仍保留前序结果缓存。两个 typed 适配器的新 veto 均已清空前序结果，避免下一序号的未执行证据被旧结果毒化。`block-veto-cache-build.log`、`block-veto-cache-tests.log`：电源/BlockInput **2/2 通过，13.11 秒**。
- `block-admission-native-build.log`、`block-ack-quota-build.log`：追加原 owner 离开后的后台释放、聚合证明隔离、退役-before-factory、准备/结果确认丢失和普通配额耗尽后的释放预留，构建通过。`block-admission-native-tests.log`：扩展四项 **2/4 通过，112.20 秒**。电源测试的准备 callback 在故障开关解除后仍永久 veto Close，已修正夹具；实际主机四种退出释放用例发现 QUIC 已退役记录、但原 backend 尚未关闭普通门的顺序问题，原释放被 veto，预期 API 故障尚未触发。
- admission 现先关闭全部已保留 BlockInput 后端，再退役其 typed 记录；覆盖尚未发布原线程准备的对象。后端在 API 前复查普通门，已持久准备却未执行的普通阻塞用 `NotSubmitted` 收尾。追加准备回调暂停、同期退役及真正未调用 API 的用例。另覆盖保留 callback 确认丢失而线程从未启动的原 owner，不能因此永远 pending 或伪造线程。
- `block-retirement-order-build.log`、`block-retirement-order-tests.log`：修正后的电源/BlockInput/admission/实际 host **4/4 通过，89.15 秒**。实际 QUIC 的两个 listener 模式 × 阻塞/释放 × Written/Published 共八种原结果失败，保持故障直到 viewer/listener 销毁后才解除；原线程准确记账、只成功调用一次阻塞和一次释放、实际 join 后才完成原对象及 scope。还覆盖阻塞结果未落盘时关闭桌面工作并拒绝下一桌面，以及自定义旧 BlockInput 后端没有 provider 时完全不调用它。
- 随后增加同一 admission 同时持有电源与 BlockInput 的独立子对象/资源 ID 检查，并补“保留后、线程启动前已退役”的竞争，防止已按未启动线程收尾的原对象随后再启动线程。最终验证另列；上述失败日志保留，不用中间结果替代最终版本。

BlockInput 阶段最终验证：

- `block-final-build.log`：Release 主机和受影响十二项测试对应目标构建成功；`block-combined-admission-build.log`：追加同一 admission 的两种实际资源后重建成功。`block-final-tests.log`：keyboard、block_input、host_control、host_live_connection、host_ticket_lease、reference_counted_lease、journal/input/power/BlockInput/admission 和实际 control_cleanup_host **12/12 通过，195.01 秒**。完整子用例输出保留为 `block-regression-full-output.log`，本批次没有 skip。尚未运行完整 104 项 allowlist，也不由本机 loopback 代替硬件/双机/生产验收。
- 随后只修改 observed 后端的启动门并追加独立竞争用例：保留 callback 返回前原 backend 已退役，则 `start()` 在原 mutex 内拒绝创建线程，不复活已按未启动收尾的对象；线程 provider 和 API provider 调用数均为零。`block-start-gate-final-build.log`：最新 Release 主机及三项直接受影响目标重建通过。`block-start-gate-final-tests.log`：BlockInput/admission/实际 host **3/3 通过，86.16 秒**。这三项与前批次重叠，不累加成 15 个不同测试；最后改动未触及普通旧后端或其他产品路径，未重复前批次其余九项。
- `git diff --check`、23 个新增源码/文档尾部空白检查和七份当前文档的本地链接检查通过。五个原未跟踪探针/测试产物保留。所有新增 BlockInput、电源、输入、媒体与平台控制都使用合成 provider/callback；测试只在隔离目录、真实原线程及本机 QUIC loopback 上执行，没有真实 BlockInput、电源、驱动、SCM、重启或物理输入操作。当前代码未提交、打包、签名、安装或部署。

壁纸阶段中间验证与定位记录（最终范围另列）：

- `wallpaper-boundary-build.log`：首次构建缺少当前头文件配置下的 `SPI_GETDESKTOPWALLPAPER`，已同步旧实现已有的兼容定义；`wallpaper-boundary-corrected-build.log` 随后四个目标构建成功。
- `wallpaper-boundary-tests.log`：两项 **1/2 通过，5.52 秒**。一条保留失败断言混淆“原后端确实没有运行 API”与“可以核实一个已经绑定的原日志对象”。已拆开：未绑定对象不能完成原对象核实，只能由原工厂执行 retire_unused；其后端仍可报告已知无效果。产品代码没有因此放宽原对象绑定。
- `wallpaper-proof-build.log`、`wallpaper-proof-tests.log`：追加实际准备发布/确认丢失及普通门关闭后的未执行证明，四项 **4/4 通过，99.00 秒**。这是中间结果，早于 cleanup_pending、原生缓冲区预备和在途 API 非阻塞观察，不作为最终版证据。
- `wallpaper-final-build.log` 已构建 Release 主机和七个目标，随后误用了不存在的独立 `chast-control-cleanup-host-test` 构建目标而退出；实际 `control_cleanup_host` 是 `chast-host-control-test --durable-admission` 的独立 CTest 用例。修正命令后的主机测试成功构建保存在 `wallpaper-final-corrected-build.log`，失败日志保留。
- `wallpaper-final-verified-build.log`：主机和七个不同测试可执行文件构建成功。随后只修正 retained backend 的失败标志写入锁：主机和三个直接受影响目标重建成功，见 `wallpaper-retention-final-build.log`；最后只增加 fixture 创建失败必须报错的检查，测试重建成功见 `wallpaper-fixture-final-build.log`，避免环境失败被静默跳过。最终八项 CTest 用例范围另列。

壁纸原对象组件阶段验证（早于共享租约/主机接线）：

- 最新 Release 主机及七个不同测试可执行文件构建通过，构建迭代见上述日志。`wallpaper-final-tests.log`：wallpaper_lease、host_control、control_cleanup_journal、control_cleanup_power、control_cleanup_block_input、control_cleanup_wallpaper、control_cleanup_admission 和实际 control_cleanup_host **8/8 通过，178.83 秒**。最后一项使用同一个主机测试可执行文件的 `--durable-admission` 入口；没有虚构独立构建目标。最终完整八项输出另保存于 `wallpaper-final-full-output.log`，没有 FAIL/SKIP 标记。
- 壁纸回归覆盖五次实际 API 的 Written/Published 结果与意图故障、原准备/结果确认丢失、准备记录部分发布、末次核实丢失、不同原身份和序号、实时读取失败、FALSE 部分移除、成功 setter 尚未恢复、外部变化、缺失原 API 返回、原桌面重试、保留失败、退役门竞争、在途 API 非阻塞关闭、共享末位释放，以及普通配额耗尽/清理额度耗尽。只读结果未落盘须保留 cleanup_pending，后续协调仍不得伪报已恢复。fixture 环境失败明确计为失败，不静默跳过。
- 其余回归验证当时已接线的输入/电源/BlockInput 和实际主机路径保持可用；**这八项运行时壁纸尚未接入实际主机**，不能用它们证明后续接线。该阶段明确 allowlist 为 105，只运行本批八项。`git diff --check`、27 个新增源码/文档空白检查、八份当前文档本地链接检查通过，五个原未跟踪产物保留。
- 所有新增壁纸效果使用合成 SPI provider，原进程/桌面身份读取和隔离目录操作是真实调用；实际主机回归仅使用本机 QUIC loopback 与既有合成后端。没有真实壁纸、BlockInput、电源、驱动、SCM、UAC、重启或物理输入/剪贴板修改。当前代码和文档尚未提交、打包、签名、安装或部署。

共享租约/实际壁纸主机阶段迭代（最终验证另列）：

- `wallpaper-lease-build.log`：新增成员 journal、共享 pool、admission 及实际主机目标构建成功。`wallpaper-lease-admission-build.log`：测试首次缺少局部 `Bytes` alias，改为显式 `std::vector<uint8_t>` 后构建通过。`wallpaper-lease-tests.log`：旧共享租约、原基线组件及扩展 admission **3/3 通过，28.31 秒**，早于实际主机和后续边界补充。
- `wallpaper-lease-integrated-tests.log`：admission 通过、实际壁纸 host 失败，**1/2 通过，48.02 秒**。最初断言用固定总资源数和 `sessions()[1]` 指代第二位查看者，但 journal 按随机 session ID 排序。先改为成员类型检查后两项通过；后续复核进一步改为按进入第二连接之前捕获的原 session/connection 定位，检查第二 session 恰有一个 `CWS1`、没有新 `CWL1`，且成员准备确实引用原基线 nonce 和原 session。最终定向复验单列，不能用较早的通过结果替代这次身份关联检查。
- `wallpaper-lease-proof-build.log`、`wallpaper-lease-proof-tests.log`：初步接线及保留确认丢失/空池刷新后 **2/2 通过，49.09 秒**；完整输出保存为 `wallpaper-lease-proof-full-output.log`。已修正实际 Published 夹具：第一次故障必须到达所选 Published 边界，之后才保持后续 Written 失败直到 viewer/listener 销毁，避免 Published 用例实际上只测了 Written。
- `wallpaper-lease-boundaries-build.log`、`wallpaper-lease-boundaries-tests.log`：补准备失败、意图后关门、错误工厂、旧备份及缺少观察器，**0/2 通过，56.45 秒**。三条断言错误要求 NotSubmitted 的 result 为空，但 journal 明确编码 `CIV1`；另外两个旧备份夹具误把非日志文件放进 journal 根，真实存储正确拒绝未知最终条目。分别改为检查原序号/`CIV1` 且无 `CWB1`，以及将旧备份放在隔离目录中的独立路径，没有放宽存储校验。补上旧备份启动失败的具体诊断，失败和完整输出保留。
- `wallpaper-lease-boundaries-corrected-build.log`、`wallpaper-lease-boundaries-corrected-tests.log`：修正并追加同进程跨 runtime 拒绝后 **2/2 通过，58.07 秒**。完整输出保留为 `wallpaper-lease-boundaries-corrected-full-output.log`。准备/意图发布失败不会获取或释放 counter；已发布意图后关门明确 NotSubmitted；错误 factory 对象保留协议失败且不运行其 API；原 baseline 独立收尾；旧备份逐字节保留、自定义旧工厂缺少观察器时调用数为零。异步清理未完成不再输出空的恢复错误。

共享租约/实际壁纸主机阶段验证：

- `wallpaper-lease-final-build.log`：Release 主机及十个不同测试可执行文件构建成功。`wallpaper-lease-final-tests.log`：host_live_connection、wallpaper_lease、host_control、journal/input/power/BlockInput/wallpaper/admission、实际 control_cleanup_host、实际 control_cleanup_wallpaper_host 和 host_ticket_lease **12/12 通过，245.52 秒**。完整输出为 `wallpaper-lease-final-full-output.log`，已核对包含十二项且无 FAIL/SKIP。三个主机入口使用同一个 `chast-host-control-test` 可执行文件，不虚构额外构建目标。
- 随后只收紧实际共享查看者测试的原 session 关联，使用原 session/connection 和 baseline nonce 检查第二 session 的真实成员，避免依赖随机 ID 的排序和总资源数。产品源码未再变化；`wallpaper-lease-session-final-build.log` 重建成功，`wallpaper-lease-session-final-tests.log` **1/1 通过，27.21 秒**。对应 `wallpaper-lease-session-final-full-output.log` 已核对原 context、第二成员引用、首位不得恢复和末位完成断言均执行，无 FAIL/SKIP；不把这次复验累加为第十三个不同 CTest 项。
- 本阶段明确 allowlist 枚举为 106，没有运行完整集合。新增壁纸效果均使用合成 SPI provider，原进程/桌面身份读取和隔离目录操作是真实调用；实际主机只使用本机 QUIC 与合成平台后端。没有真实壁纸、BlockInput、电源、驱动、SCM、UAC、重启或物理输入/剪贴板修改。源码及文档尚未提交、打包、签名、安装或部署；旧安装包不包含这些修改。
- 最终 `git diff --check`、27 个新增源码/文档的尾部空白检查、八份当前文档的 74 条本地链接检查通过；五个原未跟踪探针/测试产物保留。更新各入口的当前状态，组件阶段的八项和本阶段的失败日志仍按当时范围保留。

此前定位日志同样保留：

- `journal-build.log`：测试辅助函数名称初次编译错误，随后修正。
- `journal-tests.log`、`journal-trace-tests.log`、`journal-error-tests.log`：共享创建器 ACL 顺序问题；测试原先在准备失败后继续索引空快照导致测试进程异常，已补失败诊断及快照边界。
- `journal-acl-build.log`、`journal-acl-tests.log`：ACL 修正后的基础层/机器安全中间回归 **2/2，通过，1.05 秒**，早于容量预留、输入适配器及 serial 追加，不作为最终版验证。

本轮仅操作测试拥有的隔离目录、真实短命子进程、原注入线程和合成 API 回调。没有真实驱动/SCM、重启、BlockInput、物理键鼠或物理剪贴板操作，没有正式签名、重新打包、安装或部署。

源码和文档尚未提交到 GitHub；原有未跟踪探针/测试产物保留。当前安装包仍属于此前阶段，不包含本轮修改。

## 下一接线顺序

1. 原所有者输入、电源、BlockInput、壁纸及原目录/文件的实际对象/API、共享成员与存储失败协调已有实现。目录/文件、原父 HANDLE 借用及 lineage、命名对象表、暂存寿命和原 receiver 的 transfer/generation/offer 摘要及原 sidecar 身份/效果前确认已有组件，见 [原接收器阶段](control-role-observed-receiver-2026-12-06.md) 和 [文件树对象表](control-role-file-tree-builder-2026-12-06.md)，元数据边界见 [原 sidecar 阶段](control-role-receive-sidecar-2026-12-06.md)，原接收前缀检查点见 [检查点阶段](control-role-receive-checkpoint-2026-12-06.md)。原 token 身份/实际 Close/共享引用释放见 [令牌 owner 阶段](control-role-file-access-owner-2026-12-06.md)。原调用借用/barrier 关联及借用前身份复核也已有组件。下一步补原线程模拟身份/恢复作用域和再次使用前身份复核，再补原 reader/source/hash/access 共同关联与生产发送路径、检查点可信重建/接续及逐暂存列表独立退出/退役，再接实际 ClipboardStaging/HostServer 完整持久树。之后继续媒体、helper/display 等逐实际资源证明，提供机器信任锚点和 SYSTEM producer/受限用户 broker；默认生产启用继续以这些依赖完成为门槛。
2. 实现旧进程、登录/开机变化和异常日志的受信任恢复/最终裁决。不能将只读拒绝、隔离或内存为空当作恢复。
3. 设备密钥签名回执、服务端持久验证、重复/迟到/离线处理和持久确认，之后才压缩记录并开放绑定、求值来源及 UI。
4. 按原规划继续 H02 精确 monitor/PnP/CCD 身份重建、新 LUID 重绑定和最终归档。H01 真实发布证书仍未取得，C03 继续最后处理。
