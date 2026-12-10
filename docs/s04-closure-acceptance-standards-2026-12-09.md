# S04 五项技术状态与复启验收标准

更新日期：2026-12-10。**当前决策：暂停 S04 的扩展投入，暂不追求五项全部通过，也不开放生产持久恢复。**本文保留五项技术状态和验收条件，供将来有明确产品理由时重新评估；它们不是当前排期或继续编码的承诺。投资边界与复启条件见 [S04 投资决策](s04-investment-decision-2026-12-10.md)。

本次暂停不等于技术闭环完成或生产就绪。既有未知效果仍须保持 pending，不能伪报成功、重复执行未知副作用或据此归档来源日志。历史测试记录用于说明已验证范围，不构成继续投入的理由。

## 将来复启后的生产验收规则

- 只有产品负责人按复启条件明确恢复投入后，以下五项才作为生产开放门；不能用总体百分比代替逐项结论。
- 每项必须保存源码 revision、构建配置、实际测试命令及原始结果。环境验收另记录 Windows 版本、进程身份/SID、服务配置、权限、设备/应用条件和时间。
- 测试必须覆盖成功、拒绝和崩溃/确认丢失路径。未知系统效果必须继续可见，不能被报告成 `Verified`、成功回执或已归档。
- 一个门的未完成条件不会被其他门的测试抵消。将来若决定开放生产恢复，五门必须全部完成且生产入口门明确通过；在此之前保持受限。

## 暂停时的技术状态

## 1. 原生资源恢复与原事务最终处置

**投入状态：冻结；仅处理已部署路径的安全性缺陷。** ClipboardStaging/file tree、部分 CFO6 FileSource 和严格零副作用资源已有 participant/successor 阶段实现；未知 native `Read`、逻辑 `Seek`/`Release`、scope `Restore` 结果丢失，以及其他 native resource 和全局 source/effect 裁决仍可能阻止最终化。上述缺口不作为当前待办自动继续扩展。

**完成标准**

1. 维护 `ControlCleanupResourceKind` 全量矩阵，逐类列明原始身份、效果 API、成功证明、结果未知时的处置方式、恢复 participant、可否自动最终化及对应测试。新增 kind 必须同时更新矩阵和回归测试。
2. 每类都要有进程内收尾、进程退出后的 successor、successor 再次退出/重建、native Intent 已提交但 Result 丢失、授权撤销及伪造/冲突证据的测试。确实无法安全恢复的类别必须明确保持 pending，并证明不会执行可能重复的副作用。
3. CFO6 必须验证完整 namespace 和 effect 关联，覆盖多个 session/resource/transfer/generation、重复或冲突名称、来源快照变化、未知 Read/Seek/Release，以及连续 successor。旧数值 HANDLE 不得作为恢复能力。
4. `AdjudicationFinalize` 仅在 sealed lineage 中每个 source resource 都有可重放验证的原生 terminal proof 或绑定精确 source 的 participant certificate 时成功。日志重开后重新计算证明；缺项、未知效果、伪造参与者、前驱冲突必须拒绝，原始 source history 不得改写。
5. 完整回归同时证明 `Ended + Verified` 的可结案场景及至少一组未解决场景保持原 journal/资源不变。输出 lineage 清单，证明没有遗漏 source resource 或 recovery participant。

**当前代码基线矩阵**（描述 successor/finalization 能力，不代表原 worker 在线清理不存在）：

