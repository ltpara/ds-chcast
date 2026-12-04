# Windows 远程控制项目功能审计（2026-12-02）

## 审计结论

当前实现与既定目标基本一致：以 Windows 主机和查看端、自有协议及企业管理能力为产品范围，先保障会话、权限和故障恢复，再推进发布验收。代码与自动化已经覆盖大量桌面、多会话、音视频、文件、协作和管理功能。本次没有发现应通过增加 RustDesk 特有功能来矫正产品方向的依据。

**项目尚未达到发布候选或“全面对齐 RustDesk”状态。** 阻断结论来自验收闭环和少数功能契约，不是普通界面功能数量：C03 历史查看端进程退出原因仍未定位；H01 于 2026-12-04 已配置正式发布公钥/key id 并通过发布包验签，但真实管理员机上的高权限启动链路仍未验收；H02 不能证明按稳定 PnP 身份精确恢复已删除的虚拟显示输出；W1 外部环境验收和 W5 发布门禁尚未完成。双机、跨网、真实系统设备以及同条件性能 A/B 也没有本轮证据。

> **2026-12-03 证书前提修正。** 项目当前和长期都不购买公共 CA 证书。原审计中“缺真实发布证书”的阻断条件据此改为项目自管 Ed25519 发布清单；这不改写 2026-12-02 已观察到的证据，也不把当时不存在的签名说成已经验收。完整策略见[不依赖公共 CA 的发布与设备信任方案](release-signing-without-ca-2026-12-03.md)。

本轮在仓库和本机验收中关闭了三项问题：

1. 全量 Release 构建中，`chast-display-mode-guard-test` 链接到了只含捕获实现的 `chast.dxgi`，而测试及显示模式生产代码需要上层 `chast.host` 中的持久驱动状态。现将显示模式变更、守护和租约协调源文件放入 `chast.host`，捕获库仍保持可独立使用；修复后该 Release 测试目标构建成功，对应 CTest 通过。完整构建和 reviewed-nondestructive CTest 收尾结果在下方验证记录更新。
2. 查看端进程验收脚本在原生 Go 命令失败时没有显式把 exit code 写入摘要，PowerShell 对原生 stderr 的默认处理也可能影响日志收集。脚本现明确关闭原生命令 stderr 的自动异常转换，保留 Go 退出码并纳入失败信息，再尽力收集事件日志和 WER 元数据。诊断扫描限定查看端文件名和验收时间窗口，不复制 dump。历史故障时间窗未找到匹配事件或 WER 产物，因此这项改进提高下次故障的可诊断性，**不构成 C03 根因定位或修复**。
3. C03 当前 Flutter 原生验收第一次运行被标签辅助功能脚本中的 trace 计数误判挡住。事件轨迹显示进程更早已写入一个旧方向事件，但断言把它算入刚启动的两个方向；本轮修正为从调用前的事件数量起算，并等待本次正向、反向事件各自出现。修改后，多标签关闭失败注入和三轮关闭/重连 loopback 验收 **PASS，60.9 秒**；无效 HWND 返回 Win32 1400、状态正确回滚，三轮均关闭目标标签后保持兄弟连接，最后精确断开目标时兄弟会话仍活动。这关闭的是验收探针误报和所测功能回归，不解释 2026-11-22 的历史查看端退出原因。

## 目标符合度

