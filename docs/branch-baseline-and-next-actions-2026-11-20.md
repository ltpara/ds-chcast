2026-12-03 证书前提修正（本段优先于下文历史记录）：项目当前和长期都不购买公共 CA 证书。下文出现的“实际发布证书/发布证书 pin/publisher pin”均为历史阶段记录；H01 现以项目自管 Ed25519 发布清单为准，见[不依赖公共 CA 的发布与设备信任方案](release-signing-without-ca-2026-12-03.md)。

2026-12-03 当前执行入口：分支 `codex/complete-workspace-2026-11-20`。已实现 CCO1/CCOJ1/CCOA1、计划生成/审阅/精确哈希批准、只读验证，以及获批布局和 runtime/saved mode plane 的 `execute-recovery-plan`。布局与模式写入均由独立 `chast-display-guard.exe` Job 监督；模式 helper 只继承一个共享内存 capability，复核原登录/启动身份、活动未锁定桌面、精确 monitor/adapter 和双样本 mode 前置值，写入只包含分辨率/刷新率/色深，saved plane 使用注册表专用标志。协调器在 mode 观察前后复核上下文，helper 在显示 API 前后再次复核。每个写动作先持久化前置摘要，再单独保存 helper 或目标接手回执，并双样本确认效果；前置值、精确目标以外的第三状态保留 pending 且拒绝重放。模式恢复计划先恢复并确认 saved plane，再恢复 runtime plane；验证器拒绝违反该顺序的计划。helper 超时先终止 Job，Job 终止失败时回退为直接终止子进程并等待排空。跨进程 coordinator 强杀测试覆盖 ActionIntent 后及模拟布局效果后接班；mode helper 写入后被强杀的隔离故障测试也已通过，协调器按精确目标状态接管并独立确认，未发生重复写入。Release `chast-host`、installer test 和 persistent mode test 构建成功；最新 17 项关联 CTest **17/17 PASS，157.92 秒**（含 `persistent_display_mode`）。mode 执行使用内存及隔离文件后端（含真实子进程调用生产条件写入原语后强杀），真实 mode helper 使用不存在设备验证拒绝回执；未对真实显示应用模式；真实布局正向写入也仍未在可回滚设备上验收。当前构建尚未配置 Ed25519 发布公钥/key id，H01 正向验收仍 fail-closed；不再等待公共 CA。详见[专题记录](display-recovery-coordinator-review-2026-12-03.md)。

下一步：把 adapter LUID 变化映射与精确 PnP 输出重建作为一个身份恢复链实现：只有当前 monitor interface、PnP instance 和完整 CCD 输出映射唯一时才允许重绑定，LUID 改变本身不能作为身份依据；并完成源事务最终归档。随后在可回滚 Windows 环境验收真实布局与 runtime/saved mode 写入，以及显示/驱动/ACL/UAC/SCM/重启路径，并完成 W1/W5 发布门禁。证据不完整时保留 pending，不启动未验证的活动多事务恢复。

2026-12-03 后续验证：把真实 `chast-display-guard.exe` 子进程接入协调器的隔离执行测试。helper 收到无效计划摘要后在任何显示 API 或写入前以 `ERROR_INVALID_DATA` 拒绝；活动桌面捕获前后字节一致，协调器日志只保留一条可接手的 `ActionIntent`，外部第三态不会重放，恢复到原前置状态后可继续完成。Release installer test 构建通过，`display_recovery_coordinator_execute` 与真实 helper handoff **2/2 PASS**。该用例没有执行显示写入；helper 写入后进程退出及提交结果不确定仍待故障注入。

2026-11-29 Windows 虚拟显示缩容恢复推进：`enableidd 0` 使用独立 **CDD1** 删除日志，逐步保存完整 PnP 清单和安装器进程树结束证据；只有恰好一个 PnP 实例消失且相应 CCD 活动目标不再出现，删除才算确认。扫描不完整、执行结果未知或活动目标仍在时保留 pending；恢复重试再次核验 CCD，避免已删设备的旧确认过期。拓扑记录升级为 **CVD6**，保存有界有符号输出数量变化，继续读取旧 CVD5。缩容接入拓扑守护；由于 usbmmidd 数量接口不能重建已删除的 PnP 实例，失败恢复只恢复仍可用的布局，不宣称完整回滚。定向 CTest **3/3 PASS，79.64 秒**（display_installer、virtual_display_probe、display_topology_recovery），四个 Windows Release 目标及完整 `build/root` Release 构建通过；Flutter analyze 无问题、Flutter 测试 **1154 项通过**，Go `./...` 全通过；详见[精确删除恢复记录](display-removal-recovery-2026-11-29.md)。真实驱动/显示、stop/remove 包级部分失败回滚、跨会话与系统重启验收仍待；C02/H02 未整体完成。以下为此前阶段记录。

2026-11-29 驱动卸载共同事务再推进：未知 stop/remove 命令经稳定完整清单管理员审计裁决后，CDP4 现把 CDL1 operation ID 持久写入每条命令帧，并在创建、追加、恢复、裁决重试时核对 ID 与阶段；新 durable stop/remove 必须绑定生命周期。CDP1–CDP3 的普通历史结果继续兼容；旧 CDP3 未知卸载若对应 CDL1 pending 因没有绑定 ID 将 fail-closed，并已有拒绝迁移回归。Release 三目标构建成功，定向 `display_installer`、`virtual_display` **2/2 PASS，17.17 秒**。下一步为真实可回滚驱动/服务及跨会话/重启/ACL 验收，并设计 stop 成功、remove 失败补偿；未提交/推送。详见[卸载生命周期专题](display-driver-lifecycle-2026-11-28.md)。

2026-11-29 未知 stop/remove 命令现可经 CDP3 审计类型 2 单独裁决：要求匹配 CDL1 当前阶段和捕获设备身份、两次完整扫描稳定；日志记录决策 ID/管理员 SID/UTC 时间，不重放命令；生命周期仍需独立恢复或放弃。Release `display_installer`、`virtual_display` **2/2 PASS，23.79 秒**，覆盖两种动作、执行状态及裁决改名失败后的无重复决策重试。此前“未知命令无裁决接口”的记录由此更新。下一项复核命令日志持久绑定 CDL1 operation ID，并继续保留真实驱动/服务、ACL、跨会话/重启、stop/remove 安全补偿验收；不宣称自动回滚。详见[卸载生命周期专题](display-driver-lifecycle-2026-11-28.md)。未提交/推送。

# 分支基线与下一步执行计划

