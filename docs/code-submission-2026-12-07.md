# 2026-12-07 源码提交记录

本记录描述当前 Windows 开发分支的累计交付和本轮机器 producer 接线。当前分支：`codex/s04-recovery-receipts-2026-12-07`；本轮基线：`3fb11b4`。此前的提交、历史阶段文档和本轮新增修改共同组成当前开发候选；提交 ID 与 GitHub 同步结果以本页末尾及分支 Git 历史为准。

## 提交范围

- 安装器在仅更新文件、未执行驱动最终确认时，继续保留既有恢复记录和备份。
- 原生资源清理与实际 owner 保留、逐资源持久意图/原返回值、原目录/文件/访问和寿命绑定、QUIC/HostServer 可配置持久准入。
- 接收检查点、原来源重建、独立当前授权、唯一申领、只读核查、可写接续/发布、多代恢复及全部来源参加者的裁决 fence。
- 原文件完整父链/相关发布名称、新实际句柄的身份与 namespace 核查、暂存文件处置、确认丢失协调和独立收尾。
- 配套测试、阶段记录、当前台账及[未完成工作清单](unfinished-work-2026-12-07.md)。
- Windows service worker 的机器清理目录 provisioning、受保护目录校验、实际 host identity factory，以及生产接线边界文档。
- worker 只读恢复扫描状态、service broker 状态字段和空 journal/live owner 回归。

## 本轮提交

本轮先后提交 `feat(control): wire machine cleanup producer`、`feat(control): add authenticated cleanup broker` 和 `docs: record cleanup broker progress`。本轮新增受保护 broker v3：worker 绑定调用方 logon SID、host/runtime/session、worker PID/创建时间、epoch、一次性 token 和连续请求序号；托盘只可请求 worker 自己执行的 `CleanupRetry`，不获得 journal 路径、句柄或 native resource capability。普通托盘不直接写机器 journal；恢复 claim、跨 SID 接管和真实 SCM/SYSTEM 验收仍未实现。

## 已有验证

最终 Windows Release 主机及相关测试构建通过。原生文件阶段的四项定向测试 **4/4（86.66 秒）**，随后同一阶段最终输入的十一项联动 **11/11（334.25 秒）**通过，无失败/跳过；各批次独立保存。详见[原生文件裁决阶段](control-role-native-file-adjudication-2026-12-07.md)。

本次提交前已核对原生文件阶段冻结的全部 160 个源码/文档输入、七个二进制和五个保留产物。产品源码与该快照一致；提交说明及当前台账的提交状态是之后补充的文档变化。新增 broker 后重建 `chast-host-parity-test`、`chast-service`、`chast-host-control-test`；完整 `host_parity` **1/1（220.03 秒）**，持久主机回归 `control_cleanup_source_host`、`control_cleanup_source_legacy_host`、`control_cleanup_host` **3/3（71.50 秒）**，无失败或跳过。安装器定向回归及 vet 沿用[2026-12-06 后续修复记录](review-followup-fixes-2026-12-06.md)的独立证据。本次未重跑全部 132 项安全 allowlist 或 Go/Flutter 全量。

构建日志、测试日志、输入/工作区快照保存在本地 `test-temp`；构建产物及五个既有探针/测试产物保留在本机。Git 源码提交不代表这些本地证据或二进制已上传。

## 功能与记录状态

代码开发已继续推进，但 S04/H02 整体仍未完成，默认生产持久恢复入口仍受可信启动角色限制。本次提交不等于开放完整生产入口、正式签名/打包/部署或完成实机验收。

早期阶段文档中的“未提交、未推送”描述是对应阶段写入时的工作区状态，按历史快照理解；本记录及分支实际 Git 历史用于核对当前提交。未完成工作仍以[当前清单](unfinished-work-2026-12-07.md)为准：原目录/列表和其余资源的最终裁决、原事务终态/退役、签名回执/服务端确认/归档、完整生产树、受限 broker、跨 SID 恢复、绑定/UI 和 H02 仍待，C03 最后。

本轮提交 ID：`cd16a1b`（`feat(control): wire machine cleanup producer`）、`3c4b7b1`（`feat(control): add authenticated cleanup broker`）、`e4ea81b`（`docs: record cleanup broker progress`）和 `3527d3c`（`test(control): cover broker failure paths`）。新增提交补充了 10 项原始 Windows broker 异常路径断言及 `control-role-broker-2026-12-08.md`。前述提交已通过 `http://127.0.0.1:10808` 推送；本页补记需在本次文档提交后再次推送。
本轮提交 ID：`cd16a1b`（`feat(control): wire machine cleanup producer`）、`3c4b7b1`（`feat(control): add authenticated cleanup broker`）、`e4ea81b`（`docs: record cleanup broker progress`）、`3527d3c`（`test(control): cover broker failure paths`）和 `26a34b0`（`docs: record broker failure coverage`）。本次恢复扫描实现和文档将在下一提交中补充；此前提交已通过 `http://127.0.0.1:10808` 推送，本次提交完成后仍需再次推送。

本次恢复扫描验证：Release `chast-control-cleanup-admission-test`、`chast-host-parity-test`、`chast-service` 构建通过；`control_cleanup_admission` **1/1（34.23 秒）**，最终 `host_parity` **1/1（219.01 秒）**通过。该阶段只读重建恢复状态，不创建 claim，不执行真实资源恢复。