| Kind | 已确认的真实 preparation / effect 边界 | 当前 successor / finalization 证据 | 明确缺口 |
|---|---|---|---|
| `Input` | `CIP2`（兼容精确 `CIP1`）只建立输入 owner；效果由 `SendInput`、`InjectTouchInput`、`InjectSyntheticPointerInput` 的逐次 intent/result 记录 | 从未提交效果的精确 placeholder 可绑定 producer exit 结算 | 已提交/结果未知输入没有安全的通用 OS 状态证明；逐 API 崩溃矩阵缺失，必须 pending |
| `BlockInput` | `CBL1` 绑定进程、线程/桌面与对象；效果 `CBI1/CBR1` 对应 `BlockInput` 调用 | 零效果 `CSP1` 可由 exit participant 结算；精确 `CBL1` 首次 `block=true` 若有匹配 intent、sequence 1、持久 `CIV1` 和 app scope parent，可结算该资源；role 16 可在同 kind 全部 child 已有 terminal proof 时聚合结算 scope parent | 成功启用后的系统阻塞状态仍未验证；错配/后续/未知 child 使 scope pending |
| `Clipboard` | 本次已查明 native kind 没有独立 preparation producer；剪贴板发布通过 `EmptyClipboard` / `SetClipboardData`，虚拟 OLE 发布通过 `OleSetClipboard` | 仅精确 `CSP1` 零效果 placeholder 有 exit participant | 真实发布的 owner、替换/清除和外部持有者没有 native resource participant |
| `ClipboardStaging` | 文件/目录 `CFO4/CFO5`、目录 `CDA*`、receiver `CRP2`、barrier/borrow 等带精确对象、来源和文件身份 | file-tree coordinator 为树、receive、borrow、barrier 生成 participant；部分 staging 成员可结案 | 外部占用、所有 effect/result 丢失点、全局 source binding 与长期归档/实机验证未闭合 |
| `Transport` | 精确 `CTS1` 是无字段的 transport placeholder；transport 使用独立生命周期/连接关闭机制 | 精确无效果 `CTS1` 可由 producer exit certificate 结算 | 一旦存在未决效果 intent 保持 pending；实际 transport API 尚无独立可重建 successor owner |
| `Media` | 本次已查明没有独立 native preparation producer；音视频采集/呈现由会话与媒体 pipeline 管理 | 仅精确 `CSP1` 零效果 placeholder 有 exit participant | 媒体设备、回调与 pipeline 结束没有本 journal 下的实际效果 proof |
| `FileReceive` | 普通/resume 文件为 `CFO4/CFO5`，receive 对象可能以 `CRP*` 绑定 transfer/generation/digest | 已接入 resume history 与 staging receive/file-tree participant | 每种生产来源形态及 intent/result 丢失组合、全局 source binding 未覆盖 |
| `FileSource` | 简单文件/访问 scope 使用 `CFO6`、`CSE1`、`CSI2/CSR2` 与 `CFA*`/`CFS*` scope preparation；记录 native file API 和 token/thread scope | CFO6 history、native file participant 与逻辑 successor proof；未知 native Read、逻辑 Seek/Release、scope Restore 结果丢失均保持 pending/Abandoned，不重放原操作；同事务双资源、同叶名/不同父目录/transfer/generation 已有重建与 successor 覆盖；同一 admission 拒绝重复 transfer/generation | 跨 session/resource 全局 namespace/effect 冲突裁决；Read/Seek/Release 与 scope API 的多资源/多代连续 successor 矩阵；scope 其他 API 结果未知组合 |
| `Recording` | 本次已查明没有独立 native preparation producer；录制由 recording pipeline 管理 | 仅精确 `CSP1` 零效果 placeholder 有 exit participant | 真实句柄、文件发布与录制停止没有 successor proof |
| `Elevation` | 本次已查明没有独立 native preparation producer；提升 helper/子进程走独立 process/job 协议 | 仅精确 `CSP1` 零效果 placeholder 有 exit participant | helper 授权、子进程实际效果和崩溃接管未绑定此 lineage |
| `Display` | 本次已查明没有独立 native preparation producer；显示恢复由单独 display recovery journal 管理 | 仅精确 `CSP1` 零效果 placeholder 有 exit participant | 独立显示恢复记录与本 lineage 无 terminal participant/certificate 绑定 |
| `Wallpaper` | `CWL1`/`CWS1` 绑定对象、桌面、parent/baseline；`CWI1/CWR1` 记录查询、设置和恢复 API；跨 session `CWL1` baseline 与全部共享 lease owner 进入同一 claim lineage/fence 并在 replay 重验 | 零效果 `CSP1` 可结算；精确 `CWL1` 首次 `Capture` 的匹配 intent + sequence 1 + 持久 `CIV1` + app scope parent 可结算 capture；精确 `CWS1` 首次 acquisition 未提交、持久 `CIV1` NotSubmitted 或已知 sequence 1/2 计数历史可单独结算 lease；未知 sequence 2 release 的原始 source 保持 pending，但 role 19 `CWP4/CWE4` 可在 producer exit 且同一 claim 的精确 baseline 已由 role 18 `CWP3/CWE3` 结算后，仅结算进程内 lease owner；role 16 在完整 child inventory 中允许带已验证 `CJR1` resolution 的 pending child，直接 terminal child 仍要求无 pending effect；完整且结果已知的 Capture/Remove 历史可由 role 18 通过 successor 查询/恢复结算 baseline 并 replay 复核操作历史 | sequence 3+、未知 baseline/query/setter 及不完整原历史保持 pending；未知 release 未取得 role 18 baseline proof 时仍 pending；当前非空外部壁纸不覆盖；真实桌面/session 验收与重叠 claim/subject 边界负例仍待 |
| `Power` | `CPL1` 绑定 power request 对象与需求；`CPI1/CPR1` 记录 `PowerCreateRequest`、`PowerSetRequest`、clear/close | 零效果 `CSP1` 可结算；精确 `CPL1` 首次 `Create` 的匹配 intent + sequence 1 + 持久 `CIV1` + app scope parent 可结算该 create resource；role 16 可在所有 Power child 均有 terminal proof 时聚合 scope parent | 未知/错配/后续 child 使 scope pending；新进程不能复用旧 HANDLE，请求状态没有独立 successor 关闭证明 |

