# S04：恢复接收器发布与可配置主机接线

后续新检查点持久重建见 [新接收检查点历史](control-role-receive-resume-history-2026-12-07.md)。本页记录发布/接线阶段当时的格式与批次，不代表后续 CRQ3 或再次恢复已经完成。

日期：2026-12-07；基线 `61760d8` 加累计未提交工作区。承接 [独立授权与可写接续](control-role-receive-resume-2026-12-07.md)。本阶段补齐实际恢复文件的发布确认、FileReceiver 接收器及可配置 HostServer 入口。普通准入仍拒绝原日志中没有可信所有者的未决事务，完整生产恢复入口尚未闭合；S04/H02 总体未完成。

## 发布与清理证据

正文 Resume 句柄增加原生 Rename 必需的 DELETE 访问权，但不开放 Delete 操作。只有实际接续 owner 的私有发布 gate 可在已确认完整 CRF2 摘要、单链接身份、精确长度/位置及最后原 Flush 后，提交同一父目录下的指定最终名称，固定 `replace=false`。不跨父目录，不覆盖已有文件，不采用新原始路径代替能力。

`CRN1` 绑定原 claim、正文准备、原 Rename 意图/返回、NTSTATUS/IO_STATUS、原序号、身份和最终名称。其确认之后再记录 `CRF3`，同时绑定 claim、完整 CRF2 和原生发布证据；只有 CRF3 的意图与结果都确认，才向接收器返回成功路径。CRF2 仍只表示完整摘要。

意图/原返回/CRF3 确认丢失时，不返回成功路径，不重复 Rename。文件可能已经改名，由同一保留实例协调实际已返回或 NotSubmitted 的结果，再关闭自己的句柄/父锚点和哈希。`CRE3` 分别保存摘要确认、发布尝试、公开发布确认、原生实际发布及原生名称观察，保留各证明摘要。清理观察按实际结果报告 Published、ResumePreserved 或 NoFiles；本实例清理完成不能代替原 receiver/body/CRM1/目录/借用/barrier 的退役。原树继续 pending。

## 接收器与原生操作边界

`IResumedFileReceive` 的构造仅允许实际 `ControlCleanupReceiveResume`，不可复制。transfer 库通过虚接口调用，不反向依赖 host 库，不从公开布尔值或序列化证明构造权限。`FileReceiver::create_resumed()` 只接受精确 offer、原父目录、单次绑定、允许 resume 且禁止 overwrite；不另外创建 legacy 文件或哈希。

Start 的实际前缀重核/截断/Flush 确认后才公开 offset；Write、独立新检查点及完整摘要委托给同一个实际 owner，原 `FileReceiveCheckpoint` 不能冒充新恢复检查点。Finish 经过 CRF2、再次取消检查、原生 Rename、CRF3 和再次取消检查才返回路径。接收器退出后仍可读取及重试原实例的独立清理观察。

最后补齐接收器的剩余磁盘空间规则：Start 确认实际 offset 后，按未接收字节检查原父目录所在卷的可用空间，并保留与普通接收相同的 64 MiB 下限；空间查询失败、越界或取消时独立收尾，不向调用者公开 offset。不能把原已存在前缀按全文件再次计算，也不能因使用恢复 owner 而省略空间规则。

修复同一父目录末尾分隔符的正常拼接被误判为不同目录的问题。父目录仅在词法规范化并去除末尾空组件后比较，实际 native 仍重新固定原父身份，不放宽目标目录或链接限制。

取消回调和关闭标记只能追加拒绝条件。普通 native 操作在 Intent 持久确认之后、实际 API 提交之前，再核对取消/关闭状态与当前密封授权；哈希及逻辑证据也在其意图确认后重查。Intent 写盘期间取消，不提交 Truncate/Write/Rename，清理按 NotSubmitted 协调。清理预留不依赖已经过期的普通授权。

另外修复只读 verifier 与可写 resume 两处 Retire 首帧确认丢失后的重复退役：先核对精确会话、资源和准备证据；Open 才提交 Retire，已落盘的 Retiring 接续原清理，其他终态拒绝。不会重复写入已经持久确认的 Retire。

## 可配置主机入口的实际范围

`HostServerConfig::file_receive_resume_factory` 接收实际 `ControlCleanupAdmission::context()`、本次接收选项和 clipboard 标志，仅返回密封 owner。主机核对 store/host/SID/进程创建/OS session/account/revision/serial/connection；恢复 runtime/session 必须独立于普通连接会话。当前连接必须具备 FileTransfer 和 Clipboard 两项能力；现有 files-only 模式仅授予 FileTransfer，因此不满足本条恢复授权。配置恢复工厂后拒绝/异常/身份不符均返回错误，不回落到 legacy resume。

主机保留拒绝及 Start 失败的原 owner 清理观察；成功接续的每个上传 chunk 之后提交新检查点，完整摘要及 CRF3 成功后才发送上传成功结果。此入口未配置在默认生产启动器中。

