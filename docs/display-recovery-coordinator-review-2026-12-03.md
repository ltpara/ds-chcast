# 多事务显示恢复计划的审阅与批准

日期：2026-12-03；分支：`codex/complete-workspace-2026-11-20`。

## 已完成

- 新增受保护的 **CCOA1** 不可变批准记录。批准绑定完整 canonical CCO1 字节的 SHA-256、操作与决定 ID，并记录 Windows 当前提升管理员 SID、启动和登录上下文及 UTC 时间；计划自带的 SID/时间只作为不可信声明展示。记录先暂存、刷盘、原子发布，再读回校验。
- CCOJ1 进度追加前必须重新验证 CCOA1 与当前精确计划及批准上下文一致。缺少、损坏、错配或孤立批准记录时，不接受进度追加，pending gate 继续阻止普通显示事务。
- 新增只读计划审阅入口。它先从受保护固定路径读取 CCOJ1/CCO1，提取依赖 ID 后获取联合 recovery reservation，再只读重开日志、核对依赖绑定，并要求 canonical 计划字节与初次读取完全一致。只在预检读取的计划字段不能作为执行许可。
- 审阅日志覆盖最终 CCD 布局及全部路径/模式、每个 CDB1 源绑定和 disposition、runtime/saved registry mode 目标、完整动作顺序/前置依赖，以及用于批准的完整 SHA-256。claimed SID/time 显式标记为 untrusted。
- CLI：`chast-host.exe --vdisplay review-recovery-plan` 查看计划；审阅后使用 `chast-host.exe --vdisplay approve-recovery-plan --sha256 <64位小写SHA-256>` 明确批准该精确计划。可用 `--log <文件>` 保存审阅记录。批准不会运行设备或显示动作。

## 验证

Windows Release `chast-host` 与 `chast-display-installer-test` 构建通过。首次关联测试 `display_installer`、`display_compensation_run`、四项 coordinator 测试及 `virtual_display` **7/7 PASS，99.33 秒**。加入端到端的 pending-plan bootstrap、重新获取 reservation 和只读复核回归后，`display_recovery_coordinator_approval` 与 `virtual_display` 再次 **2/2 PASS，0.92 秒**。

验证使用隔离机器状态目录、合成布局和 Windows API；没有操作真实显示、驱动、注册表、SCM 或真实 ProgramData，也没有以真实设备执行批准后的恢复。构建保留仓库既有链接/变量隐藏警告。

## 尚未完成与下一步

2026-12-03 后续已补上 reservation 驱动的 CCO1 生成器及产品 CLI：

```text
chast-host.exe --vdisplay create-recovery-plan --operation <32位小写ID> --layout-target baseline|current [--topology-disposition restore|preserve] [--mode-disposition restore|preserve --runtime-target original|current --saved-target original|current]
```

命令只从固定 per-user 活动日志发现精确事务 ID；每份活动来源都必须显式给 disposition。它在联合 reservation 中双样本观察当前布局及 CPM1 runtime/saved 两个 plane，目标必须是明确选择的 current/uninstall baseline（生成器 API 也接受唯一映射的 CVD6 快照）。写入前重新核验 CDB1/source binding，并原子发布唯一 pending CCO1。CLI 目前不暴露 CVD6 snapshot 选择器。

目标输出集合必须与当前活动 CCD 完全一致；不接受缺失、额外、重复或 adapter LUID 不一致的输出，因为精确 PnP 重建与跨 LUID 身份证明尚未实现。计划生成后仅供审阅/批准，批准仍不执行动作。最终 Windows Release 关联 CTest **8/8 PASS，100.72 秒**；planner 专项覆盖 **12/12 场景，0.59 秒**。测试只使用隔离日志、合成布局和 fake backend。

2026-12-03 新增已批准计划的只读验证执行器：`chast-host.exe --vdisplay verify-recovery-plan` 重新发现固定 pending 计划、取得精确联合 reservation、重新打开计划并验证 CCOA1；仅接受全部由 `VerifyLayout`、`VerifyRuntimeMode`、`VerifySavedMode` 组成的 DAG。每个动作前复核 source binding，以两轮相同的布局/模式双样本观察分别追加 `ObservationReceipt` 与 `EffectConfirmed`，允许在 Intent 或 ObservationReceipt 后中断并从只读观察安全续接。出现任何写设备或 PnP 动作就先行拒绝；没有调用显示/模式写接口，源日志和 pending gate 仍保持活动。