该表按 producer/decoder 调用点、Windows API 和现有恢复入口建立；`CSP1` 只表示 kind 对应的无副作用占位，不能证明任何系统 API 状态。上述 `CIV1` 路径依据持久的“未提交”结果与精确首操作身份，只结算该操作对应资源；它本身不证明共享 lease 或 app scope 已终态。Role 16 scope proof 绑定父状态、精确 producer-exit evidence 和同 session 全部同 kind child 的 terminal proof；任一 child 未决时不签发。标为“本次已查明没有独立 preparation producer”的 kind，仍需在全仓 producer 审计中确认间接/平台专用路径；不支持或身份不足的真实 effect 必须拒绝最终化。

**验收证据**：全 resource-kind 矩阵；定向 Windows Release CTest 和新增故障注入结果；日志重放/篡改负例；跨两个以上 successor 的原始 journal 快照比较；所有未知效果仍 pending 的断言。未覆盖的 kind 不得以“整体事务测试通过”替代。

**2026-12-09 进展证据**：零副作用退出 participant 的子进程夹具已从单一 `Media/CSP1` 扩展到全部 11 个应用资源 kind，并与 `Input/CIP1`、`Input/CIP2`、`Transport/CTS1` 一起走完整 successor 和 finalization。负例注入未知 Input intent；另一负例给全部 11 个 `CSP1` 应用资源占位各注入未决 intent，逐个核对原始资源和回执仍 pending，并按精确派生 ID 确认没有为这些 effectful source 创建 `CNP1` 零效果 participant。恢复树自己的其他 participant 不纳入该断言。存在 pending 资源时，恢复回执为 `cleanup_pending`；跨策略接管时，旧策略组若资源均已 verified、事务仍未 finalization，则保留 `applied` 以符合回执协议；全部结案并 replay 后才报告 `complete`。Release 构建 `cmake --build build-review-clean --config Release --target chast-control-cleanup-receive-recovery-test --parallel 4` 成功；此前 CTest `control_cleanup_adjudication` **1/1 通过（77.05 秒）**，此前独立的 `control_cleanup_file_adjudication` **1/1 通过（78.23 秒）**；Go `go test ./internal/agent -run '^TestControlRoleReceiptNativeGoldenFixture$' -count=1` 通过。此处是对 `CSP1` 占位上注入未决 journal intent 的 fail-closed 回归，不证明 11 种资源真实系统效果的 successor 恢复已实现。

**2026-12-09 首操作 NotSubmitted 证据**：新增生产格式解码和重放校验，只允许 Power 首次 `Create`、BlockInput 首次 `block=true`、Wallpaper 首次 `Capture` 在 source 持久 `CIV1`、sequence 1、preparation/intent 身份匹配、同 session app scope parent 精确存在且 producer exit 核验通过时各自获得 `CNP1/CNE1`。子进程测试覆盖三种正例、错配 ID、非首序号、malformed preparation及缺少 scope parent；同时断言 Wallpaper `CWS1` lease 和三个 app scope parent 仍 pending、receipt 为 `cleanup_pending`、整事务不能 finalization。Release CTest `control_cleanup_adjudication` **1/1（89.42 秒）通过**。普通 preparation 无 intent、已提交或未知结果仍不能结算；没有调用真实 native API，也未验收真实系统状态 successor recovery。

**2026-12-09 Wallpaper lease 未获取证明**：补充精确解析 `CWS1`，并关联同 session `CWL1` baseline、完整 session/设备/进程身份及 wallpaper `CSP1/CSI1` parent。只有 lease 没有 acquisition intent/result，或首个 `CWA1` acquisition 明确以 sequence 1、计数 `0→未改变` 的持久 `CIV1` NotSubmitted 结束，producer-exit participant 才结算该 lease。子进程 fixture 覆盖两条正例和日志重放；同时断言独立 Capture proof 不会结算 lease、wallpaper scope parent 仍 pending、回执仍为 `cleanup_pending` 且原 session 未 finalization。Windows Release CTest `control_cleanup_adjudication` **1/1（92.19 秒）通过**。成功 acquisition、未知/后续计数效果、baseline 恢复和 scope parent 仍无 successor proof；没有调用真实 Wallpaper API。

