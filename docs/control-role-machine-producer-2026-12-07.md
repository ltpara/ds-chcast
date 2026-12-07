# S04：Windows 机器 producer 接线

日期：2026-12-07。承接 [原进程日志写入线程阶段](control-role-store-writer-2026-12-07.md)。本阶段完成了 Windows 服务 worker 的机器清理日志基础接线，并继续接入了一个受保护的托盘到 worker broker 入口；这仍不等于 S04 的跨进程恢复、异常裁决或最终归档完成。

## 已完成

机器清理日志固定使用 `%ProgramData%\chast\control-cleanup`。该目录与机器设置目录分开，不能从 policy JSON、viewer 请求或用户可写路径推导。服务安装事务和服务启动阶段会检查 `%ProgramData%\chast`，并由提升的安装器或 SYSTEM 服务创建/加固独立目录；运行时 journal 的 `open()` 只接受已经存在且 ACL 可信的根。

`chast-service --worker` 由 SYSTEM 服务从目标会话的 `winlogon.exe` 复制 SYSTEM token 启动。worker 的 `HostServerConfig::cleanup_coordinator_factory` 现在使用实际 host ID、证书 SHA-256 指纹和 `capture_control_cleanup_process()` 得到的 owner SID，打开固定机器根并创建唯一 `ControlCleanupCoordinator`。托盘保持服务管理客户端角色，不直接打开机器 journal，也不会因为 policy 或查看端参数获得机器目录写权限。

机器目录校验拒绝缺失、reparse、错误类型、未保护 DACL 和不受信任写权限。journal 仍保留自己的 writer lock、原进程固定写入线程、祖先锚点、完整帧链和 identity check；factory 打开失败时 HostServer 创建失败，不能回退到内存账本或用户目录。

## 验证

Windows Release 构建通过：`chast-host`、`chast-service`、`chast-host-control-test`。既有持久主机回归 `control_cleanup_source_host`、`control_cleanup_source_legacy_host`、`control_cleanup_host` **3/3 通过**，无失败或跳过。

这些回归仍使用测试提供的隔离加固目录，证明 HostServer 的持久准入、来源读取和后台收尾没有回归；本阶段没有在真实 SCM、SYSTEM 服务、ProgramData 生产目录或物理桌面上安装和运行服务，因此不能把它们解释为真实部署验收。

## 受保护 broker（2026-12-07）

控制协议已升级到 v3。交互托盘首次只能发送一次未绑定的 `Poll`，由 worker 发放一次性 broker token；后续请求必须携带连续请求序号、当前 worker epoch、调用方 logon SID、host ID、host 证书 SHA-256 指纹、host runtime ID、worker session、worker PID 和 worker 创建时间。worker 同时核对 named pipe 的服务端身份和客户端 impersonation token，拒绝未知或重复 nonce、token 错误、序号跳跃/重放、epoch 过期、runtime/session/PID/创建时间变化以及另一 logon SID。

托盘只得到身份快照和受保护的 `CleanupRetry` 请求入口，不得到 journal 路径、journal handle、旧数值 HANDLE 或 native resource capability。worker 收到请求后在自己的 host 线程触发已有清理协调器重试，并向托盘返回当前 retained 数量；这个返回只证明请求被 worker 接受，不证明所有资源已恢复。

Release 构建目标 `chast-host-parity-test`、`chast-service` 和 `chast-host-control-test` 已通过。完整 `host_parity` 为 **1/1（220.03 秒）**，持久 HostServer 回归 `control_cleanup_source_host`、`control_cleanup_source_legacy_host`、`control_cleanup_host` 为 **3/3（71.50 秒）**。本轮还修复了服务端读取客户端令牌时先检查空句柄的连接缺陷，并放宽了合法 Session 0 的响应解析；定向和完整回归均已覆盖。

## 后续 broker 验证状态

2026-12-08 已补充原始 Windows 命名管道协议回归，覆盖 nonce 复用、序号跳跃/重放、拒绝后的正确推进、真实 `CleanupRetry` 请求在 ACK 丢失后的继续执行，以及 worker endpoint 重启后的旧 token/epoch 拒绝。完整 `host_parity` **1/1（219.75 秒）**通过。详细记录见[受保护 broker 异常路径验证](control-role-broker-2026-12-08.md)。

## 当前边界

broker 基础身份绑定和清理重试入口已经接入，但它还没有实现恢复 claim、跨 SID 重启恢复、worker 崩溃后的全事务接管、服务重启后的恢复、异常 journal 的人工裁决、旧进程资源的可信重建、长期容量、签名回执及服务端确认。当前 grant 只在 worker 生命周期内由容量上限淘汰，尚未有面向产品的显式撤销/过期和跨进程恢复状态机。

便携模式和没有服务的普通用户托盘继续不启用默认持久清理准入；它们没有机器 producer 身份。当前实现因此采取按启动角色区分的 fail-closed 策略：服务 worker 可使用机器 journal，其他 HostServer 入口没有 factory 时保持原有非持久路径和既有产品范围。

## 下一步

1. 为 broker 补序号重放/跳跃、旧 token、epoch 变化、worker 重启、请求已执行但响应丢失和 grant 淘汰的独立回归，并决定产品级 token 撤销/过期策略。
2. 在独立 SYSTEM/交互用户环境验证 worker 崩溃、服务重启、会话切换、日志 writer lock、确认丢失和再次打开；同时验证另一 SID 不能接管 store identity。需要真实 SCM/SYSTEM 和双用户证据，不能用当前同进程测试代替。
3. 实现恢复 claim、participant 接管和异常 journal 裁决，把完整 ClipboardStaging/HostServer 资源树及其他资源恢复对象接到 broker，再补资源逐项终态、签名回执、服务端确认、绑定/UI 和 H02。
