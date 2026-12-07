# S04：Windows 机器 producer 接线

日期：2026-12-07。承接 [原进程日志写入线程阶段](control-role-store-writer-2026-12-07.md)。本阶段完成了 Windows 服务 worker 的机器清理日志基础接线，但没有把 S04 的跨进程恢复、异常裁决或最终归档标记为完成。

## 已完成

机器清理日志固定使用 `%ProgramData%\chast\control-cleanup`。该目录与机器设置目录分开，不能从 policy JSON、viewer 请求或用户可写路径推导。服务安装事务和服务启动阶段会检查 `%ProgramData%\chast`，并由提升的安装器或 SYSTEM 服务创建/加固独立目录；运行时 journal 的 `open()` 只接受已经存在且 ACL 可信的根。

`chast-service --worker` 由 SYSTEM 服务从目标会话的 `winlogon.exe` 复制 SYSTEM token 启动。worker 的 `HostServerConfig::cleanup_coordinator_factory` 现在使用实际 host ID、证书 SHA-256 指纹和 `capture_control_cleanup_process()` 得到的 owner SID，打开固定机器根并创建唯一 `ControlCleanupCoordinator`。托盘保持服务管理客户端角色，不直接打开机器 journal，也不会因为 policy 或查看端参数获得机器目录写权限。

机器目录校验拒绝缺失、reparse、错误类型、未保护 DACL 和不受信任写权限。journal 仍保留自己的 writer lock、原进程固定写入线程、祖先锚点、完整帧链和 identity check；factory 打开失败时 HostServer 创建失败，不能回退到内存账本或用户目录。

## 验证

Windows Release 构建通过：`chast-host`、`chast-service`、`chast-host-control-test`。既有持久主机回归 `control_cleanup_source_host`、`control_cleanup_source_legacy_host`、`control_cleanup_host` **3/3 通过**，无失败或跳过。

这些回归仍使用测试提供的隔离加固目录，证明 HostServer 的持久准入、来源读取和后台收尾没有回归；本阶段没有在真实 SCM、SYSTEM 服务、ProgramData 生产目录或物理桌面上安装和运行服务，因此不能把它们解释为真实部署验收。

## 当前边界

机器 producer 已接到服务 worker，但受限 broker 尚未实现。托盘到服务的控制 IPC 仍只负责审批、状态、聊天和文件操作，尚未提供由 SYSTEM worker 代执行恢复 claim 的专用协议。跨 SID 重启后恢复、journal 异常最终文件的人工裁决、旧进程资源的可信重建、长期容量、签名回执及服务端确认仍未完成。

便携模式和没有服务的普通用户托盘继续不启用默认持久清理准入；它们没有机器 producer 身份。当前实现因此采取按启动角色区分的 fail-closed 策略：服务 worker 可使用机器 journal，其他 HostServer 入口没有 factory 时保持原有非持久路径和既有产品范围。

## 下一步

1. 为 SYSTEM worker 与交互托盘定义最小的受保护 broker 协议，绑定 host/runtime/session、请求序号、调用方 logon SID、worker PID/创建时间和一次性授权，不能把 journal handle 或旧数值 HANDLE 传给托盘。
2. 在独立 SYSTEM/交互用户环境验证 worker 崩溃、服务重启、会话切换、日志 writer lock、确认丢失和再次打开；同时验证另一 SID 不能接管 store identity。
3. 将完整 ClipboardStaging/HostServer 资源树、其他资源的恢复对象和异常日志裁决接到 broker，再补资源逐项终态、签名回执、服务端确认、绑定/UI 和 H02。
