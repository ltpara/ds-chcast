# S04 五项闭环工作与验收标准

更新日期：2026-12-09。本文将 S04 剩余工作收敛为五个可逐项判定的交付门。代码存在、局部单测通过或文档声称已接线，均不单独构成完成证据。状态只在对应实现、负向/故障测试和所需目标环境验收均具备后更新。

## 总体判定规则

- 五项分别记录为 `未开始`、`进行中`、`代码完成待验收` 或 `完成`；不能用总体百分比代替逐项结论。
- 每项必须保存源码 revision、构建配置、实际测试命令及原始结果。环境验收另记录 Windows 版本、进程身份/SID、服务配置、权限、设备/应用条件和时间。
- 测试必须覆盖成功、拒绝和崩溃/确认丢失路径。未知系统效果必须继续可见，不能被报告成 `Verified`、成功回执或已归档。
- 一个门的未完成条件不会被其他门的测试抵消。只有五门全部完成，且生产入口门明确通过，才可将 S04 标为完成。

## 1. 原生资源恢复与原事务最终处置

**当前状态：进行中。** ClipboardStaging/file tree、部分 CFO6 FileSource 和严格零副作用资源已有 participant/successor 阶段实现；未知 `Read`、其他 native resource 及全局 source/effect 裁决仍可能阻止最终化。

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
| `BlockInput` | `CBL1` 绑定进程、线程/桌面与对象；效果 `CBI1/CBR1` 对应 `BlockInput` 调用 | 仅精确 `CSP1` 零效果 placeholder 有 exit participant | `BlockInput` 成功后的系统阻塞状态没有独立 successor proof |
| `Clipboard` | 本次已查明 native kind 没有独立 preparation producer；剪贴板发布通过 `EmptyClipboard` / `SetClipboardData`，虚拟 OLE 发布通过 `OleSetClipboard` | 仅精确 `CSP1` 零效果 placeholder 有 exit participant | 真实发布的 owner、替换/清除和外部持有者没有 native resource participant |
| `ClipboardStaging` | 文件/目录 `CFO4/CFO5`、目录 `CDA*`、receiver `CRP2`、barrier/borrow 等带精确对象、来源和文件身份 | file-tree coordinator 为树、receive、borrow、barrier 生成 participant；部分 staging 成员可结案 | 外部占用、所有 effect/result 丢失点、全局 source binding 与长期归档/实机验证未闭合 |
| `Transport` | 精确 `CTS1` 是无字段的 transport placeholder；transport 使用独立生命周期/连接关闭机制 | 精确无效果 `CTS1` 可由 producer exit certificate 结算 | 一旦存在未决效果 intent 保持 pending；实际 transport API 尚无独立可重建 successor owner |
| `Media` | 本次已查明没有独立 native preparation producer；音视频采集/呈现由会话与媒体 pipeline 管理 | 仅精确 `CSP1` 零效果 placeholder 有 exit participant | 媒体设备、回调与 pipeline 结束没有本 journal 下的实际效果 proof |
| `FileReceive` | 普通/resume 文件为 `CFO4/CFO5`，receive 对象可能以 `CRP*` 绑定 transfer/generation/digest | 已接入 resume history 与 staging receive/file-tree participant | 每种生产来源形态及 intent/result 丢失组合、全局 source binding 未覆盖 |
| `FileSource` | 简单文件/访问 scope 使用 `CFO6`、`CSE1`、`CSI2/CSR2` 与 `CFA*`/`CFS*` scope preparation；记录 native file API 和 token/thread scope | CFO6 history、native file participant 与逻辑 successor proof；未知 Read 保持 pending/Abandoned，不重放 native effect | 全局 namespace/effect 冲突裁决；所有 Read/Seek/Release 与 scope API 的崩溃和连续 successor 矩阵 |
| `Recording` | 本次已查明没有独立 native preparation producer；录制由 recording pipeline 管理 | 仅精确 `CSP1` 零效果 placeholder 有 exit participant | 真实句柄、文件发布与录制停止没有 successor proof |
| `Elevation` | 本次已查明没有独立 native preparation producer；提升 helper/子进程走独立 process/job 协议 | 仅精确 `CSP1` 零效果 placeholder 有 exit participant | helper 授权、子进程实际效果和崩溃接管未绑定此 lineage |
| `Display` | 本次已查明没有独立 native preparation producer；显示恢复由单独 display recovery journal 管理 | 仅精确 `CSP1` 零效果 placeholder 有 exit participant | 独立显示恢复记录与本 lineage 无 terminal participant/certificate 绑定 |
| `Wallpaper` | `CWL1`/`CWS1` 绑定对象、桌面、parent/baseline；`CWI1/CWR1` 记录查询、设置和恢复 API | 在线 observer 有调用记录；跨进程仅零效果 placeholder 有 exit participant | 未完成恢复证明依赖原桌面状态；当前无 successor 查询/恢复与 journal participant 协议 |
| `Power` | `CPL1` 绑定 power request 对象与需求；`CPI1/CPR1` 记录 `PowerCreateRequest`、`PowerSetRequest`、clear/close | 在线 observer 有逐调用结果；跨进程仅零效果 placeholder 有 exit participant | 新进程不能复用旧 HANDLE；请求状态没有独立 successor 关闭证明 |

