# S04：命名子目录与原文件树

日期：2026-12-06；基线 `61760d8` 加未提交工作区。承接 [父子借用阶段](control-role-tree-lineage-2026-12-06.md) 和 [暂存寿命阶段](control-role-staging-lifetime-2026-12-06.md)。本阶段补齐原目录组件和 admission 的命名子目录能力；实际 ClipboardStaging/HostServer 持久文件树及接收器仍待接线。

## 行为与归属

`prepare_directory()` 可以在原父目录计划下固定一个安全名称。名称在 factory 之前交给 typed journal 保存；factory observer 或准备帧即使换成另一个合法名称，也会在 native Create 之前被拒绝。根目录仍使用原 nonce 名称，命名子目录只允许借用原父 HANDLE，不能通过外部绝对路径打开已有目录。

原 native 创建仍采用相对父 HANDLE 的 `FILE_CREATE` 和 `OBJ_DONT_REPARSE`，结果、实际创建句柄及身份分别确认。名称存在，包括大小写等价的名称，都会失败；失败对象只退役自己的计划和原借用，没有删除、替换或接管已有条目的权限。需要复用目录时，后续树构建器应查自己的原对象表；不能把磁盘上同名条目认作本代目录。

名称校验复用现有单组件文件名规则：拒绝路径分隔符、冒号、控制字符、DOS 保留名、尾部点或空格、超过 255 个 UTF-16 单位及无效代理对。接收链路继续负责先做协议名称清理。Unicode 和有效代理对可以原样保存。

命名父目录也能给其原子目录或文件提供独立借用。父目录仍等待实际 child native 证明、未使用的原计划及已确认的原借用归还。带暂存 lifetime barrier 时，即使子目录为空，也不能在本代退出证明持久确认前删除。

## 持久格式

- `CDA4`：scope、原资源 nonce、是否带 barrier、完整原父借用、可选原 barrier 引用、原进程/父路径及精确请求的单组件名称。该版本专用于命名子目录，没有独立重开的父锚点。
- `CDE4`：原资源 nonce、带长度的完整原 `CDE2` 或 `CDE3` native/lineage 证明，以及完整原 `CDA4` 准备帧的 SHA-256。准备帧摘要关联名称、父对象和本代 barrier。
- `CLT1` 的归还继续分别关联原准备与原终态的摘要；借用读取器接受命名父/子目录，但文件准备不会被误认作命名目录。`CTT1`/`CTT2` 继续按原 ID/nonce 聚合，不以相同名称替代另一代义务。

不带请求名称的旧 `CDA1`/`CDA2`/`CDA3`、`CDE1`/`CDE2`/`CDE3` 编码和行为保持。

## 验证与失败记录

日志位于 `test-temp/review-61760d8-20261206/`。仅操作自有隔离文件/目录、合成平台 callback 和本地 QUIC。

- `named-tree-first-build.log`：Release 主机、树和暂存寿命构建成功。
- `named-tree-first-tests.log` / `named-tree-first-full-output.log`：首轮树项失败，76.32 秒。故障夹具在补存原 Create 结果时又开启了已解除的故障，使两处恢复断言持续失败。原结果补存本来就应再次调用观察器；修正夹具为只在首次 Create 返回时开启故障，保留原 native 调用次数和所有断言。
- `named-tree-corrected-build.log` 构建成功；`named-tree-corrected-tests.log` / `named-tree-corrected-full-output.log`：树项 **1/1（54.59 秒，单项 54.55 秒）**通过，没有失败或跳过。
- 最后将 `CDE4` 写成带长度的原证明封装，并追加逐原准备摘要检查；`named-tree-final-build.log` 的 Release 主机及九个相关测试可执行文件重建成功。`named-tree-final-tests.log` / `named-tree-final-full-output.log`：目录、文件、树、暂存寿命、admission、clipboard_staging、display_subscriptions、host_control 和 host_ticket_lease **9/9（178.23 秒，两个独立测试并行）**通过，完整输出无失败或跳过。此前单项为中间证据；重叠批次不累加。

新增用例实际创建 Unicode/代理对嵌套目录，写入原子文件，验证大小写冲突保留原对象，逐层确认原 native 清理及借用归还。另覆盖不安全组件/命名根拒绝、factory 更换合法名称、空目录本代 barrier，以及 Written/Published 下准备、Create 意图和 Create 原结果确认丢失的六个组合。实际创建结果只补存，未提交的原计划不执行 Create。

明确 CTest allowlist 仍为 **110 项**，没有执行整个集合。`named-tree-static-checks.log`：48 个新增文本文件、13 份变更文档的 127 条本地链接检查通过，五个原探针/测试产物 SHA-256 未变，`git diff --check` 通过。源码与文档未提交、未推送，没有新打包、签名、安装或部署。

## 接下来的接线

命名组件已经具备，下一步应在实际树构建器中维护本代原目录表，再接收原 transfer/generation/offer digest 与最终名称绑定、receiver、sidecar/resume、reader/哈希/访问 token 的逐原资源观察。接收调用退出与仍由暂存 owner 持有的原文件 HANDLE 必须分别证明，避免 barrier 等待自身受保护文件关闭而形成循环。

随后完成实际 ClipboardStaging/HostServer 持久树，继续 S04 机器 producer/受限 broker、跨进程恢复及授权裁决、签名回执/服务端确认与压缩、绑定/UI，再做 H02 精确重建和所有源事务最终归档。默认生产持久路径仍未启用，S04/H02 整体未完成，其余功能台账范围保持，C03 继续最后处理。H01 缺少真实发布证书和签名构建，不以测试证书替代。
