# S04：带角色修订的签票与原生主机执行

日期：2026-12-05；基线 `d47d584` 加当前工作区，账号 schema 仍为 v34。承接 [角色存储/API](control-role-storage-api-2026-12-05.md)，本阶段将角色约束接入实际签票，并实现原生主机的签名策略校验、准入/续票及按账号关闭旧会话。服务器策略投递、agent 持久化、回执、解绑墓碑及完整绑定 UI 仍待接线；未开放绑定激活 API，不表示 S04 已完成。

后续服务端已推进至 schema v35，增加完整持久策略、撤销历史和注册回复签名投递；票据改用 canonical Revision/权限上限，解绑后仍携带 v2 修订。agent 尚未处理新增注册字段，完整链路与回执仍待。最新范围见 [服务端策略阶段](control-role-policy-delivery-2026-12-05.md)；本页其余内容按签票/原生阶段保留证据。

## 签票路径

普通账号签票会从同一个 SQLite/PostgreSQL 读事务取得账号状态、设备准入、账号/设备权限上限和角色/绑定快照。现有设备所有者例外仍按当前注册表身份检查，角色限制仍然裁剪所有者的票据；应急访问保留原有单独权限与审计路径，并明确作为 break-glass 不求值 Control Role，审计带 `control_roles=bypassed(break-glass)` 标记（见总契约审查修复一节）。

存在角色绑定时，票据使用 **access-ticket v2**：在两个权限/策略 u32 字段后增加非零的 32 字节 `ControlRoleRevision`，并使用独立 `chast-access-ticket-v2\0` 签名域。修订来源于固定全能力求值的账号/设备作用域摘要，包含角色与绑定 incarnation；全局写序号不是会话撤权标识。

实际签出的权限仍是查看端原始请求与角色、账号、设备上限的交集。求值中的全能力请求只用于计算角色上限，不能代替用户请求或本机同意。角色 enable 不自动增加票据中未请求的权限；偏好启用的客户端应用尚未接线。

无绑定账号继续使用原 **v1** 布局和签名域，固定向量保持逐字节一致。v2 空修订、截断、未知版本和伪造签名均拒绝。旧主机只理解 v1，会明确拒绝 v2；没有降级开关或通过重新解释字节忽略角色限制。绑定落在未受管设备时，签票返回冲突，lookup 也拒绝这一不支持的配置，不静默改走本地认证。

`/v1/access-tickets` 增加实际 `permissions` 和可选 `control_role_revision` 元数据；lookup 的票据也提供该修订。权限与修订仍以签名票据为准，不从界面文案推断授权。

## CRP1 签名角色快照

新增 Go/C++ 一致的 `CRP1` 二进制格式：固定头、Ed25519 算法/保留位、issuer/kid/host ID、u64 serial、i64 签发时间，以及按 subject 严格排序的记录。每条记录包含 subject、32 字节修订、enable/disable 掩码和显式权限上限。已签名数据上限 128 KiB、最多 512 个 subject；重复/无序记录、未知权限位、矛盾三态、空修订或尾随数据拒绝。

签名域为 `chast-control-policy-v1\0`，与 v1/v2 票据均分离。主机使用管理员配置的访问票据 issuer 公钥验证它，并检查精确 host ID。签名策略不是访问票据，不能作为凭据用于登录或续票。

策略作为 `control_policy` base64url 字段放在受管状态 JSON 中，主机在准入和续票时独立验签。已知策略序号不回退，同序号内容矛盾拒绝；同一状态被重新签名、时间或轮换 kid 变化而记录相同时可以接受。已知 subject 必须保留撤销墓碑，不能通过从完整快照中省略记录来恢复 v1 权限。

当前回退保护在共享 HostSecurity 对象存活期间生效，同设备/issuer 的配置刷新不会清除它。跨进程的可信高水位、墓碑生成和恢复需与 agent 持久化一起完成；不能将一个旧但有效的签名文件当作已经证明最新状态。

## 主机执行与真实会话

v2 票据必须匹配当前 subject 的签名角色修订。缺策略、策略不可读/验签失败、旧修订均拒绝；已知绑定 subject 不能使用 v1 绕过角色。策略的权限上限还要与主机配置、Hello 请求和本地审批取交集；输入被移除时，需要输入的 OS-login/block-input 能力一起移除。

续票检查同一账号、客户密钥、主机挑战及当前角色修订。本机审批返回后再次检查角色，进入媒体/文件/控制循环前也重检，避免审批期间旧角色继续启动工作。

新增 `HostServer::apply_control_policy`：调用者须先持久化同一份签名快照，主机拒绝与已保存状态不一致的通知。共享策略验签后，每个已建立会话使用自己的 subject 和角色修订核对，旧修订只请求关闭对应会话。返回 true 表示快照已校验并发出必要的关闭请求，**不是受签名的应用回执或所有资源已清理的证明**。

真实双账号 QUIC 文件会话测试验证：Alice/Bob 同时连接；更新 Bob 后 Bob 关闭、Alice 保持；Bob 使用新任务 ID 但旧角色修订重新连接，明确因角色修订拒绝，避免把 replay/capacity 拒绝误当成角色执行证据；之后更新 Alice 才关闭 Alice。该测试直接用测试密钥签名、写入状态文件并调用原生主机接口，未经过 Go 服务端→agent 自动投递，不能作为完整链路验收。未安装服务、驱动或执行物理输入。

