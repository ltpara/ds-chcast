# 驱动事务落盘与失去恢复进程后的接班

日期：2026-11-29；分支：`codex/complete-workspace-2026-11-20`；基线 HEAD：`971f841`；未提交/推送。

承接[迟到设备效果交接](display-driver-effects-2026-11-28.md)。CDE1 内存日志只能在原父端或 helper 存活时保存义务。本轮增加磁盘记录及显式恢复入口，避免全部进程退出后待处理驱动操作被当作不存在。

## 2026-11-29 后续：安装归属与持久事务绑定

本轮已补上此前缺失的安装归属交接。安装启动前，**CDP2** 同步保存 128 位事务 ID、包 SHA-256、原 `virtual-display.json`（若存在）和拟提交的新记录。所有追加帧都带同一份元数据，并参与校验。

- 只有设备效果被确认后，独立 helper 或 `--vdisplay recover` 才提交新 owned 记录；证明命令未运行时保持原记录不变。提交按事务 ID 幂等重试。
- 提交前读取当前安装记录：它必须仍与事务捕获的原记录一致，或已经等于本事务目标记录。其他变化会保留 pending 并拒绝覆盖。
- 安装记录新增 `transaction_id`；旧 JSON 没有该字段时仍可读取。此前的 CDP1 二进制日志不会按 CDP2 解析，会失败关闭并保留 pending；这套开发格式尚未发布，也未执行真实 ProgramData 迁移。
- 验证：Windows Release 下 `display_installer` 与 `virtual_display` **2/2 PASS，12.62 秒**；包含父进程退出后的 helper 提交、未启动时不认领、恢复重试只观察一次、旧 JSON 兼容、冲突记录保留。`chast-display-guard`、`chast-host` 目标构建通过。只使用测试目录和模拟 PnP，未调用真实驱动或修改 ProgramData。

## 生产行为

- 新增 `src/win/display_driver_store.{h,cc}`，生产 install/stop/remove 使用固定 `%ProgramData%\chast\display-driver.pending`。目录必须已受保护；文件以 CREATE_NEW、no-follow 和排斥其他写入/删除的共享方式打开，使用既有机器状态接口保护并校验文件 owner/DACL。不能创建/加固/刷盘时不启动驱动命令，也不覆盖已有记录。
- 当前 **CDP3** 是有长度上限的追加记录，每帧含格式标识、大小、递增序号、CDE1 数据、安装归属元数据、可选管理员裁决和损坏检测校验值；读取核对完整帧、阶段转移、命令/基线一致性、元数据一致性、裁决一致性和终结状态。校验值仅检测损坏，信任依赖目录和文件 ACL。拒绝截断、超长、非法阶段、错误校验、重解析点、目录和硬链接。
- 顺序为初始基线刷盘→helper 确认继承日志句柄→执行意图刷盘→创建安装器。收到 done 或父端退出后才由 helper 接管写入：根据 Job 总进程数写出“未运行”或“进程树结束”，后者待独立设备确认后追加终结记录。父端和 helper 不并发修改共享文件指针。
- 完成后通过原文件句柄改名为 `display-driver.pending.last`，保留最近一项终结证据；目的记录必须可信，覆盖或改名失败保留 pending，后续可显式重试。它不是完整历史库，下一条完成结果会替换 `.last`。
- 新进程的显示占用申请、共享和恢复忙碌检查额外查看 pending 路径；存在、损坏或不可读均拒绝新操作。该轻量检查不尝试解析/修复文件。原有 Local 标记继续保护 helper 活动期间的操作。
- `chast-host.exe --vdisplay recover` 需要管理员，固定读取上述记录，不接受任意日志路径或驱动命令。它先排他打开日志：原父端/helper 仍持有写句柄时拒绝接管；完成后保留 `.last`，不会安装、停止、移除驱动或写入显示布局。`recover --acknowledge-unchanged-install` 是单独的高风险裁决入口，只接受未知 install 且原基线无驱动的事务；必须连续取得两次完整且与基线完全相同的设备扫描，然后把管理员 SID、UTC 时间和随机决策 ID 刷入日志，最后才退休 pending。该裁决不运行驱动命令、不提交安装归属，也不适用于 Stop/Remove。若扫描失败、设备变化或退休失败，pending 保留；裁决已落盘而改名失败时，重试只退休原裁决，不重新扫描或生成新决定。`status` 会附加持久 pending 提示。

恢复判定：

| 持久阶段 | 恢复动作 |
| --- | --- |
| 仅初始基线，未写执行意图 | 记录“未运行”并终结；生产始终在刷出意图后才启动命令 |
| 已写意图、进程执行未知 | 保持 pending；设备出现不证明该命令已结束或由本程序创建 |
| 已写 install 意图、执行未知，管理员显式选择“确认未变化” | 仅原基线无驱动且两次完整扫描都精确匹配时记录带审计的无变化裁决；扫描失败、变化以及 Stop/Remove 继续 pending |
| 已证明整个进程树结束 | 按原命令和基线重新观察迟到设备效果；不符合仍 pending |
| 已保存终结结果，尚未改名 | 重试保留结果和解除 pending，不重放命令 |
| 截断、损坏、不可信或正在被原进程持有 | 拒绝接管，不删除/重建记录 |

