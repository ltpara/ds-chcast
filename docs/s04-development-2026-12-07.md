# S04 开发与验证记录

五项未闭环工作的统一完成条件见[五项闭环工作与验收标准](s04-closure-acceptance-standards-2026-12-09.md)。本文后续阶段日志是历史证据；验收状态以该标准表和[未完成工作清单](unfinished-work-2026-12-07.md)当前表格为准。

## 服务端 ACK 的 CRA1 本地 handoff（2026-12-09）

Go tunnel agent 在服务端持久确认回执后，现将 `reported_at_ms` 和 `current` 与回执身份、策略、runtime、sequence、source head、状态及 digest 一起写入 CRA1，并使用当前设备 Ed25519 密钥签名；ACK 通过 digest/公钥指纹命名并先落盘，再由 agent 清理对应 JSON spool。native 增加 CRA1 规范解码、当前 `tunnel_key` 派生公钥匹配、签名域验证、文件名绑定及机器状态文件信任检查接口。Go 与 native 共用的确定性签名向量通过 Release 定向测试，`go test ./internal/controlrole ./internal/agent -run 'TestControlRoleReceipt' -count=1` 通过。

**边界：**native 尚未扫描并消费 ACK 文件，也未将 receipt source/ACK 事件写入原始 cleanup journal；ACK 与最终化 proof 的同源 replay、崩溃恢复、归档/压缩均未实现。当前 ACK 文件只是 agent 到 native 的签名 handoff，不能据此声称本地 journal 已接受确认或允许删除/归档来源历史。验证命令为 `cmake --build build-review-clean --config Release --target chast-control-cleanup-receive-recovery-test -- /m` 与 `build-review-clean/Release/chast-control-cleanup-receive-recovery-test.exe --receipt-ack-tests`；两者通过。Debug 测试可编译 `chast.host`，但测试可执行文件链接因环境缺少 `vpld.lib` 失败，故本轮使用 Release 测试结果。

## Flutter 回执响应一致性（2026-12-09）

Flutter 的 `ControlRoleReceiptStatus` 之前会跳过非对象资源项，并允许服务端整体状态与资源状态互相矛盾，可能将损坏响应显示为错误的资源数量或“清理已完成”。现在按服务端 canonical 规则检查回执摘要字段的十六进制格式、版本/来源身份、每项资源身份及 kind、重复项和状态关系；Flutter 不会自行重算摘要或验证设备签名，设备签名由服务端接收回执时验证。解析器拒绝缺字段、无效状态和身份冲突，合法 `applied` 仍可包含 pending。`cd app && flutter test test/server_api_test.dart` **123 项通过**。该项修复提升了 UI 对服务端已验证回执数据的结构保真度，不构成管理台浏览器 E2E、真实登录账号集成或第三方剪贴板联测证据。

随后扩展托管 SessionPage widget 联测：通过活动会话工具栏入口打开回执对话框，验证当前设备/账号 token 参数、无回执、旧策略、pending 与 complete 展示、账号切换后的凭据使用、查询错误提示及归档边界说明。测试注入 receipt loader 以避开 Flutter widget-test 对真实 HttpClient 的拦截，因此服务端 HTTP 鉴权仍由 API 定向测试覆盖；这不替代真实服务环境验收。最近一次 `cd app && flutter test test/session_viewer_strategy_test.dart` **5 项通过**，定向 analyze 无问题。

随后对新增注入点和回执解析改动运行 Flutter 全量回归：`cd app && flutter test --reporter compact` **1163 项全部通过**；本次没有改动依赖声明。完整目标环境验收仍按五项闭环标准执行。

## 跨策略恢复回执修复（2026-12-09）

复审发现，当前策略接管旧策略事务后，旧策略组可能已有全部资源 verified、但整条事务尚未 finalization。旧逻辑仍生成 `cleanup_pending`，与资源明细矛盾，native canonical encoder 会拒绝该回执并中断同批后续 spool 发布。现改为仅在存在 pending 资源时将未结案组标为 `cleanup_pending`；资源已全部 verified 但事务尚未结案时保留 `applied`，finalization 并重放后才变为 `complete`。同时修复 spool 临时文件 ACL：先通过打开的文件句柄设定受保护 SYSTEM/Administrators DACL，再验权并原子发布。新增回归覆盖仅变 policy serial 与同时变 revision 两种切换、两份 canonical 回执、真实 spool 文件内容、journal replay、幂等重发和最终结案。Release 目标构建成功，CTest `control_cleanup_adjudication` **1/1 通过（80.27 秒）**，`git diff --check` 通过。