**2026-12-09 application scope 聚合证明**：新增 role 16 `CSP2/CSE2`，在 producer exit 已核验且同 session 同 kind 的全部 child 均有直接 terminal proof 或已验证 `CJR1` resolution 时，结算 app scope parent。child 清单按资源 ID 排序，包含低于 64 的合法 ID；finalization replay 从 sealed source 重建完整 inventory 并核对 participant terminal 与 source certificate。正例覆盖全部 11 种 application kind，并在低 ID BlockInput child 上验证清单包含性；负例中可终态的 BlockInput/Wallpaper scope 可分别出证，而含错配/后续未决 Power child 的 Power scope 不出证并阻止整事务 finalization。重放允许 successor claim 各自保留有效的 source `CJR1`，每份 scope proof 只使用同 adjudication session 的 child resolution。tree-finalization 夹具在前代恢复前注入真实未决 `CIN1`，确认多代有效证书可重放且该 Input resource 仍是精确的 finalization blocker；不再以 `CIP1` 零效果占位的未终态状态作为未知效果负例。Release `control_cleanup_adjudication` **1/1（98.01 秒）通过**，独立 `--application-scope-tests` 与 `--adjudication-finalization-tests` 通过。该证据只覆盖 aggregate protocol 和 journal replay，不代表成功 Wallpaper lease、已启用 BlockInput 或 Power HANDLE 已通过真实系统 successor recovery；S04 第 1 项仍进行中。

**2026-12-09 首次成功 Wallpaper acquisition 的进程退出证明**：新增 role 17 `CWP1/CWE1`，只接受精确 `CWS1` 与 `CWL1` baseline 绑定、sequence 1 `CWA1` acquisition 和匹配 `CWB1` 计数增加，并将完整 source 状态摘要及实际 producer-exit evidence 写入 participant；finalization replay 重新验证身份、计数和退出证据。lease 的进程内计数所有者退出后，该 lease 可单独获得终态证书；这不证明 baseline 已恢复。子进程正例确认成功 lease 可重放结算，同时 `CWL1` baseline、Wallpaper scope 和 receipt 仍 pending；负例使用不匹配的 `CWB1` 计数结果，确认不生成 participant。另修正 malformed `CWS1` fixture，使其确实损坏 baseline object ID 并进入 Retiring 判定。Release CTest `control_cleanup_adjudication` **1/1（101.12 秒）通过**，构建保留既有 MSVC `LNK4098` 警告。该阶段只验证 journal 协议，没有调用真实 Wallpaper API；后续计数序列、release reconciliation、baseline successor 查询/恢复和真实桌面验收仍未完成。

**2026-12-10 sequence 2 完整历史证明**：新增 `CWP2/CWE2`，只在 sealed source 中取得精确六条 lease 记录（prepare、sequence 1 acquire intent/result、retire、sequence 2 release cleanup-intent/result），并验证 acquisition `0→1`、release counter decrement、generation 顺序及 producer exit 后，才签发 role 17。participant 绑定六条记录摘要；日志 reopen 和 `AdjudicationFinalize` replay 会重建原记录并重验摘要与计数。定向 lease history **4/4**、完整 CTest `control_cleanup_adjudication` **1/1（104.89 秒）通过**。这只结算 lease owner 的进程内计数；Wallpaper scope、`CWL1` baseline 和原事务仍 pending。未调用真实 Wallpaper API。sequence 3+、结果未知的 release、baseline successor 当前桌面查询/恢复，以及跨 session baseline 被引用时的完整 lineage/fence 仍待完成。

**2026-12-10 跨 session baseline fail-closed 回归**：子进程 fixture 新增独立 session 的 `CWL1`，由 root `CWS1` lease 指向它。验证 root claim lineage/fence 不包含外部 session、外部 baseline 保持 Open、lease 无 participant/certificate、receipt 仍 pending，且 finalization 不改变 journal sequence。Wallpaper lease history 定向用例 **5/5**，完整 Release CTest `control_cleanup_adjudication` **1/1（117.40 秒）通过**，Release 测试目标构建和 `git diff --check` 通过。该用例只验证 fail-closed 边界；跨 session 依赖闭包/fence 和 baseline successor 恢复仍未实现。

**2026-12-10 跨 session baseline 依赖闭包续记**：跨 session baseline owner 与所有共享同一 `CWL1` 的 `CWS1` lease owner 已加入 claim source list、sealed lineage、session fence 及 finalization proof/replay；store、subject、root/fence 不一致或 malformed shared-reference inventory 均 fail closed。双 lease owner fixture 验证外部 baseline 与两个 lease owner 均 fenced，其中未获取 lease可独立结算，而 baseline 和 Wallpaper scope 仍使 finalization 保持 pending。旧 transaction-only claim 允许按历史格式重放，但 current/finalization 重新计算依赖闭包并拒绝遗漏或未 fence 的依赖。`--wallpaper-lease-history-tests` **5/5**，最新 Release CTest `control_cleanup_adjudication` **1/1（105.26 秒）通过**，`chast-service` 和测试目标 Release 构建成功，`git diff --check` 通过。未调用真实 Wallpaper API；baseline successor 查询/恢复、sequence 3+、未知 release reconciliation、重叠 claim/subject 边界额外负例与真实桌面验收仍待完成。

