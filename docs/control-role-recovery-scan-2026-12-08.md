# S04：worker 恢复扫描状态

日期：2026-12-08。范围限定 Windows。本文记录恢复 claim 接入前的只读阶段，承接[受保护 broker 验证记录](control-role-broker-2026-12-08.md)。本阶段没有创建恢复 claim、修改原事务 journal、调用文件/剪贴板/设备 API，也没有把 journal 路径、句柄或 native capability 暴露给托盘。

## 本阶段交付

`ControlCleanupCoordinator::recovery_status()` 由 worker 自己读取完整的持久 journal，并重建未完成 original lineage。它使用现有的 `ControlCleanupRecoveryLineage::read()` 和 `ControlCleanupRecoveryProducerSet::observe()`，输出以下状态：

- pending lineage、session、resource 和 effect 数量；
- abandoned resource 数量；
- journal 是否可读、完整扫描是否成功；
- producer 退出观察是否完整，以及所有 producer 是否已经实际退出；
- 是否存在未决 native effect、PID reuse 或扫描错误；
- 是否满足后续恢复授权/申领的基础条件。

仍由当前 coordinator 保留的 live owner 不会被重复计入 restart recovery。没有当前 owner 的未完成 root 才进入扫描；producer 仍存活、访问被拒绝、超时或无法证明退出时，扫描可以完成，但 `recovery_ready` 保持 false。未知 effect 只作为状态事实保留，不被解释为成功、NotSubmitted 或已清理。

状态在 coordinator 内缓存最多一秒。新 admission 和 retry/prune 会失效缓存，避免 service broker 的常规轮询在每次 250 ms 查询时重复读取完整 journal 和执行进程观察。

## broker 和管理端

worker 在 service broker 的正常回执中增加只读恢复状态。托盘只能看到计数、布尔状态和错误文本，不能提交 lineage、producer proof、journal 路径、数值 HANDLE 或资源 capability。`CleanupRetry` 仍然只触发 worker 自己的 coordinator；本阶段没有把 recovery claim 接到该命令上。

## 验证

Windows Release 构建通过：

- `chast-control-cleanup-admission-test`；
- `chast-host-parity-test`；
- `chast-service`。

定向回归：

- `control_cleanup_admission` **1/1，34.23 秒**，新增空 journal 与 live owner 的只读扫描断言；
- `host_parity` **1/1，219.01 秒**，覆盖现有 broker、ACK 丢失、序号/epoch/token 边界及新增回执字段解析。

这些结果仍是隔离测试和同一 Windows 用户环境。没有证明真实 SYSTEM/SCM 重启、worker 崩溃后的生产恢复、跨 logon SID、注销/登录、会话切换或真实资源接管。

## 下一步

1. 在 worker 内增加受保护的 recovery request，输入只允许当前 broker 已认证的 ticket/proof 和显式恢复目标；worker 自己重新验证 HostSecurity、当前 role revision、policy serial、票据时限、owner SID、实际 process identity 和 producer exit evidence。
2. 将 `claim_adjudication()` 接入 worker recovery coordinator。要求完整 lineage、全部 producer 退出、当前授权和 writer chain CAS；claim 发布确认丢失时只能重新扫描/reconcile，不能返回或复用不确定的 process-local capability。
3. 先接入一种完整资源 participant，优先 ClipboardStaging/file tree，验证独立句柄、原 parent identity、Intent/Result/unknown effect、Close/Delete/Retire 和独立终态。
4. 再覆盖其余资源、原事务/participant 终态、签名回执、服务端幂等确认、绑定/UI，并在这些条件完成后再考虑默认生产恢复入口。

S04、H02 和正式 Windows 服务验收仍未完成。真实签名证书缺失继续阻塞 H01 正向验收，不用测试签名替代。
