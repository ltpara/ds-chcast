# S04：受保护 broker 异常路径验证

日期：2026-12-08，按本轮 S04 接线进展更新。承接 [Windows 机器 producer 接线阶段](control-role-machine-producer-2026-12-07.md)。本文同时记录 broker v3 的协议边界和恢复裁决 claim 的 worker 接入；跨 SID 接管、资源 participant 实际恢复和真实服务验收仍未完成。

本文的 participant 待办描述 claim 首次接线时的状态；后续完成的 ClipboardStaging/file tree participant 与 receiver/barrier terminal proof 见[文件树恢复记录](control-role-file-tree-recovery-2026-12-08.md)。当前执行顺序以[未完成工作清单](unfinished-work-2026-12-07.md)为准。

## 已完成

服务控制协议的首次连接仍要求未绑定 `Poll`。worker 为当前调用方发放一次性 token，并把 token 绑定到调用方 logon SID、host ID、证书指纹、host runtime、worker session、worker PID 和创建时间。后续请求必须带当前 worker epoch、连续递增序号和同一组身份值。

新增的 Windows 命名管道原始协议回归覆盖：

- 一次性 nonce 不能复用。
- 请求序号不能跳跃。
- 被拒绝的跳号不会消耗当前有效序号。
- 已接受的序号不能重放。
- 正确序号可以在一次拒绝后继续推进。
- 请求已由 worker 执行但客户端没有发送 ACK 时，后续正确序号仍可继续。
- worker endpoint 重启后旧 epoch 和旧 token 不能继续使用。
- worker 重启后会发放新的 epoch 和 token。
- `CleanupRetry` 的执行仍由 worker 自己完成，托盘不接触 journal 路径、journal handle 或旧数值 HANDLE。

原始回归客户端使用和生产客户端相同的 named pipe 访问掩码、消息模式和 overlapped I/O，避免只在高层客户端自动重连逻辑中验证协议。生产客户端的正常服务连接、审批、聊天、文件、目标路由和端点重启流程也继续由 `host_parity` 覆盖。

## 验证

Windows Release 目标 `chast-host-parity-test` 构建通过。完整 `host_parity` 为 **1/1（219.75 秒）**，没有失败或跳过；其中新增 broker 原始协议断言为 10 项。之前的持久主机回归 `control_cleanup_source_host`、`control_cleanup_source_legacy_host`、`control_cleanup_host` 已在本轮代码基线上通过 **3/3（71.50 秒）**。

本阶段的协议回归在同一 Windows 用户和测试 worker 内运行。它证明了序号、nonce、epoch、ACK 丢失和高层请求边界，但不能证明跨 logon SID、真实 SYSTEM worker、SCM 重启、会话切换或物理桌面环境的行为。

## 当前边界

当前已实现 worker 侧的完整来源重读、producer 实际退出观察、当前授权复核和唯一 `claim_adjudication()` 发布。`CleanupAdjudicate` 通过已认证 broker 传递显式 original session、密码、客户端 nonce、签名 ticket、host nonce 和 possession proof；worker 自己创建 owner context，并把成功 claim 保留在 coordinator。管理客户端获得本地 action ID，并通过同一 ID 的通知区分请求已排队、claim 已发布和 worker 拒绝；请求不会把 journal 或 native capability 暴露给托盘。

该 claim 只建立整事务 fence，不代表任何资源已恢复、participant 已接管或原事务已终态。尚未实现：

- 逐资源 participant 的重新验证、实际处置、Result/unknown effect 和独立终态。
- worker 崩溃、服务重启、注销/登录和会话切换后的完整跨进程资源恢复。
- 另一 logon SID 的真实接管拒绝和真实双用户验证。
- 请求执行后客户端完全断线时的持久操作查询、幂等回执及托盘 UI 状态恢复；当前 action ID 只提供在线本地通知。
- grant 的产品级撤销、过期、跨 worker 持久状态和容量策略。
- 异常 journal 的人工裁决、完整资源树恢复和原事务最终归档。

## 下一步

1. 扩展已接入的 ClipboardStaging/file tree proof 至多列表/代次、取消/撤权、后台调用和 successor 再次崩溃场景。
2. 在独立 SYSTEM 服务和交互用户环境运行 broker，验证 SCM 启动、worker 崩溃重启、服务重启、会话切换、writer lock、响应丢失和另一 SID 接管拒绝；当前协议测试仍是同一用户进程夹具。
3. 逐项接入其他资源 participant，并形成原事务及全部恢复 participant 的最终状态；不能把 claim fence 当成实际清理完成。
4. 增加持久幂等查询、设备签名回执、服务端确认、绑定和管理 UI，再评估是否开放默认生产恢复入口。
5. S04 闭环后继续 H02 虚拟显示精确恢复，并把 C03 历史查看端退出问题留在最后处理。

## 本轮验证

新增 coordinator 测试覆盖 worker 完整重建来源、全体 producer 退出、当前 ticket/proof 与 role serial 校验、原子 claim 持有、重复 claim 拒绝，以及无效 possession proof 在写入 fence 前拒绝。新增服务 broker 回归经生产 `ServiceControlClient` 编码 `CleanupAdjudicate`，确认无可用 coordinator 时 worker 安全拒绝并返回相同 action ID 的结果通知。

Release 构建目标 `chast-control-cleanup-receive-recovery-test`、`chast-host-parity-test`、`chast-service` 已通过。`control_cleanup_adjudication` 定向执行通过；`control_cleanup_admission` **1/1（39.36 秒）**通过；完整 `host_parity` **1/1（220.86 秒）**通过。恢复 session 回执上限统一为 journal 支持的 1024 条，单条消息仍受 512 KiB broker 限制。

本轮还未证明真实 SYSTEM/SCM、跨 SID、worker/服务崩溃恢复或任何真实 Clipboard/File participant 的资源效果；action ID/通知也不是持久操作状态。