**2026-12-10 Wallpaper baseline successor 阶段**：完整、结果已知的 Capture/Remove 历史现在可在 fenced successor 中查询当前桌面；只在当前壁纸为空时恢复 baseline 并复查，已有非空外部壁纸不覆盖。Capture 成功且 Remove 持久记录为 `CIV1` NotSubmitted 时可直接生成 proof。查询/恢复 intent 与结果持久化为 `CWO1`，role 18 `CWP3/CWE3` 绑定 baseline 历史、桌面身份、producer exit 和全部 successor 操作尝试；已知终态可 replay 重建，已知 NotSubmitted 尝试可在 replay 后安全地创建新 intent，未知 query/setter 保持 pending 且不会重放 setter。Coordinator 最终化重试已接入该流程，并支持注入 API/桌面 provider。合成 provider 定向测试 `--wallpaper-baseline-tests` **10/10**、`--wallpaper-lease-history-tests` **5/5**；当时源码 Release CTest `control_cleanup_adjudication` **1/1（105.52 秒通过）**。未调用真实 Wallpaper API，真实桌面/session 验收未完成；PostgreSQL 实测按要求跳过。sequence 3+、未知 baseline/query/setter 边界、重叠 claim/subject 额外负例及其他资源/effect 矩阵仍待。

**2026-12-10 未知 Wallpaper release owner 结算**：新增 role 19 `CWP4/CWE4`，只在精确 `CWS1` 有完整 acquisition 与 sequence 2 pending release intent、producer exit 已验证、且同一 claim 中 baseline 已通过 role 18 `CWP3/CWE3` 并有匹配 `CJR1` 时，结算进程内 lease owner。原 `CWS1` sequence 2 intent 保持 pending、结果为空，receipt 仍报告 pending；没有将 release 改写为成功或 `NotSubmitted`。Replay 重算 source/history digest、exit、baseline terminal digest，并要求精确绑定同一 claim 的 role 18 certificate。Role 16 scope inventory 允许带独立 `CJR1` proof 的 pending child，直接 terminal child 仍要求自身无 pending effect。负例让 baseline Remove 结果未知，确认不生成 role 18/19、不调用 Wallpaper API，finalization 不推进。Release recovery test 构建成功，`--wallpaper-lease-history-tests` **8/8**，完整 CTest `control_cleanup_adjudication` **1/1（111.18 秒通过）**。所有 Wallpaper API 测试使用合成 provider；PostgreSQL 实测按要求跳过。Sequence 3+、未知 baseline/query/setter、重叠 claim/subject 边界及真实桌面/session 验收仍未完成。

**2026-12-10 Wallpaper 越界序列与授权边界 fail-closed 回归**：lease history 新增 sequence 3 intent 已提交但结果丢失，以及结果已知的 sequence 4 历史；journal replay 后两者都不能生成 lease terminal participant、resolution 或成功回执。finalization 尝试不推进 journal sequence，且完整 source resource 与重放前快照相等。生产 admission 集成测试验证正常 acquire/release 后拒绝再次 acquire 或 release，且不追加历史。claim 测试进一步验证异 subject 授权拒绝不改变 head/sequence，第二个已授权重叠 claim 不能覆盖胜者或推进日志。Release 构建两个受影响测试目标成功；`--wallpaper-lease-history-tests` **10/10**、admission 测试可执行文件通过，最新 Release CTest `control_cleanup_adjudication` **1/1（108.40 秒）通过**，`git diff --check` 通过。测试使用合成历史/provider，未调用真实 Wallpaper API。下一步是完成未知 baseline/query/setter 与 release 前提负例的矩阵盘点，再逐 kind 核对 source/effect、连续 successor 和未知结果路径；真实桌面/session 验收仍需独立执行。不支持或授权不完整的路径必须继续 pending。

**2026-12-10 Wallpaper 多代 successor 未知操作阻断**：修复新 successor 只检查本代 `CWO1`、遗漏 claim lineage 中前代同一 `CWL1` 未决操作的问题。恢复前遍历前代操作绑定，验证已终态记录的 intent、结果及 terminal proof；任何未知或非终态操作都阻止桌面 API、role 18 participant 和 `CJR1` resolution 写入。跨进程回归覆盖前代未知初始查询、Restore 结果和恢复后验证查询；第二代保持原操作和 source 快照不变、不调用 API、不生成 baseline 证明，第三代仍阻止 finalization。Release `chast-service`、recovery test 和 admission test 目标构建成功；`--wallpaper-baseline-tests` **13/13**，CTest `control_cleanup_adjudication` **1/1（109.83 秒）**、`control_cleanup_admission` **1/1（23.73 秒）通过**。Wallpaper API 使用合成 provider；真实桌面/session 验收、其他 resource kind/effect 矩阵及 S04 其他交付门仍待。