| 方向 | 审核判断 | 当前边界 |
| --- | --- | --- |
| Windows 自有协议远控 | 符合 | 有真实进程与本机回环证据；双机、跨 NAT、代理、生产网络及长期稳定性仍需单独验收。 |
| 企业账号、策略、审计和管理台 | 符合 | 现有 W1 状态记录了 Strategy、活动连接定向断开和 Admin Role 的代码闭环及单机/数据库测试。生产数据库、多实例接管、双机和完整浏览器/辅助技术覆盖仍有边界。 |
| 多连接、显示、文件、剪贴板、音视频 | 符合，功能代码不是主要缺口 | 查看端交互已有较多 Flutter、原生和本机 Release 回归；真实设备、IMEs、混合 DPI、多屏热插拔、长时音质和跨网络体验仍需实机证据。C03 退出问题单独保持未解决。 |
| 主机特权 helper（H01） | 方向符合，环境验收未完成 | 授权/撤权、生命周期、恢复与隔离测试较完整；2026-12-03 起不再使用 Authenticode publisher pin，改为项目自管 Ed25519 发布公钥/key id，并支持最多 8 把密钥的并行信任集合用于无 CA 轮换。2026-12-04 已配置正式发布公钥/key id 并完成 host、安装器清单与发布记录验签，双模式 lifecycle 回归通过；真实机器级 UAC、SCM/SYSTEM、ProgramData ACL、安全桌面和崩溃恢复仍待。输入 grant 继续关闭符合当前输入源隔离安全要求。 |
| 虚拟显示（H02/C02） | 恢复安全策略符合既定精确恢复目标，但闭环未完成 | usbmmidd 数量接口不足以证明重建原 PnP 实例。跨启动人工裁决、多事务 disposition、saved registry mode 与 CCO1 接续语义也尚未完成；保持 pending/fail-closed 是正确边界，不能以近似数量恢复冒充精确完成。 |
| W1/W5 与 RustDesk 比较 | 计划顺序符合，尚未到最终验收 | 本地自动化和 loopback 不能替代第二台 Windows、生产拓扑、容量、同条件性能 A/B 或完整发布矩阵。 |

上述判断与 [RustDesk Windows 差异审计](rustdesk-windows-gap-audit-2026-12-02.md)、[RustDesk 对照执行方案](rustdesk-execution-plan-2026-11-16.md)、[W1 状态和后续计划](w1-status-and-next-plan-2026-11-19.md)及[当前状态文档](current-status-and-next-plan-2026-11-17.md)一致。较早记录中“待做”的多标签、缩放/光标倍率、触控板、SVG 剪贴板和按键发送等项目后来已实施，不能继续按旧审计标成当前代码缺口；应保留它们的真实设备/跨机待验收边界。

## 按优先级排列的功能缺口和处置