该表按 producer/decoder 调用点、Windows API 和现有恢复入口建立；`CSP1` 只表示 kind 对应的无副作用占位，不能证明任何系统 API 状态。标为“本次已查明没有独立 preparation producer”的 kind，仍需在全仓 producer 审计中确认间接/平台专用路径；不支持或身份不足的真实 effect 必须拒绝最终化。

**验收证据**：全 resource-kind 矩阵；定向 Windows Release CTest 和新增故障注入结果；日志重放/篡改负例；跨两个以上 successor 的原始 journal 快照比较；所有未知效果仍 pending 的断言。未覆盖的 kind 不得以“整体事务测试通过”替代。

**2026-12-09 进展证据**：零副作用退出 participant 的子进程夹具已从单一 `Media/CSP1` 扩展到全部 11 个应用资源 kind，并与 `Input/CIP1`、`Input/CIP2`、`Transport/CTS1` 一起走完整 successor 和 finalization。负例注入未知 Input intent；另一负例给全部 11 个 `CSP1` 应用资源占位各注入未决 intent，逐个核对原始资源和回执仍 pending，并按精确派生 ID 确认没有为这些 effectful source 创建 `CNP1` 零效果 participant。恢复树自己的其他 participant 不纳入该断言。存在 pending 资源时，恢复回执为 `cleanup_pending`；跨策略接管时，旧策略组若资源均已 verified、事务仍未 finalization，则保留 `applied` 以符合回执协议；全部结案并 replay 后才报告 `complete`。Release 构建 `cmake --build build-review-clean --config Release --target chast-control-cleanup-receive-recovery-test --parallel 4` 成功；此前 CTest `control_cleanup_adjudication` **1/1 通过（77.05 秒）**，此前独立的 `control_cleanup_file_adjudication` **1/1 通过（78.23 秒）**；Go `go test ./internal/agent -run '^TestControlRoleReceiptNativeGoldenFixture$' -count=1` 通过。此处是对 `CSP1` 占位上注入未决 journal intent 的 fail-closed 回归，不证明 11 种资源真实系统效果的 successor 恢复已实现。

## 2. 服务端确认与本地 journal 归档协议

**当前状态：进行中。** 规范回执、设备签名、服务端持久幂等写入、离线重试和 agent 匹配确认后消费 JSON spool 已实现；Go agent 已输出 CRA1 签名 handoff，native 已实现当前设备密钥验签/规范解码及受保护文件读取接口。native 尚未扫描消费 handoff，也没有把 receipt source 与 ACK 作为可重放事件写回原生 journal，更没有确认后的归档/压缩流程。

**完成标准**

1. 定义版本化确认协议，精确绑定 `peer_id`、reporter key、runtime、subject、policy revision/serial、receipt sequence、source sequence/head 和 canonical receipt digest。服务端确认必须由当前登记设备密钥验证，重放只能返回同一确认。
2. 本地 journal 必须先持久记录回执源点，再发布回执；收到确认后再追加本地 acknowledgement/retirement event。只有 journal 重放验证了“确认与本地最终化证明同源”后，才允许 archive/compact。
3. 覆盖每个持久化边界前后的进程崩溃、断网、重复上传、HTTP 成功但响应丢失、错误/旧签名确认、旧策略、服务端数据库恢复及本地 spool 删除失败。所有路径重启后幂等收敛；没有有效确认时原始日志字节必须保留。
4. 归档使用原子、可恢复的写入协议；归档后可验证原始 sequence/head、finalization digest、server acknowledgement digest 和 archive digest。归档失败时源 journal 必须仍可完整读取；禁止先删源后写归档。
5. 管理 API/UI 区分“设备报告已确认”“原事务已最终化”“日志已归档”，不可把其中一个状态推导为另一个。

**验收证据**：协议/状态机说明和 schema 迁移；本机 journal 重放及 server DB 重放测试；崩溃点注入矩阵；归档前后逐字节/哈希核验；旧确认、跨设备确认和 source-head 不匹配负例。

**2026-12-09 验证边界**：`go test ./internal/agent ./internal/api ./internal/account ./internal/controlrole ./internal/webadmin` 全部通过（agent 133.040 秒，其余使用缓存）。此外，Go/native CRA1 确定性签名向量和 native 当前设备密钥验签负例通过 Release 定向测试。它们验证回执接收、服务端/API、持久化、管理台逻辑及二进制 handoff 编解码；不提供 native journal ACK event、source-point 持久绑定、归档/压缩或 ACK 丢失后跨存储崩溃恢复的证据，因此本项仍为进行中。

## 3. SYSTEM/SCM、跨 SID 和 publisher ACL 实机验收

**当前状态：代码完成待验收/部分进行中。** 固定机器根、service worker producer factory、只读扫描、broker claim 和同用户协议夹具已有；真实 SYSTEM/SCM 故障接管与跨 SID 证据缺失。