**2026-12-10 CFO6 未知效果、多资源 namespace 与原事务 finalization 证据**：在 `5a33399` 基线上扩充 `tests/control_cleanup_file_adjudication_cases.h`，并在 `src/host/control_cleanup_admission.cc` 拒绝同一 admission 下重复的 transfer/generation 绑定；`tests/control_cleanup_source_test.cc` 证明重复请求在资源分配和 journal 写入前被拒绝，原 source 仍可用。故障点按 journal Commit 序号定位：Seek 的原生文件结果已持久确认后，仅让 CFO6 逻辑结果写入失败；Release 在退休与逻辑 intent 持久化、局部释放已发生后，仅让逻辑结果写入失败；scope Restore 在原线程实际恢复后丢失逻辑结果。恢复历史断言保留精确 `CSI2`/`CXI1` pending intent、空结果，不补造成功/NotSubmitted；Seek 的 native effect 仍已知，`unknown_effects()` 只对未知 native Read 置位。两个连续 successor 对 Read/Seek/Release/Restore 均保留未决/Abandoned 状态且不重放原 native/scope 操作；第二代 finalization 失败，并以重放 snapshot 的 sequence/head 和全 session/resource 对比证明 journal 未改变。另增同事务双 FileSource：同一叶名位于不同 pinned parent，transfer ID、generation、对象 nonce 均不同；两个 CFO6 history 均可重建，successor 为两个 source 各自产生终态 participant 且不重放 native 调用。正向场景按 coordinator 次序完成 CFO6 successor 与 transport `CTS1` producer-exit participant，`AdjudicationFinalize` 成功；重开 journal replay 后所有 session 均为 Ended + Verified，原 source session 的 operation frame 字节逐条保持不变。Release 构建 `chast-control-cleanup-source-test` 与 `chast-control-cleanup-receive-recovery-test` 成功（MSVC 有既存 `LNK4199`/`LNK4098` warning）；`--source-history-tests`、`--source-successor-tests` 均通过，CTest `control_cleanup_source` **1/1 通过（22.36 秒）**、`control_cleanup_source_host` **1/1（11.78 秒）**、`control_cleanup_source_legacy_host` **1/1（2.62 秒）**、`control_cleanup_file_adjudication` **1/1（103.04 秒）**，原始 file-adjudication 日志 `build-review-clean/Testing/Temporary/LastTest.log`。跨 session/resource 冲突、全局 namespace/effect 矛盾、完整 Read/Seek/Release 与 scope API 多资源/多代故障矩阵及其他资源 kind 仍未覆盖；第 1 项保持进行中。

## 2. 服务端确认与本地 journal 归档协议

**投入状态：冻结。** 规范回执、设备签名、服务端持久幂等写入、离线重试和 agent 匹配确认后消费 JSON spool 已实现；Go agent 已输出 CRA1 签名 handoff，native 已实现当前设备密钥验签/规范解码及受保护文件读取接口。native 尚未扫描消费 handoff，也没有把 receipt source 与 ACK 作为可重放事件写回原生 journal，更没有确认后的归档/压缩流程；除非复启决策明确纳入范围，否则不继续补齐。

**完成标准**

1. 定义版本化确认协议，精确绑定 `peer_id`、reporter key、runtime、subject、policy revision/serial、receipt sequence、source sequence/head 和 canonical receipt digest。服务端确认必须由当前登记设备密钥验证，重放只能返回同一确认。
2. 本地 journal 必须先持久记录回执源点，再发布回执；收到确认后再追加本地 acknowledgement/retirement event。只有 journal 重放验证了“确认与本地最终化证明同源”后，才允许 archive/compact。
3. 覆盖每个持久化边界前后的进程崩溃、断网、重复上传、HTTP 成功但响应丢失、错误/旧签名确认、旧策略、服务端数据库恢复及本地 spool 删除失败。所有路径重启后幂等收敛；没有有效确认时原始日志字节必须保留。
4. 归档使用原子、可恢复的写入协议；归档后可验证原始 sequence/head、finalization digest、server acknowledgement digest 和 archive digest。归档失败时源 journal 必须仍可完整读取；禁止先删源后写归档。
5. 管理 API/UI 区分“设备报告已确认”“原事务已最终化”“日志已归档”，不可把其中一个状态推导为另一个。