网络协议为 **v84**；当前显示格式为 **CVD6 / CDG1 / CDD1 / CPM1 / CDE1**（继续读取 CVD5），新建磁盘驱动记录使用 **CDP3**，并使用 helper `--installer-driver-file`；主机/服务/helper 须配套。读取器可识别 CDP1（不含 owned 元数据）及 CDP2，并在原格式中追加普通恢复结果，不会自动改写或迁移；未知执行的显式审计裁决只支持 CDP3。较旧的 CDP1/CDP2 二进制不能读取 CDP3，因此降级时可能保留阻断记录。开发格式尚未发布，发布前需验证升级/降级策略。

## 验证

安装器测试直接编译生产文件后端与启动器；文件打开、读写、刷盘、改名、硬链接、Job 和进程均真实，但 ACL 验证/加固替换为只接受本次唯一临时目录的边界，并注入拒绝。因此测试不改变真实 ProgramData 或安全配置，不能代替真实受保护目录验收。

- 首轮 **2/2 PASS，11.90 秒**：display_installer、virtual_display。文件场景 **10/10**、原安装器 **28/28**、效果进程 **23/23**；日志 `build/display-driver-durable-first-tests-20261128.log`、`build/display-driver-durable-first-detail-20261128.log`。
- 文件覆盖基线、未知意图、已结束、已终结、短写、刷盘失败、损坏、信任拒绝、硬链接和目录/加固失败；进程新增持久成功/父端退出/启动前退出/超时/停止/移除，以及同时失去父端与 helper 后由全新进程接班、未知执行不可清除。
- 最后补改名失败后重试、连续事务替换上一条终结结果，扩展专项 **2/2 PASS，14.44 秒**，文件场景 **12/12**，效果进程 **23/23**、原安装器 **28/28**。日志 `build/display-driver-durable-expanded-tests-20261128.log`、`build/display-driver-durable-expanded-detail-20261128.log`。
- Windows Release **134.6 秒通过**，日志 `build/display-driver-durable-flutter-release-20261128.log`，保留原有 LNK4098/LNK4199、UNICODE 和 getenv 警告。最终关联回归结果待补充；没有 Dart 修改，未重复 Flutter 单测/analyze 或真实窗口验收。
- 2026-11-29 新增未知 install 的受限管理员裁决与 CDP3 审计帧，并为 CDP1/CDP2 增加按原帧格式读取、追加和恢复。未知旧格式不支持 CDP3 审计裁决，会在扫描前拒绝并保留 pending。Windows Release 构建 `chast-display-installer-test`、`chast-virtual-display-test`、`chast-display-guard`、`chast-host` 通过；最终定向 CTest **2/2 PASS，12.99 秒**。隔离测试覆盖两次基线匹配后成功、设备变化/扫描失败/Stop/Remove 拒绝、裁决改名失败后不重扫，以及 CDP1/CDP2 终结恢复和 CDP2 owned 元数据保留。无真实驱动、ProgramData、服务或显示布局操作；全仓 `git diff --check` 受到工作区既存 CRLF/空白告警影响，不能作为本切片的干净性证据。

## 仍待推进

1. **未知执行仍可能阻断。** install 只有在无变化基线经两次完整扫描确认后才可由管理员显式裁决；若设备变化或扫描不完整则仍 pending。Stop/Remove 的未知执行没有人工裁决入口。不会因为重启、等待时长或设备已出现就自动终结；也没有自动后台接班。
2. **驱动生命周期与模式持久化仍有缺口。** CVD6/CDG1/CDD1 拓扑、增长与精确删除状态已由[拓扑持久恢复专题](display-topology-durable-recovery-2026-11-29.md)记录；`enableidd 0` 的精确 PnP/CCD 删除确认与拓扑恢复见[删除恢复专题](display-removal-recovery-2026-11-29.md)。stop/remove 驱动包级部分失败回滚仍未实现；CPM1 持久模式恢复另见[持久模式恢复记录](persistent-display-mode-recovery-2026-11-28.md)。
3. **跨会话并未完整协调。** 固定磁盘路径对使用同一 ProgramData 的新驱动事务提供互斥和 pending 可见性，但已存在的跨登录会话模式/拓扑操作仍使用 Local 能力；不能宣称全局显示事务已完成。ProgramData 路径仍沿用项目现有环境变量解析规则。
4. **真实系统重启与断电未验收。** 已执行刷盘并通过新进程重新读取验证；未进行真实系统重启、断电、文件系统故障或真实 ACL/驱动验收，不能将测试描述为这些场景已通过。

用户约束继续有效：仅非破坏性测试，真实驱动/服务/双机后置；H01/账号安全、原生标签和关闭路径保持原分工。C02/H02 未整体完成，未提交/推送。
