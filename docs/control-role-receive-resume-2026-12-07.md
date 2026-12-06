# S04：原文件的独立授权、截断与写入接续

本页保留此前可写组件阶段及其独立验证。后续已增加实际发布、CRE3 清理和 FileReceiver/可配置 HostServer hook，当前范围及其仍待闭合的生产准入/原树裁决见 [恢复接收器发布阶段](control-role-receive-publication-2026-12-07.md)。下文“不授予发布”“接收器尚未接线”等按此前阶段理解。

日期：2026-12-07；基线 `61760d8` 加累计未提交工作区。承接 [新所有者申领与实际前缀核对](control-role-receive-recovery-2026-12-07.md)。本阶段新增实际可写句柄上的前缀重核、后缀截断、继续写入、新检查点、完整摘要和新所有者独立清理组件。Release 主机及相关回归已验证，范围如下。普通 FileReceiver、ClipboardStaging 和 HostServer 生产恢复入口尚未接线；S04/H02 总体继续推进。

## 两次授权与独立会话

只读 CRF1 不能充当写权限，其文件/哈希所有者完成清理后会 End 会话。`HostSecurity::authorize_receive_resume()` 要求原私有核对实例已 verified、cleaned，原准备/CRE1、全部新资源终态与原事务/父目录/借用/barrier 证据一致。再次真正验证新的 v2 签票、持有证明、当前角色、本地无人值守认证、host/account 和实际进程/SID/OS session；新 runtime/session 独立，保持原 offer 的大小、摘要和名称，采用已核对恢复代次的 offer。原只读票据无需延长为写权限。

CCJ1 opcode 14 `ReceiveResumeClaim` 在原 writer 队列中再次验权并 CAS 完整链点，一帧建立新 resource 64，把原 receiver/body/sidecar 的 fence 从已结束核对会话转到新接续会话。CRQ2 保存新授权、本次完整签票和原 CRF1/CRE1；重放要求前驱全部 verified、已 End，CRE1 明确前缀核对成功。并发只能一个新 owner 成功，普通原资源操作仍拒绝。申领不代表原文件/树已清理。

Staged/Written/Flushed 失败可在原链不变时重试同一授权。Published 确认丢失不给新 native authority，reconcile 保留唯一 fence；不确定申领的继续/人工裁决仍待，不能凭第二票据或旧数字句柄接管。未知原效果、不能确认 producer 退出或旧已退役记录不进入这条有限候选路径。

## 实际稳定对象与写入边界

恢复只读源和普通发送源此前共用 CFO6，但布局不同；恢复源已改为 CFO7/CFE7，普通发送源 CFO6 保持。新接续文件采用独立 CFO8/CFE8。新 resource 65 正文、66 旧 sidecar 各自拥有新 nonce/实际句柄，逐级固定父目录后相对 no-follow FILE_OPEN，核对原卷/FileId/创建时间和父身份，拒绝 reparse、替换和多硬链接。正文仅通过接续组件的私有工厂开启写数据权限；不授予删除或发布权限。句柄阻止并发写入/删除，旧 HANDLE 不采用。

在同一实际可写 HANDLE 上重新读取正文前缀并重建 SHA-256，同时重核实际 CRM1 完整字节与长度。CRH2/CRJ2 保存 Init/Update/快照 Final/Clear 的意图及原返回；快照 Final 不消费继续写入的哈希状态。CRP3 持久确认实际前缀和长度后，私有 gate 才接受 Truncate。

新增 `FileObjectApi::Truncate = 14`，旧 API 数值保持。实际 `SetFileInformationByHandle(FileEndOfFileInfo)` 和 `GetFileSizeEx` 两个返回分别保存，再确认 Flush，才公开已确认 offset。普通 source/temporary/staging 不接受 Truncate，接续文件也只能在精确前缀位置执行一次。前缀确认后关闭 Read/Seek；Write 必须连续、处于原 offer 长度内、当前权限仍有效。实际 Write 返回持久确认后才将完整原字节提交到新哈希；短写或任一确认失败关闭继续操作，保留未确认后缀和原返回。

