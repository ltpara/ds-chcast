# 未完成工作与继续推进顺序

更新日期：2026-12-08。范围限定 Windows；分支 `codex/s04-recovery-receipts-2026-12-07`，本轮起始基于 `8bec9ca`。最新 broker 与恢复裁决接线见[受保护 broker 验证记录](control-role-broker-2026-12-08.md)，只读扫描阶段见[worker 恢复扫描记录](control-role-recovery-scan-2026-12-08.md)。

代码修复继续推进。**S04 与 H02 整体尚未完成，默认生产持久恢复入口仍按启动角色和可信 producer 条件限制。**服务 worker 已完成机器 producer 的固定根 provisioning、factory 接线、只读恢复扫描，以及基于当前授权和完整 producer 退出证据发布原子 recovery claim 的 broker 接线。本轮完成 ClipboardStaging/file tree participant coordinator，并补足已确认完整摘要/发布场景下 receiver 与 lifetime barrier 的独立恢复 terminal proof、borrow-before-barrier 次序及同 claim proof 重建。原事务终态、完整多列表生产接线、跨 SID 真实服务故障恢复、持久回执和 UI 仍未完成。本清单依据当前工作区、阶段测试日志及[总体功能台账](remaining-features-and-plan-2026-12-05.md)，不代表重新做过全仓或 RustDesk 对照审计。

## 2026-12-08 暂停交接

本次 HostServer 暂存树接线、回归测试与进度记录基于 `6482595`，交付分支为 `codex/s04-recovery-receipts-2026-12-07`。

