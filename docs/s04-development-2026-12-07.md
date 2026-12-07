# S04 开发与验证记录

本轮由用户于 2026-12-07 明确要求完成 S04 开发及验证，恢复该项开发。基线为 `73161e3`，保留本会话已完成的文件哈希取消修复及其六项原生回归。旧文档中的暂停、未提交和早期组件待办均按历史记录理解。

本轮交付位于分支 `codex/s04-recovery-receipts-2026-12-07`。此前三个提交完成文件源取消恢复、CFO6 来源重建和服务端签名回执；本轮继续补 Windows 机器 producer 的受保护目录 provisioning 与 service worker factory 接线。

## 交付范围

沿用 `unfinished-work-2026-12-07.md` 的九项 S04 工作，不将单个恢复 owner 的成功解释为原事务成功，不用旧数值 HANDLE 执行恢复，不重写原未知 API 返回值，不在缺少当前授权及实际资源证据时开放生产恢复入口。

- [ ] 原 source/reader/hash/access/线程恢复及寿命关联的完整可信重建。
- [ ] 目录完整来源、子到父清理、原借用/barrier 和逐列表终态。
- [ ] 其他原生资源的独立恢复证据及整事务最终处置。
- [ ] ClipboardStaging/HostServer 的完整生产持久树。
- [ ] 机器 producer/broker 接线，跨进程/SID、容量和再次崩溃覆盖。Windows service worker 已接入固定机器根和 producer factory；受限 broker、跨 SID 恢复及真实 SCM/SYSTEM 验收仍待。
- [ ] 无检查点、旧版本、未知效果及确认丢失的明确处置。
- [ ] 全部来源事务及恢复参加者终态、退役和归档约束。
- [ ] 设备签名回执、服务端验签/持久确认/幂等与离线重试。
- [ ] 账号组绑定、激活、求值来源及管理台/客户端 UI。

## 当前工作

实现 CFO6 历史读取：从同一已验证日志快照重建原文件准备、逻辑 reader、token 获取/借用、原线程作用域、独立恢复资源和寿命成员，并核对逻辑结果与原 native Intent/Result 摘要。源进程句柄仅保留为证据，不生成 token 或线程使用权限。同时重建原目录父子顺序与寿命身份：目录裁决以 `FILE_DIRECTORY_FILE` 打开句柄，并在每个原目录子项完成各自独立处置前拒绝父目录处置。

服务端新增加密签名的原生控制回执（`POST /v1/hosts/{peer}/control-role/receipt`，迁移 37）：回执绑定 subject、revision、policy serial、runtime 与来源头，按 sequence 幂等去重，旧回执保持可审计但不能激活新 revision。

提交前在本机复核：Go `go build ./...`、相关包 `go vet` 与 `go test ./internal/account ./internal/api ./internal/identity ./internal/controlrole` 全部通过；Windows Release 重建 `chast-control-cleanup-receive-recovery-test`、`chast-control-cleanup-source-test`、`chast-file-transfer-test` 后，`ctest -R "control_cleanup_file_adjudication|control_cleanup_source"` 四项与 `file_transfer` 一项全部通过（无失败/跳过）。

构建与测试记录保存在 `build-review-clean/s04-*`。各阶段独立记录，不合并重叠测试数字为全量验收。实际物理设备、管理员机器变更、双机与生产验收需有各自证据。

## 拉取后的取消恢复修复（2026-12-07）

在 `3be20a5` 上补充审核并修复 CFO6 取消恢复：原生 Read/Seek 已改变文件位置时，逻辑操作仍可能因取消、撤权或摘要计算失败而返回失败。旧重建器跳过整个失败结果，导致随后成功的 Release 被判为位置不一致。现在对照原生 Intent/Result 校验 API、句柄关联、偏移及实际读取字节数，再保留失败操作已观察到的位置；哈希进度和摘要必须保持失败前的值，不将逻辑失败或原生结果确认丢失解释为成功。

新增七种离开原进程后的来源场景，包含正常哈希、未知原生结果、哈希取消、读取取消、seek 撤权、原生读取成功但摘要失败，以及未知原生结果后的成功 Release。恢复后核对原文件仍存在、原日志未变、逻辑失败与 Release 成功分别保留，未知效果仍为未知。另覆盖多块文件在第二块读取后取消，保留第一块哈希状态；使用具有有效外层日志链的隔离副本，确认伪造位置、哈希长度、摘要、缺失原生证据及修改读取字节数均被拒绝。