**验收证据**：协议/状态机说明和 schema 迁移；本机 journal 重放及 server DB 重放测试；崩溃点注入矩阵；归档前后逐字节/哈希核验；旧确认、跨设备确认和 source-head 不匹配负例。

**2026-12-09 验证边界**：`go test ./internal/agent ./internal/api ./internal/account ./internal/controlrole ./internal/webadmin` 全部通过（agent 133.040 秒，其余使用缓存）。此外，Go/native CRA1 确定性签名向量和 native 当前设备密钥验签负例通过 Release 定向测试。它们验证回执接收、服务端/API、持久化、管理台逻辑及二进制 handoff 编解码；不提供 native journal ACK event、source-point 持久绑定、归档/压缩或 ACK 丢失后跨存储崩溃恢复的证据，因此本项仍为进行中。

## 3. SYSTEM/SCM、跨 SID 和 publisher ACL 实机验收

**投入状态：冻结，环境验收未完成。** 固定机器根、service worker producer factory、只读扫描、broker claim 和同用户协议夹具已有；真实 SYSTEM/SCM 故障接管与跨 SID 证据缺失。

**完成标准**

1. 在干净 Windows 虚拟机或专用可回滚主机执行，记录 OS build、服务账户、服务启动类型、worker PID/创建时间、logon SID、ACL、签名 build hash 和 journal 根目录 ACL。
2. 用 SCM 启停及强制终止 worker/service，覆盖在线原 owner、worker 重启、机器重启、注销/登录、另一 logon SID 请求、named-pipe ACK 丢失、writer lock 冲突和恢复期间再次崩溃。每次都核对唯一 claim、当前授权重新验证和旧 token/epoch 失效。
3. 普通交互用户不能读取或改写机器 journal/spool；SYSTEM publisher 能按预期写入；非授权 SID、普通用户、reparse point、硬链接/替换文件、ACL 回退和容量耗尽均拒绝且不损坏原证据。
4. 至少执行连续两代 successor recovery，并在第二代恢复中再次终止 worker；重启后只复用已验证 terminal proof，不重复危险 native effect。
5. 对恢复耗时、journal/spool 增长、文件数/字节上限和保留/告警阈值做持续运行测量，证明上限触发时失败关闭并保留来源日志。

**验收证据**：自动化 VM/测试机脚本、SCM/安全日志、ACL 导出、跨 SID 正反向结果、每次故障前后 journal/spool 哈希清单、重复副作用计数及资源用量报告。相同用户进程测试只算协议单测，不算本项实机通过。

## 4. Web 管理台、Flutter 与真实剪贴板使用联测

**投入状态：冻结，环境联测未完成。** 管理台角色/绑定/回执页与 Flutter 当前账号回执入口已实现，API/Flutter 定向测试通过；缺管理台浏览器端到端和外部剪贴板应用联测。

**完成标准**

1. 浏览器端到端测试从登录开始，覆盖创建/编辑/删除角色、直接账号绑定、组绑定、成员加入/移除、权限拒绝、冲突 revision、回执按设备/subject 查询和资源详情；刷新页面后状态与服务端一致。
2. 以至少两个账号、两个设备和两个组验证隔离：账号只能读取自己的 receipt；无 `control_roles.read/write` 权限的管理用户不能越权；UI 不泄露设备私钥或其他账号回执。
3. Flutter 真实托管会话覆盖未登录、无回执、旧策略、cleanup pending、complete、HTTP 错误和账号切换；显示的资源数/状态必须与 API 原始响应一致，并保留“回执不等于归档”的说明。
4. 在目标桌面会话通过生产 OLE sink，至少用一个系统组件和两个常见第三方应用完成虚拟文件延迟读取、路径式 CF_HDROP 打开/复制、列表替换、应用长时间持有、viewer 断开和应用退出。逐项检查内容哈希、文件存在性和 staging cleanup 状态。
5. 运行归档联测：UI 中“设备报告、事务最终化、journal 归档”三种状态与 server/native 持久事实分别对应，不允许仅靠 mock 标记通过。

**验收证据**：Playwright/等价浏览器用例及录屏或 trace、测试账户权限配置、API 请求/响应断言、Flutter 集成测试结果、目标应用和 Windows session 版本、CF_HDROP/OLE 文件 hash 与收尾日志。