当前正在处理可信准入下的剪贴板文件列表。HostServer 配置文件列表路径写入回调时，每个列表使用独立的持久目录树和寿命屏障。补上撤权分支和定长屏障证据后，Windows Release 重建通过，主机定向回归 **2/2** 通过，覆盖单列表的 QUIC 上传、路径发布和会话结束后清理。[实现与验证记录](control-role-file-tree-recovery-2026-12-08.md#hostserver-暂存树接线与验证)

晚间从同一会话内列表替换、撤权和后台发布时的逐列表收尾继续。当前原 owner 的清理重试以会话进入退役为条件，需要验证会话仍在线时旧列表的目录和句柄能否独立清理。随后推进原事务最终 disposition、所有参加者退役和签名回执确认后的归档。

## 最新已完成范围

原文件来源读取、完整父目录身份核查、记录过的恢复发布名称核对、新实际文件 owner 的暂存文件处置与独立句柄清理已有实现。已发布 Temporary 和普通 Source 保留，替换、多链接或身份不明对象拒绝删除；日志确认丢失由原实际 owner 协调，Delete 确认后再次核对权限。全部原来源会话的资源、上下文、End 和未知效果保持不变。

本阶段 Release 主机与相关测试构建成功。四项定向测试 **4/4（86.66 秒）**通过；强化全部来源不变断言后的十一项联动 **11/11（334.25 秒）**通过，无失败或跳过。两批结果独立记录，不能合并为当前全量验收。安全测试 allowlist 当前为 132 项，本阶段未运行全量 allowlist 或 Go/Flutter 全量。

阶段细节见[原生文件裁决记录](control-role-native-file-adjudication-2026-12-07.md)。证据保存在仓库本地 `test-temp/review-61760d8-20261207/native-file-adjudication/`，包括独立构建日志、测试日志、输入快照和最终工作区清单。`test-temp` 为本地证据目录，随 Git 提交文档不代表这些文件也已上传。

**文件处置成功或新 owner 的 AFE1 Verified，只证明该新 owner 的独立收尾，不能替代原事务的最终裁决、退役或归档。**

2026-12-08 更新：CFO6 来源读取、文件/目录 native participant、ClipboardStaging participant discovery 和 successor claim 的阶段组件已经实现。coordinator 能从同一 sealed lineage 发现 payload、sidecar、目录、receiver、borrow 和 barrier；已确认的 predecessor terminal proof 可以在 successor worker 中重建，未确认 native effect 则继续 blocked/unknown。续接修复后，完整摘要和实际发布已确认、但原 worker 在 receiver/barrier terminal 前退出的场景可由 successor 依据精确 producer exit 与 child proof 终态化；新增同一 source lineage 两个 transfer ID/generation（一代已 terminal、一代已发布未 terminal）、已确认半文件取消/未确认取消拒绝终态化，以及双 successor worker完整 file tree 后复用 borrow `CBE3` proof 的回归。恢复别名和 successor claim 会阻止旧取消被误判为最终状态。旧记录中 `control_cleanup_adjudication` **1/1（44.85 秒）**是单独批次；另一次联测批次实际包含 `control_cleanup_receive_history`、`control_cleanup_adjudication`、`control_cleanup_file_adjudication` **3/3（120.71 秒）**，其中 adjudication 是重复运行，两个批次不合并计数。后续修复 receive/barrier successor 核验；复审再关闭旧 `CTRE4`/`CTE4` 的差异宽松兼容，仅保留精确字节复用，并升级 `CTRE5`/`CTE5` 保存和核验稳定 `CPE1` 原生退出观察字段。新格式下 source/preparation/child proof 与 OS 退出结果必须一致，旧 proof 的退出 session 必须匹配当前 lineage 的有序前缀；伪造 terminal 与无效状态组合保持 pending。Release recovery-test 构建及 `--adjudication-tests` 全部通过；上一轮 CTest `control_cleanup_file_adjudication` **1/1（69.72 秒）**通过，旧批次保持独立，不视为本格式迭代的全量验收。详细范围与限制见[ClipboardStaging/file tree participant recovery](control-role-file-tree-recovery-2026-12-08.md)。

## 当前修复主线：S04

以下是继续实施的顺序与完成条件，均尚未形成完整产品闭环。

| 顺序 | 未完成工作 | 下一交付与完成条件 |
| --- | --- | --- |
| 1 | CFO6 原 reader/source/hash/access 的生产闭环 | 来源重建和逐项关联组件已完成；仍需把真实发送/读取生命周期、确认丢失后的最终处置和原事务退役接入完整生产流程。不采用日志里的旧数值 HANDLE |
| 2 | 原目录树、父子次序、借用与寿命屏障 | coordinator 已覆盖 native 文件/目录、子到父顺序及 borrow-before-barrier；已确认摘要/发布后的 receiver、缺少原 barrier terminal 的 successor exit proof，以及 borrow `CBE3` proof 的跨 successor 字节复用已完成受控阶段验证。仍需完整多列表生产路径、逐列表退役和最终归档。身份不明、外部占用或残留对象必须保留明确状态 |
| 3 | 其余资源的持久恢复与最终裁决 | 继续覆盖输入/BlockInput、壁纸、电源、媒体、录制、helper、显示及连接等资源的原身份、实际效果与独立恢复义务。已有进程内清理结果和 producer 退出证据不能统一解释为系统状态已恢复 |
| 4 | 完整 ClipboardStaging 与 HostServer 持久树 | 恢复 participant、双 transfer generation 和已确认取消已有阶段验证。可信 HostServer 文件列表接收已接入持久树并通过单列表回归。待验证多列表替换、撤权和后台调用期间的独立退役，补齐默认原生虚拟文件及实际发送路径。未确认效果保持 pending |
| 5 | 机器 producer、受限 broker 与边界覆盖 | 已完成 service worker 固定机器根、目录 provisioning、实际 identity factory、只读恢复扫描、完整 lineage/producer 退出重建、当前授权核验和原子 recovery claim；另有跨 worker successor fixture。仍需真实 SYSTEM/SCM、跨 SID 接管、broker 撤销/持久操作查询、长期运行、容量预留、日志增长及恢复再次崩溃验证 |
| 6 | 未知原效果及异常恢复的整事务处置 | 现有代码已能保留无检查点、历史 CRQ2、申领 ACK 丢失和相关发布名称，但还需解决其全部资源义务及最终裁决。发布不确定时不能重复 Rename；旧备份或全部可信状态回退时需要明确协调路径 |
| 7 | 原事务及全部恢复参加者的终态与退役 | 在逐资源实际证据成立后形成原 root 和全部恢复参加者的终态。原未知 API 结果保持可审计，不补造成功或 NotSubmitted；新协调资源完成不能替代旧事务完成 |
| 8 | 设备签名回执与服务端持久确认 | 回执绑定 subject、revision、serial、主机及来源状态，覆盖重复、迟到、离线和仍有待清理项；服务端完成验签、持久化及幂等确认。签名回执和服务端确认均成立后，才可归档或压缩来源事务 |
| 9 | 绑定激活、求值来源与管理台/客户端 UI | 接入账号组绑定、可信能力与已验证回执，区分策略已投递、已应用、待清理和已完成。完成偏好/UI、兼容失败处理及完整实际链路后，才评估开放默认生产入口 |

## 随后推进：H02 与历史异常

| 项目 | 尚未完成 | 完成条件 |
| --- | --- | --- |
| H02 虚拟显示精确恢复 | 已删除 PnP 输出的精确重建、新 adapter LUID 唯一映射、所有源事务最终处置与归档 | 用持久来源证明恢复了原输出及布局，并处理全部来源事务；USBMMIDD 数量恢复不能证明原实例恢复。真实驱动重启与系统重启仍需后续验收 |
| C03 历史查看端退出 | 2026-11-22 标签关闭后异常退出的根因尚未定位 | 保留现有退出 JSON/进程外转储和失败证据，取得同类异常证据后定位修复。现有故障夹具或附加联测通过不能证明历史问题已修复；按既有顺序最后处理 |
| 前阶段恢复清理断言差异 | 一次清理后句柄计数/owner 释放组合断言失败尚未复现或定位 | 保留原失败日志和三次诊断复验记录，继续定位时序与实际引用寿命；本阶段十一项通过不将该历史差异标为已修复 |

## 其他产品缺口

这些事项沿用总体台账，尚未在本次修复中完成。

| 项目 | 剩余工作及依赖 |
| --- | --- |
| A01 密码同步设计 | 确认“全部可信设备及恢复包丢失后服务器不能恢复”的产品取舍，完成实现库选择与安全评审 |
| A02 独立命名共享地址簿 | 多本独立命名簿、稳定 book_id、成员与所有权转移、旧簿迁移、API 及查看端入口 |
| A03 个人/共享密码同步 | 设备密钥、加密信封、配对/恢复包、共享包装、轮换撤权、跨设备同步及冲突 UI；依赖 A01/A02 |
| H01 便携提权 helper | 受支持输入能力、物理输入冲突与紧急释放、hang 处置，以及真实 UAC/SCM/SYSTEM/ACL/安全桌面验收。当前缺真实发布证书 SHA-256 thumbprint 和签名构建，正式签名正向验收受外部条件阻塞；不以测试签名代替 |
| H03 录制归档 | 确定成功上传后主机源 MP4 的保留/清理策略，补长时录制、配额联动、多实例和部署验收；已有服务端留存功能不重复列为未实现 |
| S05 安全告警 | 事件目录、跨事件聚合/风暴控制、SMTP 与数据库回写失败后的重复投递语义、生产留存值 |
| O01 多实例协调 | 共享普通/登录限流、录制租约与存储 fencing、两实例故障接管及活动连接路由/指令投递验证 |
| O02 部署与灾备 | 生产拓扑、容量/RPO/RTO、数据库与 MP4 一致备份恢复、切换、滚动升级和监控演练；依赖 O01 |
| O03 受限网络 API 回退 | 普通 API 的回退覆盖、等价鉴权、限流与恢复流程 |
| O04 定制客户端运营 | 品牌/配置管理、客户与构建关联、审批和下载交付流程 |
| 当前版本正式发布 | 按既有发布身份重新构建、签名、打包和验证。原开发候选不含后续累计修改；原发布私钥位置尚未取得，不能将开发候选视为正式发行 |

## 已有功能的后续验收

这部分主要是验证缺口，不能与尚未实现的产品功能合并计算“完成百分比”。

- 当前版本的双机、跨 NAT/IPv6/代理/CDN、断网重启与撤权、长时稳定性、生产容量和接管；双机验收继续按既有决定后置。
- 真实混合 DPI、旋转、全屏、多屏热插拔、窗口可见恢复，以及同硬件同条件的 RustDesk 性能对照。
- 真实电源行为、物理键盘/IME/触控板、触摸/笔、异常桌面、剪贴板/OLE 与应用互通。
- 当前版本的 WASAPI、真实音频/麦克风、语音可懂度、AEC/降噪及物理设备变化。
- S01/S02/S03 管理主干的完整当前链路，S06 邀请/邮箱验证/设备登记及丢失设备恢复的真实 SMTP/部署浏览器验收。
- 本阶段未运行的 132 项完整安全 allowlist 和 Go/Flutter 全量；后续按实际改动范围补验证，保留独立输入与失败批次。

## 交付状态与范围约定

本次暂停时的分支和验证结果见文首。真实服务、跨 SID 和物理桌面验收仍待执行。

跨平台完整客户端、官方 RustDesk 无修改协议兼容、远程打印、Switch Sides、软件 VP8/AV1、AV1 4:4:4、MaxMind 自动选路及 LDAP 组同步沿用原规划的条件或范围外状态；在线自动更新仍暂停，不列为本轮修复阻断项。

后续顺序更新为：**S04 扩展 receiver 多列表/代次/取消等生产场景 → 原事务最终 disposition、全部 participant/session 退役和归档约束 → 其他资源 participant → SYSTEM/SCM/跨 SID 真实服务验收 → 持久签名回执、服务端确认及绑定/UI → H02 精确重建和全部源事务归档 → C03 历史退出。**已完成的 participant terminal proof 只覆盖其列明的阶段场景，不能替代原事务最终处置、完整产品路径或真实服务验收。其他产品事项按上述依赖及[总体规划](remaining-features-and-plan-2026-12-05.md)安排。