新 `ControlCleanupReceiveResumeCheckpoint`/CRK2 关联新会话/文件/offer/代次、单调 ordinal、offset、SHA-256 与原身份/长度查询和 Flush 的 CRW1，不复制旧 native 序号。最终摘要同样要求实际长度、原 Flush 和新哈希匹配完整 offer，CRF2 保存后才公开成功证明。CRF2 尚不表示发布、交付、原树退役或服务端确认。

## 失败协调与清理

新 owner 自我保留，caller release 不丢失待清理状态。Read/Write/Truncate/Flush/Query 和 hash/evidence 的意图/结果确认丢失时，仅协调本实例已返回或 NotSubmitted 的原证据，不重新执行未知效果。独立预留允许在权限过期/撤销后清零哈希、逐个关闭正文/sidecar/父锚点，保存 CFE8、CRE2 后 End 新会话。原 receiver/body/sidecar、目录/借用/barrier 和原 session 继续 outstanding；不删除原数据，不伪造原物理义务完成。

## 验证记录

首次构建缺少 `<span>`；首次测试还发现 Truncate 没有进入普通效果编码列表，实际 API 因而未提交。失败日志均保留。修正后早期定向 **1/1（43.33 秒）**通过；该批早于实际 Query/Flush 关联和扩展故障覆盖，不能代替当前最终验证。此前失败/早期日志保留于 `test-temp/review-61760d8-20261207/recovery-grant/resume-*.log`。当前证据目录 `test-temp/review-61760d8-20261207/receive-resume/`：`final-rebuild.log` 保留首批主机及相关测试构建；首批相关回归 **13/14（530.84 秒）**，`related-tests.log`/`related-native-output.log` 保留多硬链接拒绝后新 owner 无法关闭句柄的一处真实失败，其余 13 项通过，无跳过。修复后 `cleanup-rebuild.log` 重建主机及相关测试成功；最终接续/文件 **2/2（122.10 秒）**通过，`final-tests.log`/`final-native-output.log` 无失败/跳过。`reviewed-tests.json` 保存首批命令与隔离 TEMP/TMP，`final-reviewed-tests.json` 保存最后两项。每批独立记录，不合并宣称一次 14/14 或完整 allowlist。

新增测试只操作自有隔离日志/文件、受控 producer 子进程及实际进程查询。覆盖 13 字节已确认前缀和未确认尾部、清理前不可申领、重复/并发申领、四个发布点、新身份/权限/PoP 拒绝、核对后的正文/CRM1/对象/硬链接变化、过期/撤权、实际写入/检查点/完整摘要，以及关键意图/原返回确认丢失和 caller release 后原 owner 清理重试。当前明确非破坏 allowlist **124 项**，没有运行完整 allowlist 或 Go/Flutter 全量。

`resume-regression-build.log` 与 `final-build.log` 保留一次私有工厂声明调整时的旧对象链接失败；强制重编其实现后最终重建通过。构建有 OpenSSL 3 低级 SHA 接口弃用、现有 DELAYLOAD 和测试运行库 LNK4098 警告；本阶段没有修改这些依赖。

没有真实 SetThreadToken、SCM/UAC、驱动/显示/重启、物理输入、剪贴板/OLE、壁纸/电源变更，没有打包、正式签名、安装、部署或 GitHub 发布。

修复多硬链接拒绝后的清理边界：新接续 owner 可以记录实际查询到的多硬链接身份来关闭自己已打开的 HANDLE；这不授予写权限。实际 start、前缀确认和 Query/Flush 检查点/最终摘要仍要求单链接。原有 source/temporary/staging 的授权条件没有改变。

## 后续边界

继续完成可信 FileReceiver/ClipboardStaging/HostServer 接线、新检查点持久重建及再次恢复、原文件发布和完整原树义务最终裁决、申领确认丢失及原未知结果处理。随后补其余资源、机器 producer/受限 broker、跨 SID/容量、签名回执/服务端确认、绑定/UI，再推进 H02 全部精确重建/归档。C03 仍最后；H01 缺真实发布证书/签名构建，不以测试签名代替。

代码与文档未提交、未推送，默认生产持久路径仍关闭；此处是可写接续组件，不表示可信续传产品、S04、H02 或总体功能完成。