| 优先级 | 项目/状态 | 下一步 | 受限原因或完成条件 |
| --- | --- | --- | --- |
| P1 | C03 查看端退出，未定位 | 运行失败时保全原验收日志、进程退出码、生命周期 trace、Windows 事件及 WER 文件元数据；收集到退出堆栈后再确定代码修复。 | 2026-11-22 历史窗口无匹配事件或 WER 产物；近期多轮未复现只说明暂未复现。不得据此关闭问题。 |
| P1 | H01 正向签名与高权限链路，环境阻塞 | 用项目自管 Ed25519 发布密钥为 `chast-host.exe` 生成 `chast-release.manifest` 与 `.sig`，配置 `CHAST_PORTABLE_HELPER_RELEASE_PUBKEY/KEY_ID/NAME` 或 `CHAST_PORTABLE_HELPER_RELEASE_KEYS` 后重建，再在隔离管理员 Windows 环境验收 staged launch、拒绝/接受 UAC、服务身份、ACL、安全桌面和失败恢复。 | 2026-12-04 已配置正式发布公钥/key id（`90ac8e6837028857`），host 和安装器清单验签通过；有/无公钥双模式 lifecycle 回归均通过。尚未在隔离管理员机执行真实机器级安装、SCM/SYSTEM、ProgramData ACL、UAC 和安全桌面验收，因此 H01 仍不能标为完成。键鼠 grant 需来源隔离完成后再评估。 |
| P1 | H02 精确虚拟显示恢复，设计/后端阻塞 | 获得供应商支持的跨重建稳定实例身份和命令效果回执，或选定可提供此契约的驱动后端；先解决人工裁决和不同事务的目标/disposition，再实现及验收恢复。 | 不按设备数量、枚举顺序或新 ContainerId 猜测旧输出。当前只读身份解析不等于恢复执行器；真实驱动、显示、热插拔、重启未验收。 |
| P1 | W1 企业主干外部验收，待验收 | 在目标数据库/拓扑上验收权限隔离、精确断开回执、重启、断线重试、浏览器和至少两 Windows 节点。 | 现有单机、本机 PostgreSQL 快照和自动化有明确范围，不能推为生产 HA 或双机通过。 |
| P1 | W5 发布候选，待验收 | 完成候选矩阵：全量构建、96 项当前审核非破坏性 CTest、全 Flutter/Go/管理台检查、服务端容量、双机/网络、目标 Windows 设备及 RustDesk A/B；报告所有通过、失败、跳过。 | C03、H01、H02 的阻断边界仍开；不能标记“完整对齐”或发布验收完成。 |
| P2 | CPU 软件编码与协商覆盖有限 | 按客户设备硬件覆盖与许可/性能目标评估软件 VP8 等回退；先做兼容需求和 A/B，再立项。 | 当前 CPU 软件路径为 VP9；H.264/HEVC/AV1 使用硬件编码时不等价于软件回退支持。非当前 P1 阻断。 |
| P2（条件启动） | 远程打印 | 需求确定后先拿到可签名虚拟打印驱动、部署与回滚方案，再设计两端协议及作业生命周期。 | 当前为产品暂缓，不应在驱动供应链缺失时只接 UI/协议。 |
| P2（待产品决定） | 共享地址簿密码 | 先定义端到端密钥、恢复、撤权和设备更换安全边界。 | 当前本地地址簿有导入/导出；限制是共享条目不保存目标主机密码，不能误记为没有地址簿功能。 |
| 范围外（已定） | Switch Sides | 保持排除；仅在产品范围改变后重开决策。 | 这是有意产品取舍，不是遗漏实现。 |

观看者 1–8 人容量是当前明确产品边界，但本次没有证据表明低于 RustDesk 的可比部署容量。超过 8 人应先取得需求，再设计压力测试。没有同设备、分辨率、编码器、网络与测量工具的 RustDesk A/B，本报告不判定性能优劣。

## 当前验证记录

环境与代码基线：Windows 11，分支 `codex/complete-workspace-2026-11-20`，审计开始时 HEAD `cb93443`，2026-12-03 最终复核时 HEAD `82d1c02`。本轮全量检查使用隔离构建目录 `build-review-clean`；目标文件编译和只读状态查询没有安装驱动、操作真实显示器、注册表、SCM、ProgramData、防火墙或生产数据库。