**完成标准**

1. 在干净 Windows 虚拟机或专用可回滚主机执行，记录 OS build、服务账户、服务启动类型、worker PID/创建时间、logon SID、ACL、签名 build hash 和 journal 根目录 ACL。
2. 用 SCM 启停及强制终止 worker/service，覆盖在线原 owner、worker 重启、机器重启、注销/登录、另一 logon SID 请求、named-pipe ACK 丢失、writer lock 冲突和恢复期间再次崩溃。每次都核对唯一 claim、当前授权重新验证和旧 token/epoch 失效。
3. 普通交互用户不能读取或改写机器 journal/spool；SYSTEM publisher 能按预期写入；非授权 SID、普通用户、reparse point、硬链接/替换文件、ACL 回退和容量耗尽均拒绝且不损坏原证据。
4. 至少执行连续两代 successor recovery，并在第二代恢复中再次终止 worker；重启后只复用已验证 terminal proof，不重复危险 native effect。
5. 对恢复耗时、journal/spool 增长、文件数/字节上限和保留/告警阈值做持续运行测量，证明上限触发时失败关闭并保留来源日志。

**验收证据**：自动化 VM/测试机脚本、SCM/安全日志、ACL 导出、跨 SID 正反向结果、每次故障前后 journal/spool 哈希清单、重复副作用计数及资源用量报告。相同用户进程测试只算协议单测，不算本项实机通过。

## 4. Web 管理台、Flutter 与真实剪贴板使用联测

**当前状态：代码完成待验收。** 管理台角色/绑定/回执页与 Flutter 当前账号回执入口已实现，API/Flutter 定向测试通过；缺管理台浏览器端到端和外部剪贴板应用联测。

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

**当前状态：受限策略仍是正确状态，S04 整体开放门未通过。** 生产持久恢复必须继续默认关闭或受启动角色/可信 producer 条件限制；本项不是通过文档声明就可开放。

**完成标准**

1. 代码默认 fail-closed：无可信机器根、无有效 host identity、无当前策略授权、无完整 producer exit proof、journal 损坏/超限、恢复 claim 冲突或未支持资源时，不执行恢复副作用。
2. 自动化负例证明普通启动、托盘调用、未授权/过期 ticket、跨 SID、旧 epoch/token、部分 lineage、未知 native effect 和服务端不可达时均不能绕过恢复 fence。
3. 开放前必须有第 1–4 项签字证据；首次启用采用显式机器级开关、审计事件、限定 canary 设备和可撤回流程。没有配置时继续保持限制；回滚到旧版本或备份后不得因缺失状态自动放宽。
4. canary 阶段设置设备数、并发恢复数、journal/spool 容量、错误率和暂停阈值；触发阈值自动停止新 claim，不删除既有证据。验证暂停、撤回和重新启用都不会重复 native effect。
5. 每个发布版本重新执行恢复入口门禁测试，并把提交/二进制哈希、策略配置、审计记录和批准者写入发布证据。不得把开发构建或测试签名产物当作生产验收。

**验收证据**：默认配置检查、权限/授权负例、canary/暂停/回滚演练、审计记录、release gate checklist 和签名产物 hash。第 1–4 项任一未通过时，本项结论保持“受限且未开放”，不得标记为 S04 完成。

## 当前五项状态

| 项目 | 状态 | 已有证据 | 下一条完成门槛 |
|---|---|---|---|
| 1. 资源恢复与原事务最终处置 | 进行中 | file-tree/CFO6 successor 与零副作用 participant 阶段回归 | 全 resource-kind 矩阵、source/effect 全局裁决、所有 participant finalization 与未知效果故障矩阵 |
| 2. 回执确认与 journal 归档 | 进行中 | 签名回执、服务端幂等写入、CRA1 agent/native handoff 与 native 验签定向测试 | native 消费接线、receipt source/ACK journal event、同源崩溃重放及归档/压缩哈希证据 |
| 3. SYSTEM/SCM/跨 SID 验收 | 进行中 | service worker/broker 接线、同用户协议测试 | 目标 Windows 环境 SCM、SYSTEM、跨 SID、再崩溃、ACL 和容量实测 |
| 4. UI 与真实剪贴板联测 | 进行中 | 管理台和 Flutter 实现；系统 OLE/CF_HDROP 受控 fixture | 浏览器 E2E、Flutter 集成、第三方应用和归档状态联测 |
| 5. 生产入口门禁 | 受限，开放门未通过 | 当前恢复受可信启动/producer 条件限制 | 负向门禁测试；前四项通过后才能 canary，当前不得开放 |

## 完成签核

签核记录必须逐项包含：结论、代码 revision、构建/配置、测试命令和原始日志位置、环境信息、遗留缺陷、证据文件 SHA-256、执行人及日期。缺失字段视为未完成。S04 完成需要 1–5 均满足各自标准；第 5 项明确记录开放或维持受限的机器级决定。若第 1–4 项未通过，最终结论必须为“实现阶段交付，生产恢复仍受限”。