修复前先运行新增回归，四条取消/失败路径均复现拒绝重建；修复后的两个专项入口通过。记录位于本地 `test-temp/fix-source-reconstruction-3be20a5-20261207/`，与前轮 `test-temp/review-github-3be20a5-20261207/` 审核失败证据分别保留。

最终 Release 重建恢复、source、host-control 和 file-transfer 四个测试目标后，`control_cleanup_file_adjudication`、`control_cleanup_source`、`control_cleanup_source_host`、`control_cleanup_source_legacy_host`、`file_transfer` **5/5 通过（148.80 秒，无失败或跳过）**。新增专项已包含在前两项中，不重复累加为更多独立测试。最终构建和测试日志分别为 `final-build.log`、`final-ctest.log`；本轮未修改 Go/Flutter，也未重跑其测试或执行实机验收。

本次只关闭已确认的取消日志重建缺陷。S04 九项整体仍未完成：生产目录恢复接线、完整来源事务终态、主机签名上报/离线重试、服务端确认后的归档及绑定/UI 仍按前述计划推进。

## Windows 机器 producer 接线（2026-12-07）

新增 [Windows 机器 producer 接线记录](control-role-machine-producer-2026-12-07.md)。服务安装和启动会 provision `%ProgramData%\\chast\\control-cleanup`，worker 由 SYSTEM token 启动并使用实际 host identity 打开该根；托盘不直接写机器 journal。随后加入受保护 broker 基础入口，绑定调用方 logon SID、host/runtime/session、worker PID/创建时间、worker epoch、一次性 token 和连续请求序号，只允许 worker 自己执行 `CleanupRetry`。Release `host_parity` **1/1（220.03 秒）**及三个持久 HostServer 回归 **3/3（71.50 秒）**通过。恢复 claim、跨 SID/崩溃恢复、真实 SCM/SYSTEM 验收、完整资源树、签名回执/确认、绑定/UI 和 H02 继续是后续工作。

## ClipboardStaging participant recovery（2026-12-08）

本轮新增 [ClipboardStaging/file tree participant recovery 记录](control-role-file-tree-recovery-2026-12-08.md)。worker 在已确认的 recovery claim 上从同一份 sealed lineage 发现 payload、sidecar、目录、receiver、parent borrow 和 lifetime barrier，并按文件/sidecar、receiver、子目录到父目录、borrow/barrier 的依赖顺序协调。native file/directory participant 使用根据原 session、原 resource 和 role 稳定派生的持久 ID；恢复不会采用旧数值 HANDLE，也不会把完整来源历史复制进单个 participant frame。participant 已有 predecessor terminal proof 时直接重建终态；predecessor 留有未确认的 native Intent 时保持 blocked/unknown，不改写成 NotSubmitted，也不重复 native API。

本轮修复还拒绝把 adjudication claim 的保留 resource ID `64` 当作 participant ID。原始 ClipboardStaging barrier 本身可以使用 source session 的 resource `64`，coordinator 已按 session 边界区分它。跨 worker successor 回归覆盖了前一 worker 创建 claim、完成 native participant、退出，后续 worker 重建 successor claim 和 participants 的过程，验证不重复 Delete；同一 claim 重建、borrow/barrier 发现、目录父子顺序、权限撤销、替换文件、hard link、外部句柄、确认丢失和 CFO6 source 场景也已通过。

最终验证：Windows Release 构建 `chast-control-cleanup-receive-recovery-test` 与 `chast-service` 成功；`--file-adjudication-tests` 全部通过；CTest `control_cleanup_adjudication` 与 `control_cleanup_file_adjudication` **2/2 通过（80.10 秒）**。构建中的既有 MSVC 默认库冲突警告仍存在，但没有新增编译错误。本轮仍未进行真实 SCM/SYSTEM、跨 logon SID、服务崩溃自动重启、注销/登录或物理剪贴板验收。

本轮只完成 participant coordinator 的阶段性交付，不关闭 S04。receiver 的真实接收/发布 terminal proof、lifetime barrier 的独立原始退出证明、原事务最终 disposition/退役/归档、其他资源 participant、跨 SID 服务接管、签名回执确认和绑定/UI 继续按[未完成工作清单](unfinished-work-2026-12-07.md)推进。