另补真正的异步审批竞态：真实 QUIC v2 请求在本机审批回调内暂停，测试确认尚未启动会话；此时只持久化更高序列/新账号修订的撤权策略，刻意不调用主机策略通知，再返回同意。主机审批后独立重读策略并明确拒绝旧修订，没有记录成功审批或启动文件工作。使用 promise 同步实际回调状态，不依赖固定延迟模拟审批期间发生变化。

## 验证与证据

Go v1 固定向量保留，新 v2/CRP1 向量冻结在 `server/internal/acl/testdata/control_policy_vectors.json` 与 `tests/control_policy_vector.h`。C++ 同时验证 Go 签名，并反向重现完整 envelope/signature，补齐跨语言字节格式证据。

原生 `access_ticket`、`host_security`、`host_settings`、`host_ticket_lease` **4/4 通过，26.55 秒**；汇总 `build/code-review-2026-12-05/controlrole-native-runtime-verified-tests.log`。新策略签名、单账号隔离、缺失策略、v1 绕过、本地密码认证、续票和精确持久状态检查均有定向回归。之后新增异步审批撤权用例，`host_ticket_lease` **1/1 通过，18.01 秒**；包含原双账号断言和新增审批断言的完整日志已另存 `controlrole-approval-assertions.log`，构建/汇总见 `controlrole-approval-build.log` / `controlrole-approval-test.log`。这一项是重新验证同一 CTest 项，不累加为第五项。

当前 Go 全量与 vet 通过，日志 `go-controlrole-ticket-full.log` / `go-controlrole-ticket-vet.log`。隔离 PostgreSQL **9 项顶层通过，0 失败/跳过/残留 schema**，包括新增实际 v2 签票回归；目录 `build/postgres-console-20261205-152620-dfb08293/`，汇总 `controlrole-wire-postgres.log`。这 9 项不与此前 33/8 项累加为不同验收项。

Release 主机/服务已重建，Flutter Windows Release 构建通过（288.0 秒）。默认 v1 Flutter 双标签联测 **71.13 秒通过**，涵盖三个关闭/重连周期、兄弟标签存活、真实关闭失败回滚、快捷键/辅助功能和精确连接断开回执，目录 `build/native-runtime-controlrole-msaa-verified-20261205/run-3262396657/`，日志 `controlrole-legacy-client-msaa-verified.log`。该轮有附加诊断器，未复现历史 C03 异常退出。Dart 源码未变化，不重复以新次数替代此前 Flutter 测试证据。

兼容联测先有一轮 104.37 秒失败：脚本连续发字符后立即提交，截图显示令牌只输入部分内容，真实握手报令牌无效。首次改用 UIA 字段读回又因 Flutter 使用 MSAA 而在提交前失败（9.95 秒）。最终 harness 通过 MSAA 确认字段焦点并逐字符等待精确前缀，完整字段确认后才连接；新增证据 JSON 只记录期望长度与匹配结果，未写入令牌值。原连接、关闭及失败注入断言保留。前两轮日志分别保留为 `controlrole-legacy-client-acceptance.log` / `controlrole-legacy-client-input-verified.log`，不归因为角色协议或 C03 产品退出。

已生成当前开发候选 `build/offline-candidate-controlrole-20261205/chast-0.1.0-setup.exe`，49,196,503 字节，SHA-256 `3e7b1bb2da9164890cd78517dd422b8cebf20a3497b73b0dea7a9bbd418e3006`；18 个嵌入文件的 allowlist、CRC 和完整字节与当前 Release 输入一致。单独服务端 `build/code-review-2026-12-05/chast-server-controlrole-ticket-v34.exe` 的 SHA-256 为 `970cc0fc1ae32914ae693e2ca5b8beab417ef4f880d6e9507c3e455b3c75df12`。未实际安装、部署或正式签名；没有 H01 manifest/虚拟显示驱动。哈希、验证范围和 S04 未完成边界记录在候选目录的 `candidate-evidence.json`。此前两个服务端/客户端候选均早于本阶段，不能用其旧哈希表示当前实现。

## 下一阶段与完成边界

1. 服务器生成并投递完整签名快照，持久记录已绑定 subject 的墓碑和状态序列；所有影响快照的变更在同一事务中更新。
2. agent 在注册、事件、重启和恢复中保留/验核签名策略，防止普通设备策略刷新删掉角色字段，且不能用未经验证的高序号阻止合法恢复。
3. 主机缓存、关闭请求、实际资源释放和后台回执分别记账；管理台只有取得匹配修订的证据才显示已应用。
4. 验证主机支持和 pin 配置后开放绑定激活 API，接通绑定 UI 与允许覆盖的客户端偏好。补齐断网/重启、策略撤回、删用户、跨实例、旧主机和真实双机验收。

这些工作仍属于当前目标，不能用本阶段通过的签票和原生回归替代完整 S04 交付。C03 历史退出和正式发布私钥接入等其余目标项保持原状态。
