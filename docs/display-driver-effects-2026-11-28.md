# 安装停止移除的迟到设备效果交接

日期：2026-11-28；分支：`codex/complete-workspace-2026-11-20`；基线 HEAD：`971f841`；未提交/推送。

承接[安装卸载监督和失败顺序](display-driver-lifecycle-2026-11-28.md)。此前独立安装器监督只等待进程树退出；之后才显现的设备变化、调用方退出后的效果查询没有恢复者继续负责。本轮把设备效果确认交给同一个独立监督进程。

## 行为

- 新增 **CDE1** 继承内存日志，记录单个 install/stop/remove 命令的完整 PnP 基线、命令类型、执行阶段和终结观察。日志先交给 `chast-display-guard --installer-driver`，收到 ready 才允许启动命令。
- 执行意图、进程树结束、设备效果确认分别记录；Job 的 `TotalProcesses=0` 才证明未启动，退出码或等待时长不能代替这一证据。守护 ready 前父端退出也不能造成额外驱动命令。
- 安装等待原本不存在的驱动变为一个注册的适配器且没有未请求的显示器；停止等待原适配器清单与注册保持、显示器消失，并通过 `CM_Locate_DevNodeW` / `CM_Get_DevNode_Status` 确认原适配器不再处于 `DN_STARTED`；移除等待适配器、注册及显示器全部消失。读取失败、多个新增适配器、停止过程中设备身份改变等均继续 pending。
- 确认前后核对两次完整清单，拒绝混合不同时间的 PnP 观察；这仍不构成操作系统原子事务，也不证明外部程序没有同时执行相同命令。
- 进程树已结束但效果未确认时，helper 继续持有包锁、拓扑能力和新的 Local pending 标记。已有 `display_installer_idle`、能力申请/共享及只读占用查询也检查该标记，因此旧恢复者不能因为 Job 已空便先恢复显示，新操作也不能越过它。
- 调用方等待效果最多 60 秒；超时返回失败，helper 继续等待。父端正常退出或崩溃后，已交接的观察继续；helper 只读取状态，不写显示、不自动追加 remove 或补偿命令。
- 非零命令退出也可能已经有部分效果，仍需等待确认后释放；返回的命令退出码保持原值，生命周期顺序函数仍据此停止后续命令。单独 helper 退出码 0 不等于完成，父端还必须读到终结字段。
- 网络、拓扑、增长和模式格式仍 **v84 / CVD5 / CDG1 / CPM1**；另增 CDE1，主机/服务/helper 必须配套构建。

## 验证

生产启动器/守护代码配合真实测试父子进程、Job、继承句柄和临时包文件；PnP/devnode 为内存替身。逻辑测试直接使用生产效果判断函数，扫描测试直接编译生产 CM 读取代码但替换 OS 边界。测试不调用驱动安装器、不改真实设备或显示。

- 首轮三项 **3/3 PASS，7.96 秒**：安装器原有 **28/28**，新增效果进程 **10/10**，扫描断言 **177**；设备效果逻辑覆盖未提交/未知执行、未运行、只见注册、额外适配器、未停用、身份替换、残留注册、第二次读取变化及无效请求。
- 首轮日志 `build/display-driver-effect-first-tests-20261128.log`、`build/display-driver-effect-first-detail-20261128.log`；构建 `build/display-driver-effect-first-build-20261128.log`、`build/display-driver-effect-process-build-20261128.log`。
- 扩展停止/移除各自的父端退出、效果超时，以及安装器尚在运行时超时五项后，最终 **9/9 PASS，126.43 秒**，无 skip。新增效果进程 **15/15**，原安装器 **28/28**，扫描 **177 条断言**，拓扑累计 **62/62**、持久模式 **33/33**。超时测试另确认旧所有者不能共享能力启动下一命令、新模式/拓扑操作被拒绝，效果到达后占用最终释放。
- 最终回归日志 `build/display-driver-effect-final-tests-20261128.log`、完整输出 `build/display-driver-effect-final-detail-20261128.log`；九项为 host_display_mode_recovery、host_display_topology_recovery、display_mode_guard、persistent_display_mode、display_installer、virtual_display_probe、virtual_display、display_privacy、display_topology_recovery。未重复完整 host_parity，未新增 CTest/allowlist 项，清单仍 **131/88**，不表示全量门禁已执行。
- 主机/服务/helper 和测试构建通过：`build/display-driver-effect-final-build-20261128.log`、`build/display-driver-effect-final-process-build-20261128.log`。配套 Windows Release **129.4 秒通过**：`build/display-driver-effect-flutter-release-20261128.log`；保留原有 LNK4098/LNK4199、UNICODE 重定义和 getenv 警告。无 Dart 修改，未重复 Flutter 单测/analyze、真实窗口或完整发布门禁。

收尾检查：相关测试与守护进程无残留，差异空白检查通过；暂存区为空，HEAD 仍为 `971f841`，保留工作区累计修改，未提交/推送。

## 未完成与下一步

后续已新增 CDP1 磁盘记录和 `--vdisplay recover`，见[持久恢复记录](display-driver-durable-recovery-2026-11-28.md)。其中已证明进程结束的驱动事务可由新进程继续核对设备效果；未知执行、安装归属、其他显示日志落盘和完整回滚仍待。以下保留本专题完成时的边界。

1. **日志尚未落盘。** CDE1 只在持有继承句柄的进程存活时保留；全部恢复者同时失效、helper 自身在效果等待期退出、系统重启后仍没有可靠接班或持久 pending。下一步把执行意图、安装归属和终结结果写入受保护的持久事务，先明确不可恢复窗口和失败策略。
2. **观察不等于安装归属。** 本轮只证明观察到预期设备状态，未改写 CLI 现有 owned 判断，也未让新主机接收原命令终结结果。父端退出后的持久安装记录更新、外部同时安装同名驱动的判定仍待。
3. **完整回滚仍待。** stop 已生效、remove 失败时不自动启动/重建驱动或恢复布局；`enableidd 0` 的迟到删除和精确设备/布局恢复仍未实现。未知效果不会因等待变长自动清除，持续 pending 的诊断和人工恢复入口尚需完善。
4. **作用域仍是当前登录会话。** 新标记、安装器 Job 和拓扑能力均为 Local；跨登录会话的机器级驱动协调未完成。
5. **真实环境后置。** 本地包的 `idd_instructions.txt` 提供 stop→remove 顺序，但无法证明真实系统的 PnP/停用时序满足当前确认条件。真实驱动、服务桌面、无头、热插拔和双机仍需可回滚测试环境验收，不能用模拟结果宣称完成。

C02/H02 未整体完成。H01/账号安全和原生标签/关闭路径按既定分工；未安装服务/驱动、改变真实显示、ProgramData、防火墙或安全配置，未注入远端输入。未提交/推送。
