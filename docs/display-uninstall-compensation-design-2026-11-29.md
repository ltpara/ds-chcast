# 虚拟显示卸载部分失败的补偿设计

日期：2026-11-29；分支：`codex/complete-workspace-2026-11-20`；基线 HEAD：`7398695`。

状态：CDL3/CUT2、CDC3 / CCG3 / CAW2 和 CCF1 恢复链已有显式 CLI，已终结桌面记录可先归档。本轮新增 **CRI1 桌面事务持久身份**：新 CPM1/CVD6 日志在动作前保存事务 ID、类型及原启动/登录，活动恢复校验归属，完整 Terminal 只归档历史结果；旧日志保持无身份。身份专项 **40/40 PASS**，最终关联 **9/9 PASS，214.05 秒**，Release host/service/helper 及六个测试目标构建成功；前轮协调 **25/25**、命令 **34/34** 保持通过。CRI1 尚未与原卸载决定建立持久依赖，未完成事务编排、部分移除/已删输出精确重建和图形批准仍待；现有 Amyuni 数量接口不足以证明原实例重建。CDC2 内部能力按原格式保留，新完整 CLI 拒绝旧格式，CDC1 只读；CCF1 是历史结果。以本段及最新章节为准，承接[卸载生命周期记录](display-driver-lifecycle-2026-11-28.md)。完整目标保持不变，保留 pending 或管理员放弃事务均不等于回滚完成。

## 目标与当前证据

目标是 stop 已改变设备状态、remove 又失败时，能够恢复本次操作开始前由本项目负责的适配器、输出及布局，并在调用方/helper 退出后继续核验补偿结果。设备已经完整移除时完成卸载；不能证明安全恢复时保留可解释、可审计的待处理状态。只能恢复部分布局时必须报告部分恢复，不得报告完整回滚。

当前源码事实：

- `src/host/virtual_display.cc` 在共同生命周期下执行 stop/remove，安装器 helper 监督进程树及设备效果；新日志为 CDL3，部分失败仍保留 pending。
- CDL2 的运行状态/问题码、安装归属和包摘要已由 CDL3 延续；CDL3 另存同一 operation ID 下的原活动桌面布局、CCD/PnP 输出映射与登录上下文，覆盖校验和且跨帧不可变。新采集使用 CUT2，另存 Windows BootId；旧 CUT1 读取时保留缺失标志，不补造。其余拓扑/持久模式事务的恢复顺序协调尚未完成。
- 生产 provider 在 stop 前重复读取完整清单、逐适配器状态、归属及原桌面；只有稳定且 owned/安装事务 ID/包摘要相符才创建带快照的 CDL3。直接 provider 调用遵守相同检查。缺失或旧版不完整归属记录、摘要不符或桌面不可读会在 stop 前拒绝，不能静默补造旧安装事务 ID 或把读取失败当无头桌面。
- CDL1/CDL2 继续按原始字节格式读取、追加普通阶段和退役，不自动转换为 CDL3；旧事务缺少的原桌面不从当前登录用户的数据补造。缺原桌面的补偿诊断在稳定清单观察后直接报告依据不足，不再验包或读取当前用户桌面。内部创建 API 允许无快照记录用于普通观察路径，但生产卸载入口始终要求完整快照。
- 对有原 CUT2 桌面的候选事务，诊断现重复读取当前桌面并核对原 BootId/SID/会话/登录、精确输出及完整模式；只有原虚拟输出可缺席。物理输出缺失/移动、外部输出出现、身份或模式变化均不发布适配器恢复候选。缺原启动计数的 CUT1 经稳定清单观察报告依据不足，不再验包或查询当前桌面。另在采集前后检查本用户 CVD6/CPM1 是否待恢复或不可读；只检测冲突，尚未实现多事务协调恢复。
- `DisplayDriverAction` 仍只有 Install/Stop/Remove。适配器补偿通过独立 CAW2 工作进程调用精确 SetupAPI 后端，不复用原 stop/remove 命令语义；固定哈希官方包的 INF 已只读核对，未运行包内工具。包级实际恢复行为仍待真实环境验证。
- 本机 RustDesk 对照文件 `D:/rustdesk-ref/src/virtual_display_manager.rs` 的 `amyuni_idd` 模块使用 `remove usbmmidd` 或 SetupAPI 卸载，并有安装/监视器增减路径；本轮阅读的这些路径没有提供 stop→remove 部分失败的持久补偿方案，不能作为本项目补偿语义的证据。
- CDD1/CVD6 删除恢复已明确：按数量新增输出不能保证重建被删除的原 PnP 实例。完整补偿还需要可验证的输出重建/映射能力，不能仅恢复屏幕数量。

## 已修正的前置问题：零输出不代表适配器已停止

旧生命周期恢复在 `StopIntent` 下仅比较适配器身份、服务注册及零输出清单，可能把仍运行但没有输出的适配器记为 `StopConfirmed`。现改为完整清单 → 原适配器 devnode 停止检查 → 再次完整清单；状态检查失败、适配器被替换、扫描不完整或清单改变时，不追加停止确认。

管理员显式放弃仍是独立审计决定：稳定清单符合原设备范围时，可从 StopIntent 直接记为 Abandoned，不伪造 StopConfirmed，也不运行启动、重装或拓扑恢复命令。旧 CDL1 的历史 StopConfirmed 不能代替未来补偿启动前的实时状态复核。

新增隔离回归先在旧逻辑上失败，再在修正后通过；覆盖仍运行、状态不可读、检查后设备变化/扫描失败、初次扫描失败、外部适配器、原先零输出、输出仍存在，以及放弃事务不夹带停止确认。安装器生命周期场景累计 13 项。Windows Release 重建安装器测试、虚拟显示测试、host 及依赖的 display-guard 成功；CTest **2/2 PASS，19.86 秒**。证据见 `build/display-lifecycle-stop-evidence-red-tests-20261129.log`、`build/display-lifecycle-stop-evidence-build-20261129.log`、`build/display-lifecycle-stop-evidence-tests-20261129.log`、`build/display-lifecycle-stop-evidence-detail-20261129.log`。未执行真实驱动或显示写入。

## 卸载前必须持久保存的恢复依据

已引入 CDL3，保留 CDL1/CDL2 的观察、追加与审计恢复能力；缺字段的旧事务不能猜测升级成可自动补偿事务。以下第 1–3 项中的运行前态、归属及经验证包摘要已落盘，第 4 项的原活动布局/输出映射现与同一卸载 operation ID 关联。恢复失败诊断会重新打开/核验并锁定包；执行期包锁交接和第 5 项内部管理员决定已有实现，产品明确批准入口及与其他拓扑/持久模式事务的协调仍待接线。

1. 同一 operation ID、原始完整 PnP 清单，以及每个原适配器的精确实例身份和“原先运行/原先停止/无法确认”状态。无法确认时不得声明具备自动补偿能力；原先停止的设备不能因失败恢复被自动启动。
2. 安装归属记录的有界快照、安装事务 ID、包摘要及本次是否拥有恢复授权。直接 provider 调用也需要同等证据，不能依赖 CLI 曾做过检查。
3. 经验证包的身份，以及重启后重新校验/锁定包的规则。不能仅保存一个可被替换的文件路径；校验失败时保留待处理状态。
4. 原输出实例与 CCD 目标的关联、原布局/模式快照或其持久事务 ID。跨用户恢复不能拿当前登录用户的另一份快照替代原事务。
5. 补偿策略与操作者决定。既有 `--acknowledge-abandoned-uninstall` 继续只表示审计放弃，不能借这个参数执行补偿。

这些记录须在第一次 stop 意图发出前落盘；准备失败则不得继续破坏性步骤。现有短时 transaction gate 协调创建/恢复，生命周期句柄继续覆盖所有阶段，单命令日志不得成为绕过共同事务的入口。

## 2026-11-29 快照与只读分类实现验证

运行状态读取只在全部原实例查询成功后发布结果，第二个适配器读取失败时不会暴露第一个适配器的部分结果；问题码仅在状态标记其有效时保存。快照采集要求两次运行状态和安装记录一致，并由两次完整设备扫描包围。最多保存 16 个原适配器，归属 JSON 有界为小于 8192 字节。CDL2 的无效/缺失字段、短写、Flush 失败和损坏记录保持失败或 pending；跨帧更换运行前态即使重算校验和也会被拒绝。

CDP4 命令创建还会将 stop 的清单与生命周期原基线、remove 的清单与已确认阶段清单比较；只有 operation ID 正确而设备已变化的请求不能启动。CLI 在卸载失败时复用既有安装归属对账写入接口保存错误，发现当前记录与原记录不符时不覆盖。该检查不声称能阻止外部管理员绕过事务机制的任意并发写入。

`assess_display_driver_compensation` 是无副作用的分类函数：区分命令 pending、缺依据、身份冲突、部分移除、已完全移除、需要恢复原先运行的适配器、需要恢复原输出，以及仍须验证布局。只列出“原先运行、现在停止”的实例；原先停止但被外部启动、问题状态和不完整运行清单不会得到普通恢复候选。归属比较允许失败后的 `last_error` 变化，但安装事务、包、owned 等身份字段须一致。后续已接入生产 CLI 的恢复失败诊断（见下段），仍未接入执行器，不会签发执行能力或报告完整回滚。

Windows Release 安装器测试、虚拟显示测试、探测测试及 host/display-guard 构建通过；service 后续构建也成功，见 `build/display-uninstall-baseline-service-build-20261129.log`。最终 CTest `display_installer`、`virtual_display_probe`、`virtual_display` **3/3 PASS，19.97 秒**；覆盖采集稳定性、混合运行状态、原先停止、读取失败、归属替换/缺字段、CDL2 落盘与篡改、短写/Flush 失败、CDL1 原格式追加/退役及只读分类。探测断言累计 **188 PASS**。日志：`build/display-uninstall-baseline-verified-build-20261129.log`、`build/display-uninstall-baseline-verified-tests-20261129.log`、`build/display-uninstall-baseline-detail-20261129.log`；首次三项运行也通过（20.14 秒），随后补强错误写回与问题状态拒绝后重建复测。测试使用隔离目录、替身设备及已有监督进程，不代表真实驱动/服务、ACL、重启或跨会话验收；未运行完整发布门禁。

## 2026-11-29 生产恢复失败只读诊断

`--vdisplay recover` 在命令或卸载生命周期恢复失败后追加分类诊断，保留原失败退出码和 pending。新增诊断函数只以读取权限打开现有受信任 transaction gate 和生命周期日志；不会创建缺失文件、修改 ACL、追加日志、退役事务或执行设备命令。命令仍 pending 时不继续探测；日志仍由原所有者持有、损坏、路径不符或 gate 缺失时报告诊断不可用，不使用旧候选结果。

符合补偿前置阶段且有完整原桌面的 CDL3 会重新验证默认目录下的包并持有文件锁直至分类结束；运行状态、安装归属和当前桌面各读两次，由前后完整设备清单包围。部分移除不查询已缺失的适配器；旧 CDL1/CDL2/缺依据和已完整移除的情况只作稳定清单观察，不伪造运行前态或要求重新安装包。外部身份改变、运行状态/归属/桌面变化、扫描失败均保留阻塞。输出包含稳定分类名称、原先运行而当前停止的实例数、桌面核验类别、缺失原活动虚拟输出数及 `compensation_authorized=false`，不输出整个归属记录。

这仅是恢复失败后的诊断；`recover` 原有的观察确认、日志追加/退役和显式审计行为仍可能执行，不能将整个 `recover` 命令称为只读。包锁在本次诊断返回时释放，后续执行器必须重新独立核验并持有；分类结果不能作为稍后执行的能力。

隔离测试新增 **22/22** 诊断场景，涵盖候选排除原先停止的设备、输出/布局缺口、部分/完整移除、字节级 CDL1、未知命令、活跃日志持有者、gate 缺失、日志损坏、不可信目录、扫描/运行状态/归属/包失败及外部替换。逐字节核对诊断前后日志相同且 pending 未退役；活跃或无效记录阻止所有设备/包观察。首轮三个定向 CTest **3/3 PASS，20.35 秒**，host/service/display-guard 及测试 Release 构建通过；日志 `build/display-uninstall-diagnostics-build-20261129.log`、`build/display-uninstall-diagnostics-tests-20261129.log`、`build/display-uninstall-diagnostics-first-detail-20261129.log`。随后补查诊断持锁期间并发写入会被拒绝，再重建复测。

最终复测 **3/3 PASS，20.13 秒**（display_installer 19.79 秒、virtual_display_probe 0.05 秒、virtual_display 0.28 秒），新增诊断仍 **22/22 PASS**，包含诊断期间生命周期和 transaction gate 的竞争写入均被拒绝。host/service/display-guard 及测试目标再次 Release 构建成功；日志 `build/display-uninstall-diagnostics-verified-build-20261129.log`、`build/display-uninstall-diagnostics-verified-tests-20261129.log`、`build/display-uninstall-diagnostics-detail-20261129.log`。原有测试包含源码导致的 C4459 及 LNK4098/LNK4199 警告保留。验证未操作真实驱动、显示、服务或真实 ProgramData，也未运行完整 host_parity、Flutter/Go 全量与 W5 发布门禁；真实环境验收和自动回滚仍待。

## 2026-11-29 原桌面与卸载操作关联

原 CVD6 拓扑日志按用户保存，而卸载生命周期按机器保存；生产卸载并不总有可借用的 CVD6 事务。因此 CDL3 将独立的 **CUT1 原桌面快照**直接嵌入共同卸载日志，绑定同一 operation ID；后续补偿可以读取原操作自己的证据，不必选择当前登录用户目录下可能属于另一操作的快照。

CUT1 保存完整活动 CCD 路径/模式、每条路径的监视器接口与经 SetupAPI 解析的精确 PnP 实例，以及用户 SID、会话号、登录 authentication ID。包含物理和虚拟活动输出；未活动的原虚拟实例仍由原 PnP 清单表示。最多 64 条活动路径、256 个模式，CCD 接口小于 128 个宽字符、PnP 身份小于 200 个宽字符，整个 payload 不超过 65536 字节。空路径且空模式的成功查询可表示无头起点；查询失败、身份未解析、重复目标/实例、越界或无效登录信息均拒绝。未使用的结构、联合体及尾部字节归零，读取时重新编码比对规范形式，避免未初始化字节进入恢复依据。

生产卸载采集两次原桌面，与两次运行状态/归属及前后完整 PnP 扫描组成同一准备过程。两次结果不一致时不发布部分快照，stop 不启动。当前以规范字节相等作保守稳定检查，CCD 仅重排枚举顺序也要求重试。CDL3 每帧校验快照且禁止后续阶段替换；CDL1/CDL2 读取与追加仍保留旧 magic、布局和长度，不猜测补造原桌面。单命令 CDP4 格式及其 operation ID 绑定不变。

新增 **14/14** 桌面快照场景，包括物理+虚拟输出、无头、查询/第二身份失败、登录变化、缺模式、重复实例/目标、身份越界、无效 SID/登录及目标数量越界；快照采集另补拓扑读取失败/变化/损坏，持久化覆盖重开后原桌面不变、有效校验和下跨帧替换仍被拒绝、创建前拒绝坏 payload、CDL1/CDL2 原字节追加与退役。首轮 `display_installer`、`virtual_display_probe`、`virtual_display` **3/3 PASS，20.56 秒**；Windows Release 测试/host/service/display-guard 构建成功。日志 `build/display-uninstall-topology-build-20261129.log`、`build/display-uninstall-topology-tests-20261129.log`、`build/display-uninstall-topology-first-detail-20261129.log`。随后补强保留字节归零、登录差异比较和身份读取失败输出清理，再构建复测。

此切片只持久保存原活动布局，不执行布局恢复。还需补偿授权、恢复时会话/原设备与外部更改核验、执行期包锁交接、各补偿阶段日志/helper 接班及和 CVD6/CPM1 恢复顺序协调；登录标识不是跨系统重启可复用的恢复许可。保存输出映射也不能让数量接口重建已删除的原 PnP 身份。真实驱动/显示、服务与跨会话/重启验收仍待可回滚环境。

收尾 Release 重建通过；最终 CTest **4/4 PASS，96.93 秒**：display_installer 20.16 秒、virtual_display_probe 0.05 秒、virtual_display 0.98 秒、display_topology_recovery 75.72 秒。新增快照 **14/14**、既有诊断 **22/22**，探测断言累计 **197 PASS**；拓扑恢复进程场景分组 **15+21+8+10+12=66 PASS**。证据 `build/display-uninstall-topology-verified-build-20261129.log`、`build/display-uninstall-topology-recovery-build-20261129.log`、`build/display-uninstall-topology-verified-tests-20261129.log`、`build/display-uninstall-topology-detail-20261129.log`。已检查测试/守护无残留、已跟踪差异与新增文件尾部空白通过；原有 C4459/C4312、拓扑测试 C4100 及 LNK4098/LNK4199 警告保留。本轮仍为隔离测试，没有真实驱动/显示/服务或真实 ProgramData 写入，没有完整 host_parity、Flutter/Go 或 W5 发布门禁；未提交/推送。

## 2026-11-29 会话、外部布局及其他恢复事务预检

