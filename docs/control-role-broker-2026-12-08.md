# S04：受保护 broker 异常路径验证

日期：2026-12-08。承接 [Windows 机器 producer 接线阶段](control-role-machine-producer-2026-12-07.md)。本阶段验证 broker v3 的协议边界和请求丢失语义，仍不把 S04 的恢复 claim、跨 SID 接管或真实服务验收标记为完成。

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

broker 现在是可验证的受保护请求入口，仍不是完整恢复协调器。它尚未实现：

- 恢复 claim、全部 participant 的原子接管和裁决 fence。
- worker 崩溃、服务重启、注销/登录和会话切换后的跨进程恢复。
- 另一 logon SID 的真实接管拒绝和真实双用户验证。
- 请求已执行但客户端完全断线时的产品级操作查询、幂等回执和 UI 状态恢复。
- grant 的产品级撤销、过期、跨 worker 持久状态和容量策略。
- 异常 journal 的人工裁决、完整资源树恢复和原事务最终归档。

## 下一步

1. 先使用 worker 的[只读恢复扫描状态](control-role-recovery-scan-2026-12-08.md)作为受保护 recovery request 的输入，恢复 claim 仍由 worker 自己创建和复核。
2. 在独立 SYSTEM 服务和交互用户环境运行 broker，验证 SCM 启动、worker 崩溃重启、服务重启、会话切换、writer lock、响应丢失和另一 SID 接管拒绝。
3. 将恢复 claim、participant 接管和异常 journal 裁决接入 broker；每个恢复资源必须保留独立的实际身份、Intent、Result、未知效果和终态证据。
4. 补完整 ClipboardStaging/HostServer 持久资源树、签名回执、服务端确认、绑定/UI，再评估是否开放默认生产恢复入口。
5. S04 闭环后继续 H02 虚拟显示精确恢复，并把 C03 历史查看端退出问题留在最后处理。
