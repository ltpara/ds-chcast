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

随后仍需实现获批计划的独立执行者能力交接、helper 崩溃后的安全接班和每个设备动作的独立结果确认。当前 opaque worker receipt 不能证明动作或设备效果真实发生；计划 codec、journal 和 CCOA1 都不执行设备操作。

适配器重启后的新 LUID 与旧身份映射、usbmmidd 对已删除 PnP 输出的精确重建能力、跨启动人工裁决、真实 Windows 显示/驱动/ACL/UAC/SCM/重启验收，以及 W1/W5 发布门禁仍待。H01 签名正向验收需要用户目前没有的真实发布证书和签名映像；该限制不阻碍隔离协调器开发。