**2026-12-09 验证边界**：管理台包包含在上述 Go 定向回归中并通过；仓库未发现针对 S04 管理台流程的 Playwright 配置/用例，故此结果不算浏览器 E2E。Flutter 回执解析要求摘要字段为小写 64 位十六进制，并检查完整版本/来源字段；验证每项资源的 session、revision、serial、ID、kind 和 evidence digest 格式；拒绝非对象、未知资源状态、重复/缺失资源身份，以及 `complete`/`cleanup_pending` 与资源明细矛盾的响应；`applied` 仍可正确呈现待处理资源。Flutter 不重算 canonical digest，也不自行验证设备签名；设备签名由服务端接收回执时验证。API 定向测试 **123 项通过**。托管 `SessionPage` widget 联测通过真实工具栏入口验证：无回执、旧策略、`cleanup_pending`、`complete`、服务端错误、账号切换后的 token/设备参数传递，以及“回执不代表归档”说明；该 widget 用注入 loader 隔离 HTTP 边界，真实 HTTP 鉴权由 API 测试覆盖。最近一次 `flutter test test/session_viewer_strategy_test.dart` **5 项通过**，`flutter analyze test/session_viewer_strategy_test.dart` 无问题。现有 OLE/CF_HDROP 受控 fixture 记录见阶段开发文档，不能替代真实管理台浏览器 E2E、第三方应用和长期占用验收。

**全量回归（2026-12-09）**：`cd app && flutter test --reporter compact` **1163 项全部通过**。该结果覆盖 Flutter 全套 widget/unit tests，但仍不提供真实托管服务器、管理台浏览器、目标桌面剪贴板应用的环境验收证据。

## 5. 生产恢复入口与分阶段开放门

**投入状态：维持受限，不开放。** 生产持久恢复继续默认关闭或受启动角色/可信 producer 条件限制；本项不是通过文档声明就可开放。

**完成标准**

1. 代码默认 fail-closed：无可信机器根、无有效 host identity、无当前策略授权、无完整 producer exit proof、journal 损坏/超限、恢复 claim 冲突或未支持资源时，不执行恢复副作用。
2. 自动化负例证明普通启动、托盘调用、未授权/过期 ticket、跨 SID、旧 epoch/token、部分 lineage、未知 native effect 和服务端不可达时均不能绕过恢复 fence。
3. 开放前必须有第 1–4 项签字证据；首次启用采用显式机器级开关、审计事件、限定 canary 设备和可撤回流程。没有配置时继续保持限制；回滚到旧版本或备份后不得因缺失状态自动放宽。
4. canary 阶段设置设备数、并发恢复数、journal/spool 容量、错误率和暂停阈值；触发阈值自动停止新 claim，不删除既有证据。验证暂停、撤回和重新启用都不会重复 native effect。
5. 每个发布版本重新执行恢复入口门禁测试，并把提交/二进制哈希、策略配置、审计记录和批准者写入发布证据。不得把开发构建或测试签名产物当作生产验收。

**验收证据**：默认配置检查、权限/授权负例、canary/暂停/回滚演练、审计记录、release gate checklist 和签名产物 hash。第 1–4 项任一未通过时，本项结论保持“受限且未开放”，不得标记为 S04 完成。

## 暂停时五项状态与复启门槛

| 项目 | 当前决策 | 已有证据 | 若复启，首先需要 |
|---|---|---|---|
| 1. 资源恢复与原事务最终处置 | 冻结 | file-tree/CFO6 successor、零副作用 participant、Wallpaper proof 与 fail-closed 回归、跨 session lineage/fence/replay 闭包、异 subject 拒绝和重叠 claim 原子性负例 | 先证明存在具体用户/生产问题，再重新裁定支持的资源范围；不要默认追求全 resource-kind 覆盖 |
| 2. 回执确认与 journal 归档 | 冻结 | 签名回执、服务端幂等写入、CRA1 agent/native handoff 与 native 验签定向测试 | 证明归档是实际用户/运维需求，并评估简单保留策略能否满足；再决定是否建设 ACK journal 与归档协议 |
| 3. SYSTEM/SCM/跨 SID 验收 | 冻结，未实机验收 | service worker/broker 接线、同用户协议测试 | 只有生产部署决定依赖该恢复路径时，才安排目标 Windows 环境验收 |
| 4. UI 与真实剪贴板联测 | 冻结，未完成联测 | 管理台和 Flutter 实现；系统 OLE/CF_HDROP 受控 fixture | 只有该能力进入发布范围时，才安排浏览器、第三方应用及真实会话联测 |
| 5. 生产入口门禁 | 保持受限 | 当前恢复受可信启动/producer 条件限制 | 未有明确重新立项和完整证据前，不开放、不 canary |

## 完成签核

将来若复启生产开放，签核记录必须逐项包含：结论、代码 revision、构建/配置、测试命令和原始日志位置、环境信息、遗留缺陷、证据文件 SHA-256、执行人及日期。当前项目结论为“暂停投入，生产恢复保持受限”，不以补齐本表作为当前工作目标。