Windows Release `chast-host` 与 installer test 构建通过；新增 verifier 故障注入及 CLI 回归 **2/2 PASS**，受影响的完整关联 CTest **9/9 PASS，101.22 秒**。隔离测试覆盖 Intent 后续接、ObservationReceipt 持久后读取中断再续接、精确逐动作证据链、写动作计划零进度拒绝，以及 fake mode backend 写计数为零。此 `ObservationReceipt` 是只读观察证据，不是独立 worker 或写动作回执；截至只读 verifier 阶段，获批写动作执行者、helper 能力交接、崩溃接班和设备效果确认尚未实现。

2026-12-03 后续新增获批布局恢复执行器及 CLI：`chast-host.exe --vdisplay execute-recovery-plan`。它只接受精确批准计划中的 `RestoreLayout`、`VerifyLayout`、`VerifyRuntimeMode` 和 `VerifySavedMode`。写动作意图先持久化执行前拓扑 SHA-256；每次接手时，只有当前拓扑仍匹配该前置状态才重试，精确目标状态可经独立双样本观察后记录为恢复接手回执，其他状态一律保留 pending。写动作经 `chast-display-guard.exe` 子进程提交；子进程在进程创建时加入关闭即终止的 Job，只继承单个共享内存请求句柄，并重新核验桌面、输出身份和前置拓扑。协调器随后持久化进程回执，并独立双样本确认精确目标后追加 `EffectConfirmed`。模式写入、适配器操作与 PnP 重建在任何进度记录前拒绝；源日志和 coordinator pending gate 不在本阶段清除。

Windows Release `chast-host` 与 `chast-display-installer-test` 构建通过，新增 helper handoff 与 Job-close 两项实际进程测试后，关联 CTest **13/13 PASS，103.03 秒**。fake-worker 场景覆盖获批动作筛选、同前置状态安全重试、外部布局变化时拒绝重放、回执丢失后的只读接手、模式双平面验证写计数为零及 CLI 解析。真实 helper 集成测试经生产启动器创建 `chast-display-guard.exe` 子进程，将其加入指定 Job，并通过单一继承共享内存接收回执；故意错误的前置摘要使 helper 在任何 `SetDisplayConfig` 调用前返回 `ERROR_REVISION_MISMATCH`（退出码 8），实际桌面拓扑前后相同。Job-close 测试复用生产进程创建器，使用仅发 ready 信号并等待的测试子进程，验证关闭最后的 Job 句柄会终止它。此次不执行真实显示写入；父进程崩溃后的事务接班、helper 超时/异常退出和真实硬件恢复仍待。进程测试也暴露并修复了进程属性值指向 `init()` 局部句柄变量的问题；现在句柄列表由属性所有者持有，且子进程恢复前验证了 Job 成员关系。

2026-12-03 已将生产 helper 等待路径提取为受监督等待函数：等待超时或 API 等待失败时终止专属 Job，并等待子进程排空；超时错误明确保留 pending 动作供后续重试。新增真实子进程超时 CTest：测试 worker 发出 ready 后无限等待，生产等待函数在 50 ms 超时后终止 Job，验证子进程退出码 92 且已退出。该测试不触碰显示状态。Windows Release `chast-host` 与 `chast-display-installer-test` 构建通过；新增超时/Job-close 专项 **2/2 PASS，0.24 秒**，14 项关联 CTest **14/14 PASS，102.21 秒**。此次仍未做真实显示写入；启动后异常退出和协调器进程崩溃后的端到端日志接班仍待。

下一步补真实 mode helper 在设备提交后异常退出、coordinator/helper 交界回执丢失，以及执行期间桌面/登录上下文变化的故障注入；实现 adapter LUID 变化映射、精确 PnP 输出重建和源事务最终归档。布局与 mode 的生产正向写入路径仍需在专门可回滚环境中验收。

适配器重启后的新 LUID 与旧身份映射、usbmmidd 对已删除 PnP 输出的精确重建能力、跨启动人工裁决、真实 Windows 显示/驱动/ACL/UAC/SCM/重启验收，以及 W1/W5 发布门禁仍待。H01 签名正向验收需要用户目前没有的真实发布证书和签名映像；该限制不阻碍隔离协调器开发。