`assess_display_uninstall_desktop` 将原 CUT1 与当前完整桌面作语义比较。SID、会话号或登录 authentication ID 变化报告 `context-changed`。每个仍活动的输出必须保持原 PnP 实例、接口、CCD 源/目标 ID 与适配器身份，且分辨率、桌面位置、像素格式、旋转、缩放、输出类型、刷新率和目标信号时序一致。模式数组重排及数值相等的有理数刷新率不视为布局变化；本轮精确布局恢复已修正旧的路径重排判断，存活活动路径必须保持原相对优先级。源/目标更换、路径优先级变化、物理屏缺失/移动、新输出出现及其他模式变化报告 `layout-changed`。这个结论不推断变化来自用户还是 Windows 自动重排，只表示无法证明本次操作拥有覆盖权限。

只允许原 PnP 清单中的虚拟输出从活动桌面缺席，单列为 `original-virtual-outputs-missing`；同时缺少物理屏不会被这项允许掩盖。比较无头起点和当前无头时同样遵守这个规则。当前 CCD 仍显示原虚拟输出、但同次完整 PnP 清单已无该实例，是矛盾证据，不能产生恢复候选；PnP 实例仍在但未活动则明确需要输出恢复，不能因数量未变报告完整布局。

生产 `recover` 失败诊断已接线：采集两次当前桌面，要求与运行状态/归属/前后设备清单一起稳定。缺原快照时不读取当前桌面冒充原状态；读取失败或两次变化不发布部分候选。诊断日志增加 `desktop=...` 与 `missing_original_outputs=...`。候选前还会在采集前后各检查一次当前用户的拓扑/持久模式 pending，存在、不可读或采集中出现均报告 `pending-desktop-recovery`，不自动重放或退役另一事务。

首轮新增桌面语义比较 **27/27 PASS**、诊断累计 **33/33 PASS**，定向 `display_installer`、`virtual_display` **2/2 PASS，21.23 秒**，host/service/display-guard 与测试 Release 构建通过。日志 `build/display-uninstall-preflight-build-20261129.log`、`build/display-uninstall-preflight-tests-20261129.log`、`build/display-uninstall-preflight-first-detail-20261129.log`。随后补充其他恢复日志存在/不可读/迟到三类场景、缺原桌面提前拒绝，再重建复测。

最终 Release 重建成功；定向 `display_installer`、`virtual_display` **2/2 PASS，21.53 秒**（20.50 秒、1.00 秒）。桌面比较 **27/27 PASS**、诊断累计 **36/36 PASS**，原快照/格式兼容/监督进程测试保持通过。证据：`build/display-uninstall-preflight-verified-build-20261129.log`、`build/display-uninstall-preflight-verified-tests-20261129.log`、`build/display-uninstall-preflight-detail-20261129.log`。无测试/守护残留；已跟踪差异和新增文件空白检查通过。已有测试 C4459 和 LNK4098/LNK4199 警告保留；本轮未重跑上轮四项全关联、完整 host_parity、Flutter/Go 或 W5 发布门禁，未操作真实驱动/显示/服务或真实 ProgramData，未提交/推送。

本轮未添加写设备入口或授权参数。预检结果仅对采集时的观察有效；执行器仍须取得明确管理员决定、原 operation ID、包锁、显示占用及持久补偿意图，在每次设备或布局写入前重验。登录字段相等不能单独作为跨重启许可，仍需可靠的启动周期/会话绑定。当前 CVD6/CPM1 检查仅为冲突检测，不等于获得另一事务的恢复权。后续授权不能复用 `--acknowledge-abandoned-uninstall`，也不能把诊断中的候选数组直接交给未经监督的启动命令。

## 2026-11-29 补偿授权与 CDC1 动作日志

已实现内部持久化接口；产品 CLI 尚未提供补偿授权参数，也未启动任何真实恢复动作。独立 **CDC1** 保存到 `display-driver.pending.compensation`，不改变 CDL3/CDP4 格式。首次授权要求已提升的管理员、明确且相符的卸载 operation ID、完整 CDL3 原始依据、StopConfirmed/RemoveIntent 阶段，以及没有命令 pending。管理员 SID 必须与原桌面所有者相同；决定 ID、SID、UTC 时间、原生命周期末帧校验值和适配器计划绑定到每一帧。普通“审计放弃”不能生成这份授权。

动作序列为 `Authorized → AdapterIntent/Drained/Confirmed（逐实例）→ OutputsIntent/Drained/Confirmed → LayoutIntent/Drained/Confirmed → RollbackVerified`。最多 16 个适配器、56 帧；无须启动适配器的计划直接进入输出阶段。计划仅包含原先运行而授权时停止的适配器，按原清单索引推进。未知意图重开后不得重放、跳阶段或更换索引；Drained 只记录调用方独立监督后的执行结束，必须另读设备效果才能 Confirmed。前一步已恢复的运行状态或输出消失时停止推进；输出确认要求完整原 PnP 清单，布局与最终确认还要求原活动输出、身份和完整模式匹配。

每帧包含完整清单、运行状态、CUT1 桌面、包摘要与归属观察；读取重验有界长度、序号、校验链、固定授权/计划及原生命周期版本。校验和用于损坏检测，可信边界仍由受保护目录、ACL 和排他文件句柄提供，不是抵抗管理员重写全部文件的签名。创建使用共同事务 gate、固定路径、CREATE_NEW、no-follow 和 Flush；短写、Flush 或 ACL 加固失败保留阻塞文件。并发写持有者、硬链接、损坏日志、源事务被替换均拒绝继续；不截断或猜测修复。调用方必须持续持有原生命周期排他写句柄并串行移交。

普通安装/卸载、生命周期追加/退役、旧恢复/审计入口及卸载占用凭证共享均检查补偿 pending，孤立或损坏的标记也不能绕过。`--vdisplay recover` 遇到补偿 pending 明确报告未完成，不误报无恢复事务。暂不提供补偿退役 API；即使 RollbackVerified，仍保留 pending，直到共同生命周期的最终收尾实现并验证。

本层接收协调器提供的观察，不证明采集的时效与锁归属。可靠启动周期/当前登录重验、明确产品批准流程、执行期包锁和显示占用、多事务协调、helper 监督/接班、真实适配器启动、精确输出修复和布局写回仍待实现。现有登录字段相等及日志 Authorized 都不能直接成为跨重启设备执行许可。所有阶段目前只在隔离测试中推进，不代表产品已能自动回滚。

首轮定向 `display_installer`、`virtual_display` **2/2 PASS，22.39 秒**，新增日志场景 **38/38 PASS**，证据 `build/display-uninstall-compensation-first-tests-20261129.log`。随后补强规范清单字节检查、旧占用凭证阻塞、CLI 孤立标记处理及零/最大适配器计划；重建后日志场景 **42/42 PASS**。

最终 Windows Release host/service/display-guard、安装器/虚拟显示/探测/拓扑恢复测试目标构建成功，CTest **4/4 PASS，97.49 秒**：display_installer 21.80 秒、virtual_display_probe 0.04 秒、virtual_display 1.05 秒、display_topology_recovery 74.58 秒。桌面比较 **27/27**、诊断 **36/36**、探测 **197 断言**、拓扑恢复 **66 场景**保持通过；未发现测试/guard 残留。证据 `build/display-uninstall-compensation-final-build-20261129.log`、`build/display-uninstall-compensation-final-tests-20261129.log`。已有 C4459、LNK4098/LNK4199 警告保留。一次中间构建使用了错误的拓扑测试目标名称，已改为 `chast-display-topology-recovery-test` 后完整构建通过，不属于源码编译失败。

以上使用隔离目录、模拟管理员检查/设备观察与既有监督进程；真实文件读写及重开有覆盖，真实机器 ACL/管理员授权、驱动/显示/SCM、跨登录/重启及硬件效果没有验收，也没有操作真实 ProgramData。未运行完整 host_parity、Flutter/Go 或 W5 发布门禁，未提交/推送。

## 2026-11-29 CUT2 启动计数及当前进程上下文校验