| 检查 | 当前结果 | 解释 |
| --- | --- | --- |
| Flutter `analyze --no-pub` | 通过，0 issues | 审计开始时完整分析结果。 |
| Flutter `test --no-pub --reporter expanded` | **1154/1154 通过** | 本轮完整 Flutter 单测。 |
| Go `go test ./...` | **通过** | 全部 Go package tests；`CHAST_TEST_POSTGRES_DSN` 未设置，依赖外部 Postgres 的用例按其测试契约跳过/不运行。 |
| 管理台 Node 测试 `app_session_test.cjs` | **53/53 通过** | 页面会话、权限撤销、旧异步响应、断开重试和键盘导航等 DOM 契约回归。 |
| 查看端诊断器历史时间探针 | 完成，匹配事件 0、WER 元数据 0、扫描错误 0 | 只说明本机历史窗口没有留下可检索证据。 |
| `chast-display-mode-guard-test` Release + 定向 CTest | **构建通过，1/1 通过** | 验证发现并修复的链接层依赖缺口。 |
| Release 全量构建 | **通过** | CMake 构建退出码为 0；保留项目已有 LNK4098/LNK4199 等警告。 |
| 审计时 92 项 `reviewed_non_destructive` CTest 首轮 | **91 PASS，`host_parity` 在旧 240 秒门限超时，0 SKIP** | 其余项目均通过。全量主机契约用例在 240 秒时仍推进于共享 codec 场景，并非失败断言。 |
| `host_parity` 独立直接运行 | **通过，0 个失败场景** | 完成全部 **3383 行输出**。 |
| 审计时 92 项 `reviewed_non_destructive` CTest（480 秒门限复跑） | **92/92 PASS，0 SKIP，311.89 秒** | `host_parity` 用时 311.87 秒；其余 91 项通过，清单均在本机隔离/loopback 或纯逻辑边界内。 |
| 2026-12-03 最终工作区 `chast-display-installer-test` 重建 | **重建后 4/4 PASS；显示相关 CTest 38/38 PASS** | 首轮 4 项 coordinator 选择器失败来自 `build-review-clean` 中 12 月 2 日的旧测试二进制，不是源码回归；CTest 前应显式重建测试目标。 |
| 2026-12-03 最终工作区 96 项 `reviewed_non_destructive` CTest | **96/96 PASS，0 SKIP，873.64 秒** | 当前完整清单；`host_parity` 用时 323.27 秒。仍是本机隔离/loopback 非破坏性集合，不等于 W5 发布验收。 |
| Flutter 多标签关闭失败注入 Release loopback | **通过，60.9 秒** | 含实际 Flutter 窗口、2 个并行会话、无效 HWND 回滚、3 轮关闭/重连和最后精确断开；不等于历史进程崩溃已定位。 |
| W1 双机 / 正式服务 / 生产拓扑、H01 正向 staged launch、H02 真实驱动/重启、RustDesk A/B | 本轮未运行 | 依赖隔离管理员环境、第二台 Windows、真实后端和生产测量设备；应用发布不依赖公共 CA。 |

审计时 92 项 CTest 的首轮唯一超时来自已不足以覆盖测试集时长的 240 秒门限；将门限调整为 480 秒后，整批 92 项在同一轮通过。后续提交将当前清单扩展到 96 项。最终工作区首轮因 `chast-display-installer-test.exe` 陈旧缺少新选择器而出现 4 项假失败，重建该目标后 4/4、显示相关 38/38 及完整 96/96 均通过。该结果仍只覆盖已审核的非破坏性集合，不等同于包括机器级测试、双机、正式服务、生产数据库或真实显示设备在内的 W5 发布验收。

本轮差异空白检查通过。工作区原有的 `$null`、`build-review-clean/`、`ds-chcastbuildgui-viewer-01.png` 和 `server/chast-setup.exe` 为既有未跟踪内容；现已加入 `.gitignore`，文件保留未删除，避免误提交本地产物。

## 后续顺序

1. 继续 C03 失败取证，不改动未证明有问题的窗口关闭语义；复现时关联 Go 测试失败日志与同一时间窗的查看端事件/WER 证据。
2. H01 先用项目自管 Ed25519 发布密钥生成清单，配置单 key 或 `CHAST_PORTABLE_HELPER_RELEASE_KEYS` 集合后重建，再在隔离管理员环境完成正向 staged-launch/SCM/ACL 验收；轮换按“双钥过渡版本→新钥签名→移除旧钥”顺序执行。键鼠来源隔离之前保持输入授权关闭。不得把购买公共 CA 证书列为前置。
3. H02 先冻结驱动包/源码版本和跨重建 PnP 身份/效果回执契约，明确多事务最终态与跨启动裁决；后实现并在专用可回滚机验证。
4. 收口 W1 的双 Windows、数据库、浏览器与故障接管验收；H03 外部服务/部署、录制源文件保留策略也记录明确负责人和目标。
5. 最后按 W5 执行发布矩阵和同条件 RustDesk A/B，按需求再排软件编码器/远程打印/共享密码，不重开已排除的 Switch Sides。

以下仅追加已完成验证结果，不改变上文未完成项目的状态。

### 2026-12-03 不购买 CA 前提修正后的复核