2026-12-03 跨进程协调器崩溃接班验证：测试使用真实独立协调器子进程、受保护 CCOJ1/CCOA1 文件及生产 recovery reservation；两个边界分别在 ActionIntent 刷盘后、模拟布局效果写入后立即强杀协调器。新进程重新取得源日志与拓扑 lease，确认磁盘上仅有完整 ActionIntent：若合成当前状态仍等于持久前置状态则按原批准动作重试，若已等于精确目标则不重放写动作而写入 RecoveryReceipt，之后均独立确认效果并完成布局验证。测试覆盖 2/2 崩溃边界；Release installer test 构建通过，关联 CTest 15/15 PASS，103.33 秒。桌面状态通过隔离文件和 fake worker 表示，未调用真实 SetDisplayConfig，也没有改动物理显示器；该验证证明协调器日志/租约的进程级接手，不证明真实 worker 在设备写入窗口内崩溃时的驱动与 CCD 行为。

当前下一步：把 adapter LUID 变化映射与精确 PnP 输出重建作为一个身份恢复链实现：必须通过当前 monitor interface、PnP instance 和完整 CCD 输出映射唯一重绑定，不能只因 LUID 变化就放宽匹配；同时完成源事务最终归档。随后在专门可回滚环境验收真实布局和 runtime/saved mode 正向写入及 Windows 显示/驱动/ACL/UAC/SCM/重启路径，并完成 W1/W5 发布门禁。H01 签名正向验收因缺少真实发布证书和签名映像暂不可做，但不阻碍隔离开发。

2026-12-03 helper 超时清理回退：生产等待函数在专属 Job 的 `TerminateJobObject` 失败时，改为直接 `TerminateProcess`，并记录 Job、进程终止及排空阶段的 Win32 错误；等待失败仍保留可重试 pending。超时专项保留 Job 终止成功场景，另用非 Job 事件句柄触发 Job 终止失败，确认直接进程终止后子进程排空且退出码为 92。Release `chast-host` 与 installer test 构建通过；关联 CTest **16/16 PASS，148.84 秒**。测试只运行隔离等待子进程，没有执行显示或驱动写入；真实 helper 提交结果不确定与跨进程崩溃接班仍待后续故障注入。

2026-12-03 真实 helper 提交前退出接入：在隔离计划执行测试中调用生产 helper 启动器与 `chast-display-guard.exe`，故意提交零计划摘要，helper 在任何显示 API 或 `SetDisplayConfig` 前返回 `ERROR_INVALID_DATA`。测试确认 helper 进程身份/拒绝回执有效、真实桌面捕获字节前后相同、协调器只持久化 `ActionIntent`，外部第三态保持拒绝，回到精确前置状态后可安全重试并完成。Release installer test 构建通过，`display_recovery_coordinator_execute` 与 `display_recovery_coordinator_helper_handoff` **2/2 PASS**。这证明拒绝路径及 pending 续接，不覆盖真实提交后异常退出的 CCD 效果。