真实 loopback 测试使用同一 host/account 身份下的两个独立自有日志，分别验证普通连接和恢复参加者。这只验证可信 hook 的连接绑定和实际上传链，不证明已解决同一机器日志里的原事务准入阻塞。现有协调器仍拒绝无法恢复的旧 owner；还需要机器 producer/受限 broker 的恢复专用准入与完整原树裁决。

ClipboardIncoming 为新列表创建的新 root 不能接管旧 root；当前精确父目录和禁止 overwrite 的限制会拒绝这类冒认。完整 ClipboardStaging 持久树、旧列表独立发布退出和最终退役继续待实现。

## 验证记录

证据目录：`test-temp/review-61760d8-20261207/receive-publication/`。各批次分开记录，不合并成一次全部通过。初始 `reviewed-tests-01.json` 因 label 拼写错误为空，已补 `reviewed-tests-corrected-01.json`；实际首批执行的四项均带 reviewed label。最后选择分别保存在 `final-reviewed-tests.json` 和 `space-reviewed-tests-06.json`，完整 `full-reviewed-selection.json` 核对 126 个已审阅注册项。

- `build-01.log`：Release 主机、恢复测试和普通文件传输测试构建成功。首批四项 **1/4（161.56 秒）**，`tests-01.log`/`native-output-01.log` 保留目录末尾分隔符造成的接收器失败，以及只读恢复/可写接续各一处进程总句柄数断言失败。后两项没有清理错误文本；添加诊断后串行复核未重现，不能宣称已证明其根因。
- `build-02.log` 后三项恢复/接续/发布 **3/3（189.57 秒）**通过，分别 36.41、105.40、47.72 秒；该批早于 HostServer 接线与测试夹具扩展。`tested-inputs-01.json`/`tested-inputs-02.json` 保存各自当时源码和二进制摘要，不代表当前工作区。
- `build-03.log` 构建新主机入口成功。`host-tests-03.log` 保留 **0/1（0.89 秒）**：测试把原 TLS 指纹改成小写后用于要求精确匹配的 existing identity 查询，未替换证书。
- `build-04.log` 后 `host-tests-04.log` 保留 **0/1（69.41 秒）**：夹具等待函数重复消费一次性应答、正向使用仅文件权限的模式，最后一个用例因前面等待而票据过期。随后修正等待、每个场景的固定时钟和模式，并以 atomic shared_ptr 发布测试 owner。
- `build-05.log` 后实际主机入口 **1/1（13.97 秒）**通过，`host-tests-05.log`/`host-native-output-05.log` 覆盖单/多会话正向 QUIC suffix/FIN、实际新检查点/摘要/Rename/CRF3/独立清理，以及另一连接、可信工厂拒绝和缺权限拒绝。所有场景都保留原树 pending。

`final-tests.log`/`final-native-output.log` 的七项相关串行回归 **7/7（264.96 秒）**通过：恢复 37.09、接续 104.18、发布 47.81、持久源主机 14.42、legacy 源主机 1.87、持久主机准入 58.81、普通文件传输 0.77 秒。普通 file_transfer 三条符号链接子检查因本机无法创建链接而跳过，其余无失败/跳过。该批早于最后剩余空间检查，保留在 `tested-inputs-05.json`，不代替之后的当前源码证据。

最后 `build-06.log` 重建主机/恢复测试成功；`space-tests-06.log`/`space-native-output-06.log` 发布与实际主机 **2/2（61.98 秒）**通过，分别 48.14、13.83 秒，无失败/跳过，最后产品源码未再修改。各批独立记录，不合并为一次 8/8 或完整 allowlist。当前源码/二进制/五个保留产物及冻结日志摘要见本证据目录 `tested-workspace.json`；没有运行完整 allowlist 或 Go/Flutter 全量。明确非破坏 allowlist 现为 **126 项**。测试只操作隔离文件/日志、受控 producer 子进程、实际进程/token 查询、loopback，以及合成媒体/剪贴板/输入边界。TLS 使用现有本地 Chast 身份，不创建或替换证书；这不是 H01 的正式发布签名证书。

构建保留现有 OpenSSL 3 低级 SHA 弃用、DELAYLOAD、MSVC 运行库 LNK4098 及既有 getenv 警告，本阶段没有更换依赖。

没有真实 SetThreadToken、SCM/UAC、驱动/显示/重启、物理输入、真实剪贴板/OLE、壁纸或电源修改，没有打包、正式签名、安装、部署或提交/推送。

## 后续顺序

继续新恢复检查点的持久重建/再次恢复、申领确认丢失和未知原效果裁决、原树最终退役/归档、完整 ClipboardStaging 树及机器 producer/broker 恢复准入。其余逐资源持久身份、跨 SID/容量、签名回执/服务端确认、绑定/UI 继续保持；然后推进 H02 全部精确重建与源事务最终处置/归档。C03 最后，H01 缺真实发布证书与签名构建，不用测试签名代替。默认生产持久入口关闭，代码和文档未提交。