- H01 发布真实性已改为项目自管 Ed25519 清单，不再要求 Authenticode
  发布证书。C++ 侧严格解析 `chast-release-manifest-v1`，校验 key id、
  Ed25519 签名、名称、size 和 SHA-256；源映像必须位于 Windows Known Folder
  解析的 Program Files 根下，路径各级与映像拒绝重解析点，写权限只允许
  SYSTEM、Administrators、TrustedInstaller。
- 发布者信任支持 `CHAST_PORTABLE_HELPER_RELEASE_KEYS` 并行集合（最多
  8 把），C++ 侧逐条校验 key id 由其公钥派生；集合中任何一条坏配置都
  整体 fail-closed。查看端 `CHAST_PUBLISHER_KEYS`、更新助手与服务端的
  `--publisher-pubkey`/`--software-publisher-key` 同样可重复。
- 未配置任何发布公钥时，staging 在任何提权、文件系统或 SCM 操作前
  fail-closed。当前工作区构建未配置，因此本报告仍不能声称 H01 正向链路
  已验收。
- Release 全量构建成功；`portable_helper_lifecycle`、
  `portable_helper_authorization`、`portable_helper_elevation`、
  `portable_helper_manager_lifecycle`、`machine_state_security` 通过。
- 安装器改用 Windows Known Folder API 解析机器级目录，拒绝 Program Files
  之外的 `--root`、重解析点及非受信写 ACL；卸载器必须从安装根内部运行。
  发布 key id 还必须确由固定 Ed25519 公钥派生。
- 上述修改后完整 `reviewed_non_destructive` CTest **96/96 PASS，0 SKIP，
  870.60 秒**（`host_parity` 328.01 秒）。Go `internal/release`、
  `internal/identity`、`internal/setup`、`cmd/chast-publish` 测试与全量
  `go vet` 通过。
- 2026-12-03 轮换补齐后再次复验：Release 全量构建通过；
  `reviewed_non_destructive` **96/96 PASS、0 SKIP、352.81 秒**
  （`host_parity` 318.74 秒）；Go 全量 `test`/`vet`、Flutter
  `tunnel_agent_test` **19/19** 及相关 analyze 通过；H01 生命周期测试
  覆盖双钥集合接受旧/新签名、集合外 signer 拒绝、重复或错配 key id
  拒绝以及旧单 key 兼容。
- 最终安装器现在也有独立发布链：打包生成
  `chast-<version>-setup.exe.release-manifest` + `.sig`，清单覆盖安装器全部
  字节（因而绑定内嵌 payload 与 H01 清单），`chast-publish verify`
  可按固定发布公钥集合离线核对文件名、size、SHA-256、key id 和签名。
  安装器自身支持 `--verify-release`，验签后不进入安装。后缀刻意避开
  `<exe>.manifest`，因为 Windows 会把该名称当作外部应用程序清单加载。
  发布公钥仍需独立渠道分发，不能靠同一台可被攻陷的下载服务器建立
  发布者身份。
- 机器可读发行索引也已具备：打包生成
  `chast-<version>-release.json` + `.sig`，记录版本、构建标识、公钥、
  产物哈希与清单/签名文件名；`chast-publish verify-record` 复验记录规范
  编码、记录签名及每个产物。实测记录验签通过，篡改记录后签名被拒绝。
- 安装器链端到端实测：65,210,004 字节安装器由打包脚本生成，host 清单与
  安装器清单均通过 `chast-publish verify` 自检；安装器 `--verify-release` 使用正确旧钥
  通过且未安装文件，错误公钥被拒绝，翻转一个字节后 SHA-256 不匹配被拒绝，
  重命名后因清单 `name` 不匹配被拒绝；
  残留 `<exe>.manifest` 会让安装器丢失参数，打包脚本现会删除该旧文件。
- 尚未在隔离管理员机执行真实 Program Files→ProgramData→SCM/SYSTEM→
  撤权/清理正向验收，也未验证打包服务端使用真实发布密钥生成并安装后的
  完整链路。上述测试不等于 W5 发布验收。