2026-12-03 获批 runtime/saved mode 恢复执行：新增条件 mode-plane 写入原语，先以 identity-bracketed 双样本观察核对精确前置语义值；runtime 与 saved registry plane 分开写，API 请求只含尺寸/刷新率/色深，保留位置、方向和其他布局字段。新增 CWM1 单句柄共享内存请求并复用固定 `chast-display-guard.exe`、精确 Job 监督与排空；helper 校验父进程创建时间/会话、非零计划/动作摘要及重算后的 mode 前置值摘要，并以 monitor interface 与 adapter LUID 限定写入对象。协调器现在接受获批 `RestoreRuntimeMode`/`RestoreSavedMode`，先持久化 mode-plane 前置摘要，再由 helper 条件写入；目标观察已成立但进程回执缺失时记录 `RecoveryReceipt`，其余成功路径先记录 `WorkerReceipt`，之后独立双样本复核才写 `EffectConfirmed`。第三状态保持 pending 并禁止重放，回到精确前置值可安全重试。测试覆盖 runtime/saved 写入、保留 saved 布局、helper 提交后回执丢失接手、提交前无效果退出后遇第三态拒绝并恢复前置值续接；真实 mode helper 的隔离启动测试使用不存在设备验证受监督拒绝，未进行真实 mode 写入。Release `chast-host`、installer test 和 persistent mode test 构建成功，相关 CTest **17/17 PASS，150.40 秒**，`persistent_display_mode` 专项亦通过。真实设备正向写入、写期间会话/桌面上下文复核、跨进程 helper 崩溃及源日志归档仍待。
2026-12-03 获批 runtime/saved mode 恢复执行：新增条件 mode-plane 写入原语，先以 identity-bracketed 双样本观察核对精确前置语义值；runtime 与 saved registry plane 分开写，API 请求只含尺寸/刷新率/色深，保留位置、方向和其他布局字段。新增 CWM1 单句柄共享内存请求并复用固定 `chast-display-guard.exe`、精确 Job 监督与排空；helper 校验父进程创建时间/会话、非零计划/动作摘要及重算后的 mode 前置值摘要，并以 monitor interface 与 adapter LUID 限定写入对象。协调器现在接受获批 `RestoreRuntimeMode`/`RestoreSavedMode`，先持久化 mode-plane 前置摘要，再由 helper 条件写入；目标观察已成立但进程回执缺失时记录 `RecoveryReceipt`，其余成功路径先记录 `WorkerReceipt`，之后独立双样本复核才写 `EffectConfirmed`。第三状态保持 pending 并禁止重放，回到精确前置值可安全重试。测试覆盖 runtime/saved 写入、保留 saved 布局、helper 提交后回执丢失接手、提交前无效果退出后遇第三态拒绝并恢复前置值续接；真实 mode helper 的隔离启动测试使用不存在设备验证受监督拒绝，未进行真实 mode 写入。Release `chast-host`、installer test 和 persistent mode test 构建成功，关联 15 项 CTest **15/15 PASS，46.71 秒**。真实设备正向写入、写期间会话/桌面上下文复核、跨进程 helper 崩溃及源日志归档仍待。

2026-12-03 恢复顺序约束：CCO1 planner 现在先恢复并双样本确认 saved registry plane，再恢复 runtime plane，避免待放弃的 saved profile 在中断或重启后重新应用；计划验证器也强制 runtime restore 依赖 saved restore 与 saved verification。新增回归确保 runtime-first 的序列化计划会被拒绝，并更新接手日志断言。Windows Release `chast-host`、installer test、persistent mode test 构建通过；persistent mode、compensation 和 coordinator 关联 CTest **15/15 PASS，46.71 秒**。测试使用合成布局与内存 mode backend，没有在真实显示器上执行写入。

2026-12-03 mode 写入上下文复核：协调器在每次 mode 观察前后双样本读取当前用户/登录/启动身份，并要求与获批计划一致；同时验证会话仍活动、未锁定，线程和输入桌面均为 `WinSta0\Default`。CWM1 helper 将获批桌面上下文作为单句柄 capability 的一部分，在调用条件 mode 写入前复核当前身份和桌面，写入返回后再次检查；上下文变化则不回报成功，协调器保持 pending。新增隔离测试在布局恢复后模拟登录身份变化，确认 mode 写入前没有新 Intent 或 helper 调用，身份恢复后可接手完成；真实 helper 的错误身份测试确认在任何模式 API 前拒绝，当前桌面保持不变。Release `chast-host`、installer test、persistent mode test 构建成功；15 项关联 CTest **15/15 PASS，47.49 秒**。没有操作真实显示模式。
2026-12-03 mode helper 写入后强杀接手：新增独立测试子进程，经生产条件 mode-plane 写入原语和隔离文件后端将 runtime plane 写到获批目标，再于 helper 回执前强杀。协调器读取到精确目标后写入 RecoveryReceipt，不重放写入；随后双样本独立确认并追加 EffectConfirmed，saved/runtime 两个 plane 各只写入一次。Release `chast-host`、`chast-display-installer-test`、`chast-persistent-display-mode-test` 构建通过；17 项关联 CTest **17/17 PASS，157.92 秒**。测试没有调用真实显示 API 或改动物理显示器。真实设备正向写入、adapter LUID 与 PnP/CCD 身份重绑定、源事务归档及 W1/W5 门禁仍待。