已直接核对微软[内存完整性启用文档](https://learn.microsoft.com/en-us/windows-hardware/design/device-experiences/oem-hvci-enablement)：该文档将 `HKLM\SYSTEM\CurrentControlSet\Control\Session Manager\Memory Management\PrefetchParameters\BootId` 定义为每次成功启动递增的计数。实现只用 `RegGetValueW` 读取这个值，要求 DWORD 类型及精确长度、使用 64 位注册表视图；不创建/写入键、不更改内存完整性或其他安全设置，不采用未文档化结构、启动配置项 GUID 或系统时间减运行时长估算。

`read_display_uninstall_context` 在进程 token 的 SID、TokenSessionId 和 AuthenticationId 读取前后各读一次 BootId，失败或变化时清空输出并拒绝。新原桌面采集必须有该证据，并在 CCD/身份采集前后复核上下文。**CUT2** 在 CUT1 原始结构后增加 BootId 和零保留字段，沿用 CDL3/CDC1 的有界 topology payload 与完整校验，不增加新的外层日志版本。明确区分“值为零”和“没有该字段”；未知/不配套的 magic、长度、非零保留字节仍拒绝。

CUT1 按原字节格式读取及重新编码，不能把当前计数填入旧记录。旧 CDL3 的 CUT1 诊断只观察稳定设备清单并报告 `insufficient-baseline`，不发布补偿候选；缺启动依据与实际 BootId/登录变化分别报告依据不足、上下文冲突。旧 CDC1/CUT1 仍可只读解码供审计，但授权、重开写持有权和追加动作都拒绝缺失的原启动依据。新 CUT2 需要配套更新 host/service/helper，旧二进制无法解码新 payload，不应混用。

CDC1 授权、重开和追加在日志/观察校验前后分别读取**当前进程**的真实上下文，与原 CUT2 比较。即使调用方提供的库存、运行状态、归属和桌面仍是旧的匹配快照，当前 BootId/SID/session/authentication ID 不同、不可读、缺字段或第二次检查变化，也不能创建或推进补偿。失败保留原日志和未知动作，换回匹配上下文后仍不得重放已记录意图。只读加载不要求当前上下文相符，因为历史证据读取不能被误解成动作授权。

这完成的是记录中的成功启动计数绑定及日志边界的当前进程身份重验。它不验证当前桌面处于可交互/未锁定状态，也不保持 OS 会话、包文件或显示布局不变；真实执行器仍须独立获取占用、检查目标桌面并在副作用前再次核验。BootId 是文档化的成功启动计数，不是加密启动证明；计数被管理员重置、系统镜像整体回退、失败启动及快速启动/休眠的产品恢复策略没有验收，不能仅凭字段相等声称这些场景可自动恢复。

首轮 `display_installer`、`virtual_display` **2/2 PASS，22.23 秒**；上下文场景 **20/20**、CDC1 **43/43**、快照 **16/16**、桌面比较 **29/29**。本机实际 token/BootId 两次只读采集也通过。证据 `build/display-uninstall-boot-context-first-tests-20261129.log`。随后增加旧 CUT1 缺依据的生产诊断提前拒绝及新启动/当前缺失/采集中变化的诊断场景，再构建复测。

最终 Release host/service/display-guard 及测试构建成功；`display_installer`、`virtual_display` **2/2 PASS，24.63 秒**，诊断扩展为 **40/40**，上述上下文/CDC1/快照/比较场景保持通过。证据 `build/display-uninstall-boot-context-verified-build-20261129.log`、`build/display-uninstall-boot-context-verified-tests-20261129.log`。既有 C4459、LNK4098/LNK4199 警告保留。仅隔离日志/模拟设备与本机只读上下文采集，没有注册表写入、真实驱动/显示/服务或真实 ProgramData 写入；未进行真实重启/跨登录，不将这次通过称为系统重启验收。未重跑上一轮四项关联、完整 host_parity、Flutter/Go 或 W5 发布门禁；未提交/推送。

## 2026-11-29 补偿准备、资源持有及实时证据

新增内部 `DisplayDriverCompensationSession`。`prepare` 要求明确 operation ID 和管理员身份，独占打开原 CDL3 及已有 CDC1，核对 CUT2 与当前进程上下文，再取得补偿专用显示占用并重新验证默认目录下的驱动包。原事务仍由其他写持有者占用、源阶段不符、命令 pending、损坏补偿、其他模式/拓扑 owner 或 CVD6/CPM1 恢复 pending 时拒绝准备。包签名/摘要/ACL 验证沿用正式校验器，必须取得仍活动的包文件锁且摘要匹配原记录；不接受仅返回摘要的无锁结果。

原日志句柄、已有补偿日志句柄、包 guard 和显示占用由同一对象持有。补偿专用占用入口是 `DisplayChangeLease` 的私有方法，仅该准备类可调用；它只绕过由自己持有的机器 pending，继续检查命令 pending、监督进程/效果标记、模式 owner、拓扑 owner 和其他桌面恢复。原公共显示/恢复入口仍不能跨过补偿。准备失败释放已取得的句柄，关闭对象不会删日志或退役事务；已有 CDC1 可重新取得资源，但不会推进阶段或重放未知动作。方法限制在准备线程调用。

重新准备和刷新还将当前观察与 CDC1 已记录进度比较：已运行的适配器再次停止、旧输出再次消失，或并非当前未知动作目标的适配器自行启动，都拒绝继续。当前 AdapterIntent/AdapterDrained 的精确目标可能已产生效果，这类迟到效果可以观察，但不会据此补造进程排空证明或推进阶段。历史记录可读不等于已确认效果始终有效。

`observe` 在持有上述资源时重新读取：原启动/登录与交互桌面 → 完整清单 → 桌面、运行状态、归属各两次 → 完整清单 → 启动/登录、交互桌面及其他恢复状态复核。运行状态只查询仍完整匹配的原适配器；部分移除不把缺失 devnode 当完整设备查询。两次证据不一致、归属/包/设备身份冲突、外部布局变化、其他恢复迟到或读取失败时清空输出与候选。准备成功仍只是诊断快照；独立 `authorize` 再采集一次后才调用 CDC1 授权持久化，不能复用准备时旧结果，已有决定不能替换。

`display_uninstall_desktop_ready` 只读核验进程 session 与原 session 相同且非 0，WTSInfoEx 完整、Level 1、session ID 相符、WTSActive 且明确解锁；未知锁状态、断开、截断/错误查询均拒绝。然后检查进程窗口站为 WinSta0、调用线程桌面为 Default，且通过只读 `DESKTOP_READOBJECTS` 打开的输入桌面也是 Default。名称长度必须完整匹配，查询失败或安全桌面拒绝；不切换桌面，不关闭借用的 station/thread 句柄，只释放自己打开的输入桌面及 WTS 缓冲。Win32 字段依据微软 [WTSINFOEX_LEVEL1_W](https://learn.microsoft.com/en-us/windows/win32/api/wtsapi32/ns-wtsapi32-wtsinfoex_level1_w) 与 [GetUserObjectInformationW](https://learn.microsoft.com/en-us/windows/win32/api/winuser/nf-winuser-getuserobjectinformationw) 定义，软件既有包校验限制仍适用。

本层尚不发布任何设备执行能力。`observe` 后 Windows/其他软件仍可能改变设备或桌面，后续执行器必须在副作用前再次复核；本项目的显示占用不锁定整个操作系统。准备对象退出后如何由独立 helper 继承包/日志/占用、如何证明每个动作进程树排空、如何按精确 PnP 实例恢复和共同终结，仍需接入。CVD6/CPM1 目前是排斥冲突，不是跨事务协调或接管权限。包真实性在隔离测试中替换，实际句柄共享锁是真实文件锁；测试通过不代表已验收正式签名包、真实驱动或真实管理员 ACL。

首轮测试发现错误 operation ID 被拒绝但未填写原因，已补上明确错误；随后安装器 CTest **1/1 PASS，23.87 秒**，准备场景 **40/40 PASS**。证据 `build/display-uninstall-preparation-second-tests-20261129.log`。补充交互桌面 Win32 边界测试后进行关联回归；早期源码直接包含导致的辅助函数重名编译错误已通过独立命名消除。

关联回归 `display_installer`、`virtual_display`、`display_topology_recovery` **3/3 PASS，100.44 秒**，准备 **40/40**、交互桌面 **20/20**、原拓扑恢复 **66 场景**通过；Release host/service/display-guard、安装器/虚拟显示/拓扑恢复测试构建成功。证据 `build/display-uninstall-preparation-verified-build-20261129.log`、`build/display-uninstall-preparation-verified-tests-20261129.log`。之后补充恢复已有 CDC1 的进度退化/意外启动/迟到效果检查及五个场景，再进行定向复测。

最终 Release 重建通过，`display_installer`、`virtual_display` **2/2 PASS，25.39 秒**（24.36 秒、1.02 秒）；准备 **45/45**、交互桌面 **20/20**，既有上下文 **20/20**、CDC1 **43/43**、诊断 **40/40**等均通过。证据 `build/display-uninstall-preparation-final-build-20261129.log`、`build/display-uninstall-preparation-final-tests-20261129.log`。最终新增修改限于准备对象的进度比较及测试，拓扑关联结果沿用本轮此前运行，未重复执行。无测试/guard 残留，已跟踪和新增源文件空白检查通过；已有 C4459/C4100、LNK4098/LNK4199 警告保留。未触碰真实驱动、显示、SCM、注册表写入或真实 ProgramData；没有正式签名包、真实 ACL/重启/跨登录验收，也未运行完整 host_parity、Flutter/Go 或 W5 发布门禁。未提交/推送。

## 2026-11-29 独立 helper 资源交接与父端监督

新增 `DisplayDriverCompensationGuard`，接入配套 `chast-display-guard --compensation-custody`；生产 CLI 尚未调用。准备对象的 `handoff` 先重读已有管理员决定并重新观察设备/桌面，随后冻结自身并启动 helper。未授权不能交接；一旦进入启动尝试，即使启动失败或五秒确认超时也不能复用 session 的日志访问，避免迟到 helper 与父端共享文件位置竞争。应关闭原 session，等待保管方释放后重新 prepare。

CCG1 只读共享结构绑定父进程 PID/创建时间、包句柄数量、原 operation ID、管理员 decision ID、CDC1 sequence/phase/adapter index。通过限定的句柄继承列表传递八个控制/资源句柄和 1–96 个包文件/目录句柄；helper 检查继承标志、重复数值/对象别名、Job 与显示占用对象身份、Job 初始为空及 kill-on-close、父子 Windows session、原日志完整性及当前启动/登录和交互桌面。原日志只读继承，确认后不再读取共享文件位置；包校验来自准备对象的正式校验器及其仍持有的文件锁，helper 本身不重新验证包签名。Windows SDK 中 `CompareObjectHandles` 的导入由 `OneCore.lib` 提供，构建已补依赖。

正常交接后父端与 helper 均保留包/日志/占用句柄。helper 等待父进程退出或显式 release，再等待整个 Job 的 ActiveProcesses 为零；查询失败继续保管。父端监督线程持有自己的资源副本，即使公共 guard 析构也继续存在；helper 异常退出时停止剩余 Job 进程，独立确认排空才释放。release 超时返回 Pending 并撤销后续 job 获取；helper 异常退出在排空后仍返回 Failed。若父端和 helper 同时丢失，kill-on-close 约束工作进程，磁盘 pending 继续保留；此协议不证明设备效果或双端丢失后的安全重试。所有动作执行、意图发布与再次复核仍须后续执行器实现，借用 job 句柄不是可任意重放设备动作的权限。

新增 **17/17** 独立进程场景：无工作、正常完成、后代存活、父进程退出、工作前退出、公共 owner 释放、创建失败、错误版本、上下文变化、迟到确认、helper 崩溃（含 guard 已释放）及重复/别名/非继承/错误 topology/错误 Job 句柄。崩溃用例在测试边界暂缓终止，验证父端继续保管资源且不报告释放；随后才放行真实测试进程终止。新增 **12/12** 启动前拒绝场景覆盖 operation/decision/sequence/phase/index 变化、非管理员、包数量/类型/重复、错误占用和交换日志；准备测试另补未授权不能启动 helper。每个进程场景逐字节检查 CDC1 未改写且 pending 仍在，不追加 Drained/Confirmed/RollbackVerified，不运行真实驱动命令。

首轮 10 场景及既有安装器回归 **1/1 PASS，31.45 秒**；加入父端监督及两项崩溃场景后 **1/1 PASS，32.44 秒**。最终 Release host/service/display-guard、安装器/虚拟显示/拓扑恢复测试构建通过；CTest `display_installer`、`virtual_display`、`display_topology_recovery` **3/3 PASS，109.53 秒**（33.68、0.99、74.85 秒），准备 **45/45**、交互桌面 **20/20**及原拓扑恢复 **66 场景**保持通过。证据：`build/display-compensation-custody-verified-build-20261129.log`、`build/display-compensation-custody-verified-tests-20261129.log`；早期链接错误已修复，既有 C4459、LNK4098/LNK4199 警告保留。最终回归后的源码改动仅为注释及文档。

本轮仅使用隔离文件、模拟包验证/管理员/设备边界与真实测试进程。未操作真实驱动、显示、SCM、注册表或真实 ProgramData；尚无正式签名包/ACL/重启/跨登录验收，完整 host_parity、Flutter/Go 与 W5 发布门禁未运行，未提交/推送。下一项是受监督的精确适配器恢复及动作日志接线，随后完成输出/布局修复、部分移除能力、产品批准入口和共同退役。

## 2026-11-29 精确适配器请求与独立效果观察

新增 `display_driver_adapter_restore.h/.cc` 并纳入 `chast.host`。这是未来受监督工作进程使用的同步后端：`submit_display_driver_adapter_restore` 只处理同一 operation/decision 的 AdapterIntent、原先运行而当前停止的精确索引；调用方必须先持有原日志、包锁及显示占用，持久发布本次新意图，并提供在这些资源下重新采集完整证据的回调。结构体参数及返回值本身不证明锁仍有效、意图刚发布或工作进程已排空，不能作为公共执行能力。当前无 CLI 或 helper 调用该后端，未知历史意图重开后仍不能重放。

请求前两次核对完整运行状态/设备/桌面观察与记录意图，比较归属、包摘要及原启动/登录和交互桌面；只打开原完整 PnP 实例的显示类信息集，核对 SetupAPI 实例、绑定 devnode、正常 present 查询、精确硬件属性和设备服务。创建/读取失败、被替换、已运行、问题状态或 DN_NEED_RESTART 均拒绝。提交前再次检查同一 devnode 与当前上下文；这些检查无法锁住操作系统或外部管理员，执行协议仍须保留错误及后续独立观察。

按 Microsoft [SP_PROPCHANGE_PARAMS](https://learn.microsoft.com/en-us/windows/win32/api/setupapi/ns-setupapi-sp_propchange_params) 的应用程序建议，使用精确设备的 `DIF_PROPERTYCHANGE / DICS_PROPCHANGE`，设置 CONFIGSPECIFIC、当前配置及 DI_QUIETINSTALL，不调用全局 ENABLE 或按硬件 ID 批量处理，不直接清除持久禁用标志。文档规定 PROPCHANGE 忽略有效 Scope 的区别并停止/重启指定设备，因此这里的范围限制来自精确设备对象，不能把 Scope 参数当作额外隔离保证。实际 usbmmidd 的停止后行为仍须在可回滚环境验证；返回成功不代表恢复运行，也不保证输出/布局恢复。

只读下载并打开官方 `usbmmidd_v2.zip`，SHA-256 与仓库固定值 `629b51e9944762bae73948171c65d09a79595cf4c771a82ebc003fbba5b24f51` 一致；未提取/执行包内程序。INF 的硬件 ID 为 usbmmIdd，设备函数服务 AddService 为 **WUDFRd**，用户态 UmdfService 为 **usbmmIdd**。据此修正早期把两种服务混用的检查；原 PnP 实例按完整值比较，不假设它以 ROOT\USBMMIDD 开头，接受记录中的 ROOT\DISPLAY 实例。包证据见 `build/display-adapter-restore-package-reference-20261129.log`；反射器背景参见 Microsoft [Adding the reflector](https://learn.microsoft.com/en-us/windows-hardware/drivers/wdf/adding-the-reflector)。正式安装后的绑定和签名验收仍待，此次仅核对固定包内容。

结果区分 NotSubmitted、Submitted、SubmissionFailed、RestartRequired、ResultUnknown，并独立保留系统错误及尝试后的安装标志是否可读/是否要求重启。调用失败也读取重启要求，因为失败可能已产生部分效果；读取失败不丢失原调用错误。不在后端重试或重启系统，也不追加 Drained/Confirmed。后续执行器必须保留这些结果，明确要求重启或重启要求未知时不能只凭当前运行状态判定立即完成。安装标志规则依据 Microsoft [SetupDiCallClassInstaller](https://learn.microsoft.com/en-us/windows/win32/api/setupapi/nf-setupapi-setupdicallclassinstaller)。

`observe_display_driver_adapter_restored` 是独立只读效果检查。它要求匹配 AdapterDrained，重新采集两份完整观察及前后当前上下文，目标必须运行且无问题/重启状态；其他适配器运行证据必须与该阶段一致，原输出不能退化，外部布局/归属/包或身份变化拒绝。原输出迟到但完整身份和布局匹配可接受；目标早已观察为运行时也只再验证，不重放。失败清空返回观察，成功仅交回新鲜观察，调用方仍须证明进程树已排空、处理重启结果并持久写入下一阶段。

首轮提交 **56/56**、效果 **30/30**，安装器 **1/1 PASS，36.03 秒**；随后按官方 INF 修正设备服务/实例前缀，并补请求失败后的重启证据。最终提交 **61/61**、效果 **30/30**：涵盖伪造/缺失绑定、原先停止、身份/类/devnode 改变、属性类型/长度/终止错误、当前/迟到运行、上下文/归属变化、各提交边界失败、失败且需重启、结果未知，以及效果缺失/不稳定/其他设备启动/外部布局变化。每个场景核对最多一个精确目标、一次调用、无自动重试、信息集释放和 CDC1 阶段未被后端推进。所有新增 SetupAPI/ConfigManager/管理员/当前桌面调用都被测试替身拦截。

最终 Release host/service/display-guard、安装器/设备探测/虚拟显示测试构建成功；CTest `display_installer`、`virtual_display_probe`、`virtual_display` **3/3 PASS，37.14 秒**（36.07、0.05、0.99 秒）。既有准备 **45/45**、交互桌面 **20/20**、CCG1 进程 **17/17**及拒绝 **12/12**、CDC1 **43/43**、探测 **197 条断言**均通过。证据为 `build/display-adapter-restore-checked-build-20261129.log` 和 `build/display-adapter-restore-checked-tests-20261129.log`；首次测试包含源码引起的辅助函数重名编译错误已修复。既有 C4459/C4312、LNK4098/LNK4199 警告保留。本轮未改变拓扑守护，未重复上轮 66 场景关联测试；未运行完整 host_parity、Flutter/Go 或 W5 门禁，未操作真实驱动、显示、SCM、注册表或真实 ProgramData，未提交/推送。

下一步将后端接入受监督工作进程及动作协议：新意图落盘后原子加入 Job，继承最小读取能力，父端退出由指定写入方继续监督，完整排空后才发布 AdapterDrained，再独立核验并写 AdapterConfirmed。需覆盖启动前后崩溃、超时、helper 失效、迟到效果、重启/未知结果和短写；不能将目前仅保管资源的 CCG1 宣称为已完成的执行接班。

## 2026-11-29 受监督的单适配器执行与阶段写入

新增 `display_driver_compensation_execute.h/.cc`，接入 `chast.host`、准备对象的 `restore_next_adapter` 和固定 helper 的 `--compensation-adapter-worker` 分支。只从已有 Authorized 或 AdapterConfirmed 选取计划内下一个精确索引，跳过原先停止的设备；Intent/Drained 和已用完的计划均拒绝再发动作。准备对象启动交接后冻结，不能再读写日志或启动第二个工作进程。该接口仍为内部能力，产品 CLI/UI 尚未提供补偿批准入口。

资源交接协议升为 **CCG2**：九个控制/资源槽及包句柄，绑定原 operation/decision、sequence/phase/index 和本次目标索引；UINT32_MAX 继续表示纯保管模式。执行模式将 CDC1 读写句柄交给 helper，由它独占执行日志写入；父端保留资源但冻结访问，helper 的 CDL3 句柄和 worker 的两份日志句柄只读。父端监督线程保留第二份资源后才发出 Arm。迟到 Ready、Arm 前父端退出或启动失败不会启动适配器动作。获得 Arm 后，父端退出或公开 guard 析构不取消已授予的本次动作，独立 helper 继续监督；调用端等待仍有界。执行模式不提供外部可用的 Job 句柄。

helper 重新验证正式包、完整当前观察和精确计划，将 AdapterIntent 持久写入并读回后，才启动固定 **CAW1** 工作进程。进程通过继承白名单和 JOB_LIST 在创建时加入受监督 Job；CAW1 绑定父 helper 身份/创建时间、operation/decision/sequence/index 及共享结果。worker 检查继承句柄及对象别名、父身份/会话、Job 成员关系和显示占用对象，重新验证包和完整设备/桌面观察，再调用精确适配器后端。验证完立即关闭自身两份 Job 查询句柄，避免它们延长 Job 生命周期；父端/helper 同时退出后，kill-on-close 可约束已进入设备调用的工作进程。

helper 在 worker 读取日志期间不访问共享文件位置，worker 和整个 Job 的后代都结束后才恢复访问。新鲜、完整且未退化的观察允许追加 AdapterDrained；worker 结果完整绑定、安装标志可读且明确不需重启后，再以独立双次观察确认目标和其他设备/输出，最后写 AdapterConfirmed。非零请求在结果可信、无需重启且实际效果明确时可确认；worker 崩溃、结果不可信、重启要求未知或明确需要重启时不确认。效果等待和排空后的观察各有五秒窗口；未获完整观察保留 Intent，已排空但未能确认效果保留 Drained。没有后台自动重放。

helper 异常退出由父端停止工作进程，并保管资源直到整个 Job 排空；公共 guard 释放不结束该监督。执行模式 `Released` 表示本次适配器已持久确认且资源正常交回，**不表示输出、布局或整个卸载回滚完成**；`Pending` 表示调用方等待超时，`Failed` 也不能证明设备未产生变化。后续必须关闭被冻结的 session 和 guard，再重新准备并读取持久阶段。

当前请求类别、Win32 错误和重启证据只写入 CAW1 共享内存，CDC1 保存阶段和设备观察，尚不能在重开后还原这些具体结果。因此 Intent/Drained 重开只允许观察，不允许重新提交；迟到效果的安全确认及结果原因持久化是下一项工作。外部状态变化、损坏/不完整日志仍保留 pending。此协议是受信任产品进程间的职责分离，不是对抗恶意管理员的边界。

新增 **32/32 进程场景**覆盖正常确认、父端退出/公共 owner 释放/调用方超时、后代延迟、helper/双端退出、工作进程创建失败、三阶段 Flush 与短写、无效果/迟到效果、非零请求但有效果、重启未知/明确需要重启、worker 崩溃/错误绑定/伪造结果、迟到 Ready、动作前上下文改变、外部设备启动、效果后归属/启动上下文改变，以及第二个计划内适配器和中间原先停用设备保持停止。重开 session 的回归验证未解决动作没有第二次启动。设备 API、包验证及系统状态由隔离替身提供，进程、Job、继承句柄和 CDC1 文件写入使用真实系统机制。

首轮执行 **24/24 PASS**，安装器 **1/1 PASS，55.45 秒**。扩充后 Release host/service/display-guard 与安装器/探测/虚拟显示/拓扑恢复四个测试目标构建通过；最终 CTest 四项 **4/4 PASS，141.25 秒**，其中安装器 69.53 秒；既有精确提交 **61/61**、效果 **30/30**、准备 **45/45**、交互桌面 **20/20**、保管进程 **17/17**、启动前拒绝 **12/12**及 CDC1 **43/43**保持通过。证据为 `build/display-compensation-execution-verified-build-20261129.log`、`build/display-compensation-execution-verified-tests-20261129.log`；已有 C4459、LNK4098/LNK4199 警告保留。

最终检查无本轮测试/helper 进程残留，已跟踪及新增源码/文档的空白检查通过；用户已有 `.chast-quic-verify-38658307018900.bin` 和 `test-temp/` 保留。最终回归之后仅补充接口注释和文档。本轮未操作真实驱动、显示、SCM、注册表或真实 ProgramData；未运行完整 host_parity、Flutter/Go 或 W5 发布门禁。产品明确批准入口、输出/布局精确恢复、部分移除重建、多事务协调及共同终结仍待；真实签名包/ACL/重启/跨登录效果仍需可回滚环境。未提交/推送。

## 2026-11-29 CDC2 结果持久化与重开效果复核

新增 **CDC2** 磁盘帧，在原 CDC1 的 operation/decision、源 CDL3 校验和、阶段/索引和完整设备观察外，持久保存本次 worker 退出码是否已知、退出码、回执是否完整可信、请求类别、Win32 错误、安装标志是否可读及是否要求重启。所有字段纳入帧校验和和前帧链。AdapterDrained 必须显式携带执行结果；AdapterConfirmed 必须沿用同一结果，不能在确认时改成成功。下一适配器的 Intent 清空当前结果，前一请求证据继续保留在历史帧中。最大 16 适配器/56 帧的边界不变。

日志同时检查结果字段的语义：布尔值必须规范、未知退出码不能夹带数值、异常退出不能有可信回执、未信任回执不能夹带请求信息、未提交不能有尝试后的安装标志、成功提交必须明确无需重启且系统错误为零。请求失败时保留实际错误，并允许重启信息未知或明确要求重启；这些都不能仅凭当前适配器运行来确认。伪造绑定、错误枚举/布尔值或非零 worker 退出，即使设备已有变化，也只保存“不可信回执”和可确认的进程结果。

CCG2 helper 仍是本次执行的唯一日志写入者：实际 worker 和全部后代结束，且新鲜完整观察通过后，将 CAW1 结果写入 AdapterDrained 并读回；之后统一根据磁盘结果决定能否进入效果观察。正常/非零请求但结果可信且明确无需重启，可在独立效果确认后完成本次适配器；需重启、未知重启或回执不可信不确认。helper 在 Drained 写入前丢失、启动 worker 失败或完整观察因外部改变而失败时仍可能只留 Intent，本轮不把缺失的执行结果补造为已知，也不重新提交。

`DisplayDriverCompensationSession::confirm_drained_adapter` 提供内部“只观察设备、可追加确认”的恢复入口：重开并独占原日志、正式包与显示占用，要求 CDC2/AdapterDrained 和可信、无需重启的结果，再通过现有独立双次效果检查及追加前启动/登录校验，写入 AdapterConfirmed。迟到效果可以在后续显式调用中确认；效果仍未出现、其他适配器变化、归属/桌面/启动上下文改变或存在别的恢复事务时保留原状态。该路径不启动 helper/worker，也不调用设备安装 API；产品 CLI/UI 尚未接入。

CDC1 按原始字节布局和校验链读取，回传 journal_version=1 且无执行结果；写入接口、下一动作选择器和重开确认入口都拒绝将其升级为新执行依据。原 Authorized、Intent、Drained、Confirmed 均有兼容测试；缺失的重启信息不会因当前设备运行而被推断为“不需重启”。历史 CUT1 缺启动计数的限制继续保留。

新增结果持久化 **33/33**，覆盖成功/非零/零错误失败、重启、未知标志、未提交、无回执、崩溃、未知退出，以及缺证据、语义矛盾、重新计算校验和后的结果篡改、版本混合、短写/Flush 失败。重开复核 **27/27**，覆盖迟到效果、无效果、重复确认、各种不可信/重启结果、运行/归属/扫描/桌面/恢复冲突/启动变化、确认短写/Flush 失败及 CDC1 四个历史阶段。原执行进程扩为 **36/36**，增加错误布尔/枚举回执、非零 worker 退出夹带回执、失败请求且重启未知；同时逐场景核对落盘退出/请求结果，并在真实测试进程完成后重开，验证迟到效果和完整 Drained Flush 失败后的恢复没有第二次请求。

首轮安装器 **1/1 PASS，69.14 秒**，持久化 33/33、重开 27/27 和当时执行 32/32 通过。扩充进程场景后的 Release host/service/display-guard、安装器/探测/虚拟显示/拓扑恢复四个测试目标构建成功；最终关联 CTest **4/4 PASS，141.36 秒**（安装器 68.71、探测 0.04、虚拟显示 0.37、拓扑恢复 72.23 秒），无 skip，结果持久化 33/33、重开 27/27、执行 36/36 及既有后端/日志/准备/保管/拓扑回归通过。证据为 `build/display-compensation-results-verified-build-20261129.log` 和 `build/display-compensation-results-verified-tests-20261129.log`。初次编译出现的结构对齐和测试符号比较警告已通过显式保留字段/类型修正，已有 C4459、LNK4098/LNK4199 保留。最终无本轮测试/helper 残留，已跟踪及新增源码/文档的空白检查通过；最终回归后仅更新文档。

此轮验证使用隔离文件、测试进程/Job、包锁及 OS 边界替身，未操作真实驱动、显示、SCM、注册表或真实 ProgramData；未运行完整 host_parity、Flutter/Go 或 W5 门禁。请求结果可持久读取不等于跨系统重启已恢复；原上下文不匹配仍拒绝推进。下一步继续输出/布局精确修复、部分移除能力、多事务协调、产品明确批准入口与共同终结，真实包/ACL/重启/跨登录验收仍待可回滚环境。未提交/推送。

## 2026-11-29 精确布局恢复后端与独立效果观察

新增内部同步后端 `submit_display_driver_layout_restore`，仅接受 CDC2 的原 operation/decision、LayoutIntent、管理员、CUT2 启动/登录及可交互桌面。完整原 PnP 清单必须已恢复，原先运行的适配器须运行、原先停止的须保持停止，问题状态或重启义务均拒绝。只允许原虚拟输出缺少活动路径；物理屏移动/消失、外部活动输出、存活输出身份/模式/路径优先级变化均停止。当前后端未接入 worker/helper 或产品命令，不能直接由此宣称已完成受监督布局恢复。

缺失活动路径时，通过 `QDC_ALL_PATHS` 查找唯一匹配的原 source/target/LUID 路径，再用 SetupAPI 和 present devnode 验证监视器 PnP 身份与适配器归属。可用的未活动路径允许模式索引无效，提交使用原快照完整模式；其他非匹配候选路径不参与选择。虚拟输出必须属于原先运行的原适配器，物理输出不能映射到本项目适配器。不按数量创建输出、不选择备用 source、不替换实例或放宽模式；原 PnP 或原 route 缺失仍留给后续精确修复能力处理。

先以 `SDC_VALIDATE | SDC_USE_SUPPLIED_DISPLAY_CONFIG` 验证原配置，之后重新读取完整观察、可用路径及设备身份、核对当前上下文，才最多一次提交 `SDC_APPLY | SDC_USE_SUPPLIED_DISPLAY_CONFIG`。全部路径查询中的活动子集还须与完整观察的相对优先级、route、模式和位置一致，防止“路径仍存在”掩盖两次查询之间的外部改动。验证使用副本，系统修改入参不能改变待提交的原配置。已恢复或原来无活动桌面返回 AlreadyRestored，不进行显示写入。返回值区分未提交、无需写入、已提交和已尝试但失败；不会将返回成功写成效果确认，也不自动重发失败请求。

新增 `observe_display_driver_outputs_restored` 与 `observe_display_driver_layout_restored`，在各自 Drained 阶段独立读取两次完整观察并重验当前上下文。输出确认要求完整原 PnP 身份；布局确认另外要求原活动输出、顺序、完整模式及位置恢复。两个观察接口不调用设备/显示写入，不追加日志或退役事务。原桌面比较器同步修正路径优先级：模式数组重排及等值刷新率仍可接受，存活路径顺序变化必须拒绝。

实现前核对微软 SetDisplayConfig / QueryDisplayConfig 官方文档，下载证据为 `build/display-layout-setdisplayconfig-reference-20261129.html`、`build/display-layout-querydisplayconfig-reference-20261129.html`。本后端只恢复活动配置，不使用 ALLOW_CHANGES、SAVE_TO_DATABASE 或拓扑自动选择，不宣称恢复持久显示数据库。项目占用不能锁住 OS 或其他管理员，最后一次检查与系统写入之间仍存在竞态；真实 CCD/驱动行为须在可回滚环境验收。

首轮安装器与设备探测 CTest **2/2 PASS，72.58 秒**，布局提交 49/49、输出/布局效果 40/40、桌面比较 30/30、探测 211 条断言通过。补充活动路径模式迟变、第二次查询迟变及额外活动路径三项后，最终关联 **4/4 PASS，145.51 秒**（安装器 73.72、探测 0.05、虚拟显示 0.44、拓扑恢复 71.28 秒），无 skip；布局提交 **52/52**、效果 **40/40**、比较 **30/30**、探测 **211 条断言**，既有结果持久化 33/33、重开复核 27/27、适配器执行 36/36 及拓扑恢复 66 场景均通过。Windows Release host/service/display-guard 和四个关联测试目标构建成功；日志 `build/display-layout-restore-first-build-20261129.log`、`build/display-layout-restore-first-tests-20261129.log`、`build/display-layout-restore-verified-build-20261129.log`、`build/display-layout-restore-verified-tests-20261129.log`。测试后仅将局部变量改名消除新增 C4456 遮蔽警告，并更新文档；该改名不改变控制流。

消除遮蔽警告后的安装器测试及 host/service/display-guard Release 重建成功，日志 `build/display-layout-restore-clean-build-20261129.log`；仅有原有警告，无新增 C4456。该局部改名后没有重复运行已通过的四项测试。无本轮测试/helper 残留，已跟踪差异与 16 个新增源码/文档空白检查通过；用户既有 `.chast-quic-verify-38658307018900.bin` 和 `test-temp/` 保留。

下一步接入受监督输出/布局阶段，持久保存布局请求结果，明确区分“未执行写入”“无需写入”“已尝试写入”和“结果未知”，不能套用适配器的安装标志/重启语义。随后推进部分移除精确重建、多事务协调、产品明确批准和共同终结。当前 CDC2 只持久保存单适配器请求证据；本轮布局接口及效果观察不改变这一边界。验证使用隔离目录、内存设备/显示替身与测试进程，未操作真实驱动、显示、SCM、注册表或真实 ProgramData；未运行完整 host_parity、Flutter/Go 或 W5 门禁，未提交/推送。

## 2026-11-29 CDC3 输出与布局结果、CCG3 监督执行

新补偿记录升级为 **CDC3**，在原适配器结果之外单独保存输出/布局 worker 退出码是否已知、退出码、回执可信性、请求类别与系统错误。布局请求区分 NotSubmitted、AlreadyRestored、Submitted、SubmissionFailed；结果未知通过无可信回执表示，不借用适配器的安装标志或重启字段。OutputsDrained / LayoutDrained 必须明确携带执行证据，Confirmed 沿用同一份结果；LayoutIntent 清空上一输出动作结果，RollbackVerified 保留最后布局结果。结果与动作阶段、完整观察、原 operation/decision、CDL3 校验和及前帧链一起验证。

CDC1 保持只读；CDC2 按原始帧大小/校验链读取，并允许继续原本支持的适配器动作和效果确认，追加保持 CDC2 字节格式。CDC2 不允许推进输出/布局或补造缺失请求证据，即使历史记录已到 LayoutDrained 也不能用当前桌面推断旧请求。没有自动日志格式迁移。原 CDL1/CDL2/CUT1 的依据不足限制继续保留。

资源交接升为 **CCG3**，动作工作进程为 **CAW2**。同一执行器一次绑定一个适配器、输出或布局动作，绑定阶段、索引、sequence、operation、decision 和父进程身份；不同动作的回执不能混用。父端在 helper 确认资源并启动独立监督后才发 arm；helper 先落盘 Intent，随后以 Job 约束的工作进程执行。父端会话冻结共享日志位置，helper 是唯一写入者，worker 仅保留日志读取、包文件和显示占用能力，执行前释放自己持有的 Job 查询句柄。父端退出、对象析构或等待超时后，helper 继续持锁；helper 丢失时父端监督终止并等待全部后代排空。helper/host/service 必须配套更新，旧 CCG2/CAW1 不能与新协议混用。

新增内部 `restore_next_desktop`：仅在原适配器全部确认或无适配器计划时进入 OutputsIntent；只有 OutputsConfirmed 可进入 LayoutIntent。输出 worker 通过 `inspect_display_driver_outputs_restore` 独立读取完整原 PnP、运行状态与桌面，两次一致才报告 AlreadyRestored；它不创建设备，也不伪造 Drained 阶段。原 PnP 缺失时返回 NotSubmitted，保留后续精确重建义务。布局 worker 使用上轮精确后端，原配置验证后重验再最多一次应用；已恢复和无头起点不调用显示写入。

helper 独立确认工作进程及全部后代退出，读取完整新观察后持久写入 Drained，并重新读取磁盘结果。只有可信的无需写入或已尝试布局结果才进入独立效果检查；请求失败但原效果已完整恢复可以确认，同时保留实际错误。NotSubmitted、崩溃/非零 worker 退出、错误绑定/枚举/适配器标志、回执不可信均不能凭当前效果确认，更不能自动重发。无法取得完整观察、Intent 写入失败、工作进程创建失败或 helper 在 Drained 前丢失时仍可能只留 Intent，不能据设备状态补造执行历史。

新增 `confirm_drained_desktop`：重新独占原日志、包与显示占用后，仅对 CDC3 的可信 OutputsDrained / LayoutDrained 进行新鲜效果复核并追加确认；不启动 helper、worker 或显示请求。布局已经恢复但外部桌面、归属、适配器、启动/登录或其他恢复事务变化时停止。短写保留损坏 pending，完整写入后的 Flush 失败可能留下可读取阶段，重开只能依实际阶段继续观察，不能重发已完成请求。LayoutConfirmed 本身不退役共同生命周期或补偿日志。

隔离测试新建 `display_desktop_compensation`，复用生产实现和真实测试进程/Job、独占文件与包锁，所有显示/设备 API 均被替身拦截。新增 57 个持久化/重开场景、32 个进程场景，并补实际输出→布局连续执行；原适配器与安装器回归独立保留，原 120 秒超时不放宽。CTest 清单现 **133 项**，经过检查的非破坏性 allowlist **90 项**；本轮不表示执行了全部项目。首次编译的测试辅助函数作用域问题及首次进程测试的夹具文件共享标志问题已修复；随后扩展专项 **1/1 PASS，29.24 秒**（57/57、32/32），证据 `build/display-desktop-execution-expanded-tests-20261129.log`。

最终 Windows Release host/service/display-guard 和四个测试目标构建成功；关联 CTest **5/5 PASS，192.41 秒**：display_installer 86.30、display_desktop_compensation 29.87、virtual_display_probe 0.11、virtual_display 0.73、display_topology_recovery 75.37 秒，无 skip。新增结果/重开 **57/57**、进程 **32/32**、连续输出→布局 **1/1**，原适配器执行 **36/36**、布局提交 **52/52**、布局/输出效果 **40/40**、桌面比较 **30/30**、探测 **211 条断言**及拓扑恢复 **66 场景**保持通过。证据 `build/display-desktop-execution-final-build-20261129.log`、`build/display-desktop-execution-final-tests-20261129.log`。仅原有 C4459、LNK4098/LNK4199 警告，无本轮测试/helper 残留；已跟踪差异与 17 个新增源码/文档空白检查通过。用户原 `.chast-quic-verify-38658307018900.bin` 和 `test-temp/` 保留，最终测试后仅更新文档。

产品 CLI/UI 明确批准入口、共同生命周期收尾/退役及失败重试、多事务协调、已删输出/部分移除的精确重建仍待。只恢复活动配置，不包含持久显示数据库；最终检查与 OS 写入之间仍存在外部修改竞态。真实 PnP/签名包/ACL、管理员会话、跨登录/系统重启/断电等仍须可回滚环境验收。未操作真实驱动、显示、SCM、注册表或真实 ProgramData，未运行完整 host_parity、Flutter/Go 或 W5 发布门禁，未提交/推送。

## 2026-11-29 CCF1 共同终结与归档续接

新增 `DisplayDriverCompensationSession::finalize_rollback`：仅接受 CDC3 的 LayoutConfirmed 或 RollbackVerified，在独占原生命周期/补偿记录、包锁及显示占用下，再次双次观察完整原设备、运行前态、归属、活动布局与原启动/登录/交互桌面。满足后追加 RollbackVerified；已存在该阶段时仍重验实际效果，不重复追加。进入归档前冻结会话，失败后也不能用旧句柄继续推进动作，必须释放后重新准备或续接既有终结决定。

终结采用独立 **CCF1** 记录，保存原 operation、管理员 decision/SID/授权时间、验证时间以及两份日志的文件 ID、大小和末帧校验和。480 字节固定格式先完成受保护创建、写入与 Flush，再按“CDL3 生命周期 → CDC3 补偿 → CCF1”顺序改名为各自的 `.rollback-<operation>` 档案。CCF1 最后改名，期间普通显示/驱动、补偿准备/追加/交接及普通生命周期放弃均被 pending 阻止。归档不覆盖既有文件，不删除日志，不改写 CDL3 历史或 CDC3 对源末帧的校验绑定。

新增 `resume_display_driver_compensation_finalization`，要求明确指定原 operation 且由原提升管理员执行。它只续接已持久发布的原决定，核对完整日志链、可信文件/目录、单链接、文件身份/大小/末帧和原授权，不读取当前 BootId、登录桌面、设备或包，不启动 helper/worker，也不发显示请求。因此同一管理员在后续启动或登录中可以完成历史元数据归档，但返回的是验证时刻的历史结果，不能用它证明当前设备仍已恢复。全部归档后重复调用保持字节不变，只复核并重新 Flush 原档案，不触碰后来的事务。

部分改名成功、改名后报告失败或完整记录写入后的 Flush 失败可沿原记录续接；CCF1 缺失时不能凭 LayoutConfirmed 发明终结决定。短写、坏校验和、语义/身份不一致、缺日志、同一日志同时出现在 pending 和归档位置或名称被其他文件占用时保留证据和阻塞，不截断、不覆盖、不猜测修复。仅有损坏/孤立 CCF1 也不能重新放行设备操作。校验和用于发现损坏，可信边界是 ACL、固定路径校验和排他句柄，不是抵御管理员主动改写的签名。

首轮共同终结专项 **1/1 PASS，22.12 秒**，文件/会话 **42/42**、进程中断与新进程重开 **4/4**，日志 `build/display-compensation-finalization-first-tests-20261129.log`。四个中断点分别为 CCF1 Flush 后、生命周期改名后、补偿改名后、CCF1 改名后；新进程恢复将当前上下文读取设为失败，验证收尾只处理历史元数据。后续补强孤立/缺失记录、旧 CDC1/CDC2、未确认阶段和陈旧观察，并将实际输出→布局进程链延伸至共同终结。补强首次构建发现测试调用私有占用接口，已改为公开准备/占用入口；生产接口保持私有。

本轮新增 CTest `display_compensation_finalization`，60 秒超时并共享 `display_change_lease` 资源锁。清单现 **134 项**，非破坏性 allowlist **91 项**；这些数量不代表全量执行。补强后 Release host/service/display-guard 及四个测试目标构建成功，最终关联 **6/6 PASS，200.00 秒**：display_installer 78.11、display_desktop_compensation 27.71、display_compensation_finalization 21.45、virtual_display_probe 0.08、virtual_display 0.42、display_topology_recovery 72.20 秒，无 skip。终结文件/会话 **49/49**、进程中断/新进程重开 **4/4**、连续输出→布局→共同终结 **1/1**；原桌面结果/重开 **57/57**、桌面进程 **32/32**、适配器执行 **36/36** 及其余关联回归保持通过。证据：`build/display-compensation-finalization-verified-build-20261129.log`、`build/display-compensation-finalization-verified-tests-20261129.log`。保留原有 C4459、LNK4098/LNK4199 警告。

收尾确认无相关测试/helper 残留，已跟踪差异与 18 个新增源码/文档文件的空白检查通过。用户既有 `.chast-quic-verify-38658307018900.bin`（4614540 字节）和 `test-temp/` 保留；未清理或覆盖累计工作。最终测试后仅更新四份状态文档。

共同终结属于内部恢复能力，尚无产品 CLI/UI 明确批准与操作入口。已删除输出/部分移除精确重建、多事务协调以及完整回滚仍未完成。测试使用隔离目录、替身设备/显示 API 和测试进程，进程终止不等于断电验收；真实 ACL/驱动/签名包、跨登录、系统重启和断电仍待可回滚环境验证。活动配置恢复不包含持久显示数据库，OS 外部修改竞态仍在。本轮未操作真实驱动、显示、SCM、注册表或真实 ProgramData，未运行完整 host_parity、Flutter/Go 或 W5 门禁，未提交/推送。

## 2026-11-29 后端重建能力核对与显式操作入口

本轮只读核对本机 `D:/rustdesk-ref/src/virtual_display_manager.rs` 的 Amyuni 实现，以及已固定 SHA-256 的 `build/usbmmidd-reference-20261129.zip` 内 `usbmmidd_v2/idd_instructions.txt`。包说明使用 `enableidd 1/0` 增减输出；RustDesk 的该后端向固定接口发送四字节增减请求，返回后观察数量变化，并明确注释其进程内计数不能反映其他进程操作和崩溃重启。已检查的接口没有原 PnP 实例、持久输出键或创建请求 ID 参数，也没有将新输出映射回原输出的可信回执。因此这些接口不能证明原设备精确重建。RustDesk 的另一套 IDD 有按索引操作，但它是不同后端，不能作为当前 usbmmidd 包的能力。未执行包内工具、安装驱动或修改 RustDesk。

完整目标继续保留已删设备/部分移除重建。下一步后端契约至少需要：在卸载前保存持久输出身份；创建请求与同一 operation/decision 绑定；恢复者崩溃后可查询原请求结果；逐个确认原逻辑输出到当前 PnP/CCD 的唯一对应关系；拒绝外部设备/活动布局变化；映射和新请求结果持久化后才允许布局恢复。仅新增屏幕数量、用发现顺序配对或重新安装整个硬件 ID 都不足以满足该契约。当前执行器继续拒绝部分适配器丢失，原输出缺失只核验、不盲目创建；这仍是待补齐能力，不将其算作完整回滚交付。

在上述后端工作之外，已接入可用恢复范围的显式管理员 CLI，并通过隔离验证：

```text
chast-host.exe --vdisplay compensate --operation <32位小写十六进制事务ID> --approve-rollback
chast-host.exe --vdisplay finalize-compensation --operation <同一事务ID>
```

第一条命令明确批准恢复原设备运行前态和原活动布局，独占原事务后最多创建一份管理员决定，按磁盘进度逐个执行适配器、核验原输出、恢复布局并共同终结。每步重新取得原日志/包/显示占用、检查原启动登录和效果；只能继续同一 decision 及递增 sequence。可信 Drained 只补效果确认；Intent 未知或不可信结果立即停止。现有 CDC1/CDC2 不能借新命令升级为完整恢复。第二条命令只续接已发布 CCF1，不发设备请求，返回验证时刻的历史结果。参数解析拒绝缺失/重复批准、错误或重复 ID、路径替代 ID、包目录/数量参数与其他审计决定混用；`recover` 和既有放弃参数不会执行新补偿。恢复诊断日志新增原 operation ID 供后续明确选择。

CLI 使用 120 秒调用方等待预算；超时不等于取消，独立协调器继续持有日志、包锁和显示占用，保留 pending。下一次调用按实际落盘阶段继续，不能根据超时或进程退出猜测动作没有发生。共同归档失败须使用第二条命令，只完成原终结决定。公共成功退出只在共同档案完成时返回；单个 helper 成功不足以报告整个回滚成功。图形批准界面和多事务协调仍待，真实管理员/驱动/服务、跨登录/重启/断电及 ACL 端到端验收仍未完成。

连续执行核查发现父端监督在发布排空事件后仍可能短暂持有已空的命名 Job，导致马上启动下一动作与上一 Job 冲突。现由调用线程收到排空事件后关闭父端 Job 句柄；等待超时不关闭，后台监督仍继续持有资源。相关连续执行、超时接续及原监督回归已共同通过。

首轮专项与虚拟显示解析回归 **2/2 PASS，8.01 秒**，新增命令/会话 **26/26**。随后补充原输出 Drained 仅确认、不需布局写入、诊断 ID 清空/发布及执行入口二次校验，最终 **34/34**；原参数解析另覆盖 2 个有效调用与 15 个缺失/重复/混用等拒绝调用。首次编译中的夹具字段误用已改为生产追加接口传入真实执行证据，ID 窄化警告也已消除。

最终 Release host/service/display-guard、安装器/虚拟显示/探测/拓扑恢复四个测试目标构建成功；关联 CTest **7/7 PASS，217.00 秒**：display_installer 88.31、display_desktop_compensation 27.02、display_compensation_finalization 21.92、display_compensation_run 6.38、virtual_display_probe 0.09、virtual_display 0.40、display_topology_recovery 72.85 秒，无 skip。共同终结 **49/49 + 4/4**、桌面结果/重开 **57/57**、桌面进程 **32/32**、连续输出→布局→终结 **1/1**、适配器执行 **36/36** 等原回归保持通过。新增 CTest `display_compensation_run` 为 90 秒并与显示恢复共享资源锁，旧门槛不放宽。CTest 清单/非破坏性 allowlist **135/92**，不表示执行全部清单。

证据：`build/display-compensation-run-first-tests-20261129.log`、`build/display-compensation-run-final-build-20261129.log`、`build/display-compensation-run-final-tests-20261129.log`；中间首次编译失败日志保留在 `build/display-compensation-run-first-build-20261129.log`。最终构建只保留原有 C4459/C4312/C4100 及链接警告。无相关测试/helper 残留，已跟踪差异与 21 个新增源码/文档空白检查通过；用户原验证 bin（4614540 字节）及 `test-temp/` 保留。测试使用隔离目录、真实测试进程/Job和设备/管理员/包边界替身，验证公共解析器与生产 CLI 分派函数、编排器及恢复链，不代表真实提升主机可执行文件端到端验收。未操作真实驱动、显示、SCM、注册表或真实 ProgramData；未运行完整 host_parity、Flutter/Go 或 W5 门禁，未提交/推送。最终回归后仅更新四份状态文档。

## 2026-11-29 已终结桌面事务的元数据协调

显式 `compensate` 现在能先收尾当前用户已经持久写入 Terminal、但尚未完成 `.last` 归档的 CPM1 持久模式和 CVD6 拓扑记录，再继续原卸载补偿。准备阶段先独占指定的原生命周期，核验可补偿阶段、命令占用及原 BootId/SID/登录/交互桌面；然后依次处理模式、拓扑，重新核验上下文并取得原有包锁和显示占用。普通准备接口默认仍不执行这项协调；`finalize-compensation` 仍只续接已发布 CCF1。

新增两个只处理终结元数据的入口，复用各自既有 Terminal 解码和归档规则。只有日志完整、末帧为支持的终结结果且可独占打开，才完成刷盘和改名；不查询或设置显示，不启动 worker，不申请恢复显示占用，不截断半写尾部，也不把 retained 快照或当前设备外观补成 Terminal。拓扑 Skipped 和持久模式 Retained 都保留其原始结果，不能改称已恢复。桌面 `.last` 延续既有最近结果保留语义，与按 operation 唯一命名、不可覆盖的 CCF1 共同档案不同。

两份桌面记录分别完成归档；若模式成功而拓扑失败，已完成部分保留，并通过执行结果及 CLI 日志报告。再次明确调用时仅处理剩余记录，然后重新观察完整设备/布局；只有原补偿共同终结完成才返回整个命令成功。未完成、损坏、半写、尺寸/结果非法或其他进程仍持有的记录继续阻塞，不因管理员批准跳过证据。错误 operation、启动上下文不匹配、未批准、未提升管理员及已有 CCF1 均不能触发桌面归档。

本轮首轮协调测试发现夹具错误地将 `ProgramData` 和 `LOCALAPPDATA` 指向同一根目录；在 Windows 上 `chast`/`Chast` 为同一目录，真实用户日志 ACL 更新影响了使用权限替身的机器日志，重新打开生命周期得到错误 5。夹具现将用户状态放入独立 `user-local` 子目录；生产权限检查保持原规则，生命周期打开失败诊断补充 Windows 错误码。失败及修复日志保留在 `build/display-compensation-coordination-*-20261129.log`。

修复后的首轮协调 **22/22** 与原命令/会话 **34/34 PASS**，随后补齐未提升管理员、普通准备不归档以及部分归档失败续接，协调达到 **25/25 PASS**。每个场景核对原始日志字节，确认归档无设备 worker；新增有效未完成模式/拓扑日志的拒绝检查，确认之后原恢复路径仍能正常执行。最终 Windows Release host/service/display-guard 及安装器、持久模式、拓扑恢复、虚拟显示探测、虚拟显示五个测试目标构建成功；关联 **8/8 PASS，223.75 秒**：persistent_display_mode 7.59、display_installer 76.50、display_desktop_compensation 26.97、display_compensation_finalization 30.40、display_compensation_run 9.17、virtual_display_probe 0.06、virtual_display 0.51、display_topology_recovery 72.52 秒，无 skip。证据为 `build/display-compensation-coordination-final-build-20261129.log` 和 `build/display-compensation-coordination-final-tests-20261129.log`；保留既有 C4459、LNK4098/LNK4199 警告。CTest 清单/非破坏性 allowlist 仍为 **135/92**，未运行全量清单。

收尾确认无相关测试/helper 残留，已跟踪差异和 21 个新增源码/文档空白检查通过。用户原 `.chast-quic-verify-38658307018900.bin`（4614540 字节）及 `test-temp/` 保留。测试只使用隔离文件、测试进程和设备/显示/管理员替身；真实驱动、显示、SCM、注册表和真实 ProgramData 未操作。本轮未运行完整 host_parity、Flutter/Go 或 W5 门禁，未提交/推送；最终代码回归后仅更新四份状态文档。

这完成了多事务协调中的“已终结但未归档”部分。真正未完成的桌面事务仍需独立设计：先持久绑定依赖记录身份、归属和原上下文，确定模式/拓扑与设备补偿的恢复顺序，再将排他能力和每步结果交接给协调器，覆盖冲突、部分完成和进程中断后重开。不能直接解除 pending 检查或借另一事务的快照覆盖当前桌面。部分移除/已删输出精确重建、图形批准界面、真实管理员/驱动/ACL/跨登录/重启/断电验收仍待，完整卸载回滚尚未完成。

## 2026-11-29 桌面事务持久身份与恢复上下文

继续分析未完成事务的依赖协调时，确认 CPM1/CVD6 只有模式或布局快照，没有独立事务 ID 和完整启动/登录归属。仅靠当前用户目录、设备名称或后来创建的卸载 operation，无法证明另一份待恢复记录就是应当协调的原事务。本轮补齐这项前置证据：新建拓扑和持久模式日志先写入并 Flush **CRI1 身份帧**，之后才能保存恢复快照、启动守护和发送显示请求。

CRI1 为 328 字节规范格式，包含随机 128 位事务 ID（32 位小写 hex）、Topology/PersistentMode 类型、原用户 SID、会话号、登录 authentication ID 和已知 BootId；保留字节必须为零，已知为零的 BootId 仍有效。身份必须是日志第一帧且只能出现一次，旧日志或半写首帧不能追加一份新身份。创建前后重复读取上下文，发布后发现变化则保留 pending，不能返回可用句柄。身份和后续快照仍放在原受保护用户日志中，依靠现有排他句柄和帧校验；随机 ID 不等于授权，也不构成签名。

生产模式/拓扑创建、守护接班和从磁盘恢复已接入。读取时拒绝错误版本、大小、类型、SID/ID、非零尾部、重复或错位身份，以及模式/拓扑记录混用。新记录的活动恢复必须匹配原 BootId/SID/会话/登录，失败时保留原记录且不发显示请求；模式 retained 快照尚无 Terminal 时也不能借另一登录完成终结。已经存在有效 Terminal 的元数据归档只检查身份结构，不读取当前上下文，因此仍可在后续登录中收尾历史结果。

旧 CPM1/CVD5/CVD6 无身份帧的单事务恢复保留既有规则，解码明确返回 `present=false`，不补造新 ID 或当前归属。未来跨事务协调必须显式要求身份存在并绑定原文件，不能把这种兼容返回当作已验证依赖。CTP1 容器扩展记录类型为 Identity=5，原 CVD6/CPM1 快照及网络版本未改；旧二进制不识别新记录类型会拒绝读取，因此主机/服务/display-guard 必须配套部署。

首轮专项 **3/3 PASS，81.16 秒**，身份场景 **35/35**；补充两个类型的损坏/交叉类型磁盘记录与已知零 BootId 后达到 **40/40 PASS**。场景包括独立随机 ID、唯一首帧、原字节保留、错误身份清空输出、旧记录不补造、初次上下文缺失/发布时变化、身份写完但尚无快照时中断、终结归档不读取当前上下文。持久模式的四个双进程退出场景及拓扑 all-crash 场景均新增错误启动/登录拒绝验证，随后恢复原上下文仍正常恢复；设备/注册表写入使用替身。

最终 Release host/service/display-guard 及安装器、持久模式、拓扑恢复、拓扑存储、虚拟显示探测、虚拟显示六个测试目标构建成功；关联 **9/9 PASS，214.05 秒**：persistent_display_mode 7.81、display_installer 75.28、display_desktop_compensation 29.61、display_compensation_finalization 21.26、display_compensation_run 7.18、virtual_display_probe 0.05、virtual_display 0.53、display_topology_recovery 72.03、display_topology_store 0.28 秒，无 skip。持久模式 **38/38**、原归档协调 **25/25**、命令 **34/34**、共同终结 **49/49 + 4/4** 及连续恢复链保持通过。证据：`build/display-recovery-identity-first-tests-20261129.log`、`build/display-recovery-identity-final-build-20261129.log`、`build/display-recovery-identity-final-tests-20261129.log`。未新增 CTest 注册，清单/allowlist 仍 **135/92**，不是全量执行。

构建只保留既有 C4459/C4100、LNK4098/LNK4199 警告。收尾无相关测试/helper 进程残留，已跟踪差异及 25 个新增源码/文档空白检查通过；原验证 bin（4614540 字节）与 `test-temp/` 保留。未操作真实驱动、显示、SCM、注册表或真实 ProgramData；原安装器回归仍含既有只读 token/BootId 烟雾检查，新增身份与进程场景使用上下文替身。没有运行完整 host_parity、Flutter/Go 或 W5 门禁，真实 ACL/驱动、跨登录/系统重启/断电尚未验收。本轮未提交/推送，最终代码回归后只更新四份状态文档。

本项提供原桌面事务可被可靠引用的基础，尚未将它与 CDL3/CDC3 建立持久依赖关系，也未解除其他未完成桌面事务的阻塞。下一步需保存事务 ID 与文件身份/已验证记录位置的绑定，核验原上下文与快照的关系，定义依赖顺序，再设计排他占用交接及中断后恢复。旧事务缺失归属的处置、真实跨登录/系统重启策略、已删输出的精确重建及图形批准仍待，不能据身份落盘宣称多事务回滚完成。

## 恢复决策

| 当前证据 | 可执行的下一步 | 禁止宣称的结果 |
| --- | --- | --- |
| 原命令仍由 helper 持有，或执行结果未知 | 继续监督/观察；保留命令与生命周期 pending | 不能同时启动补偿，也不能把审计确认当成命令成功 |
| CDC2/CDC3 AdapterDrained，结果可信、无需重启，原上下文及设备归属仍匹配 | 重新持锁，仅观察独立设备效果，满足后补写本次 AdapterConfirmed | 不能再发同一请求，也不能把单适配器确认当完整回滚 |
| CDC3 OutputsDrained / LayoutDrained，结果可信且允许效果确认 | 重新持锁，只观察原输出/布局，满足后补写对应 Confirmed | 不能重发请求或将 LayoutConfirmed 当共同终结 |
| CDC3 LayoutConfirmed / RollbackVerified，原设备及活动布局再次复核通过 | 在原上下文和能力下发布 CCF1，联合归档原生命周期与补偿记录 | 单阶段确认或只看到 RollbackVerified 不能当成归档完成 |
| 完整 CCF1 已发布，部分或全部文件已归档 | 原提升管理员指定 operation，只续接原文件归档或读取历史结果 | 不能重放设备动作、改写原决定或将历史结果当当前设备状态 |
| CCF1 孤立、损坏、来源不明或日志身份/位置冲突 | 保留全部证据并阻止新的设备/补偿操作 | 不能删除标记、覆盖旧档或从当前桌面补造决定 |
| 输出缺少原 PnP、布局请求 NotSubmitted、旧 CDC2 桌面阶段或回执未知 | 保留 pending 和原结果，后续精确修复/明确裁决 | 当前外观正常不能补造请求或执行结束证据 |
| 仅留 AdapterIntent、旧 CDC1、重启未知/明确需重启或无可信回执 | 保留原证据和 pending，报告缺少结果或重启义务 | 当前运行状态不能补造进程结束、可信回执或无需重启 |
| StopIntent，适配器仍运行或停止状态无法读取 | 保留原阶段，等待完整证据；显式放弃另行审计 | 零输出不能证明 stop 完成 |
| RemoveIntent，两次完整清单确认适配器/服务/输出均不存在 | 确认移除并完成卸载 | 不能因工具非零退出再自动重装 |
| 原适配器全部仍在且停止、归属/包/运行前态均匹配 | 生成只包含“原先运行、现在停止”实例的补偿计划；执行前再次核对 | 适配器恢复运行不等于输出和布局已恢复 |
| 只剩部分原适配器、服务状态不一致或输出实例已删除 | 进入部分移除恢复；先证明后端能精确修复/映射，再执行相应步骤，否则保留人工修复状态 | 不能用全局硬件 ID 启动或按数量补屏冒充完整恢复 |
| 出现外部实例、归属记录/包摘要改变、扫描不稳定 | 保留 pending，报告身份冲突 | 不能操作新出现的外部设备或覆盖当前归属 |
| 原设备本来已停止 | 保持原停止状态，按原输出/布局目标核验 | 不能自动启动原先关闭的设备 |
| 用户/登录/会话变化、物理屏或其他存活输出的身份/布局变化 | 保留 pending，报告上下文或布局冲突 | 不能把原布局覆盖到新会话或修改后的桌面 |
| 当前用户拓扑/持久模式已有完整 Terminal，仅归档尚未完成 | 显式补偿在原生命周期与上下文核验后，仅完成模式→拓扑的元数据归档，再重验原补偿 | 归档不代表当前设备已恢复，也不授予重放另一事务动作的许可 |
| 当前用户拓扑/持久模式仍未完成、记录损坏/半写、不可读或被占用 | 保留 `pending-desktop-recovery`，后续按原事务依赖协调 | 不能只因运行状态匹配而跨过另一恢复义务 |

## 2026-11-29 CDB1 桌面恢复引用绑定

在 CRI1/CRR1 之后新增独立 **CDB1** 记录，将一个已识别的用户拓扑/持久模式事务引用绑定到原 CDL3 operation、CDC3 管理员 decision、授权者/时间及补偿日志序号，并保存原生命周期与补偿日志的文件身份、边界和校验依据。记录固定 896 字节、校验和保护、只用 `CREATE_NEW` 发布；重试只验证已有记录，不能覆盖。精确验证拒绝任何后续进度；显式 `allow_progress` 只接受两份日志各自原前缀未改且当前完整历史仍有效的追加，仍不授权恢复动作。写入/重开继续要求原句柄、管理员、启动/登录上下文及既有命令/终结排斥条件。

安装器隔离测试新增两组 CDB1 场景，覆盖创建、重开、重复调用字节不变、两侧合法追加、错误 operation/decision/kind、校验损坏及用另一恢复事务的有效记录替换；均通过。只在测试进程自有的 ProgramData/LOCALAPPDATA 临时目录和日志上运行，生产设备、显示、SCM、注册表及真实 ProgramData 未触碰。

最终 Release host/service/display-guard 与持久模式、安装器、探测、虚拟显示、拓扑恢复/存储测试目标构建成功；关联 CTest **9/9 PASS，220.63 秒**，其中 `display_compensation_run` 8.44 秒、`display_topology_store` 0.67 秒。日志：`build/display-recovery-binding-final-build-20261129.log`、`build/display-recovery-binding-final-tests-20261129.log`、`build/display-recovery-binding-detail-20261129.log`。构建保留既有 C4459、C4100、LNK4098/LNK4199 警告；未跑完整 host_parity、Flutter/Go 或 W5 发布门禁，未提交/推送。

CDB1 仍只是可验证的引用绑定：尚未证明快照内容在语义上对应哪一项卸载/恢复义务，也没有定义多事务恢复先后、把所有依赖句柄/占用交接给同一恢复协调器，或实现跨进程续接。下一步先定义并验证依赖语义与冲突矩阵，再设计排他占用交接及崩溃恢复；不能据本轮结果宣称多事务协调或完整回滚完成。

## 2026-11-30 多事务依赖语义与冲突矩阵

### 证据等级

现有 CRI1 只能证明用户 SID、会话、登录 AuthenticationId、BootId 和随机事务 ID；CRR1 再证明恢复日志文件身份、完整帧边界及字节前缀；CDB1 将该引用固定到某一 CDL3 operation 和 CDC3 decision。它们不证明“两个日志是同一设备/同一用户意图”，也不证明创建先后或恢复先后。共同用户/启动上下文只是必要条件，不是因果关系；随机 ID、文件修改时间、日志序号均不得用来推断全局先后。

| 当前磁盘证据 | 当前允许行为 | 必须保持的阻塞/限制 |
| --- | --- | --- |
| 两类桌面日志均不存在且可确认路径可读 | 继续原补偿自身的既有检查 | 仍须重新采集设备、归属、桌面与交互会话；无 pending 不等于恢复已授权 |
| 日志完整、末尾是该格式支持的 Terminal | 只按原协议完成 Terminal 元数据归档，之后重采集卸载补偿证据 | 归档不代表显示状态已恢复；不得重放桌面请求，也不能跳过外部布局/设备检查 |
| 已识别且绑定的活动拓扑恢复日志 | 保留原日志；不能将其当作 CVD6 与 CDL3 同一目标的证明 | 无语义匹配、因果关系或最终状态政策；不得自动排序/执行 |
| 已识别且绑定的活动持久模式日志 | 保留原日志；不能将其当作 CPM1 与卸载输出集合相符的证明 | 当前格式记录 monitor device-interface path、adapter LUID 和模式，但 CDB1 未比对 CDL3 输出/模式，也没有共同 owner-generation |
| 拓扑和持久模式两者均活动 | 两者都保留；仅在已有独立 Terminal 时各自元数据归档 | 两个独立日志没有共同因果序号或声明的依赖边；“模式→拓扑”等顺序不能外推成活动恢复顺序 |
| 旧格式无 CRI1、半写尾、损坏/未知版本、身份或文件替换、被占用/不可读、CDB 缺失/损坏/错绑 | 维持 fail-closed，保留所有证据 | 不猜 ID、不清 marker、不用另一个事务快照替代，也不授予任何 worker 能力 |

注意：现有终结元数据协调器可以按已存 Terminal 逐条归档（模式记录先于拓扑记录），发生部分成功时保留精确进度；这只是无 OS 副作用的文件整理惯例，不构成活动事务的依赖语义或恢复排序。本轮在隔离测试中将 topology 与 persistent-mode 两份活动日志都绑定到同一个有效 CDL3/CDC3 后，再走正式准备入口；准备仍在“仅 Terminal 可协调”的门槛拒绝，未取得设备/显示能力，worker 计数不变，四份日志逐字节不变。CDB1 不削弱 pending 排斥。

### 后续依赖模型必须补齐的字段与策略

进入活动多事务协调前，恢复事务需能提供规范化的资源集合：稳定的适配器安装事务/owner generation、适配器 PnP 实例集合、每个活动输出的 monitor PnP instance 与 CCD target/source 身份，以及 CPM1 目标设备/adapter/interface 和原 runtime/registry mode。协调器必须把这些字段与 CDL3 原始 inventory、CUT2 输出和 CDC3 原授权逐项核对，并把核验结论绑定到文件身份和记录边界；只证明某一个 monitor 重合不足以代表整套布局相同。

还必须明确最终意图：恢复卸载之前的完整状态，还是优先完成更早的用户拓扑/模式恢复。若各日志保存的目标状态相互冲突，必须保留 pending 并请求明确处理，不能选“最后写入”或按固定顺序覆盖。能证明资源关系之后，才可建立依赖 DAG：设备/包存在是相关模式与布局操作的前置条件；CPM1 与 CVD6 若对同一输出目标有不一致，DAG 必须判冲突而不是强行串行。管理员对该最终状态及精确操作的授权须独立、持久、不可重放，并与后续每步结果关联。实际 worker/helper 的占用交接应在这套决策格式稳定后设计，不能先释放既有 pending gate。

本轮冲突门槛回归：Release 安装器目标构建通过，CTest `display_compensation_run` **1/1 PASS，8.92 秒**；原 CLI/会话 34/34、桌面协调 25/25、CDB 3/3 场景通过。新增用例确认两个已绑定活动日志仍被终结门槛拒绝，拓扑、模式、CDL3、CDC3 和两条 CDB 记录六份证据字节不变，无 worker。证据：`build/display-recovery-dependency-matrix-final-build-20261130.log`、`build/display-recovery-dependency-matrix-final-tests-20261130.log`。这验证 fail-closed 矩阵，不声称已实现活动事务协调；其他关联 9 项 CTest 未在本轮重跑，真实驱动/显示/SCM/注册表/ProgramData 未操作，完整 host_parity/Flutter/Go/W5 未运行，未提交/推送。

### 排他占用交接与中断恢复设计约束

现有 `DisplayChangeLease` 用“命名对象存在”表示占用：拓扑恢复占用同时排斥模式组；模式及拓扑启动都先检查用户 pending，再经短时全局 gate 竞争。补偿普通 lease 故意拒绝所有桌面 pending。因此未来协调器必须是新的、私有窄能力，不能简单删掉 `desktop_idle` 或复用普通 `topology_for_driver_compensation`。

建议的接管顺序：

1. 独占打开明确 operation 的 CDL3/CDC3，校验原管理员决定、CDB 列表与所有源日志身份；此时不执行动作。
2. 经全局 display-change gate 检查安装 Job/命令状态和 mode-group 空闲，再建立独占 topology 占用标记。占用应由 RAII capability 持有，后续 mode/topology/恢复入口都必须看到它；若已经有 owner，则不等待其日志写完、不抢锁，保留证据并退出。
3. 占用建立后，按明确路径打开每个依赖日志为独占句柄并验证对应 CDB/CRR。新事务即使此前已做 pending 初检，进入 gate 后也会看到占用标记；旧活跃 owner 则通过占用或文件共享冲突被拒绝。任一日志未能独占、身份变化或快照语义未满足，关闭本次新能力而不改任何日志。
4. 在持有全部原日志、依赖日志、包锁及显示占用期间重复当前设备/桌面/启动上下文观察；只有经过单独定义并持久化的管理员最终状态决定，才允许构造有向恢复步骤。
5. helper 接手时一次性继承精确文件句柄和占用句柄；父端冻结，child 校验文件 ID、operation/decision、依赖列表、Job 与 owner 边界后才可推进。任何发出请求的阶段先落盘 Intent，返回结果要区分可信完成/拒绝/未知；未知结果只许独立观察，不得重放。

进程中断边界必须覆盖：占用取得前、占用取得后但首个 coordinator intent 前、依赖绑定列表落盘后、每个子事务动作前后、确认后、最终共同终结前后。占用消失后，新的管理员 invocation 只能从 durable coordinator journal 读取原 operation、绑定及精确 phase；Intent 而无可信 receipt 进入未知态，不能根据进程退出或 OS 外观猜测未执行。已完成动作的确认若受外部变化影响，先失效并重新观察；不允许旧 lease 的迟到 child 与新 owner 同时写日志。无 coordinator 决定、孤立标记、部分绑定或任意证据歧义时保持永久阻塞，提供只读诊断和显式人工裁决路径，不自动清理。

实现前还需新增独立、不可覆盖的 coordinator decision/progress journal（暂称 CCO1）：固定依赖 ID/文件身份/CRR 前缀、语义核验结果、管理员目标状态和依赖 DAG；每个动作按 intent→worker receipt→独立效果确认追加，最终与 CDL3/CDC3 用同一个 operation 共同终结。CDB1 继续只做 immutable reference，不被改造成隐含审批或可变进度表。下一工程切片应先增加私有联合 lease 的竞争/交接单测和“获取占用后 parent death”隔离进程测试，再实现 CCO1 与 helper 续接；在此之前依赖矩阵所有活动项继续 fail-closed。

2026-11-30 联合预约前置实现：新增内部 `DisplayDriverRecoveryReservation`。它要求明确卸载 operation、原 CDC3 决定和每个待协调活动桌面事务的 CRI1 ID；未选择的固定 topology/mode 日志必须确实不存在。按固定顺序独占持有 CDL3、CDC3、被选中的桌面日志和 CDB1 文件，再经 display-change gate 检查 command/finalization/installer 与 mode-group 状态并建立 topology 排他标记；持有标记后重新验证源决定和所有 CRR1/CDB1 前缀。它只提供不可变快照/引用和 RAII reservation，不提供审批、恢复写入、helper handoff 或终结接口，也不判断 snapshot 的语义因果/恢复顺序，因此不能启动活动事务协调或替代 CCO1。

Release `display_compensation_run` **1/1 PASS，10.19 秒**：覆盖 topology+mode 双依赖 reservation、单一依赖时另一固定日志确实缺席、错误 topology/mode ID、未选但仍 pending 的依赖拒绝、mode/topology owner、命令/终结 pending、活动 installer Job 拒绝，以及隔离 owner 在 reservation 后、CCO1/动作前死亡；父进程验证 CDL3、CDC3、桌面日志与 CDB1 字节不变且所有文件/volatile 占用释放。该测试不启动设备 worker、不触碰真实设备；没有验证 CCO1、helper 继承此联合 reservation、设备观察重验或完整恢复动作。Release `display_installer` 全量进程回归 **1/1 PASS，82.62 秒**；其他 host/Flutter/Go/W5 与真实环境验收未做，未提交/推送。

### 2026-12-01 联合 reservation 竞争与 owner 退出闭环

在 `display_compensation_binding_tests.h` 增加并发负例：有效联合 reservation 持有期间，另一调用方获取 topology recovery lease 失败；第二个 coordinator 对相同活动依赖集执行 `prepare` 也失败。随后通过隔离子进程结束原 owner，验证 volatile reservation 随 owner 释放；原 CDL3/CDC3、桌面事务与 CDB1 仍保持 pending，普通恢复仍受 durable marker 阻止，新 owner 则可重新取得同一完整 reservation。

Release `display_compensation_run` 首轮 **1/1 PASS（8.70 秒）**，随后重复三轮 **3/3 PASS（24.83 秒）**。测试只覆盖当前 reservation 的排他与崩溃后重新预约，不代表 coordinator 语义决策已持久化，也不验证 helper 继承/交接、CCO1、设备效果观察或真实恢复动作。未操作真实显示、驱动、SCM、注册表或 ProgramData。

下一步仍按语义先行：为联合 CPM1 只读观察定义已选择 CVD6 时的交叉映射结果（包括未选择、旧格式/缺失、输出未出现、身份冲突与映射无效等明确状态）；随后确定 saved registry mode 的目标以及每个活动事务的 disposition。上述输入和冲突政策稳定后再实现 CCO1 的持久决定/进度及 helper 接续。精确输出重建能力和可回滚专用 Windows 实验条件未具备前，保持 pending，不做真实驱动恢复。

### 2026-12-02 CPM1/CVD6 联合只读观察

`DisplayDriverRecoveryReservation::observe_selected_persistent_mode` 在同时选择 topology 和 CPM1 时，现在读取由各自 CDB1 精确绑定的最新 CVD6 Recovery 与 CPM1 持久模式记录。先完成 CPM1→CUT2 唯一映射，再要求 CVD6 original/expected/pending（若有）的每个输出都唯一映射到 CUT2；成功时原子返回两份依赖绑定、完整拓扑身份映射和 CPM1 runtime 对 CUT2/CVD6 候选状态的兼容矩阵。CVD6 输出未包含该 CPM1 输出时保留明确的无交集分类；旧 CVD5 仅标记为 Legacy，不推断交叉关系；未知格式、CVD6 身份冲突、无效/不完整映射均拒绝整份观察，不暴露局部结果。

观察前后分别复核 CPM1/CVD6 的完整 journal record chain 与 CDB1 binding。该路径继续只读：不查询最终意图、不将 expected/pending 解释为用户目标、不选择 transaction disposition、不写 runtime/saved mode 或日志，也不授权恢复。Release `chast-display-installer-test`、`chast-display-topology-recovery-test` 构建通过；`host_display_topology_recovery`、`display_compensation_run`、`display_topology_recovery` **3/3 PASS（101.58 秒）**。验证使用合成拓扑、隔离日志与 fake mode backend，未操作真实显示、驱动、注册表或 SCM。

后续仍需先明确 saved registry mode 的最终处置、完整目标状态与每个活动事务的 disposition；之后才可固定 CCO1 持久授权/进度格式、动作 DAG 和 helper 接班协议。稳定虚拟输出身份/精确重建、跨启动人工裁决、LUID 变化时的身份验证及专用 Windows 实机验收仍未完成。在这些前提满足前，不开放活动联合恢复。

### 2026-12-02 CCO1 目标与 disposition 实施规则

按“继续执行建议”的授权，恢复协调器采用**完整目标显式选择**作为实现规则，不采用日志顺序或固定优先级猜测最终状态。每个 CCO1 决定必须同时绑定：一份完整 CCD 布局目标、每个唯一显示输出的 runtime mode 目标、每个 CPM1 输出的 saved per-user registry mode 目标，以及 reservation 中每一份活动 CVD6/CPM1 源 journal 的 disposition。目标可以来自受验证的原始快照，也可以来自管理员在观察结果后明确选择的当前状态；目标编码与规范化哈希必须覆盖所有字段。目标选择界面/命令应展示完整差异，默认不替管理员选目标。

`CVD6 expected/pending` 与 `CPM1 wanted` 仅用于说明事务阶段及验证效果，不能隐式成为目标；saved registry plane 必须独立列项，不能从 CCD 布局推导。每笔活动事务均须显式纳入决定，并归类为恢复到已选目标或保留该平面已观察到的精确值；后者也必须写入目标哈希。观察值与已记录的 original/wanted 都不相符、目标与其它已选平面不兼容、输出映射不唯一、源日志未被 disposition，或恢复所需输出不能精确重建时，整份计划为 Conflict/InsufficientEvidence：不生成可执行 DAG、不启动动作、保留所有 pending。部分成功只能按同一决定续接，不能改目标或重放未知动作。

这规定的是 CCO1 的显式授权边界，不选定某个机器的具体显示状态，也不宣称计划/CLI 已实现。它将 saved plane 与多事务 disposition 从“待定产品默认值”转为每次管理员批准时必须填写并审阅的字段；之后可以实现通用的持久计划格式，而不预设哪份历史日志天然优先。H01 现已改为项目自管 Ed25519 发布清单，不再要求公共 CA 或 Authenticode 发布证书；方案见 [不依赖公共 CA 的发布与设备信任方案](release-signing-without-ca-2026-12-03.md)。

### 2026-12-02 CCO1 未批准计划编解码器

新增 `display_recovery_coordinator` 计划模型与 CCO1 v1 规范编码/解码，并纳入 `chast.host`。载荷要求完整且 boot-bound 的 CCD 目标；每个 CDB1-bound CPM1 source 必须分别列出 runtime 与 saved registry mode；每份 topology/mode source 必须有 disposition；每个动作均绑定同一目标哈希，并校验动作 ID、DAG 边、mode 恢复/验证配对及 whole-layout preserve/restore 约束。当前版本没有证明跨输出副作用独立的证据格式，因此 DAG 必须串行排序。拓扑 source 选择 `PreserveObservedValue` 时只接受来源绑定的布局验证，不要求或允许因此写入 layout。编解码输入/输出均有总长、字符串、source、mode target、action 和边数限制；source 中声明的 recovery kind 必须与解码 CRR1 一致。

此切片仅是**未批准计划的结构编解码器**。`claimed_administrator_sid` 与 `claimed_approved_at_utc` 只是调用方声明；目标 SHA-256 绑定布局和 mode 目标，载荷尾部 SHA-256 只防意外损坏。任何人都能改写计划并重新计算这些哈希/校验和，所以成功 seal、validate、encode 或 decode 均不代表管理员身份、批准、持久决定或设备执行授权。今后只有独立的受保护管理员决定存储在验证真实 actor/ACL 后，绑定**完整规范化 CCO1 字节**且确认显式批准，才可授权后续动作；当前没有该存储、CLI/UI 或批准 API，也没有动作执行接口。

Release `chast-display-installer-test` 构建通过；新增 `display_recovery_coordinator_plan` 与现有联合预约/补偿 `display_compensation_run` **2/2 PASS（12.95 秒）**。隔离回归覆盖双 mode plane、保存 plane 缺失、source disposition、动作依赖、目标变更、可被伪造的 SID/时间声明、错误校验和与截断载荷。测试只证明结构和完整性处理，不证明授权。未触碰真实显示、驱动、注册表、SCM 或 ProgramData。后续仍须实现 exact-byte-bound 受保护决定/进度日志及崩溃安全事务、helper 精确能力交接与父进程死亡后的安全续接、receipt/独立效果确认；未知执行不能重放。虚拟输出精确重建、LUID 变化映射、跨启动人工裁决和实机验收仍为前置门槛。2026-12-03 前提修正：H01 不再等待真实发布证书，改为项目自管 Ed25519 发布清单；当前构建尚未配置发布公钥/key id，因此正向验收仍 fail-closed。

### 2026-11-30 CCO1 最终状态与依赖语义草案

进入 CCO1 写入格式前，需把“目标状态”表达为用户/管理员明确选择，而不是由日志时间、默认顺序或“最接近当前状态”推断。当前最少有三种不可互换的恢复依据：

- CDL3/CUT2：驱动卸载前捕获的完整桌面布局与虚拟输出实例，是“回到卸载开始前”候选目标；不能因为该快照关联到本次 operation 就推定它压过已有用户恢复意图。
- CVD6：事务原始 `RecoveryData.original` 是拓扑事务自己的原布局目标；`expected`/`pending` 是恢复监督用的阶段快照，不可误当最终意图。记录同时保留路径优先级、CCD source/target、monitor interface/instance 与输出变化范围。
- CPM1/DPM1：每个目标通过 GDI device 名、monitor device-interface path、adapter LUID 绑定；代码以 `EDD_GET_DEVICE_INTERFACE_NAME` 读取 monitor 字段，因此它不是 PnP instance ID，必须经 SetupAPI 解析后再与 CUT2 的 interface/instance 关联。`original[0]`/`original[1]` 分别是运行时/用户保存模式的恢复目标，`wanted[]` 仅用于核验待恢复效果。恢复依赖“当前仍是该事务 wanted 值”的门槛；不得把 wanted 误列成管理员最终选择。

语义前置分析必须把每一份记录的固定文件身份及 CRR1 前缀、CRI1 用户/登录/BootId、目标输出集合/映射、模式字段、适配器/包前置条件、日志当前阶段都规范化。CVD6 的 CCD target `(adapter LUID, target id)` 与 monitor interface、CUT2 的 PnP instance，以及 CPM1 的 monitor interface + adapter LUID 之间必须有唯一且可复核的映射；只有字符串相似、同用户或同 BootId 均不够。映射缺失/多义、虚拟输出已被移除而后端无法精确重建、原 PnP owner/package 身份变化、相关活动布局覆盖到未纳入绑定的物理输出时，计划为 Conflict/InsufficientEvidence，保持全部 pending，不生成可执行 DAG。

最终授权应选择一个完整规范化目标，而不是只批准“继续回滚”：候选包括精确 CDL3/CUT2 卸载前状态，或逐项明确决定如何处置每一份既有 CVD6/CPM1 事务；产品是否提供“逐输出自定义目标”尚未决定。CDB1 不可修改成处置批准。CCO1 决定需绑定目标状态规范化哈希、精确 CDL3/CDC3 operation/decision、每个源 journal 文件 ID + CRR1 前缀、资源映射证据、逐项 disposition、完整有向 DAG、管理员 SID/新 decision ID/时间及格式版本；任何一项改变都必须形成新的人类审批或拒绝恢复，不能重用旧批准。

DAG 只能从经验证资源映射和所选最终状态推出：虚拟输出/驱动包/适配器存在是针对这些输出的 CPM1/CVD6 布局动作前置；同一输出的 CPM1 恢复模式与最终 CCD layout 若目标不兼容，判为冲突，不能硬设固定顺序。跨不同输出的独立节点仅在能证明无共享布局/适配器副作用时才可并行；默认按单 worker 串行。每个 action 先追加带目标 hash 与前驱完成证明的 Intent，再继承 reservation 中精确 CDL3/CDC3、桌面/CDB、包和 lease 句柄；child 返回后须记录受监督进程树 receipt，独立重采样核验效果，最后追加 Confirmed。缺 receipt/未知执行不重放，只允许只读效果观察。CCO1 自身创建前后中断、部分绑定、错误 DAG、目标哈希替换、owner death 和双 supervisor death 都要有隔离进程回归。

该草案只定义 fail-closed 的输入和决策边界，没有宣布默认目标或实现 CCO1 磁盘格式/helper 接班。下节已补入 CPM1 runtime mode 与明确 CCD 布局候选的只读兼容性分类；进入 CCO1 前仍须确认最终状态选择方式，并明确 saved registry mode 的独立处置、部分删除输出的精确恢复能力及每个源事务的 disposition。只有这几项均可规范化后，才固化 CCO1 schema 与动作 DAG。此边界未解决前，当前联合 reservation 仍不得触发恢复动作。

### 2026-11-30 CPM1/CVD6 只读语义解析与身份映射

新增纯函数将 DPM1/CPM1 payload 规范化为 monitor device-interface path、adapter LUID、runtime/saved original 与 wanted mode，以及 intent/skipped/restored/outcome/retained 状态；非法长度、magic、模式和越界 outcome 会拒绝，失败清空输出。该函数不打开文件、不验证 CRI1/CRR1/CDB1、不查询桌面，也不提供显示写能力。随后新增纯 CVD6 解码器，仅接受当前完整 CVD6 payload，并分别保留 `original`、选中版本的 `expected` 与可选 `pending`，不把监督快照混作用户最终目标；未识别/旧 CVD5、无效目标和同一拓扑内重复 monitor interface 都拒绝。

新增只读映射器按 monitor device-interface path（大小写不敏感）+ adapter LUID，将 CPM1 输出映射到 CUT2 的唯一 interface/instance/CCD target，再检查 CVD6 original/expected/pending 是否含同一 `(interface, target adapter LUID, target id)`。它只报告唯一映射、基线缺失、歧义、身份冲突或该输出未出现在 CVD6 事务的布局集合中；后者不宣称 adapter/package 或整个拓扑彼此独立，也不生成 DAG/选择目标。依据 Windows `EnumDisplayDevices` 文档，启用 `EDD_GET_DEVICE_INTERFACE_NAME` 后 `DISPLAY_DEVICEW.DeviceID` 是设备接口名称；不能将原日志字段误称为 PnP instance。最终目标优先级仍待用户确认。

Release `chast-persistent-display-mode-test`、`chast-display-installer-test`、`chast-display-topology-recovery-test` 构建通过；CTest `persistent_display_mode` **1/1 PASS，8.79 秒**，`display_compensation_run` **1/1 PASS，10.38 秒**，`display_topology_recovery` **1/1 PASS，75.44 秒**。新增隔离用例覆盖 DPM1/CVD6 格式与字段拒绝、输入字节不变、CUT2 唯一/缺失/重复/错 adapter 映射，以及 CVD6 target 重映射冲突和事务输出集合不重叠。以上只验证语义解码/身份映射；没有比较最终 mode/layout 兼容性、审批选择、CCO1 DAG、helper 交接或设备效果。未操作真实驱动、显示、SCM、注册表、ProgramData；未运行完整 host_parity、Flutter/Go 或 W5；未提交/推送。

### 2026-11-30 CPM1 runtime mode 与 CCD 布局目标兼容性

新增只读比较器要求 CPM1 输出已唯一映射到 CUT2，并再次核对候选 CCD output 的 monitor interface、target adapter LUID 与 target ID。只比较 CPM1 真正写入的 runtime `original[0]` 模式字段：source width/height、pixel format 对应的 bpp，以及可证明为整数值的 path refresh；若 target signal timing 已选择，还要求其 vSync 与 path refresh 精确一致。合法 CVD6 source-only 请求（`modeInfoIdx == INVALID`）可凭明确整数 path refresh 比较；未给出 refresh 则保留为 InsufficientEvidence。位置、方向不被误当作 CPM1 目标，因为 persistent-mode 写入只请求尺寸/刷新率/色深。确定的尺寸/色深/刷新率不一致返回 Conflict；未知 pixel format、分数刷新率或 path 与 signal rate 不一致返回 InsufficientEvidence，不做四舍五入。模式字段证据不完整、路径无效则不发布结论；adapter/target/interface 与 CUT2 不一致则返回 IdentityConflict。

这只比较运行时模式与一个明确给定的布局快照，不决定应选择 CUT2 还是早先 CVD6/CPM1 意图。保存到 registry 的 `original[1]` 不是 CCD 活动布局字段，尚无相应最终状态处置策略，因此不能把 runtime 兼容性结果提升为整个 CPM1 事务已解决。Release `chast-display-topology-recovery-test` 构建通过，CTest `display_topology_recovery` **1/1 PASS，75.14 秒**；新增用例覆盖 CUT2/CVD6 精确匹配、合法 source-only 请求、CVD6 与 CPM1 目标冲突、宽度/色深确定冲突、分数刷新率不取整、目标 adapter 身份变化。仅隔离布局和内存日志；没有设备写入、最终状态选择、CCO1/DAG/helper 或真实硬件验证。未提交/推送。

### 2026-11-30 完整 CVD6 输出集合映射到 CUT2

新增只读集合映射器，对 CVD6 的 original、selected expected 和可选 pending 快照逐输出要求 CUT2 有唯一的大小写不敏感 monitor interface + target adapter LUID + target ID 对应；要求 CUT2 含 BootId 的新格式证据。分别保留 CVD6 与 CUT2 的 source adapter/source ID 路由供后续分析，但 source 路由变化本身不作为显示器身份冲突。允许 CCD target timing 未选择的 source-only path 参与身份映射。任一快照输出缺失、部分身份不一致、重复/歧义或证据无效时，返回快照与输出索引，清空所有已成功前缀，不泄漏部分映射，也不选定任何恢复目标或顺序。

隔离回归覆盖 original/expected/pending 全集映射、CUT2 输出缺失、接口与 target 错配、重复 CUT2 身份、source-only 目标和 source route 差异、pending 阶段错误及全有或全无结果。Release `chast-display-topology-recovery-test` 构建通过；CTest `display_topology_recovery` **1/1 PASS，74.78 秒**。该映射只建立身份关系，不构造 CCO1/DAG，不授权 helper/worker，也不涉及设备、显示、SCM、注册表或真实 ProgramData 操作。未提交/推送。

### 2026-11-30 CPM1 双模式面独立观察分类

新增纯语义分类函数，针对 CPM1 的单个 mode plane，把独立提供的观察值严格分类为匹配 original、匹配 wanted、同时匹配两者、两者均不匹配或证据无效。调用方必须显式选择 plane：0 是 runtime，1 是 saved per-user registry mode；不会从 CCD 布局推断 plane 1。比较要求受支持字段集合与字段掩码完整一致，缺少可选布局字段也不会被当作精确相等。结果只说明数值关系；`MatchesWanted` 不证明原写入已成功，`MatchesOriginal` 不表示整体事务已完成，也不授予写入或恢复权限。

隔离回归覆盖 runtime/saved 两个 plane 的不同 original、saved wanted、original 与 wanted 重合、外部第三值、缺少必需字段及无效输入。Release `chast-display-topology-recovery-test` 构建通过，CTest `display_topology_recovery` **1/1 PASS，75.08 秒**。真实 saved registry 观察接口、用户目标选择、CCO1 与任何设备动作仍未实现；未操作真实驱动、显示、SCM、注册表或 ProgramData，未提交/推送。

### 2026-11-30 CUT2/CVD6 × CPM1 runtime 只读候选矩阵

新增只读矩阵构造器，将 CPM1 runtime `original[0]` 的尺寸/色深/刷新约束分别对照 CUT2 卸载前基线，以及 CVD6 original、selected expected、可选 pending。它先要求 CPM1 输出存在唯一 CUT2 身份映射、且 CVD6 所有输出均完成 CUT2 唯一映射；若身份映射失败，不返回任何候选行。某个 CVD6 快照中该 CPM1 输出缺席会以 `output_present=false` 单独表达，不混同 mode conflict、identity conflict 或 whole-map failure。已有只读比较器可接受“输出未出现在该 CVD6 事务”但仍唯一绑定 CUT2 的状态，以便只比较明确给出的 CUT2 候选。

隔离回归覆盖完整候选矩阵、仅 expected 与 runtime mode 冲突但保留 CUT2 兼容、输出在单个 CVD6 候选缺席、输出不出现在任何 CVD6 候选但仍比较 CUT2，以及身份映射失败时不发布任何候选行。`mapping_complete` 只表示身份集合可枚举，不意味着候选无冲突、全布局兼容或已选作恢复目标；矩阵不触碰 saved registry plane、不选优先级、不构造 DAG/CCO1、不授权动作。Release `chast-display-topology-recovery-test` 构建通过，CTest `display_topology_recovery` **1/1 PASS，75.37 秒**。真实设备、注册表、SCM 和 ProgramData 均未操作，未提交/推送。

### 2026-11-30 CPM1 runtime 证据严格性复核

runtime 与 CCD 比较现在校验完整 CPM1 语义模式：必需 width/height/refresh/bpp 缺失、值越界、未知字段或未声明的布局值不再进入 Compatible 计算。新增回归确认缺少必需字段、未知字段、越界尺寸、未声明布局值均返回 InvalidEvidence；当尺寸/色深/刷新完全一致时，单独改变目标旋转和源桌面位置不构成 CPM1 冲突，因为 CPM1 请求/恢复不写这些布局字段。该结论仅限 CPM1 runtime 模式字段，不表示整个 CVD6 布局相同。Release `chast-display-topology-recovery-test` 构建通过，CTest `display_topology_recovery` **1/1 PASS，74.99 秒**。验证只用隔离内存拓扑与语义记录，未查询或写入真实桌面/注册表/驱动；未提交/推送。

2026-11-30 崩溃窗口回归补充：在 `display_installer` 增加隔离父进程场景，确认补偿 session 已保留包锁、创建拓扑占用后，故意停在 helper/worker 交接之前；测试进程终止该 owner，验证包锁和命名拓扑占用随进程句柄释放，CDL3/CDC3 内容逐字节不变。终止后普通 topology/mode 获取仍因 durable CDL3 pending 被拒绝，避免误把 volatile lease 释放理解成事务可恢复或已完成。Release 测试目标构建通过，CTest `display_installer` **1/1 PASS，82.56 秒**。该场景验证的是现有单补偿 session 的“lease acquired → handoff 前”失败窗口，不是未来多事务协调器的新联合 lease、CCO1 恢复决策或 helper 续接实现；这些仍待开发。未操作真实驱动、显示、SCM、注册表或真实 ProgramData。

部分移除的精确重建属于完整目标的必要部分。如果现有 usbmmidd 后端无法提供相应能力，需要补充后端能力或明确产品不支持的恢复范围；只交付“仍在设备重启”不能将整个回滚任务标为完成。

### 2026-11-30 CPM1 runtime/saved plane 双样本只读观察与 reservation 绑定

新增 `observe_persistent_display_mode_planes`，基于 CPM1 已解码的 monitor device-interface path、adapter LUID 和 GDI device 名，连续采集 runtime 与 `ENUM_REGISTRY_SETTINGS` 两个 plane 各两次；每个完整样本前后都核验输出 interface/adapter 身份。任一身份变化、查询失败、非法模式、未知 `DEVMODE` 字段、两次值不一致或身份字段无效都会失败并清空所有输出，不发布 partial plane。该底层观察器本身只读且不绑定 journal/CDB。随后 `DisplayDriverRecoveryReservation::observe_selected_persistent_mode` 仅从明确选择且已有 CDB1 的 CPM1 依赖读取当前 DPM1，先后重验 CDB1/source binding，并比较观察前后的完整 journal record chain；仅在两个 plane 都得到有效分类后才原子发布 binding、semantics、实际观察值与分类。未选择 CPM1、日志损坏/换链、绑定变化、身份不匹配或任何一侧读取失败都清空结果。此包装仍不追加日志、不获取 reservation 之外的 capability、不生成审批或写入授权。

隔离回归 `persistent_display_mode`、`display_compensation_run` **2/2 PASS，18.96 秒**，`display_installer` **1/1 PASS，83.03 秒**：覆盖 owner/helper 退出后 runtime 与 saved mode 分别读回、monitor identity 替换、saved-plane 查询失败、两次读数变化、未知 `DEVMODE` 字段、只选择 topology 时拒绝 mode 观察、选中 CPM1 时验证 CDB1 与精确 transaction identity、两 plane 分类，以及读失败时全清空。观察期间 fake backend change/write 计数为零，DPM1/CDB1 字节在 reservation 释放后逐字节不变。仅使用隔离日志和内存 backend，没有查询/写入真实桌面或注册表。仍未决定 saved mode 的目标或其与最终 CCD 状态的关系，不得据此自动恢复或推进 CCO1。

## 补偿执行与崩溃窗口

CDC3 记录补偿决定、每个动作的意图、进程树结束、独立效果确认及各类请求结果。CCG3/CAW2 已接通适配器、已有原输出核验和精确布局执行，绑定同一个 operation ID；CDC1 只读兼容，CDC2 内部仅继续原适配器能力。CCF1 共同终结与元数据归档续接已有独立 CLI，完整恢复 CLI 要求 CDC3；已终结桌面记录可先归档，未完成事务的依赖协调、部分移除精确重建和图形批准仍待，不能将单阶段确认当完整回滚。

- 写入动作意图后才允许启动；调用方退出时 helper 继承包锁、生命周期能力及相关显示占用。
- 进程排空不等于恢复成功。按原实例复核运行状态，再验证输出关联、布局/模式及归属记录；阶段转换必须引用同一版本的证据。
- helper 与父端同时退出后，新恢复者先独占取得原记录并观察效果。执行未知时不自动重放，也不删除 pending；实际动作未发生的判断需要可证明的未启动证据。
- 确认适配器已恢复但输出恢复失败时保留部分恢复阶段，重试不得重新执行已确认且仍有效的动作。外部更改会使旧确认过期，须在继续前复核。
- 最终落盘及退役改名失败时保留原终结记录，重试只能完成原决定，不能重新启动一轮补偿。
- 普通 `recover` 的现有观察行为保持明确；跨会话、服务启动或重启后的自动恢复策略须单独定义，不默认替当前登录用户写回桌面布局。

## 实现顺序与完成门槛

1. **已完成前置修正：**生命周期 stop 确认增加 devnode 证据，隔离正反例通过。
2. **已实现：**CDL3 原始依据/失败诊断、CDC3 管理员决定/动作日志及分类请求结果、CUT2 启动与当前进程上下文重验；准备对象统一持有包/日志/显示占用，重复采集完整证据并检查交互桌面和恢复冲突；CCG3 资源交接及父端持续监督、CAW2 单动作执行和 helper 唯一写入接班、显式管理员 CLI 批准/逐阶段编排/归档续接均已完成隔离验证。图形批准、多事务协调、启动/跨登录真实验收和旧归属审计升级仍待。
3. **后端、效果观察、单适配器执行及重开效果复核已完成隔离验证**；可信已结束请求的结果/错误/重启证据已持久保存，Intent 未知动作仍禁止重放。CCF1 共同终结及归档失败续接已有独立故障注入与四个进程中断边界验证；不以此代替真实断电、ACL 或硬件验收。
4. **已实现并隔离验证：**已有原 PnP/CCD 路径的精确布局后端、受监督输出核验/布局执行、持久请求结果及重开效果观察。输出精确修复/映射和部分移除重建仍待。持续验证不会移动外部显示、不会启动原先停止的适配器，也不会覆盖已变化的归属。
5. 在可回滚专用 Windows 环境验收真实驱动包、管理员 CLI、服务/跨登录会话、系统重启与断电、ACL，以及所有补偿阶段的实际设备效果；再运行受影响集成及完整发布门禁。

当前产品在默认 `recover` 中继续独立观察/显式审计；新 `compensate` 仅在本机管理员明确批准且原证据满足要求时执行现有恢复能力，未知结果保留 pending。完整重建、多事务协调和真实验收仍是未完成工作，不能据已有 CLI 与隔离测试宣称所有部分卸载均可自动回滚。

### 2026-11-30 USBMMIDD/RustDesk IDD 输出重建后端复核

本地 `D:\rustdesk-ref` 的 `amyuni_idd` provider（HEAD `7423dced37845c48093b6f71bd82e4a16cc8c79d`，2026-08-22）通过固定 GUID/IOCTL `2307084` 发送 4 字节增加/减少命令；其成功等待以 monitor 数量变化为条件，plug-out 不指定原 PnP instance。它可证明数量控制路径存在，不证明精确原输出重建。上游 RustDesk 另有 RustDesk IDD provider，以 ConnectorIndex 控制 plug/unplug 并传入 ContainerId；当前可见上游控制器在每次 plug-in 时生成新的 ContainerId，应用绑定也不接受调用方持久传入该 GUID，connector 到 Windows device name 的映射保存在进程内。该路线有更细的逻辑槽位控制，但若要精确恢复，仍需设计持久身份传递、跨进程映射恢复并验证 Windows PnP/monitor 身份跨重建稳定。不能把候选接口提升为已支持的补偿 backend。

后续只允许先固定 commit/发布包并审查 ID/EDID 生成和 PnP 映射；真实拔除/重建测试只能在可回滚专用环境进行。当前无双机/专用显示驱动实验许可，本轮未操作设备。详见[输出重建后端评估](display-output-recreation-backend-assessment-2026-11-30.md)。

### 2026-11-30 CPM1 输出映射与联合观察

将 CPM1 的 monitor device-interface path + adapter LUID 独立映射到 CDL3 中不可变的 CUT2 原始桌面。新增 CUT2-only mapper，不要求调用方构造空白/虚构 CVD6；唯一结果保留 CUT2 输出索引、原 PnP instance、CCD target adapter LUID 和 target ID。`DisplayDriverRecoveryReservation::observe_selected_persistent_mode` 解码已锁定生命周期中的 CUT2，并且只在 CPM1 输出唯一映射后采集 runtime/saved mode；映射分类与模式值、plane 分类一同原子发布。缺少/损坏 CUT2、输出缺失、adapter 不同、映射歧义或后续观察失败均不发布部分观察。

现有完整 CVD6 交叉映射保留为独立纯函数：它从 CUT2 唯一身份出发，核对 CVD6 original/expected/pending 的 interface 与 target tuple；不相交时明确报告 `NotPresentInTopologyTransaction`，interface/target 重映射为 `IdentityConflict`。联合 reservation 当前将 CUT2 映射附在 CPM1 观察上，但不自动装载已选 CVD6 并合并两个事务语义；这一步仍需明确结果模型与失败政策，不能把“在某个 CVD6 状态出现”推断为最终目标。

隔离回归新增 CUT2-only 唯一/缺失/错 adapter/歧义映射，并验证 CPM1-only reservation 无需 CVD6 也会返回原输出身份；CVD6 一致、错 target、无交集交叉映射既有用例继续通过。Release `persistent_display_mode` **1/1 PASS（8.74 秒）**、`display_compensation_run` **1/1 PASS（10.08 秒）**、`display_topology_recovery` **1/1 PASS（74.96 秒）**、`display_installer` **1/1 PASS（82.60 秒）**；相关三个 Release 测试目标构建成功。运行仅使用隔离日志与合成拓扑，未查询/写入真实显示、驱动或注册表，未提交/推送。

后续：先决定联合结果是否加入可选 CVD6 交叉映射（含旧 CVD5/缺失/无交集的显式状态），再明确 CPM1 saved plane 的目标与多事务 disposition；未完成前不创建 CCO1 执行计划、不启动真实恢复。

### 2026-12-02 静态审核修正与剩余边界

针对 `d3ac469` 的静态审核，本轮补齐并验证以下可安全修正项：

- **UAC 登录身份：**完整令牌统一使用其已验证的 linked limited token 身份；新增真实 `CreateRestrictedToken` 回归，确认托盘式受限令牌与提升恢复令牌解析到同一 SID、session 和 AuthenticationId。令牌配对不符时仍拒绝。
- **日志首帧发布：**CDL/CDP/CDC/CCF 与 CTP（含 CVD6、CPM1、CDB1）都先在受保护目录创建随机暂存文件，完整首帧刷盘后才以不覆盖方式改名到 pending 名称。首帧前崩溃或 ACL 加固失败不会发布空 pending 文件；若最终名已有记录则发布失败并保留原记录。
- **补偿启动：**进程映射、继承句柄、启动属性和已挂起 worker 均在写 Intent 前准备；写入并刷盘 Intent 后才恢复 worker。恢复失败或协调者在 Intent 后退出时，执行结果仍可能不明，继续保留 pending，禁止自动重放。
- **输出探测：**适配器恢复后对缺席原输出最多进行三次只读探测，之后保留原决定，允许显式继续；该探测不提交显示设置。
- **其他审核项：**卸载错误在后续日志读取成功时仍保留；大日志帧改由堆承载；空审计字段逐字段验证；ProgramData 使用 Known Folder API；abandon 参数加入帮助文本，且确认未知驱动命令后会继续独立的模式/拓扑恢复。

定向 Windows Release 构建通过；`persistent_display_mode`、`display_installer`、`display_desktop_compensation`、`display_compensation_finalization`、`display_compensation_run`、`display_topology_recovery`、`display_topology_store` 共 **7/7 CTest 通过**（197.82 秒）。覆盖均为隔离日志、模拟拓扑或 token API；未执行真实驱动、显示设置或重启操作。

仍有两项不能靠放宽检查安全关闭：

1. **适配器重启后 LUID 改变：**布局恢复继续要求原 CCD route 与 PnP 身份精确一致。当前回归证明 LUID/source/target 路由变化会被拒绝，但没有稳定映射可证明新 route 就是同一输出。若要支持，需设计新的 CUT 格式保存输出到适配器 PnP 身份的关联、要求唯一映射，并在可回滚专用 Windows 设备上验证；此前保留 pending。
2. **跨启动人工裁决：**BootId/login 不同的活动 CVD6/CPM1 事务仍不能恢复或归档，也没有覆盖这些日志的管理员 abandon 命令；pending 继续阻止新的显示事务。应另行设计按精确事务 ID 选择、逐日志保存不可变证据与审计决定、可中断续接且不隐式写显示设置的裁决流程。生命周期卸载的 `--acknowledge-abandoned-uninstall` 不构成此授权。

补偿 Intent 刷盘后、worker 开始前若协调者被终止，磁盘记录无法证明设备调用未发生；这是有意保留的 fail-closed 边界。worker 对设备 API 的无限等待也仍可能长期持有独立监督资源；在没有可证明安全的中止/接管协议前，不将超时等同于动作未发生。

### 2026-12-02 CCOJ1 append-only 进度记录 codec

新增 `display_recovery_coordinator_journal` 纯 codec，使用 CCJ1 有界编码并嵌入完整 canonical CCO1 字节；计划摘要绑定这些精确字节。每条记录带严格递增序号、动作 ID、计划中的目标哈希、非空 opaque payload、前一条记录哈希和自身哈希。整份编码再带意外损坏校验和。动作必须遵循 CCO1 的串行顺序，每一项依序追加 `ActionIntent → WorkerReceipt → EffectConfirmed`；拒绝乱序、重复/跳过、错误动作/目标、错误前链、过大记录、损坏及截断。有效的 Intent 或 Receipt 尾部可表示中断进度，但在该动作完成前不能开始后续动作。

该切片只实现内存结构、状态机校验和字节编解码，**没有实现磁盘持久化**。哈希不提供来源认证；任何调用方都能构造 payload，因此 codec 无法证明 worker 确实运行、进程树已退出或设备效果已独立观察。它也不验证真实审批者，不把 CCO1 中声明的 SID/时间升级成批准，不授予设备操作能力，不解决未知动作续接。`display_recovery_coordinator_plan`、`display_recovery_coordinator_journal` 与既有 `display_compensation_run` Release CTest **3/3 PASS（11.98 秒）**，构建目标为 `chast-display-installer-test`。只使用隔离日志和合成布局，未写 ProgramData、未操作真实桌面/驱动/注册表/SCM。

下一步为独立的受保护存储层：固定 ProgramData machine-state 路径、真实 elevated-admin actor 核验、精确 CCO1 字节的不可覆盖决定绑定、原子首帧发布、串行 append+flush、损坏尾帧永久保留并拒绝续写，以及跨进程竞争/owner death 测试。之后才实现用户审阅与批准入口、helper 精确 lease/句柄交接和死亡接管。存储/批准/接管未完成之前，CCOJ1 记录不作为执行证据，也不开放活动多事务恢复。H01 已改为项目自管 Ed25519 发布清单，不再依赖公共 CA；当前尚未配置发布公钥/key id，故正向验收继续 fail-closed。

### 2026-12-02 CCOJ1 受保护磁盘存储与联合接管

CCOJ1 已接入固定 ProgramData coordinator pending 路径，并复用通用受保护机器状态文件工具：首帧在受保护目录的随机暂存文件中写入、刷盘并以不覆盖方式发布；追加记录只允许严格延伸现有有效字节，追加后刷盘并读回重验。文件读取、写入和 append 均校验固定路径及文件身份；超界、损坏或截断尾部拒绝加载与续写，并保留 pending 证据。计划必须完整匹配当前 reservation 持有的 operation、原 CDC3 decision 及精确 CDB1 依赖集合，store 只接受 canonical CCO1 字节。

协调器 pending 会继续阻止普通显示变更、补偿和最终归档。进程退出后，新的联合 reservation 可以通过持有精确源文件与依赖句柄，对自身 CDB1 进行只读复核并重新打开同一 store；CDB1 复核和 CDC3 重开例外都要求 reservation 实际持有对应句柄，普通 API 没有布尔旁路。若 store 损坏，reservation 虽可为诊断/读取阶段取得精确锁，但 store 解码仍失败，不能续写或执行。

Release `chast-display-installer-test` 构建通过；`display_installer`、`display_compensation_run`、`display_recovery_coordinator_plan`、`display_recovery_coordinator_journal`、`display_recovery_coordinator_store` **5/5 PASS（98.57 秒）**。隔离测试覆盖首帧创建、普通 admission 被 pending 阻断、竞争 writer 拒绝、同一 reservation 释放后重取、有效前缀恢复、截断追加保留及后续重开/追加拒绝。未操作真实显示、驱动、注册表、SCM 或真实 ProgramData。

此存储层只持久化计划和状态字节：opaque progress payload 不能证明真实 worker receipt、进程树结束或设备效果；计划中的 SID/时间也没有与实际批准者认证绑定。尚无只读审阅/显式审批入口、exact-byte-bound 管理员决定记录、helper lease/句柄接班、死亡接管协议、真实设备执行器或共同终结。下一阶段先实现真实提升管理员身份绑定精确 canonical CCO1 字节的决定记录和审阅/批准入口；之后再评估 worker 能力交接与安全接管。H01 发布真实性使用项目自管 Ed25519 清单；当前未配置发布公钥/key id 是独立验收阻塞项，不使用公共 CA、测试证书或虚构 key id。