2026-11-29 虚拟显示 stop/remove 现已用 CDL1 共同生命周期 ID 与受保护机器状态 gate 协调，pending 跨命令阶段保留；只允许匹配 lifecycle 能力启动其 stop/remove，未知/部分状态不重放命令，需稳定扫描后显式审计放弃。Release 定向 CTest `display_installer`、`virtual_display` **2/2 PASS，16.15 秒**。单条命令 pending 若仍为未知执行，生命周期 ack 也不能越过；未知 stop/remove 命令的安全人工裁决接口待设计。真实驱动、服务、重启、ProgramData ACL 与完整回滚仍未验收；未提交/推送。详见[卸载共同事务与跨阶段恢复](display-driver-lifecycle-2026-11-28.md#2026-11-29-后续卸载共同事务与跨阶段恢复)。

2026-11-29 卸载失败路径推进：stop 未确认时诊断说明 remove 未执行及适配器状态不确定；stop 已确认、remove 未确认时保留 pending 并禁止盲目开启下一生命周期。进程故障注入验证 stop 终结记录与 remove pending 并存、helper 被杀后的新进程接管；仍安装时不清除，确认完全移除后才退役且不重放命令。定向 `display_installer`、`virtual_display` **2/2 PASS，16.95 秒**。日志仍按命令而非共同 operation ID 分段，stop→remove 间跨登录会话互斥及完整补偿回滚仍是下一步；真实驱动/显示后置。详见[卸载失败与恢复补充](display-driver-lifecycle-2026-11-28.md#2026-11-29-后续部分卸载状态诊断)。

2026-11-29 未知驱动安装意图新增受限管理员裁决：只有原始无驱动基线经两次完整扫描保持一致，才记录带 SID/时间/随机 ID 的“未变化”裁决；扫描失败、设备变化及未知 stop/remove 继续 pending，改名失败的重试复用原裁决。磁盘记录升级为 CDP3，同时补上 CDP1/CDP2 按原格式读取和追加普通恢复结果；旧格式未知执行会在扫描前拒绝新审计裁决。Windows Release 四目标构建通过，`display_installer` 与 `virtual_display` **2/2 PASS，12.99 秒**；详情见[持久驱动恢复记录](display-driver-durable-recovery-2026-11-28.md)。下一步处理 CVD/CDG/CPM 拓扑、增长和模式事务持久化；真实驱动/服务、跨会话和系统重启验收仍待，C02/H02 未整体完成，未提交/推送。

2026-11-29 已将安装归属与持久驱动事务绑定：CDP2 保存事务 ID、包摘要、原 owned 记录和目标记录；独立 helper/显式恢复在效果确认后幂等提交，并在原记录变化时拒绝覆盖。定向 `display_installer`、`virtual_display` **2/2 PASS，12.62 秒**，`chast-display-guard` 与 `chast-host` 构建通过。下一项优先处理已写意图但所有恢复者同时失效的未知执行策略，再继续拓扑/增长/模式落盘、精确删除与 stop/remove 回滚。旧开发版 CDP1 日志不自动迁移；未发布、未触碰真实 ProgramData。C02/H02 未整体完成，真实驱动/服务、跨会话和双机验证仍待，未提交/推送。

2026-11-28 安装/停止/移除的迟到设备效果已接入独立监督：新增 **CDE1** 继承日志，安装器退出后仍等待完整 PnP/devnode 确认，父端退出/超时继续持有包锁和显示占用；Local pending 标记阻止旧恢复者在效果未明时恢复。最终关联 **9/9 PASS，126.43 秒**，新增效果进程 **15/15**、原安装器 **28/28**、扫描 **177 条断言**，拓扑 **62/62**；Windows Release **129.4 秒通过**。详见[设备效果交接记录](display-driver-effects-2026-11-28.md)。网络/既有格式仍 **v84 / CVD5 / CDG1 / CPM1**，另增 CDE1，主机/helper 须配套；清单/allowlist **131/88**。下一步为受保护的持久事务、全部恢复者失效后的接班、安装归属及终结结果；跨会话、完整回滚、真实驱动/服务及双机仍待，C02/H02 未整体完成，未提交/推送。以下为此前阶段记录。

2026-11-28 安装/卸载命令监督与失败顺序已补齐：install/stop/remove 使用独立进程树监督，stop 未确认成功便停止，不再继续 remove；直接 provider 调用检查显示占用，CLI 共享原拓扑凭证，包锁跨命令及超时后的存活进程保留。专项 **3/3 PASS，5.28 秒**，关联 **5/5 PASS，114.22 秒**，共八个不同 CTest 项通过；安装器 **28/28 进程场景**、设备扫描 **172 条断言**、命令顺序 **13 个逻辑场景**，拓扑 **62/62**。Windows Release **112.3 秒通过**，详见[安装卸载监督记录](display-driver-lifecycle-2026-11-28.md)。下一步为迟到安装/停止/移除效果的日志与恢复归属、跨登录会话协调及失败回滚；当前不保证卸载完整回滚或全部恢复者丢失后的持久恢复。格式仍 **v84 / CVD5 / CDG1 / CPM1**，清单/allowlist **131/88**；真实驱动/服务及双机后置，C02/H02 未整体完成，未提交/推送。以下为此前阶段记录。

2026-11-28 显示拓扑守护接班已实现：旧守护确认退出且父端恢复失败后，替代进程继承原 CVD5/CDG1 日志与占用；正常析构也可交接，状态查询继续只收取结果，成功保留配置不回滚。关联原生 **14/14 PASS，339.74 秒**；最后补齐初次 ready 超时拒绝写入后，定向 **4/4 PASS，84.61 秒**，拓扑累计 **62/62 进程场景**（接班 **12/12**），最终 Windows Release **14.5 秒通过**。详见[守护接班记录](display-topology-guardian-replacement-2026-11-28.md)。格式仍 **v84 / CVD5 / CDG1 / CPM1**；删除/安装回滚、全部恢复者同时丢失后的持久恢复、跨主机/重启与真实环境仍待，C02/H02 未整体完成，未提交/推送。以下为此前阶段记录。

日期：2026-11-20；最新审核补充：2026-11-28

当前开发分支：`codex/complete-workspace-2026-11-20`

2026-11-28 已接入增长命令迟到效果交接：独立拓扑守护保留完整 PnP 清单与执行阶段，待新增身份和活动 CCD 目标均确认后才恢复；正常保留与恢复重试分别处理。五项 **5/5 PASS，36.81 秒**、安装器 **19/19**、扫描/目标 **170 条断言**，见[专题](display-growth-late-effects-2026-11-28.md)。当前 **v84 / CVD5 / CDG1 / CPM1** 配套，Windows Release **59.3 秒通过**；最终关联原生 **14/14 PASS，314.32 秒**，无 skip，拓扑 **50/50 进程场景**（本轮 10 项交接场景），清单/allowlist 仍 **131/88**。删除/安装生命周期、未知结果终结、守护失效接班、跨主机/重启及真实环境继续待做，未提交/推送。以下为此前阶段记录。

扫描完整性最终关联原生 **14/14 PASS，294.64 秒**，完整主机 **223.12 秒**及专项 **133 条断言**通过；Windows Release **115.9 秒通过**。无 skip，测试进程无残留，差异空白检查通过，详见下方专题。

2026-11-28 已补完整设备扫描和数量命令核验：失败扫描不再触发设零/卸载成功判断，精确清单逐步验证设备增减，消除等待成功后的未检查二次读取。专项 **133 条断言**、五项 **5/5 PASS，12.17 秒**，详见[专题](virtual-display-probe-completeness-2026-11-28.md)。清单/allowlist **131/88**，仍 **v84 / CVD4 / CPM1**；下一项为命令阶段及迟到 PnP/CCD 效果的独立守护交接，再处理删除/安装回滚与跨主机结果。真实驱动/服务、物理/双机及跨系统重启继续保留，未提交/推送。

安装器与创建恢复最终关联原生 **13/13 PASS，293.11 秒**，完整主机 **221.54 秒**、安装器 **14/14** 和拓扑 **40/40 进程场景**均通过；Windows Release **110.1 秒通过**。无 skip，测试进程无残留，差异空白检查通过，详见下方专题。

2026-11-28 已接入 `enableidd` 进程树监督和持久增长创建前拓扑快照；父进程退出/超时不再丢失包锁与占用，恢复等待安装器结束。安装器 **14/14**、拓扑 **40/40**，定向 **2/2 PASS，12.10 秒**，详见[专题](display-installer-growth-recovery-2026-11-28.md)。清单/allowlist **130/87**，仍 **v84 / CVD4 / CPM1**，新增 helper 命令须配套。下一项补命令结束后 PnP/CCD 迟到效果的阶段交接，再处理删除/安装回滚及跨主机终结结果读取；真实驱动/服务、物理/双机和跨系统重启仍待，未提交/推送。

持久模式最终关联原生 **12/12 PASS，293.86 秒**，完整主机 **225.80 秒**及专项 **33/33 进程场景**均通过，无 skip；差异空白检查通过，测试进程无残留。证据见下方持久模式专题。

2026-11-28 持久模式恢复已接入生产 provider 和独立守护：运行/保存配置使用独立基线与读回，成功保留，失败或父进程退出按归属恢复，保存配置故障不阻塞运行模式，守护退出后可重新接续重试。专项 **33/33**、定向 **4/4 PASS，12.56 秒**，Windows Release **34.3 秒通过**，见[专题](persistent-display-mode-recovery-2026-11-28.md)。主机/helper 新增 **CPM1** 配套，仍 **v84 / CVD4**，CTest/allowlist **129/86**。下一项先处理外部安装器创建/删除及附加之间的恢复边界，再处理跨主机终结结果读取；真实驱动/服务、跨系统重启与物理/双机后置，未提交/推送。以下为此前阶段记录。

自动附加本轮最终关联原生 **11/11 PASS，284.73 秒**，完整主机 **220.96 秒**、拓扑 **32/32 进程场景**通过，无 skip；差异空白检查通过且测试进程无残留。详见下方附加恢复专题。

2026-11-28 自动附加恢复：CCD 写前独立守护、写后验证保留和中途退出恢复已接入，成功启动配置继续保留；空桌面不再拒绝，失败时不撤销无头主机唯一画面，临时隐私/托管仍由原守护恢复。定向 **3/3 PASS，8.65 秒**、拓扑进程 **32/32**，原生及 Windows Release **246.8 秒通过**，详见[专题](display-attachment-recovery-2026-11-28.md)。网络 **v84 / 守护 CVD4** 配套。下一项审查持久模式设置的读回/失败保留与驱动创建至附加之间的恢复边界，再处理跨主机结果读取；物理/双机继续后置，未提交/推送。下方旧版本及待办按历史阶段理解。

本轮最终关联原生 **18/18 PASS，302.57 秒**，包含完整主机 **222.96 秒**、最终 **12/12** 主机拓扑与 **14/14** 守护进程场景，无 skip；差异空白检查通过且测试进程无残留。详见下方全拓扑状态专题。

2026-11-28 全拓扑状态推进：隐私/托管布局恢复归入监听主机，离开连接后继续重试并向新连接发布独立计数/错误；停止监听后只读收取确认结果，异常退出无完成记录不计成功。现行 **v84 / CVD3** 须成套部署，CTest/allowlist **128/85**。主机专项 **12/12 场景、22.12 秒 PASS**、守护 **14/14**，Flutter **152/152**、analyze 与 Release **341.4 秒通过**，详见[专题](display-topology-recovery-status-2026-11-28.md)。下一项核对自动附加虚拟显示的生命周期及临时改动恢复，再处理跨主机重启的结果读取；真实驱动/服务、系统重启及物理/双机仍待，未提交/推送。以下为此前各轮记录，旧配套版本及待办保留为历史。

2026-11-28 全拓扑恢复推进：修复恢复前覆盖外部布局、仅凭目标 ID 判断成功两处缺口；双槽继承共享段覆盖写入前后父进程退出，精确恢复/外部跳过/失败结果分开，成功回执说明贯穿原生查看端及 Flutter。最终原生相关 **9/9 PASS，239.15 秒**，含 **11/11** 进程场景；Flutter **128/128**、analyze 及 Windows Release **96.4 秒通过**，见[专题](display-topology-recovery-ownership-2026-11-28.md)。协议 v83，主机/helper 必须配套 CVD2；CTest/allowlist **127/84**。下一项为全拓扑失败及离开连接后的结果汇总和跨连接展示；真实驱动/服务、物理/双机及跨系统重启仍待，未提交/推送。以下为此前各轮记录。

2026-11-28 恢复状态推进：补活动连接失败统计，主机和查看端均可显示 pending/错误，成功与外部跳过分开；跨进程占用观察不把队列清空当作恢复成功。**协议 v83**，配套主机/查看端/探针更新；CTest/allowlist **126/83**。最终原生相关 **18/18 PASS，288.70 秒**、Flutter **146/146**、analyze、十二个原生目标及 Windows Release **365.0 秒通过**。本机窗口首轮标签悬停预检失败，单独复验 **21.20 秒 PASS**，首轮原因仍未确定，见[专题](display-recovery-status-2026-11-28.md)。下一项为全拓扑恢复的外部修改保护及结果传播；真实驱动/服务、物理/双机和跨系统重启仍待，未提交/推送。以下为此前各轮记录。

2026-11-28 恢复协调推进：模式守护、隐私/拓扑恢复、自动虚拟显示准备与管理 CLI 统一获取占用，冲突拒绝直到恢复释放；父子进程各自保留句柄，不同输出可并行。有效冲突基线修复后通过，定向 **3/3 PASS，3.02 秒**，九个原生目标及依赖守护、Windows Release **24.8 秒通过**；最终十四项相关回归 **14/14 PASS，273.87 秒**，见[专题](display-recovery-coordination-2026-11-28.md)。下一项接入前端待恢复状态；协议 v82、CTest/allowlist 125/82，真实驱动/服务、物理/双机与跨系统重启仍待，未提交/推送。以下为此前各轮记录。

2026-11-28 独立模式恢复推进：固定 helper 新增单输出分支，确认后才允许系统写入；正常移交/主机崩溃触发恢复，守护保持跨进程输出占用，外部状态变化时停止恢复。隔离进程 **12/12 场景**、模式层/守护扩展 **2/2**，原生目标及 Release **76.5 秒通过**；最终相关十二项均通过（守护修正测试查询权限后连续 3/3），见[专题](display-mode-independent-guardian-2026-11-28.md)。下一项协调单输出与全拓扑守护；协议 v82、CTest/allowlist 125/82，真实驱动/服务、物理/双机仍待，未提交/推送。

2026-11-28 模式恢复归属推进：主机接管离开 viewer 的失败恢复，存活期间重试；同一输出的旧模式与待恢复状态阻止新连接改写，不同输出独立。正常停机有界尝试并保留 pending/错误。新增 **10/10 场景通过**，六原生目标与 Windows Release **92.3 秒通过**，最终原生相关 **11/11 PASS，272.48 秒**；见[证据和边界](display-mode-departed-recovery-2026-11-28.md)。下一项为独立进程恢复与显示布局协调，当前仅内存恢复，不能宣称覆盖主机崩溃；协议 v82、CTest/allowlist 124/81，物理/双机仍待，未提交/推送。

2026-11-28 主机模式恢复切片：可注入系统后端已接入生产模式层与 HostServer，修复跨屏/订阅在旧模式恢复失败时仍提交的问题，并补恢复后目标变化拒绝与重试。首轮 **5 PASS / 2 FAIL**，修复扩展后专项 **11/11 场景通过**，最终原生相关 **11/11 PASS，246.98 秒**，Windows Release **70.5 秒通过**；证据见[主机恢复记录](host-display-mode-recovery-2026-11-28.md)。协议 v82、CTest/allowlist **124/81**。下一项审核会话退出恢复失败及多连接模式归属；物理/双机、C02 整体验收仍待，H01/关闭路径保持原分工，未提交/推送。下方“下一切片增加后端”为历史安排，已在本轮完成。

2026-11-28 模式恢复归属切片完成本机验证：设备身份/旋转/外部布局失效保护、恢复后的基准释放、竖屏尺寸及写入后读回失败回滚已补。新增模式层故障注入旧行为 21 条失败断言，最终相关原生 **10/10（225.98 秒）**、Release **37.5 秒通过**；详见[模式层证据与边界](display-mode-ownership-2026-11-28.md)。下一切片增加可注入模式后端，验证主机跨输出恢复失败、写入后回滚和采集重建；本轮不以常规 host_parity 证明尚未注入的系统模式故障。协议 v82、CTest/allowlist 123/80；物理/双机及 C02 整体验收仍待，H01/关闭路径保持原分工，未提交/推送。

2026-11-28 跟随关闭/手动选择切片完成本机验证：显示操作等待主机确认，命令结果与主动状态独立保存，超时或迟到返回不能误放行旧选择；只读选择仍可用。原生 **7/7**、Flutter **198/198**、最后两项回执先后复验和 analyze 通过，最终 Release **41.0 秒通过**、实际窗口 **21.29 秒 PASS**。范围及失败基线见[执行顺序记录](display-follow-selection-order-2026-11-28.md)。协议保持 v82；下一切片审核临时分辨率恢复的身份/旋转/外部修改保护与失败清理，跨连接身份及物理/双机仍待。H01 和原生关闭路径保持原分工，未提交/推送。

2026-11-28 拓扑请求保护切片已完成本机验证：操作时拓扑版本贯穿界面、原生队列、QUIC 和生产主机，重排/同名换显卡后拒绝旧索引，初始化中的变化也阻止提交，旧模式缓存不能复活。**当前协议 v82，原生端及探针须成套更新，v79/v80/v81 不兼容**。最终原生 **11/11（228.99 秒）**、Flutter **162/162**、analyze、Release 与实际窗口 **21.19 秒 PASS**；详见[证据与剩余边界](display-topology-request-boundaries-2026-11-28.md)。下一切片为切屏/关闭跟随的跨命令执行顺序与旧主动通知归属；当前版本只提供连接内拓扑身份保护，跨重连身份、物理/双机和 C02 整体验收仍待。H01、关闭路径保持原分工，未提交/推送。以下 v81/v80 为历史记录。

2026-11-28 分辨率/模式列表/跟随关联切片已完成本机验证：编号贯穿 Flutter→原生→QUIC→主机，旧回执不能完成新请求，主动跟随通知保留，本地发送失败保留最后已知有效状态。**当前协议 v81，原生端及探针须配套更新，v79/v80 不兼容**。原生 **10/10**，最后修复后相关子集 **6/6（48.99 秒）**；Flutter **154/154**、相关 analyze、最终 Release 和实际窗口 **19.73 秒 PASS**。详见[证据与剩余边界](display-mode-follow-correlation-2026-11-28.md)。下一项核对显示索引重排后的目标身份/模式缓存失效，再处理切屏与跟随跨命令顺序；H01、关闭路径和物理/双机保持原分工，未提交/推送。以下 v80 为历史记录。

2026-11-28 切屏切片最终集成：v80 配套主机/探针与 Flutter Release 在实际双标签独立窗口中 **20.38 秒 PASS**，持续解码、父子隔离、全屏及窗口恢复通过，见[证据与范围](display-switch-request-correlation-2026-11-28.md)。下一步继续分辨率/跟随各自请求关联及拓扑归属，未提交/推送。

2026-11-28 切屏请求关联切片完成：传统单流切屏使用独立 wire id 与界面 caller tag，过滤迟到、重复、未知和错误目标回执，停止重连状态清空；只读切屏保持。原生 **7/7**、Flutter 显示 **146/146 + 1/1**、最终 analyze/Release 通过，证据及集成记录见[专题](display-switch-request-correlation-2026-11-28.md)。**协议 v80，v79 原生端不兼容，主控/被控须成套部署**。下一项为分辨率/跟随请求关联及拓扑代次；H01、关闭路径、物理设备和双机保持既定分工/后置范围，未提交/推送。

2026-11-28 显示边界集成收尾：原生可见性同步现保留独立窗口最大化/最小化状态，新增六条失败断言修复后相关 **6/6**、重建 Release 与实际窗口 **24.19 秒 PASS**。失败诊断和证据见[专题](display-control-session-boundaries-2026-11-28.md)，下一项仍为原生显示队列/回执关联。关闭路径/H01 保持原分工，未提交/推送。

2026-11-28 C02 显示控制归属补齐：连接代次/轮询 epoch 隔离旧菜单与异步后续动作，分辨率绑定输出，窗口忙碌状态绑定请求；保留只读显示选择和托管布局恢复。相关 **182/182**，忙碌边界补齐后显示定向 **142/142 PASS**，analyze/最终 Release 通过，详见[显示边界记录](display-control-session-boundaries-2026-11-28.md)。下一步转向原生队列/主机回执的快速连续操作与拓扑更新关联；H01、关闭路径及物理/双机后置范围保持原安排。未提交/推送。

2026-11-28 普通窗口落点修复完成：多屏空洞/标题栏离屏/失效保存位置按工作区恢复，单屏默认位置避开任务栏；原生 **6/6**、**861 个几何组合**、Release 与实际窗口 **20.34 秒 PASS**。真实失败基线和边界见[工作区记录](display-workarea-recovery-2026-11-28.md)。下一步核对 C02 显示控制操作状态和失败恢复；物理混合 DPI/旋转/热插拔、双机后置，关闭处理与 H01 未改。未提交/推送。

2026-11-28 全屏拓扑恢复完成本机模拟/消息回归：原生 **6/6**、Release **41.6 秒通过**，实际双标签窗口连续 **3/3 轮 PASS**；覆盖全屏 DPI 建议矩形、拓扑重排、原位置保留和进入阶段重入。完整失败基线、复验与物理边界见[记录](fullscreen-topology-recovery-2026-11-28.md)。下一步检查普通独立窗口在不规则本地显示布局中的落点/可见性；物理热插拔、混合 DPI 和双机后置。关闭处理/H01 未改，未提交/推送。

2026-11-28 全屏归属切片完成：顶层 runner 保存窗口状态，标签共享容器全屏，owned display 保持独立，恢复最大化尺寸的回归也通过。原生 **5/5**、Flutter **23/23**、analyze/Release 通过，实际窗口联动 **17.34 秒 PASS**，详见[全屏记录](fullscreen-window-ownership-2026-11-28.md)。下一步先用独立回归检查 C02 拓扑/DPI 变化和位置恢复；物理操作/双机后置，关闭处理和 H01 保持既定分工。未提交/推送。

2026-11-28 C03 共享系统声音恢复修复：底层采集代次变化时清空各订阅者旧队列，拒绝取包过程中失效的包并保留新首包；过期包可有界排空，25 包/500 ms 原门槛保持。13 条失败基线修复后，关联原生 **14/14 PASS，63.22 秒**、Windows Release **94.2 秒通过**，见[共享采集恢复记录](shared-audio-capture-recovery-2026-11-28.md)。设备实测、声学与双机继续待办，未提交/推送。

2026-11-28 C03 采集恢复补齐：设备关闭/明确采集不连续时清除 Opus 未编码半包及采集器发送队列，编码配置/预测状态保留。原生关联 **14/14 PASS，63.70 秒**，涵盖恢复后 payload/时间戳、共享采集、转发及既有媒体隔离；Windows Release **92.7 秒通过**。失败基线与范围见[采集恢复边界记录](audio-capture-boundaries-2026-11-28.md)。物理驱动、音质及双机仍待，未提交/推送。

2026-11-28 采集时间收尾：实际双标签合成音频/awake lease **11.19 秒 PASS**，证据 `build/native-runtime-20261128-120311-cd8dd562/`；详见[采集时间记录](audio-capture-timing-2026-11-28.md)。真实设备包时间戳/热插拔/听感仍待，双机后置，未提交/推送。

2026-11-28 C03 采集时序补齐：麦克风及系统声音改用端点 QPC 首帧时间、补偿重采样保留量；DSP 延迟处理/不整帧输入仍读取对应参考，断续/时间倒退重置。7 条失败基线已修复，最终原生 **12/12 PASS，62.60 秒**、Release **106.0 秒通过**；真实时钟/重采样库与合成声学证据见[采集时间记录](audio-capture-timing-2026-11-28.md)。真实 WASAPI 驱动包/物理声学效果仍待验收，双机后置，未提交/推送。

2026-11-28 播放参考集成收尾：双标签合成音频静音/持续解码/awake lease **10.78 秒 PASS**，证据 `build/native-runtime-20261128-114355-c3504c98/`。与下述十项原生和 Release 构建共同构成本轮定向证据，详见[播放参考记录](viewer-playback-reference-2026-11-28.md)。下一步仍需核对真实采集时序与声学设备效果，双机后置，未提交/推送。

2026-11-28 C03 播放参考继续补齐：系统/语音只把实际端点接受的 PCM 按发声时间送入 AEC，两路生命周期独立，拒绝替换/停止后的旧回调；默认额外参考延迟由 120 ms 改为 0，避免重复补偿播放队列。五场景参考及短回声均有失败基线，最终原生 **10/10 PASS，63.83 秒**，Release **115.9 秒通过**。合成短回声 ERLE 27.29 dB、双讲相关性 0.994；证据和真实设备边界见[播放参考记录](viewer-playback-reference-2026-11-28.md)。物理音质、捕获时序及双机仍待，未提交/推送。

2026-11-28 C03 语音输出跟随已实现：预选/通话中切换和失败重试共用输出选择代次，旧初始化不启动；播放失败与通话建立状态分离，主/子窗口保留恢复/结束入口。相关 Flutter **123/123**、本地化 **7/7**、五项原生回归通过，新增九场景语音专项连续 **3/3 轮 PASS**。analyze、Windows Release 和实际双标签音频/租约 **10.90 秒 PASS**；证据及两处测试时序修正见[语音记录](voice-output-following-2026-11-28.md)。先前待核对的语音输出联动已完成此范围验证，后续仍是 C03 真实设备/音质/显示/电源与 C04 应用互通，双机后置，未提交/推送。

2026-11-28 设备恢复最终集成：实际双标签合成音频/awake lease **10.99 秒 PASS**，最终脚本内 Release 构建通过。证据 `build/native-runtime-20261128-111210-7835bb95/`，见[恢复记录](audio-device-recovery-2026-11-28.md)。下一步核对语音独立播放器与输出设备选择的联动；物理音频/显示/电源和双机仍待，未提交/推送。

2026-11-28 C03 设备恢复后续：麦克风设备/AEC/降噪更新纳入请求代次；旧初始化失败不再取消新配置。输出初次/切换/运行中失败后可重新选择或重试同一设备，慢切换旧结果不启动；主/子窗口保留恢复菜单，静音偏好可在失败期间保存。Flutter **105/105**、原生 **5/5 PASS，38.56 秒**，analyze 无问题；Windows Release **78.3 秒通过**。新增四种麦克风及五种输出场景，CTest 共 113 项，安全 allowlist 仍为 74。证据与真实设备边界见[音频设备恢复记录](audio-device-recovery-2026-11-28.md)，未提交/推送。

2026-11-28 C03 原生媒体生命周期：已修复停止后仍接受开启、慢初始化取消失效、关闭再开启沿用旧请求、快速撤权恢复丢失取消及对端结束后迟到语音启动。新增十二场景零失败，相关 CTest **6/6 PASS，36.37 秒**；Windows Release **125.3 秒通过**，实际双标签音频/租约 **10.44 秒 PASS**。CTest 共 111 项，安全 allowlist 仍为 74，未跑全量门禁。失败基线、实现和设备验收边界见[原生媒体记录](native-media-lifecycle-2026-11-28.md)。未提交/推送。

2026-11-28 C03 媒体并发后续：主/子窗口 AEC/降噪改为单字段更新，原生锁内合并并一致读取完整组合，覆盖末次轮询后的跨窗口竞争。Flutter **101/101**、原生 **3/3 PASS**（64 轮并发/7,859 次一致快照），analyze 与 Release 构建通过；双标签音频/租约 **10.83 秒 PASS**。详见[媒体记录](media-control-session-boundaries-2026-11-28.md)。真实设备/音质仍待，未提交/推送。

2026-11-28 C03 媒体菜单补齐连接/轮询代次、迟到结果隔离和确认时权限检查；主/子窗口 AEC/降噪只应用所选项意图，保留另一个最新已轮询值。定向相关 **132/132**、补充 **4/4 PASS**，analyze 与 Release 构建通过；实际双标签合成音频/awake lease **11.11 秒 PASS**。失败基线、原子并发边界及真实设备待验范围见[媒体记录](media-control-session-boundaries-2026-11-28.md)，未提交/推送。

2026-11-28 UIA 焦点验收修正：已复现调用返回后子按钮短暂成为前台并自行恢复；加入限定目标子控件的有界等待，其他窗口立即拒绝。模拟回归 **11/11**、实际 8 轮/32 次切换与输入法/输入/录制组合 **47.73 秒 PASS**，Release 构建成功，见[焦点记录](header-uia-focus-settling-2026-11-28.md)。本轮未改产品焦点/关闭逻辑；真实设备/应用、双机及历史关闭退出仍待，未提交/推送。

2026-11-28 C04 特殊组合键已补连接/输入代次、逐事件复核、失败释放及交错操作保护；旧连接菜单选择拒绝发送到新会话。最终专项 **22/22**、菜单相关 **66/66 PASS**，analyze/Go vet 通过；新增 `-SpecialKeys` 和 Go 原始 trace 独立校验。最终 Release 构建及实际窗口特殊键/输入法/发送文本/多标签组合 **53.84 秒 PASS**（主机 dry-run），证据和先前失败见[专项记录](special-keys-session-boundaries-2026-11-28.md)。UIA 偶发前台异常根因仍待，未提交/推送。

2026-11-28 C04 后续修复慢停止期间旧捕获恢复及模式回执抢走聊天焦点的问题。键盘专项 **15/15**、相关 Flutter **65/65 PASS**，analyze、Release 构建及实际窗口组合 **43.62 秒 PASS**（主机 dry-run）。失败基线、正常菜单恢复和范围见[键盘边界记录](keyboard-mode-session-boundaries-2026-11-28.md)。设备/应用互通、双机和全量发布验收仍待，未提交/推送。

2026-11-28 C04 键盘模式切换已绑定设备/连接/轮询代次，拒绝换目标及同主机重连后的旧回执，隔离新旧请求的等待状态；恢复新设备保存的模式。专项 **10/10**、相关 Flutter **49/49 PASS**，analyze 无问题；当前源码 Release 构建及实际窗口输入法/发送文本/多标签组合 **47.79 秒 PASS**（主机 dry-run），见[键盘模式记录](keyboard-mode-session-boundaries-2026-11-28.md)。实际双机及物理设备范围仍待，未提交/推送。

2026-11-28 C04 组合收尾：设置归属修复后的主机/探针及 Flutter Release 构建通过；实际窗口输入法 + 发送文本 + 多标签输入/录制隔离 **42.46 秒 PASS**（主机 dry-run）。证据与范围见[设置记录](session-view-preferences-2026-11-28.md)，未提交/推送。

2026-11-28 C04 设置对话框已补连接归属保护，覆盖换目标、返回原目标及旧会话停止延迟；速度/缩放草稿不再写到新连接。设置专项 10/10、相关 Flutter **101/101 PASS**，analyze 无问题，见[设置记录](session-view-preferences-2026-11-28.md)。物理设备、实际剪贴板互通及双机验收仍待；未提交/推送。

2026-11-28 C04 触控板取消边界和方向设置已修复：失活/换显示表面/切换交互模式后不再延续旧手势，双指平移遵守反转设置、缩放不反转。最终 Flutter 定向 **58/58 PASS**、analyze 无问题；主窗口/独立显示/子窗口及偏好恢复均有回归。详见[触控板记录](trackpad-gesture-boundaries-2026-11-28.md)。物理触控板及实际设备/应用验收继续待办，未提交/推送。

2026-11-28 C04 剪贴板写入器已修复准备阶段失败覆盖旧内容的问题，新增故障注入在修复前两项失败、修复后两项及 QUIC 剪贴板回归共 **3 项 PASS**。CMake 与 Flutter Windows Release 构建通过；原生私有窗口站仍因权限错误 5 跳过，真实应用互通继续待验收。范围、复跑和证据见[剪贴板写入记录](clipboard-write-failure-2026-11-28.md)。未修改系统权限或 H01/安全治理，未提交/推送。

2026-11-28 C04 发送文本已补会话边界修复和实际对话框证据：旧草稿在控制关闭、撤权、换连接及同主机重连后拒绝发送；Flutter 定向 **17/17**、analyze、Go vet 通过，`-SendText` Release loopback **36.96 秒 PASS**。预览/取消隔离和确认后的 Unicode/换行/空白由 Go 对主机 dry-run trace 独立复核，详见[发送文本记录](send-text-acceptance-2026-11-28.md)。下一步仍是实际剪贴板应用互通与可用设备场景；本专项未接触系统剪贴板，不能替代应用最终效果。未提交/推送。

2026-11-28 C04 本地输入法已补实际窗口证据：`-LocalIme` 显式专项最终 **37.20 秒 PASS**，覆盖快速文字/Enter、中文/emoji、德语 AltGr/死键、中文确认/取消等 12 项及布局/IME 状态恢复；主机始终 dry-run。完整输入隔离综合同时通过；前一轮专项后失焦异常保留未定位。详见[输入法记录](local-keyboard-ime-2026-11-09.md)。下一项为剪贴板按键发送与应用互通，双机目标应用最终效果、其他输入法/物理设备仍待；本轮未提交/推送。

2026-11-28 C04 配置快捷键复验 **10.29 秒 PASS**，控制开关、统计与关闭捕获后的 Flutter 回退保持正常；结果位于 `build/native-runtime-20261128-082028-289af188/`。本轮未运行全量发布门禁，未提交/推送，后续继续真实输入法和布局边界验收。

2026-11-28 C04 继续推进：已复现并修复 Legacy 原生钩子遗漏虚拟键发送的问题。Release 构建、键盘 CTest **1/1** 和补强输入综合 **30.68 秒**均 PASS；真实查看端/主机 dry-run 验证普通 VK、三种模式正反 Ctrl+Tab、物理/Legacy 持键失焦释放及原多标签输入隔离。旧状态机/注入器单测未覆盖该钩子发送缺口，已增加实际窗口回归；详见[Legacy 记录](keyboard-legacy-mode-2026-11-10.md)。下一步仍需真实输入法组合文本、布局/死键及应用效果验收，双机与物理设备按原边界后置。

2026-11-28 本轮收尾：普通多窗口综合回归 **55.76 秒 PASS**，覆盖单标签、失活恢复、UIA/焦点桥接、三轮关闭重连与精确断开。和输入 dry-run **26.58 秒 PASS** 一并确认本轮快捷键修改的定向范围，证据见[多标签记录](multi-session-tabs-design-2026-11-21.md)。本轮未执行全量发布门禁，也未提交/推送。

2026-11-28 C03 远端/本地快捷键边界：已修复本地输入法模式的远端 Ctrl+Tab 被本地标签切换截获，以及本地标签栏 Ctrl+Tab 强制把焦点移到内容的问题。Release 构建和输入 dry-run 综合 **26.58 秒 PASS**：远端 physical/local 正反方向 4 项正确送达主机，本地标签/新建按钮正反方向 4 项保留栏内焦点且不发送主机按键；释放、后台拒绝和录制隔离通过。隐藏输入检查现限定到实际探针区间，避免把切回会话后的合法鼠标移动误判。详细失败/通过证据见[多标签记录](multi-session-tabs-design-2026-11-21.md)。

NVDA 便携初始化受本机 Low Integrity 环境限制，在消息过滤器 API 处失败，真实屏幕阅读器播报仍未完成，UIA 证据不能替代；未调整安全标签或系统设置。下一项继续 C04 键盘/输入法边界的非破坏性验收，屏幕阅读器在合适环境补验。关闭处理函数保持不变，历史退出根因及物理/双机缺口仍保留。下方同日较早“远端捕获待检查”记录已由本段更新。

2026-11-28 C03 Ctrl+Tab 边界已修复：单标签不吞初次/重复/释放，双标签成功切换才拥有后续重复/释放，窗口同步失活清除旧状态。新增真实窗口正反方向回归，覆盖持键离开再返回与新手势恢复；Windows Release 构建、综合多窗口 **55.81 秒**及普通 Tab 输入隔离 dry-run **21.30 秒**均 PASS。详细证据见[多标签记录](multi-session-tabs-design-2026-11-21.md)。下一项为屏幕阅读器体验；本轮没有证明远端捕获模式下的 Ctrl+Tab 行为，关闭辅助技术入口、历史退出根因、物理设备和双机仍待。下方旧“快捷键边界待修复”是阶段记录。

2026-11-28 C03 最新执行结果：Flutter 本地控件首尾与原生标签栏的双向焦点桥接完成；远端画面处理 Tab 时保留远端语义，嵌套焦点域、原生接口回退与异步回执保护有 widget 回归。定向 Flutter **26/26 PASS**、analyze 无问题、Windows Release 构建通过；真实多窗口综合验收 **55.97 秒 PASS**。开启控制的输入 dry-run 最终 **22.03 秒 PASS**：本地导航及内容返回不增加主机按键，前后 B 与远端 Tab 正常，原输入释放/后台拒绝/录制隔离通过。证据见[多标签记录](multi-session-tabs-design-2026-11-21.md)。紧接着修复/验收旧 Ctrl+Tab 单标签重复消息与失活 key-up 清理，再推进屏幕阅读器体验；关闭入口及历史退出根因、物理设备和双机仍待。下面同日早期的“待接通边界/待输入帧验证”保留为阶段历史。

2026-11-28 C03 原生标签栏键盘导航推进：方向键焦点保持、可见焦点框和 UIA 基础事件已验证；普通 Tab/Shift+Tab 可在原生标签、新建按钮与选中会话之间移动，移入内容延迟到按键释放，宿主失活取消待转移，重复键不多跳。Flutter Release 综合回归 **55.90 秒 PASS**，含本地消息消费、失活取消、普通内容 Tab 不被原生导航处理器拦截及三轮关闭/重连；证据见[多标签记录](multi-session-tabs-design-2026-11-21.md)。下一步接通 Flutter 本地控件遍历边界返回原生标签栏的入口，并在控制开启的 host dry-run 中验证输入帧隔离；之后检查屏幕阅读器。关闭入口、历史退出根因及物理设备仍待，双机后置。

2026-11-28 C03 UIA 基础操作验收通过：新增真实 UIA 检查覆盖完整长标题及序号、唯一选中状态、`Select()` 往返与可见会话 HWND 对应，以及“新建连接” `Invoke()` 回首页并保留两会话。PowerShell 需显式注册标准控件代理；原标签实现和程序清单无需改动。Flutter Release 综合多窗口回归 **50.74 秒 PASS**，含快捷键、三轮关闭/重连及精确断开；证据见[多标签记录](multi-session-tabs-design-2026-11-21.md)。下一步补焦点/事件与屏幕阅读器体验；关闭辅助技术入口、11-22 历史退出根因和物理设备验收仍待，关闭路径未改，双机后置。

2026-11-28 C03 多标签快捷键复验：Release runner 仅在多会话宿主前台时处理 Ctrl+Tab/Ctrl+Shift+Tab；额外消费 held-key 自动重复，并抑制本次快捷键对应 key-up，应用失焦或目标切出宿主时清理挂起抑制标志。真实 Flutter loopback 以合成 previous-state `WM_KEYDOWN` 验证 repeat 不会二次切换；runner trace 明确记录实际 WM_KEYUP 被消息循环消费，数量 Tab=2/Ctrl=2/Shift=1。Release `session_tab_model` CTest 通过；完整多窗口验收 **50.81 秒 PASS** 并完成三个关闭/重连周期。证据和精确边界见[多标签记录](multi-session-tabs-design-2026-11-21.md)。后续仍需辅助技术/完整 UIA、物理显示/音频/电源验收；11-22 关闭退出根因未定位，未模拟消息队列满载，双机继续后置。

2026-11-28 H01 same-handle hardening 与真实恢复扫描/清理 ACL 证据：`machine_state_security` 隔离测试在受保护 `%TEMP%` 目录中确认原 path-based hardener 因 `WRITE_OWNER` reopen 返回 Win32 32；新 API 对原 handle 完成 harden。真实 ACL writer/reader 写入 intent 与 record 后，生产 root enumerator/candidate selector 选中有效记录、跳过 malformed intent 目录对应的真实 ACL record，并把仅有 durable intent（无目录/record）的实例作为恢复候选。孤立 `.intent.tmp` 实际经 ACL harden/verify 后删除，与 malformed intent 冲突的 temp 保留。CTest 连续 **3/3 PASS**。该证据不覆盖 ProgramData、SYSTEM 或 SCM；untrusted-owner 用例因 `SeRestorePrivilege` 未授予而 skip。

2026-11-27 H01 recovery writer share-mode 修复：持有 `FILE_SHARE_READ` 的事务写句柄时，按路径重新打开请求 `WRITE_DAC/WRITE_OWNER` 会因 `WRITE_OWNER` share conflict 失败。现用新 handle-based hardening API 在原 no-follow handle 上完成安全设置，writer 增加 `WRITE_OWNER`，再关闭并 write-through rename。Release host/service/parity/lifecycle 构建通过，两个 lifecycle CTest 各重复 3 次 **6/6 PASS**。真实 ACL recovery writer/reader 测试见 2026-11-28 记录；ProgramData/SCM/SYSTEM 尚未验收。

2026-11-27 H01 recovery fixture 冲突断言补强：隔离目录中为 malformed `<id>.intent` 同时准备了同 ID canonical instance directory 与真实 `recovery.dat`；测试证明生产 selector 不读取/不选择这份 record，而正常 intent/record 可经生产写入、Flush、原子发布、读取/解码路径被选中。无冲突的 orphan intent temp 经清理分类后实际删除；stale temp 与 malformed final 冲突时保留。Release lifecycle/parity 目标构建通过；lifecycle 与 manager-lifecycle CTest 各重复 3 次 **6/6 PASS**，`git diff --check` 通过。NTFS ACL harden/verify/owner/DACL 仍由注入回调代表，未访问 ProgramData、SCM/SYSTEM 或执行服务安装/UAC。

2026-11-27 H01 durable staging intent 与清理幂等性：staging 在实例目录创建前持久化 root-level `<instance-id>.intent`，再创建目录、写 `recovery.dat`、复制并验证镜像；扫描候选支持 intent-only、缺少 recovery record 和 legacy record，并对冲突失败关闭。孤立 `.intent.tmp` 只有在同 ID 目录和最终 intent 均不存在时才尝试清理；清理前先 harden→verify，活动 writer sharing violation 或删除失败会保留 pending。实例内 `recovery.tmp` 也采用相同顺序。复核发现目录删除后并发缺失的路径可能遗留 root intent，已改为再次核实 directory absence 后才删除 intent；目录仍存在或 absence/intent 删除失败时保持可重试。服务停止检查已覆盖 root 遍历、临时文件/恢复记录阶段与 SCM 操作。新增隔离回归覆盖候选冲突/缺失/不可用、stale temp 冲突与重试、harden/verify/remove 次序、取消边界及目录未删时保留 intent；另外在真实隔离临时目录运行生产 Win32 root enumerator，并实走 recovery 文件 CREATE_NEW→写/Flush→write-through rename→read/decode，验证硬化失败不发布及目标冲突不覆盖。安全回调为测试注入，非 ProgramData ACL 证据。Release host/service/lifecycle/parity 四目标构建通过；`portable_helper_lifecycle` 与 `portable_helper_manager_lifecycle` 各重复 **3/3 PASS**，`git diff --check` 通过。真实 ProgramData ACL、owner/DACL、SCM/SYSTEM 流程仍未验证；不做真实服务安装、UAC 或双机测试。下一步按既定顺序准备实际发布证书 pin，并规划隔离管理员正向链路验收；键鼠输入仍 fail-closed。

2026-11-27 H01 grant 后恢复扫描与 manager 句柄监视：确认恢复记录由 elevated manager PID/创建时间拥有；service recovery worker 现每 30 秒重扫，活动 owner 保留、退出 owner 进入清理。`abort_start` 超时和 session 析构遇到仍运行的 manager 时，把进程句柄转交后台监视器，记录 pending PID 与最终 exit code；隔离测试覆盖启动断管、句柄交接及 Stop ACK 后延迟退出并释放 session。Release host/service/parity 构建通过，`portable_helper_lifecycle` 与 `portable_helper_manager_lifecycle` 通过，后者连续 3 次通过，`git diff --check` 通过。未操作真实 SCM/ProgramData，也未等待真实 30 秒调度。manager 永不退出时服务安全保留其记录；未确认 durable staging record 前不强杀，仍需产品级挂起恢复策略及签名管理员验收。详情见[当前状态](current-status-and-next-plan-2026-11-17.md)及[H01 专题](h01-portable-elevated-helper-design-2026-11-25.md)。

2026-11-27 H01 失败清理重试与泄漏修复：manager task 的 session/revalidator 改为弱引用 State，解决 Stop 失败后循环引用阻止对象回收；隔离 launcher 的模式参数改为按值捕获。manager 清理失败/异常最多尝试三次，host 断管后仍执行；持续失败仍报告未确认。隔离子进程覆盖错误/异常重试、断管、NACK、回调对象最终释放及 ACK 后延迟退出/再次等待，Release host/service/parity/lifecycle 构建、三个相关 CTest 3/3、隔离高完整性 `--elevation` 均通过。下一项核查 grant 发送后启动失败、ACK 丢失及主机退出的回收/恢复责任；真实签名服务和桌面验收仍待。详情及日志见[当前状态](current-status-and-next-plan-2026-11-17.md)。

2026-11-27 H01 异步 cleanup-pending 可观测性补强：manager Stop 失败现会通过 observer 保存在取消态 reason，并由便携 host 投递主机日志；隔离 Stop NACK 回归确认 observer 与 task state 均收到清理失败。Release host/parity 构建通过，`portable_helper_manager_lifecycle` CTest 1/1 PASS。该项只处理失败可见性，没有声称增加自动重试或真实服务恢复；后续继续审查保留 manager/session 和恢复重试路径。

2026-11-27 H01 异步撤权与 capture/stop 边界验证：发现并修复 manager task 的同步 `cancel()` 在 in-flight Capture RPC 时可能阻塞 HostServer 控制循环的问题。Ready gate 现在立即关闭，Stop/cleanup 在后台串行等待当前 RPC 后执行，并要求 manager ACK 与进程退出。1.5 秒隔离 Capture RPC 子进程回归验证 cancel 小于 500 ms 且 Stop/退出在捕获请求完成后发生；per-viewer loopback 回归验证 VP9 独立源、兄弟 H264 连续、权限撤权恢复。Release host/service/parity/lifecycle 构建成功，authorization、manager lifecycle、lifecycle 三个 CTest 各重复 3 轮 **9/9 次通过**；`--elevation` 套件重复 **3/3 PASS**。上述均为合成媒体与隔离普通子进程，不是 UAC/SCM/SYSTEM/真实桌面验收；下一步仍需真实发布者 pin 和隔离管理员签名映像验收，键鼠 grant 保持 fail-closed。

2026-11-27 H01 per-viewer capture 视频路径状态修正：现有提交 `266bcbf` 已把 elevated-manager Capture RPC 接入授权 viewer 的视频发送循环。该连接通过独立捕获器取得 BGRA 帧并以隔离的软件 VP9 encoder 发流；同一主机的兄弟 viewer 仍使用共享捕获和各自原 codec。helper 只在 primary display、VP9 decoder、单路 desktop 条件满足时启用，最高 5 FPS；撤权、RPC/manager 失败和显示 scope 变化时停止 helper source 并恢复原本地捕获。parity 用例源码断言 VP9/兄弟 H264、慢 Capture RPC 时控制请求仍可处理、撤权后恢复 H264。本次仅检查已提交实现和用例，没有重跑验证；不要把代码接线当作真实产品验收。查看端已有 HelperReady 单连接提示，HostServer 记录 Ready/失败/停止日志，但尚无专用的主机托盘状态面板。下一步验证边界切换/停止竞态并补足状态可观测性；实际发布者 pin 缺失，因此真实 UAC→staging→SCM/SYSTEM→桌面捕获正向链路仍 fail-closed，键鼠 grant 仍关闭。

2026-11-27 H01 本机审批→后台 manager owner 接线：便携主机现在在 UI 线程创建 `PortableHelperLocalApprovalGate`；远端每连接请求只进入本机审批队列，本机批准时重新核对 viewer、桌面模式、键鼠控制租约和实时输入权限，随后将 move-only receipt 交给后台 `PortableHelperElevatedManagerTask`，不阻塞界面等待 UAC。便携模式的 helper 请求使用独立 `Available` 状态，不调用旧 `ElevationController` 的整主机接管；审批窗口明确说明仅对该连接启用临时桌面读取，不授权键鼠输入。Manager task 仅签发 capture capability，串行化 Capture/Stop，WorkerReady 后才回报 `HelperReady`，断开/撤权/退出会取消并停止 manager。Release `chast-host`、parity 与 lifecycle 目标构建通过；`--elevation` 子进程套件通过，`portable_helper_authorization` 和 `portable_helper_lifecycle` CTest 各重复 5 次 **10/10 PASS**。尚未把 manager capture RPC 接到 viewer 的画面路径，未接真实 UAC、SCM/SYSTEM/ProgramData 或真实桌面；发布者 pin 未配置，产品 staged launch 仍失败关闭，键鼠 grant 继续关闭。下一项接通 per-viewer capture/停止生命周期和可见状态反馈，再按实际签名/WDK/隔离管理员验收条件推进产品服务与 source-isolated 输入。

2026-11-27 H01 HelperReady 状态分离：协议 v79 增加只表示单连接 helper Ready 的状态码；HostServer 不再把它作为 task 终态，保留原 viewer 的生命周期 owner，重复请求回 Busy 并在断开时取消。Flutter 单独提示 helper 已对该连接就绪，不再与整主机 Elevated 状态混淆。Release host/parity/protocol 构建、原生 protocol test、`--elevation`、Flutter 相关用例 15/15、analyze 与 `git diff --check` 通过。尚未接入 gate receipt、manager、SCM 或 capture/input 数据路径；无真实 UAC/桌面证据，发布签名 pin 和 source-isolated 输入条件未满足，产品键鼠 grant 继续 fail-closed。下一步实现 UI 批准 receipt 到后台 manager owner 的任务状态转换，并以 HostViewer 终止/撤权回调驱动 Stop。

2026-11-27 H01 parent manager 生命周期复核：事务 API 现在在 receipt 消费后、manager 身份/管道认证后 grant 发送前、WorkerReady 后和每次 Capture/Input RPC 前复核原连接；viewer 失效时拒绝代理并 Stop manager。新增隔离 manager 子进程回归，验证 UAC 启动窗口断线不会收到 grant、Ready 后断线由下一次 RPC 触发 Stop 且等待 cleanup ACK 和进程正常退出。Release host/parity/lifecycle-test 构建通过；授权与生命周期 CTest 各重复 5 次 **10/10 PASS**，elevation 组合套件通过，`git diff --check` 通过。此事务 API 尚未接入 `host/main.cc`，所以空闲期断线需由后续 HostServer lifecycle owner 主动 Stop；viewer `Elevated/Restarting` 当前表示整主机 handoff，不可冒充 per-connection helper Ready。publisher pin 和 source-isolated 输入后端未具备，产品键鼠 grant 保持 fail-closed。下一步接入独立 helper 状态、原 viewer 撤权/关闭回调和异步 manager owner，再接 capture/input 数据路径。

2026-11-27 H01 cleanup executor 加入 fail-closed 计划验证：执行前拒绝非 key-up/未标记键、鼠标非 button-up、touch 非 canceled-up、异常 pen 数据、重复对象及超限计划；失败在 desktop/输入 API 前返回。Release host/service/parity 构建成功，高完整性授权套件通过，授权与生命周期 CTest 各重复 5 次 **10/10 PASS**。这是调用边界与错误输入回归，不代表真实桌面清理或物理键冲突已解决，产品键鼠 grant 继续关闭。

2026-11-27 H01 cleanup child 强杀后跨进程恢复回归：在 Release parity harness 中启动独立 child，使用受保护隔离文件 journal 和注入式副作用计数器；child 完成模拟 release 后、写 tombstone 前暂停并被父进程强杀，随后第二个 child 重试并持久化 released，第三个 child 验证已落 tombstone 的代次不会重复执行。副作用计数为 2。`chast-host`、`chast-service`、`chast-host-parity-test`、`chast-portable-helper-lifecycle-test` 构建通过，高完整性 `--portable-helper-authorization` 通过，授权与生命周期 CTest 各重复 5 次 **10/10 PASS**。这不是正式 cleanup-worker/Named Pipe/桌面 API/SYSTEM/SCM/ProgramData 验收。仍按当前计划先解决键鼠物理来源冲突（generation-scoped virtual HID；WDK、签名和隔离验收环境是前置），产品 grant 保持 fail-closed。

2026-11-27 H01 released journal 生命周期回收：helper 最终 staging teardown 现在先枚举实例 journal artifacts 并严格解析 scope；所有已安装记录必须是空的 `released` tombstone 才能批量清理 `.dat/.tmp/.lck`，pending、损坏、未知 scope/artifact 或仍被打开的 lock 都会保留整个实例。回归在受保护隔离目录验证 possible 状态阻止全部删除、全部 tombstone 后回收成功及未知 artifact 拒绝。Release host/service/parity/lifecycle-test 构建通过；授权/生命周期 CTest 各重复 5 次 **10/10 PASS**；高完整性 `--portable-helper-authorization` 直接执行通过，`git diff --check` 通过。该验证不是 SCM/ProgramData 实机验收。下一项仍是厘清同一 VK/鼠标按钮与本机物理状态的可靠隔离方案，再进行签名管理员 cleanup worker 与异常退出验收。

2026-11-27 H01 物理输入冲突实现前置核查：键鼠 release 仍依赖全局 `SendInput`，tag 不能区分远端与物理同 VK/按钮的当前状态；没有源码级 raw-input monitor 能单独覆盖 worker crash 后的 cleaner。仓库没有 HID driver/backend。当前 SDK 含 `shared/vhf.h` 声明，但缺少 WDK `km/wdf.h`、`vhfkm.lib`、Windows Driver build props 和驱动目标，不能据此编译 VHF/KMDF 驱动。将此工作项具体化为 source-isolated 的 generation-scoped virtual HID keyboard/mouse backend；WDK、实际发布者签名和隔离机器验收未具备前，产品键鼠 grant 继续关闭，不把进程内 monitor 作为安全关闭条件。

2026-11-27 H01 cleanup tombstone failure/ACK-loss 测试：isolated protected journal 测试注入旧 record handle 阻止原子 tombstone 替换；executor 成功但 MarkReleased 持久化失败后 possible state 保留，重试会重复执行清理并写入 tombstone；再恢复已释放 tombstone 验证 ACK 丢失后的幂等处理不会重执行。Release parity test 重建，高完整性 authorization 套件通过；授权与生命周期 CTest 各重复 5 次 **10/10 PASS**。这不是实际 child kill/pipe ACK drop/desktop effect 测试，仍待签名隔离管理员环境验证。

2026-11-27 H01 cleanup-worker 接线：同一暂存映像现有独立 cleanup-worker mode，端点及请求按 instance/connection/session/generation 绑定；child 双向验证 peer/process identity，从受保护 journal 读取 possible 状态，按记录 desktop 释放并在成功后写 tombstone。正式 service 已配置 cleanup callback，失败时 journal 保留、Stop 前重试。物理输入冲突尚未解决，产品的显式策略门禁默认关闭键鼠 grant。Release host/parity/service/lifecycle-test 构建通过；授权与生命周期 CTest 各重复 5 次，**10/10 PASS**。该证据来自隔离多进程/fake cleanup callback，不包含真实签名 SYSTEM cleanup child、SCM/ProgramData 或桌面 API。下一步解决物理 VK/鼠标状态冲突，再做签名隔离管理员 cleanup-worker 实机及强杀/丢 ACK/重启恢复验收；在这之前继续 fail-closed。

2026-11-27 H01 cleanup core（接线前阶段记录）：journal v3 现将可能仍按下的输入绑定到 WinSta0 desktop name；带 observer 的 live injector 在没有可读的当前输入桌面，或仍有旧 desktop held state 时 fail-closed。新增从 `possible` 状态生成 exact release plan（仅本项目 tagged keyboard keys、已记录鼠标按钮、touch IDs、pen），以及 executor-success 后才可 MarkReleased 的 retryable journal transaction。Release host/service/parity 目标构建通过，`protocol`、`keyboard`、`portable_helper_lifecycle`、`portable_helper_authorization` 重复 5 轮 **20/20 PASS**；高完整性 `--portable-helper-authorization` 实际执行受保护 store 回归通过。尚未实现独立 authenticated target-session process、helper emergency-release 生产接线、released journal 生命周期删除或真实桌面/崩溃窗口验收；`dwExtraInfo` tag 不能单独区分相同 VK 的本机物理按键，因此该冲突策略也待设计。产品键鼠 grant 继续 fail-closed。下一项按[H01 专题计划](h01-portable-elevated-helper-design-2026-11-25.md)接入独立 cleanup worker 和身份验证，再验证崩溃重试闭环。

2026-11-27 H01 输入释放 journal（当时阶段记录）：受保护、逐 instance/connection/session/generation 的 Windows 原子文件后端及 worker `InputSideEffectObserver` 接线已实现；v2 released tombstone 防止已有 generation 被重置。Release host/service/parity/keyboard 目标构建通过；`protocol`、`keyboard`、`portable_helper_lifecycle`、`portable_helper_authorization` 重复 5 轮 **20/20 PASS**，高完整性 `--portable-helper-authorization` 套件也通过并实际运行文件后端回归。独立认证的目标 session 清理执行端和生命周期删除接线仍未实现，产品键鼠 grant 继续 fail-closed。详见[H01 专题记录](h01-portable-elevated-helper-design-2026-11-25.md)及[当前状态入口](current-status-and-next-plan-2026-11-17.md)。

2026-11-26 H01 更新：父端 helper worker RPC caller 已补齐隔离测试；`BeginGrant` 现在要求一次性、短时效本机批准 receipt，批准 gate 限定创建线程并要求实时连接/session/权限复核。Release host/service/lifecycle/parity 目标构建成功，H01 授权 CTest 连续 5 次通过、生命周期 CTest 1/1 通过。该审批 gate 与 caller 尚未接入 `host/main.cc` 实际 UI/UAC/staging/SCM；签名 pin 和产品输入释放 provider 未配置，故仍无产品可用提权会话。真实 SYSTEM/SCM/ProgramData/安全桌面验收继续待做，详见[H01 设计与实现状态](h01-portable-elevated-helper-design-2026-11-25.md)及[当前状态入口](current-status-and-next-plan-2026-11-17.md)。

2026-11-25 C03/H01：在当前源码重建 Windows Release Flutter 查看端，并以生命周期 trace 完成 20/20 个标签关闭/重连 loopback 周期；每轮兄弟连接保持 active，末尾精确断开通过。轨迹未出现窗口集归零或主消息泵 quit/error。11-22 历史进程退出根因仍未复现/定位，C03 保持未解决风险。H01 的 framing、受限 Named Pipe、生命周期协调器、独立 service entry、staging/copy、恢复记录及正式 `chast-service` 后台恢复扫描代码均已实现并有注入式/隔离回归；不过发布签名证书正向验证、授权/UAC 接线、真实 SCM/ProgramData 管理员验收、worker-ready/capability、桌面 worker 及安全桌面验收仍待。Win32 adapter 未在本轮调用，未安装服务或修改 SCM/ProgramData/防火墙。帧序号和消息类型不授予桌面操作权限。详见[H01 设计与实现状态](h01-portable-elevated-helper-design-2026-11-25.md)。

2026-11-25 H01 恢复推进：持久恢复记录和受保护实例扫描现已实现，正式 `chast-service` 在进入运行态后启动后台扫描线程；取消检查确保服务停止后不再启动下一实例清理，主服务等待当前操作退出并记录扫描汇总。Release `chast-service` 与生命周期回归构建通过，`portable_helper_lifecycle` 1/1 PASS，SCM 外 `--run` 按预期拒绝，未安装服务或触碰 ProgramData。该接线尚缺真实已安装 SCM 服务启动、孤儿记录清理和 STOP_PENDING 行为验收；H01 的 UAC 授权、worker-ready/capability、桌面桥接及安全桌面仍未完成。更新后的功能状态与下一步见[当前状态入口](current-status-and-next-plan-2026-11-17.md)和[H01 设计记录](h01-portable-elevated-helper-design-2026-11-25.md)。

2026-11-24 C03 失败注入与压力记录：真实 Flutter Release loopback 对无效 HWND 调用 `PostMessageW` 并验证回滚保持标签数、选中项和可见窗口不变，随后 3 轮关闭/重连通过；同日另有 20 轮关闭/重连、兄弟连接持续 active 及末尾精确断开通过。两者均未模拟消息队列满载，也未定位 11-22 历史进程退出根因。详细证据见[审核修复记录](review-fixes-2026-11-21.md)及[多会话标签设计](multi-session-tabs-design-2026-11-21.md)。

2026-11-24 验收环境检查：系统只枚举到一台 `IDV10bit2K144` 显示设备（是否物理显示器未确认）；音频端点为 ToDesk 虚拟扬声器/麦克风及显示器音频，未枚举到独立物理麦克风。物理多屏/热插拔、真实麦克风/AEC 仍无法在本机验收；未打开麦克风或改变显示拓扑，双机验收继续后置。

2026-11-23 H03：服务端设备签名分片 API、Go tunnel 默认关闭的持久上传 worker、C++ MP4 封口事件、原子任务清单 producer 和 opt-in/队列参数接线均已实现。Release CTest 4/4、Go agent/tunnel 包测试、vet、C++→Go E2E 及编译态 `chast-tunnel.exe host` 经 C++ `TunnelProcess` 父进程启动后的私有 CA/CONNECT 代理、强杀回收和 offset 续传均通过；完整 E2E 连续两轮通过。另以真实便携 `chast-host`、合成 VP9 桌面和真实 tunnel 完成本机封口上传整链，owner、SHA-256 和源文件保留断言通过。验收夹具已按构建目录 Low Integrity 标签调整为由 C++ producer 创建，未放宽权限。正式服务/部署、ProgramData/防火墙和双机验证后置。上传成功不删除本地 MP4。详见 [H03 主机归档设计](host-recording-archive-design-2026-11-23.md)。

本次归档前已提交基线为 `688638a`（2026-11-21 07:41:13 +08:00）。2026-11-23 快照包含后续源码、测试和状态文档；提交/推送结果以该日 Git 历史为准。下文的 `172516e`、分支比较、早期归档说明及音频样本均保留为 2026-11-20 历史记录。

2026-11-23 归档范围与状态：提交本轮工作区内的产品源码、自动化测试/验收脚本、设计和开发记录；排除 `.obj`、测试 `.exe`、`test-temp/` 等本机生成物。实现与本机证据已覆盖 C03/C04/H03，并修复 O01 活动连接快照跨 Store 的旧写入覆盖风险。C03 无效 HWND 下的真实 Win32 失败注入已于 2026-11-24 验收通过，但历史进程退出根因、C04 物理设备/真实应用互通、H03 正式服务/生产/双机、W1 外部验收，以及 W3/W4/W5 均未因此关闭。既有测试证据按原日志范围引用，本次归档不声称重新执行了全量发布门禁。

2026-11-23 C03 补充：`PostMessage(WM_CLOSE)` 失败且 HWND 仍有效时恢复标签关闭前状态，模型 CTest 1/1、Flutter Windows runner Release 构建通过；正常关闭/重连另追加 3 轮 Release loopback 并通过，累计 49 轮。2026-11-24 又通过无效 HWND 的真实 `PostMessageW` 失败注入及 host 回滚验收，随后同进程 3 轮关闭/重连和精确断开通过。该结果不解释 12:05/12:08 历史查看端进程退出，原因仍未定位，不据此宣布整体关闭问题修复。物理键盘/IME 仍待实机验收，快捷键 Release loopback 与最终 Flutter 870/870 证据见[审核修复记录](review-fixes-2026-11-21.md)。

2026-11-22 C04 SVG 已补：剪贴板协议更新到 v78 / CCLB v5，增加安全校验和 16 MiB 单项上限；128 MiB 合法组合预算获协议测试覆盖。双向 QUIC 回环、恶意/超限容器拒绝及隔离私有剪贴板 SVG 读写通过；本机探针首次揭露的“坏 SVG 连带丢弃文本/PNG”问题已修复并通过回归。其后可配置快捷键也已实现，并通过 Flutter、原生键盘 CTest 和 Windows Release 构建；物理键盘/IME 与真实应用剪贴板验收仍待。C03 关闭冲突、双机后置及其它硬件验收保持独立待办，详情见[审核修复记录](review-fixes-2026-11-21.md)。

2026-11-22 20:00 C04 已补边缘滚动与滚动样式：滚动条/自动/边缘三种模式，边缘范围 20–150 px，按设备连接目标保存；平移后鼠标坐标重映射，普通滚轮仍独占路由到远端。Flutter 861/861、analyze、Windows Release 通过。此前已实现剪贴板按键发送入口及触控板平移倍率。物理触控板/触摸设备和真实输入验收仍待。详见[审核修复记录](review-fixes-2026-11-21.md)。

2026-11-22 H03 查看端延伸已完成本机验证：真实 Flutter Windows 进程 PATCH 挂起时强杀，重启后通过 HTTP 恢复 offset、以 SHA-256 校验归档并清空队列；未封口 MP4 首页提示及永久保留/不自动删除策略已实现。全量 Flutter 848/848、analyze、Windows Release 通过。原 H03 主机入站集中归档、生产服务端/双机验收仍未关闭；标签关闭导致进程退出的冲突继续保留，按约束不改关闭路径。

2026-11-22 11:53：`-Flutter -MultiWindowDisplay` Release loopback PASS。合成 host 的两个逻辑显示器共用只读本机捕获；A/B 显示窗口随标签切换，断开 A 后仅 A 子窗口关闭，A 进入 ended，B 窗口和标签存活且继续解码（1→115）。证据见[审核修复记录](review-fixes-2026-11-21.md)。因此当前已覆盖合成拓扑的父子窗口生命周期；物理多屏、DPI/旋转/全屏/热插拔、双机仍待。选中标签关闭计数归零冲突保持独立，按约束未改关闭流程。

2026-11-22 11:10 更新：真实 Flutter 双标签 Release loopback 中，合成音频逐标签静音隔离及 C01 保活 lease 首断保留兄弟/末断归零均通过；结束会话后立即释放该页 lease 的修复已实现。Flutter 全量测试 829/829、`flutter analyze --no-pub` 无问题，双标签原生进程验收 PASS。物理电源行为、真实音频设备/语音与混合 DPI 仍待验收；选中标签关闭计数归零问题仍有冲突证据，不改关闭路径。详细证据见 [审核修复记录](review-fixes-2026-11-21.md)。

2026-11-22 10:20：专用双标签 Release loopback 连续 3/3 验证真实 Flutter 音量按钮只切换选中会话的静音状态，隐藏/切回保持状态且两路持续解码；主机合成静音 Opus，测试播放器丢弃输出，不触碰物理音频设备。最近证据见 `build/native-runtime-20261122-102955-c7e0c926/flutter-tab-audio-3261278057/`。标签关闭结果冲突仍保留且不改关闭逻辑；接下来补显示子窗口归属、多会话防休眠释放、显示场景，以及真实语音/设备验收（依环境）。

2026-11-22 后续：新增显示子窗口归属 Win32 回归，并修正结束会话后迟到 `setKeepAwake(true)` 仍能获取电源租约的竞态；相关 CTest 6/6、Flutter Windows Release 构建通过。随后双 Flutter 标签 Release loopback 已证明首会话断开释放一个 lease 且兄弟仍持有、末会话断开后全部释放；物理电源行为和真实多显示器父子窗口关闭/切换仍待完成；标签关闭冲突不改。

2026-11-22：C03 已通过同进程双标签切换/可见性、切换输入释放/后台拒绝，以及 B 隐藏时持续收帧、解码、发布、录制的 Release loopback；最新 08:31 证据见审核修复记录。选中标签关闭 07:07 曾通过，但 07:59/08:04 后续两轮观察到标签/窗口数归零，关闭结果冲突，需复现定位；逐标签媒体 UI/音频隔离、关闭失败回滚和显示子窗口归属仍待验收。录制撤权提示完成旧 native 原因分类/本地化及 widget 回归，Flutter 全量 828/828、analyze 和本地化测试通过；尚无新的 Release 实际弹窗采证。

2026-11-22 08:59：Release loopback 新增逐标签录制状态断言通过：A streaming 且不录制，B streaming 且录制，B 隐藏期间样本 215→271；输入释放/隐藏拒绝同轮通过。录制按钮 UI、音频播放/静音隔离仍待验收；关闭计数归零问题按用户约束单独保留，当前不修改关闭逻辑。证据见 [审核修复记录](review-fixes-2026-11-21.md)。

2026-11-21 21:30：新增录制撤权和 Flutter 子窗口初始化崩溃修复，定向回归及最终 Release 构建通过；真实子窗口已验证创建、开始录制、撤权停止、恢复权限不自动重启及关闭。录制撤权提示仍待完善，设备/完整重连/独立第二连接 UI/多会话防休眠释放与物理显示验收仍缺。多连接标签页只有设计，H03 队列重启恢复和 C04 尚未实现。详见审核修复记录。

2026-11-21 20:50：最新候选 C 的干净/弱网各五轮组合门禁 10/10 PASS，AVC 重配置/解码三场景和受影响原生/Flutter 定向检查通过。当前转入真实 Flutter 子窗口媒体操作及可用显示场景，随后多连接标签页、H03 重启恢复和 C04；C03 整体、W1 外部验收及后续 W3/W4 尚未完成。历史失败与环境缺口继续保留。

## 1. 2026-11-20 分支选择依据（历史）

本轮通过 `socks5://127.0.0.1:10808` 执行 `git fetch origin --prune` 后核对提交图，并执行 `git switch codex/complete-workspace-2026-11-20` 确认当前分支。核对时本地 HEAD 与同名远端分支差异为 `0/0`。

| 分支 | 远端提交 | 与当前开发基线的关系 | 用途 |
| --- | --- | --- | --- |
| `main` | `a609e44` | 当前基线完整包含其历史，并领先 29 个提交 | 保留主线基线 |
| `codex/s03-role-console-2026-11-17` | `4ffb103` | 完整包含在当前基线中；当前基线另有 1 个提交 | 保留 S03/W1 阶段记录 |
| `codex/complete-workspace-2026-11-20` | `172516e` | 当前 HEAD；包含上述两个分支的全部提交 | 后续开发使用 |

相对 S03 分支，当前开发基线新增改动涉及 91 个文件，包含 SCM 安装/卸载与防火墙事务加固、机器状态 ACL、C01 会话防休眠、C02 视图/光标缩放、C03 显示窗口布局恢复及会话隔离回归。因此选择此分支承接后续工作。提交数量仅用于核对包含关系，完成度判断同时参考实现范围和验收记录。

核对时已有 9 个跟踪文件存在未提交改动，主要为显示子窗口媒体控制、对应 Flutter 回归、真实麦克风探针及三个状态文档。未跟踪文件也已保留。上述改动不属于远端 `172516e`，应在整理、复核后单独形成后续提交。

## 2. 2026-11-20 阶段判断（历史）

- W1：S01/S02/S03 已形成必要代码闭环，已有数据库、浏览器及原生进程的本机证据；双机、正式 SCM/worker、安全桌面、真实防火墙写入回滚及生产数据库验收仍未关闭。
- W2：C01/C02 已有实现和本机自动化证据；C03 已覆盖窗口布局、连接/录制隔离及显示子窗口媒体控制，仍有音频质量、真实显示场景和多连接标签页缺口。
- 当时的显示子窗口媒体控制仅有 Flutter 实现与 widget 证据；2026-11-21 审核发现原生桥仍拦截对应方法，本地修复已补准入和旧会话拒绝回归。停止自动录制回归和查看端自适应播放已有实现；真实麦克风探针仅复用已有当前用户证书，缺少身份时拒绝运行，不创建证书或密钥。此前探针前后证书集合一致。
- 默认弱网同版本各 5 轮：固定缓冲空转中位数 8350 ms、丢弃中位数 830 块；自适应缓冲降至 3840 ms、369 块，但有 1/5 轮视频最大帧龄 3048 ms 超过 3000 ms 门槛。音频连续性与弱网视频门禁仍未关闭。逐轮数据见 W1 状态文档。
- 本次归档重新执行 Flutter、Go、管理台与受影响原生门禁，最终结果见 W1 状态文档“本次归档验证”。较早测试数字仍保留原证据范围。
- 继续沿用既有安排：双机验收后置，本机可独立完成的 W2 工作继续推进；W1 保留发布验收待办。

具体完成状态以 [当前状态入口](current-status-and-next-plan-2026-11-17.md) 和各项原始验收记录为准。

## 3. 接下来按顺序执行

| 顺序 | 工作包 | 具体动作 | 交付与退出条件 |
| --- | --- | --- | --- |
| 1 | 归档当前实现 | 2026-11-23 已将源码、测试、验收脚本及开发记录作为当前快照归档；本机 `.obj`/`.exe` 与 `test-temp/` 排除 | 本次归档不等于全量门禁重跑；未关闭项和验证边界见状态入口及审核记录 |
| 2 | C03 音频连续性修复（组合门禁已通过） | 候选 C 固定二进制干净/弱网各五轮 10/10 PASS；AVC 重配置/解码三场景通过，历史失败证据保留 | 既有音频预算、稳定链路 skew 和 3000 ms 弱网帧龄门槛未放宽；画质、真实音质与设备体验继续在下一工作包验收 |
| 3 | C03 真实音频与窗口控制验收 | 双标签合成音频静音隔离、持续解码和 C01 首断/末断 lease loopback 已通过；2026-11-28 Release 复验确认 A/B 静音互不串用、隐藏/切回保持状态、合成 audio sink 丢弃输出；下一步仍需可控语音和下行播放参考验证麦克风可懂度、AEC/降噪及真实设备切换 | 真实音频/麦克风与物理电源行为证据仍缺；同一连接子窗口状态一致，独立连接互不误操作；双机后置 |
| 4 | C02/C03 显示场景收口 | 2026-11-28 Release loopback 两次验证合成双逻辑显示器子窗口随父标签切换，断开 A 只关闭 A 子窗口，B 继续可见、streaming 和解码；本机只检测到一台 2560×1440 显示器，未改拓扑 | 仍需按可用真实硬件验证混合 DPI、旋转、全屏、多屏布局与热插拔；核对视图、光标、输入坐标及离屏窗口恢复。几何单测/合成显示不替代物理场景 |
| 5 | C03 多连接标签页 | 基础容器、新建、切换、输入隔离、兄弟媒体连续性、逐标签录制/静音 UI、音频隔离、C01 lease 释放及合成双逻辑显示器父子窗口生命周期已有 loopback 证据；Ctrl+Tab/Ctrl+Shift+Tab、合成自动重复防连切及 WM_KEYUP 消费 trace 通过 Release loopback；UIA 名称/选中/焦点事件、普通 Tab 在原生栏与 Flutter 首尾控件间双向遍历及控制开启的 dry-run 输入隔离已验证；远端 physical/local Ctrl+Tab 与本地栏 Ctrl+Tab 分别保留远端语义/本地焦点，8 项输入边界专项通过；正常关闭及无效 HWND 下真实 `PostMessageW` 失败回滚均有 Release loopback 验收 | 单标签 repeat/失活 key-up、远端快捷键截获和本地栏焦点问题已修复并通过定向回归；NVDA 便携初始化受当前低完整性环境限制，真实播报待合适环境；12:05/12:08 历史退出根因、关闭辅助技术入口、队列满载、物理显示/电源、双机/长时验收仍待 |
| 6 | H03 主机整链验收与 C04 输入体验 | H03 查看端恢复及主机归档本机整链均已实现；Release tunnel 子进程已由 C++ `TunnelProcess` 拉起并通过私有 CA/CONNECT 代理、父进程强杀回收和 offset 恢复 E2E；2026-11-23 又以真实便携 `chast-host`、合成 VP9 桌面和真实 tunnel 完成封口上传、owner/SHA-256/源文件保留验收。C04 剪贴板按键发送、触控板、SVG、边缘滚动/样式及可配置快捷键实现和自动化已完成 | H03 生产服务/ProgramData/防火墙、双机验收后置，主机源 MP4 不自动删除；C04 本地输入法 US/德语/中文 12 项实际窗口 dry-run 及状态恢复已通过；真实剪贴板应用互通、双机输入最终效果/其他 IME 和物理触控板仍待 |

工作包 2 的组合门禁及双标签 loopback 音频/租约、合成双逻辑显示器父子窗口生命周期均已有通过证据；C03 本机 Ctrl+Tab 循环导航、自动重复防连切和 key-up 消费 trace 也已验证。工作包 3/4 的真实音频、历史窗口关闭退出根因和物理显示场景仍未全部关闭。无效 HWND 下真实 `PostMessageW` 失败回滚已于 2026-11-24 验收通过，但标签关闭后查看端进程退出的历史来源仍未定位，也未模拟消息队列满载。H03 查看端强杀重启及未封口文件保留策略、主机归档从真实 `chast-host` 封口到 tunnel/服务端的隔离 loopback 整链均已通过。下一步按可用设备补物理显示/音频/电源与 UIA 场景；当前仅有一个物理显示器，真实音频输出/麦克风测试也未执行；正式服务部署、ProgramData/防火墙、双机和 W1 外部验收仍未关闭。2026-11-23 源码快照已归档；本机生成物排除。前序发现账号隔离、越权、数据丢失、错误断开或核心连接阻断问题时，先修复并回归。

### 音频复测当前结论

早期两个单次样本如下，保留为历史起点；后续已有多轮数据，不再据此安排首次复测：

| 场景 | 时长 | starved | dropped | underruns | A/V skew |
| --- | --- | --- | --- | --- | --- |
| 干净链路 | 25 秒 | 400 ms | 42 | 2 | +22.8 ms |
| 默认弱网 | 25 秒 | 8170 ms | 812 | 2 | +18.0 ms |

同版本默认弱网 5 轮中，固定缓冲空转范围 8070–9200 ms，自适应为 2980–4510 ms；自适应组整体验证 4/5 通过。1200 kbps 起始视频码率对照空转中位数 1670 ms、丢弃中位数 152 块，5/5 整体验证通过，但伴随码率/帧率取舍，不修改产品默认 3000 kbps。可靠音频流空转中位数 7200 ms、丢弃中位数 709 块，未优于数据报。保留已学缓冲余量的实验效果较差且出现视频帧龄失败，已从源码撤回。

早期干净链路自适应 5 轮空转中位数 430 ms（380–520 ms），来自另一二进制，不能充当上述同版本交替对照。稳定链路既有 skew 目标仍为 ±40 ms；播放连续性尚未建立可失败门禁。真实 USB 麦克风信号 RMS 0.4、峰值 27 且缺下行参考，语音可懂度和 AEC/降噪效果继续待验。

## 4. 环境具备后恢复的 W1 验收

这些是发布条件，继续登记；双机后置不等于取消验收：

1. 在可回滚 Windows 测试环境验证正式 SCM 安装/卸载、worker、服务身份、异常恢复、安全桌面、Firewall COM 写入及失败回滚；补齐此前因 `SeRestorePrivilege` 不可用而 Skipped 的 owner 集成路径。
2. 使用第二台 Windows 验证实际键鼠、跨机文件传输、精确断开后非目标持续可用、真实断网/重连、NAT、IPv6 和代理链路。
3. 完成生产 PostgreSQL TLS/权限、整库备份恢复、故障切换及全管理台辅助技术验收。

W3 的加密密码同步/共享地址簿/治理能力，以及 W4 的多实例与生产部署继续沿用 [原执行方案](rustdesk-execution-plan-2026-11-16.md)，不在本轮提前扩大实现范围。

## 5. 验证与提交规则

- 每个实现切片运行受影响的定向回归、静态检查和必要构建；提交前按影响范围补完整 Flutter、Go、管理台及原生门禁。
- 分开记录“实现”“自动化”“本机实测”“双机/生产”证据；失败和 Skipped 单列。
- 较早归档已提交、推送到 `codex/complete-workspace-2026-11-20`；2026-11-23 快照按源码/测试/文档归档并排除本机生成物。GitHub 同步使用指定 SOCKS5 代理，并在推送后核对远端 HEAD；未重跑全量发布门禁时须明确记录。

## 6. 关联记录

- [当前完成状态与后续计划](current-status-and-next-plan-2026-11-17.md)
- [功能状态与阶段路线](feature-status-and-plan-2026-11-16.md)
- [W1 验收明细及 C03 最新证据](w1-status-and-next-plan-2026-11-19.md)
- [RustDesk 对照审核执行方案](rustdesk-execution-plan-2026-11-16.md)

### 2026-11-29 显示卸载补偿当前检查点

本分支现有工作继续完成 CRI1→CRR1→CDB1 的桌面恢复身份、文件前缀及原卸载 operation/管理员 decision 绑定，相关 Windows Release 回归 9/9（220.63 秒）通过。下一切片不是直接执行另一事务恢复，而是定义并验证依赖语义/顺序，再设计原日志与显示占用的排他交接和进程中断续接。真实双机不是本轮验收内容；真实驱动/显示/SCM/ProgramData、跨登录/重启及完整 W5 门禁仍待。当前改动留在工作区，未提交或推送；详细证据见[补偿设计记录](display-uninstall-compensation-design-2026-11-29.md#2026-11-29-cdb1-桌面恢复引用绑定)。

2026-11-30 已按计划明确多事务冲突矩阵并用测试证实：CDB1 绑定不代表事务因果关系；两个有效的活动拓扑/模式引用仍被 Terminal-only 门槛拒绝，六份隔离日志/绑定字节不变，`display_compensation_run` 1/1 PASS（8.92 秒）。下一工程项转为私有联合 topology lease 的竞争与进程交接/崩溃边界测试，之后增加 CCO1 持久决定/进度日志；在完成这些前不放开活动恢复。细节见[补偿设计记录](display-uninstall-compensation-design-2026-11-29.md#2026-11-30-多事务依赖语义与冲突矩阵)。