## 五项闭环推进：资源矩阵和回执状态保真（2026-12-09）

第 1 项的零副作用 producer-exit participant 回归现覆盖全部 11 种 `CSP1` application resource kind、`Input/CIP1`、未触发 effect 的 `Input/CIP2` 和 `Transport/CTS1`。故障子进程分别留下未知 Input intent 与对全部 11 种 `CSP1` 占位各注入一条未决 intent；逐个核对这些 source resource 与 receipt 仍 pending，且没有为这些 effectful source 生成精确 ID 对应的 `CNP1` participant，整条 source lineage 不允许 finalization。恢复树自身的其他 `CNP1` participant 不在断言范围。成功分支检查 11 类占位资源都由精确 producer exit proof 结算，并在 journal replay 后才进入 complete。此处是 journal intent 层的负向注入，不是对 11 种真实系统 API 效果的恢复证明。

修正 native receipt 聚合：原 producer 已有 adjudication fence 而整条 lineage 未 finalization 时，即使原 session 来不及写 End，也显示 `cleanup_pending`；只有无 fence 的未结束 session 才显示 `applied`。上述 fixture 同时断言恢复中 receipt 不会提前显示 complete，结案并 replay 后才显示 complete。扩展后 Release 构建 `chast-control-cleanup-receive-recovery-test` 成功，CTest `control_cleanup_adjudication` **1/1（77.05 秒）**通过；此前独立的 `control_cleanup_file_adjudication` **1/1（78.23 秒）**和 Go native receipt golden fixture 定向测试通过。该证据只覆盖零 effect placeholder 与 journal intent 未决时的 fail-closed，不宣称完成 11 种 kind 的真实 successor recovery。完整资源矩阵和本五项验收标准见[闭环标准](s04-closure-acceptance-standards-2026-12-09.md)。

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
- [x] 设备签名回执、服务端验签/持久确认/幂等与离线重试；设备回执状态管理台见本文末尾。
- [x] 指定账号及账号组绑定、求值来源、Web 管理台角色/绑定/回执页和 Flutter 客户端状态展示。
- [ ] 真实浏览器 UI 联测，以及服务端确认与原 journal 的原子关联、确认后的受控归档/压缩及 SYSTEM publisher ACL 实机验收。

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

## CFO6 successor 来源恢复（2026-12-09）

新增 [CFO6 文件来源 successor 恢复记录](control-role-file-source-recovery-2026-12-09.md)。`ControlCleanupFileSourceRecovery` 从 sealed source lineage 派生稳定 participant，使用后继 worker 的新 native owner 完成实际文件核验与关闭；来源组 proof 绑定原 CFO6 历史、关联来源资源、producer 退出观察和 native cleanup proof。跨 successor 重建可复用前代 terminal，而不重复 `AFI1` 文件检查。已确认效果记录为 `Verified`；未知 `Read` 则保留为 `Abandoned`/pending，恢复不会重放该读取或篡改原来源日志。

Windows Release 重建 `chast-control-cleanup-receive-recovery-test` 和 `chast-service` 成功。专项 `--source-successor-tests` 两个场景通过；CTest `control_cleanup_file_adjudication` 与 `control_cleanup_source_host` **2/2（112.79 秒）**通过，`git diff --check` 通过。既有 MSVC `LNK4098` 警告仍存在。该阶段没有完成 source namespace/effect 全局裁决、原事务最终 disposition、其他 native resource、签名回执与服务端确认、跨 SID 的真实 SYSTEM/SCM 验收或绑定/UI；S04 整体仍未完成。

## 路径式 ClipboardStaging 与系统 CF_HDROP 联测（2026-12-09）

新增 [路径式暂存与系统剪贴板联测记录](control-role-file-tree-recovery-2026-12-08.md#2026-12-09-路径式-clipboardstaging-与系统-cf_hdrop-联测)。通过真实 HostServer/QUIC 上传进入持久 ClipboardStaging，调用生产 `write_clipboard_files` 发布系统 CF_HDROP，并从剪贴板提供的宽字符路径用 Windows 文件 API 打开和核对实际上传内容；清空剪贴板后确认 producer 收尾及各 staging participant 独立 Verified。Release `chast-host-control-test` 重建成功；`control_cleanup_file_adjudication`、`control_cleanup_source_host`、`control_cleanup_clipboard_staging_host` **3/3（115.26 秒）**通过，`git diff --check` 通过。该受控阶段联测补齐 path-based staging 与系统剪贴板的组合验证，不覆盖第三方应用互通、SYSTEM/SCM/跨 SID 或原事务最终处置；S04 仍未完成。

## 原事务最终化协议阶段实现（2026-12-09）

本轮增加持久 `AdjudicationFinalize` 事件：它对封存 lineage、原资源及恢复参加者生成 `CJF1` 摘要证明，日志重放时重新计算完整证明；只有整条 lineage 的每项资源已有原生 `Verified` 证明，或已绑定到精确恢复 participant 的 `CJR1` 证书，才会原子关闭原 session、当前 adjudication claim 和恢复 sessions。未知效果、`Abandoned` 资源或未登记的恢复 participant 仍阻止 finalization。恢复证书绑定 source、binding resource、participant、role 和 participant proof digest；`Transport/CTS1` 仅在 producer 已明确退出且原传输没有未决效果时，可由独立的退出观察 participant 结算。

受控回归覆盖完整合成 lineage 最终化及重开重放、ClipboardStaging participant 证书重放，以及未解决 `Input/CIP2` 继续阻止事务关闭。Release `chast-control-cleanup-receive-recovery-test` 已有直接专项通过；CTest `control_cleanup_adjudication` 与 `control_cleanup_file_adjudication` **2/2（197.63 秒）**通过，生产 `chast-service` Release 重建成功。服务端签名回执相关 `go test ./internal/account ./internal/api ./internal/identity ./internal/controlrole` 通过，`git diff --check` 通过。构建仍报告既有 MSVC `LNK4098` 默认库冲突警告。

这只是整事务协议和当前受支持资源类型的阶段实现，不等于所有来源已可最终化：CFO6 全局 source/effect 裁决、未知输入及其他 native resource recovery、真实 SYSTEM/SCM 与跨 SID 验收、主机签名回执上报/离线重试、确认后的归档，以及管理台/客户端完成状态闭环仍待完成。具体差距以[未完成工作清单](unfinished-work-2026-12-07.md)为准。

## 原事务协调器结案与零副作用资源（2026-12-09）

修复 `ControlCleanupCoordinator::adjudicate()` 对 ticket 的解码：`TicketRequest::signed_ticket` 包含 canonical envelope 与末尾 Ed25519 签名，decoder 只接收去掉签名后的 envelope；完整带签名字节继续原样交给 `HostSecurity` 做签名、持有证明、当前策略和 replay 验证。之前 coordinator 直接解码完整 signed ticket，会把合法 v2 control-role ticket 当作格式错误拒绝。

当同一 claim 的 ClipboardStaging/file-tree 与 CFO6 source recovery 都 complete 时，coordinator retry 现在记录只依赖精确原 producer 退出观察的受支持资源并尝试原子 `AdjudicationFinalize`。`CNP1/CNE1` 仅适用于 exact `CIP1`、`CIP2` 和 kind byte 与资源一致的 `CSP1`，并要求原资源没有 effect sequence、intent、result、NotSubmitted、pending effect 或旧 terminal evidence。participant proof 绑定完整 source resource state digest 和精确 `CPE1`；重放的 `CJR1`/`CJF1` 验证会重新核验来源格式、零 effect 状态及 producer PID/创建时间/SID 退出观察。任何出现过 API intent 的 Input 或应用资源都不走该路径，未知结果仍保持原始 pending 并阻止结案。

新增真实子进程 producer 回归：无副作用的 `CIP1`、未触发 API 的 `CIP2` 与 `CSP1` 形成独立 participant/certificate，原事务在树/source 阶段均 complete 后自动结案并成功重放；带未知 Input intent 的同一来源在 producer 退出后仍保持原字节和 pending 状态。Release `chast-control-cleanup-receive-recovery-test` 与 `chast-service` 构建成功；CTest `control_cleanup_adjudication`、`control_cleanup_file_adjudication` **2/2（198.66 秒）**通过，`git diff --check` 通过。MSVC 仍报告已有 `LNK4098` 默认库冲突警告。

这关闭了受支持 file-tree/source 场景里的 coordinator 自动结案和严格零副作用 participant 缺口。其他原生资源的实际系统恢复、CFO6 全局 namespace/effect 处置、真实 SYSTEM/SCM/跨 SID 服务接管、设备签名回执上报及服务端确认后归档、管理台/客户端 UI 和真实外部应用互通仍未完成；S04 整体仍未完成。

## 设备回执确认消费与 spool 容量（2026-12-09）

Go agent 上传原生回执后，现在要求成功响应回显相同的 subject、revision、policy serial、runtime、sequence、source head、state 和规范回执摘要；空响应、损坏响应或不同摘要都保留快照并进入重试，只有与已签名快照完全匹配的服务端持久记录确认才删除本地 JSON。新增回归覆盖服务端不可用、HTTP 200 但摘要错误、正确确认、确认后本地删除失败时重放的幂等路径。Windows publisher 的容量扫描现在把中断留下的 `.tmp` 和其他常规文件一并计入 4,096 文件/64 MiB 边界，防止未完成 staging 文件绕过配额；超限时保留来源 journal 并拒绝新发布。

验证：`go test ./internal/agent ./cmd/chast-tunnel` 全包通过；Release `chast-control-cleanup-receive-recovery-test` 与 `chast-service` 构建成功，`--adjudication-tests` 通过，`git diff --check` 通过。既有 MSVC `LNK4098` 警告仍在。publisher 的 protected-directory 写入需要 SYSTEM/提升管理员 ACL；当前测试令牌未提升，因此没有把本地非特权运行冒充成 publisher 文件 ACL 验收。服务端确认后的原 journal 归档/压缩协议、真实 SCM/SYSTEM/跨 SID、其他资源恢复和管理台/客户端回执状态仍未完成，S04 仍未完成。

## 账号组绑定、回执历史与管理台（2026-12-09）

新增 [Control Role 管理台、账号组绑定与回执历史记录](control-role-management-ui-2026-12-09.md)。账号绑定扩展为指定账号×设备和账号组×设备两种来源，组成员加入会在同一事务登记 subject 并刷新主机完整策略；成员加入/移除、组删除及绑定增删都会刷新主机完整策略；角色能力既可 enable 也可 disable，因此不能假定解绑总会收窄权限，策略刷新失败时变更回滚。新增组绑定 migration v38、权限保护的 binding CRUD 与设备/subject 回执历史读取 API。管理台新增远控角色页，支持角色定义编辑、两种范围的绑定维护及按设备查看回执资源明细。回执的“当前策略版本”明确只代表 serial/revision 匹配，不表示事务已归档。

验证：SQLite/PostgreSQL 账号组绑定、成员变化、绑定权限和回执历史定向用例通过；最终 `go test ./...` 全部通过（account 47.734 秒、API 78.080 秒、agent 141.518 秒，其他 Go 包均通过），Node `--check` 和 `git diff --check` 通过。真实浏览器 UI 自动化、Flutter 客户端回执展示、回执与原 journal 归档的原子关联、其他 native resource、CFO6 全局 source/effect 裁决，以及 SCM/SYSTEM/跨 SID 验收仍未完成，S04 整体仍未完成。

## Flutter 账号自助回执状态（2026-12-09）

新增账号登录态读取接口 `GET /v1/account/hosts/{peer}/control-role-receipt`。服务端从 bearer account session 派生 subject，只返回该账号在指定受管设备上的最新回执；没有回执时返回空值，不能通过请求参数读取其他账号的回执。Flutter 远控工具栏仅在服务端托管且账号已登录的会话显示“远控清理状态”入口，弹窗显示设备回执状态、当前策略版本是否匹配、已确认/待确认资源数与序号，并说明回执不代表原始 journal 已归档。

验证：`go test ./internal/api -count=1` 通过；`flutter analyze --no-pub` 无问题；`flutter test test/server_api_test.dart` **120 项通过**，`flutter test test/l10n_test.dart` **7 项通过**。这些是账号自助 API 和 Flutter 定向验证，不代表真实浏览器联测、服务端确认与原 journal 的归档闭环、其他 native resource 或真实 SYSTEM/SCM/跨 SID 验收已完成。S04 整体仍未完成。
