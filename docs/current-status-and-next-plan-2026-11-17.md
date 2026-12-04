2026-12-03 离线安装预检与诊断日志（本段优先于下方同日记录）：按当前产品决定，在线/自动更新暂不投入，只收口离线安装可靠性。`chast-setup` 现于任何文件或服务修改前检查安装卷剩余空间（至少 256 MiB）、安装根内运行中的产品进程、Windows 待重启状态、机器级安装目录重解析点/ACL，以及已安装 `DisplayVersion` 是否高于包版本。机器级升级允许待停止的 `chast-host`/`chast-service` 进程先存在，停服后再次检查残留，若有残留则重启服务并中止。安装/卸载日志固定写在安装根之外：机器级为 `%ProgramData%\chast\logs`，用户级为 `%LocalAppData%\chast\logs`；`--quiet` 只抑制控制台输出，日志仍记录逐项进度和最终错误，失败返回实际日志路径。降级默认拒绝，数字版本可用 `--allow-downgrade` 显式放行；`dev` 等非数字版本跳过比较并记录原因。复验：`go test ./internal/setup ./cmd/chast-setup`、`go vet` 通过。日志写入默认路径、quiet 不回显、安装根外日志保留、进程范围、待重启、磁盘空间、数字版本比较及停服后残留进程均已有定向测试。该能力不包含更新服务器、状态上报或自动回滚。详见[不依赖公共 CA 的发布与设备信任方案](release-signing-without-ca-2026-12-03.md)。

2026-12-03 普通安装强制验签（本段优先于下方同日记录）：`chast-setup` 在普通安装、打开内嵌 payload 和创建安装目录之前，强制按自身文件名读取 `.release-manifest` 与 `.sig`，并用打包时通过 `-ldflags` 编入的固定发布公钥集合验证清单、key id、Ed25519 签名、文件名、size 与 SHA-256。缺失清单、篡改安装器、重命名安装器、无固定公钥的构建都会在解包前拒绝；`--list` 与 `--uninstall` 不走该门槛。发布构建不接受 `--allow-unsigned-install`；只有打包时显式 `-AllowUnsignedInstaller` 的开发构建才允许该开关。`package-windows.ps1 -PublisherKey` 同时把 host 固定的旧钥+新钥集合编入安装器，并在打包末尾直接运行生成的安装器 `--verify-release` 自检。主机自动更新也同步下载同名边车，配置了发布公钥时由更新器先复验，否则由安装器内置公钥复验，缺少边车不会启动安装器。端到端复验：测试包 65,218,196 字节，有效安装到隔离目录成功；由第二把轮换钥重签后普通安装仍成功；缺失清单、翻转字节和重命名均在解包前拒绝且未创建安装根；无公钥构建拒绝安装；在签名构建上传 `--allow-unsigned-install` 被拒绝。Go 全量 `test`/`vet`、PowerShell 语法检查通过。该门槛防止漏带签名清单和普通安装静默绕过，但内置公钥仍不是公共 CA 的 Windows 发布者身份，不能抵御能任意替换整个安装器的攻击者。详见[不依赖公共 CA 的发布与设备信任方案](release-signing-without-ca-2026-12-03.md)。

2026-12-03 验签到执行句柄绑定与发布边车补齐（本段优先于下方同日记录）：修复“先按路径验签、再按路径重新打开”之间的替换窗口。`release.VerifyArtifact(*os.File, ...)` 接受已打开句柄，`VerifyArtifactFile` 打开后立即复用该句柄；`setup.Options.SourceFile`、`OpenPayloadFile`、`OpenSelfFile` 让 `chast-setup` 只打开自身一次，验签、解包 payload 和复制卸载器都读同一句柄。主机自动更新抽出 `stageVerifiedInstaller`：下载、摘要复核、拉取 `.release-manifest`/`.sig`、按固定发布公钥验签全部成功后才返回可启动路径；`HostAgent.launchUpdate` 作为可替换 seam，默认仍调用 `updater.Launch`。服务端使用 `--software-publisher-key` 时现强制要求同名 `.pubsig`，`tools/package-windows.ps1 -SoftwareURL` 自动生成并打印部署参数；`.pubsig` 覆盖更新通告的版本/URL/摘要/大小，安装器清单则覆盖安装器字节，两条签名互不替代。复验：`go test ./...`、`go vet ./...` 全通过；Flutter `analyze --no-pub` 无问题、完整 `test --no-pub` 1155/1155 通过；`TestRunUpdateLaunchesOnlyAfterSignedSidecars` 覆盖正确签名启动一次、缺边车/错公钥/篡改通告启动次数为 0；测试密钥打包生成 65,264,708 字节安装器并通过 `--verify-release`，`release.json`、`.release-manifest`/`.sig` 与 `.pubsig` 均生成。测试密钥与构建产物仅用于隔离验证，不是生产密钥。

2026-12-03 机器可读发布记录补齐（本段优先于下方同日记录）：新增 `chast-release-record-v1` 发布记录（`chast-<version>-release.json` + `.sig`），包含版本、构建标识、发布公钥/key id 及每个产物的文件名、size、SHA-256、清单和签名。记录采用固定字段顺序与缩进，验签要求逐字节规范编码；记录自身由发布私钥签名，防止下载服务器替换公钥或哈希。`chast-publish record` 生成记录，`verify-record` 按固定公钥校验记录签名并逐个复验产物与清单。记录中的路径只允许文件名并相对记录目录解析，拒绝绝对路径与目录穿越。`package-windows.ps1 -PublisherKey` 在安装器清单后自动生成并自检记录。复验：测试打包生成 65,210,004 字节安装器及 `chast-0.0.0-rotationtest-release.json`，`verify-record` 通过；篡改记录字段后签名被拒绝；安装器 `--verify-release` 仍通过且未安装文件。Go 全量 `test`/`vet` 通过。

2026-12-03 最终安装器发布清单补齐（本段优先于下方同日记录）：此前 H01 清单只绑定 `chast-host.exe`，最终 `chast-<version>-setup.exe` 只有打印的 SHA-256，缺少可离线验签的发布记录。现 `chast-publish` 新增 `verify` 子命令（`--file`、默认 `<file>.release-manifest`/`.sig`、可重复 `--publisher-key`），`internal/release.VerifyArtifactFile` 校验清单固定格式、key id 命中固定集合、Ed25519 签名、文件名、size 与 SHA-256。`package-windows.ps1 -PublisherKey` 在生成单文件安装器后追加 `chast-<version>-setup.exe.release-manifest` 与 `.release-manifest.sig`，并立即用 `chast-publish verify` 自检，失败即中止打包。安装器自身也可用 `--verify-release --publisher-key <公钥>` 离线核对且不会开始安装。该清单覆盖安装器全部字节，因此同时绑定内嵌 payload、`chast-host.exe` 与 H01 清单；发布公钥仍需通过独立渠道分发，这是不购买公共 CA 的固有边界。安装器清单不使用 `<exe>.manifest`：Windows 会把该名称当作外部应用程序清单加载，实测会导致参数丢失或 SxS 错误；打包脚本会删除残留的旧 `<exe>.manifest`/`.sig`。未提供密钥时安装器仍可构建，但只保留 SHA-256 记录。

端到端复验：使用双钥测试构建打包出 65,210,004 字节安装器，host 清单与安装器清单均由 `chast-publish verify` 自检通过；`chast-0.0.0-rotationtest-setup.exe --verify-release --publisher-key <旧钥>` 输出 installer verified 且未安装任何文件；错误公钥被拒绝；翻转安装器一个字节后 SHA-256 不匹配被拒绝；把安装器重命名后验签因清单 `name` 不匹配被拒绝。残留 `<exe>.manifest` 场景下重跑打包，脚本先删除旧文件并重新生成清单，随后安装器恢复正常参数解析。Go 全量 `test`/`vet` 通过，PowerShell 语法与 `git diff --check` 通过。

2026-12-03 无 CA 发布密钥轮换补齐（本段优先于下方同日记录）：在不购买公共 CA 的前提下，发布者信任改为可并行固定新旧多把 Ed25519 公钥的集合，避免单钥过期、泄露或丢失时旧客户端无法安全接受新版本。Go 侧新增 `identity.ParsePublisherKeys`（忽略空项，拒绝重复 key id/公钥、拒绝超过 8 把、key id 必须由公钥派生）；`updater.VerifyPublisher` 接受密钥集合并按通告 key id 选择唯一 signer；`chast-tunnel` 与 `chast-tunnel apply-update` 的 `--publisher-pubkey`、`chast-server` 的 `--software-publisher-key` 均可重复，INI/.env/环境变量可用逗号分隔；服务端读取 `.pubsig` 一次后必须命中集合中的一把。查看端新增 `CHAST_PUBLISHER_KEYS`（逗号分隔），保留 `CHAST_PUBLISHER_KEY` 兼容，`CHAST_REQUIRE_PUBLISHER=1` 无集合时在启动 helper 前拒绝。H01 C++ 侧新增 `parse_portable_helper_release_pins`：CMake `CHAST_PORTABLE_HELPER_RELEASE_KEYS` 与旧单 key 参数合并，逐条校验 key id 由公钥派生，任一坏条目整体 fail-closed；清单 key id 命中集合中的一把后只用该把公钥验签。`package-windows.ps1` 逐条复核 key id 派生关系并要求发布私钥属于主机固定集合。推荐轮换顺序：同时固定旧钥+新钥的过渡版本仍由旧钥签名并部署 → 后续版本改由新钥签名 → 旧版本退出后移除旧钥。

轮换补齐后复验：Release 全量构建通过；`reviewed_non_destructive` **96/96 PASS、0 SKIP、352.81 秒**（`host_parity` 318.74 秒）；Go 全量 `go test ./...`、`go vet ./...` 通过；Flutter `tunnel_agent_test` **19/19 PASS**，相关 analyze 无问题；`chast-portable-helper-lifecycle-test` 覆盖双钥集合接受旧/新签名、集合外 signer 拒绝、重复/错配 key id 拒绝及旧单 key 兼容；CMake 有效集合可配置，重复 key id、与旧单 key 冲突的集合被拒绝，带集合宏的 `chast.host.tray` 编译通过。当前工作区构建现已配置真实发布公钥，H01 发布验签正向路径已闭环；隔离管理员机正向验收、真实 UAC/SCM/SYSTEM/ProgramData、H02、W1/W5 与双机仍未关闭。

2026-12-03 证书前提与 H01 发布信任修正（本段优先于下方同日记录）：项目当前和可预见长期阶段都不购买公共 CA 证书。H01 已从 Authenticode publisher pin 改为项目自管 Ed25519 发布清单：`chast-release.manifest` + `.sig`，CMake 固定 `CHAST_PORTABLE_HELPER_RELEASE_PUBKEY/KEY_ID/NAME`，并可用 `CHAST_PORTABLE_HELPER_RELEASE_KEYS`（最多 8 把 `key_id:public_key`）组成无 CA 轮换集合。源映像必须位于 Windows Known Folder API 解析的 Program Files 根下；映像到根目录的每一级目录和映像本身都拒绝重解析点，写权限只允许 SYSTEM、Administrators、TrustedInstaller。清单按固定字段与 LF 严格解析，Ed25519 签名覆盖原始字节，并校验 key id、名称、size 和 SHA-256；暂存复制后在 ProgramData 硬化并再次验证，lifecycle、service channel、worker 和服务入口使用前重复校验。`chast-publish manifest` 生成清单和签名，`package-windows.ps1 -PublisherKey` 从 CMakeCache 校验发布公钥/key id 属于主机固定的集合，避免签出清单但客户端仍永久 fail-closed。

2026-12-04 H01 管理员验收收尾（本段优先）：新增
[H01 管理员机正向验收手册](h01-admin-acceptance-runbook-2026-12-04.md)
与只读预检/机器变更脚本 `tools/h01-admin-acceptance.ps1`。脚本在真实安装器
`dist/chast-0.1.0-setup.exe` 上完成只读预检：安装器 SHA-256
`b5e2a498...355ae`，安装器清单与发行记录 `build_id` 均为
`0.1.0-b5e2a4982260`，`Result = PREFLIGHT_PASS`，预检未安装、未创建服务、
未写 ProgramData/防火墙；证据 `build/h01-admin-preflight/h01-admin-preflight-20261204-035257.json`。
该证据文件 SHA-256 为 `c69c7946...7d211`（2026-12-04 04:00 UTC 复跑）。
独立 `chast-publish verify-record` 也通过，key id `90ac8e6837028857`。机器
变更阶段仍须在独立隔离管理员机的交互会话执行 `-Execute
-AllowMachineChanges`，并单独提供 UAC、安全桌面和 staged launch 证据；本机
管理员会话不构成 H01 完成。脚本将前置拒绝、安装后失败和清理失败分别写为
`PRE_EXECUTION_FAIL`、`EXECUTION_FAIL` 和 `Cleanup.Passed=false`，不会把
`PREFLIGHT_PASS` 当成机器验收通过。

本轮 Release 全量构建成功；`portable_helper_lifecycle`、`portable_helper_authorization`、`portable_helper_elevation`、`portable_helper_manager_lifecycle`、`machine_state_security` 均通过；`reviewed_non_destructive` 全量 **96/96 PASS、0 SKIP、870.60 秒**（`host_parity` 328.01 秒）。Go `internal/release`、`internal/identity`、`internal/setup`、`cmd/chast-publish` 测试及全量 `go vet` 通过。安装安全复核补充：机器级安装根改由 Windows Known Folder API 解析，拒绝 Program Files 之外的 `--root`、重解析点及非受信写 ACL；卸载器必须从安装根内部运行；发布 key id 必须确由固定 Ed25519 公钥派生。上述修改后的 setup 测试、`chast-host`/`chast-service` 构建及完整 96 项 CTest 均已复验。2026-12-04 已配置正式发布公钥/key id（`90ac8e6837028857`），安装器与 host 清单验签通过，有/无公钥双模式 lifecycle 回归均通过；尚未在隔离管理员机完成真实 Program Files→ProgramData→SCM/SYSTEM→撤权/清理正向链路。不购买 CA 的代价仍包括“未知发布者”、SmartScreen/AppLocker/WDAC/EDR 可能拦截。方案见[不依赖公共 CA 的发布与设备信任方案](release-signing-without-ca-2026-12-03.md)。

2026-12-03 代码审查复核（本段优先于下方同日阶段记录）：当前 HEAD `82d1c02`。工作区显示模式链接层、C03 trace 计数和原生验收失败诊断改动复核通过，未发现新增 P0/P1 缺陷。Flutter 1154/1154、Go 全量、管理台 53/53 通过；重建 `chast-display-installer-test` 后完整 `reviewed_non_destructive` CTest **96/96 PASS、0 SKIP、873.64 秒**（`host_parity` 323.27 秒）。首轮 4 项失败是 `build-review-clean` 陈旧二进制缺少新选择器，不是源码回归。C03 历史退出、H01 发布公钥配置/提权、H02 精确 PnP 恢复以及 W1/W5 外部发布门禁仍未关闭。

2026-12-03 多事务恢复当前状态：CCO1/CCOJ1 持久计划与进度、CCOA1 精确计划哈希管理员批准、只读审阅入口、reservation 驱动计划生成器与 `create-recovery-plan` CLI 已完成；新增 `verify-recovery-plan` 只读执行入口。它只接受已批准且全部为布局/模式验证节点的计划，逐动作复核 source binding，分别持久化两轮相同的只读观察收据与 EffectConfirmed，可从 Intent 或 ObservationReceipt 中断后安全重试；含任何写设备动作的计划在追加进度前拒绝。该能力不调用显示/注册表写入，且不会归档或结束源事务，pending gate 继续有效。

Windows Release `chast-host`、`chast-display-installer-test`、`chast-virtual-display-test` 构建通过；最终关联 CTest **8/8 PASS，100.72 秒**（含 display installer、compensation、全部 coordinator 子项及 virtual display CLI），planner 专项覆盖 **12/12 场景，0.59 秒**。测试使用隔离日志、合成布局和 fake backend，未操作真实显示、驱动、注册表、SCM 或真实 ProgramData。专题见[计划审阅与生成记录](display-recovery-coordinator-review-2026-12-03.md)。

只读 verifier 本轮 Windows Release 构建通过；新增 `display_recovery_coordinator_verify` 与 `virtual_display` **2/2 PASS**，覆盖 Intent/ObservationReceipt 中断续接和写动作拒绝；受影响完整关联 CTest **9/9 PASS，101.22 秒**。下一步继续获批写动作的 helper 交接与设备效果确认。

当前仍未实现获批计划执行器、helper 能力交接、崩溃接班和设备动作效果独立确认；CCOJ1 opaque receipt 不能证明设备动作或效果发生。USBMMIDD 对已删除 PnP 实例的精确重建能力、新 adapter LUID 身份映射、跨启动裁决、实机恢复及 W1/W5 门禁继续待。H01 正向验收需要先生成并配置项目自管 Ed25519 发布公钥/key id，并为 host 生成清单与签名；不再等待公共 CA 证书，该配置工作不阻断隔离协调器开发。

2026-12-02 CPM1/CVD6 联合只读观察已完成：选中 topology 与 persistent-mode 事务时，reservation 现在读取精确 CDB1 绑定的最新 CVD6 Recovery 帧，并将 CPM1、CVD6 的完整输出集合一同映射到卸载时 CUT2；返回 CUT2/CVD6 身份映射及 CPM1 runtime 候选矩阵。CVD5 明确标为旧格式、不给出伪造交叉映射；无交集单独分类；身份冲突或映射不完整时拒绝整份观察。读前/读后重验两份 journal 链与 CDB1 绑定，结果原子发布，过程不写模式或日志、不选恢复目标、不授权设备动作。Windows Release 两个目标构建成功，`host_display_topology_recovery`、`display_compensation_run`、`display_topology_recovery` **3/3 PASS（101.58 秒）**；测试使用合成拓扑/隔离日志与 fake backend，未操作真实显示、驱动、注册表或 SCM。

下一步实现获批计划的独立 helper 能力交接、死亡接班和设备效果独立确认；先补齐每个 action 的持久 Intent、受监督 worker receipt、独立重采样 Confirmed 及未知结果接班规则，再决定是否开放任何设备动作。完整软件闭环通过隔离故障注入后，才安排可回滚 Windows 真实驱动/显示环境验证重启、权限和身份变化；期间不开放活动多事务恢复。
2026-12-02 功能审计结论与本轮修复见[Windows 远程控制项目功能审计](functional-audit-2026-12-02.md)：方向仍为 Windows 自有协议远控、企业部署与可靠性，不能宣称 W1 外部验收、H01/H02 完成或通过 W5 发布门禁。修复 CMake 显示模式代码的错误链接层和 C03 trace 断言的旧事件误计；C03 Flutter 多标签关闭失败注入/三轮关闭重连 loopback **60.9 秒通过**，历史查看端退出仍未定位。Release 全量构建通过；审计时 reviewed-nondestructive CTest 将 host_parity 门限升至 480 秒后 **92/92 PASS、0 SKIP，311.89 秒**（host_parity 311.87 秒）。Flutter **1154/1154**、Go 全量及管理台 **53/53** 通过。2026-12-03 前提修正：项目不购买公共 CA，H01 改为自管 Ed25519 发布清单；当前仍缺发布公钥/key id 配置。隔离管理员环境、稳定虚拟屏实例身份、双机/生产验收仍是前置；当前 96/96 复核结果见本页顶部。

2026-12-01 联合恢复 reservation 并发闭环验证：在 `display_compensation_run` 增加竞争者尝试获取 topology lease 与同一依赖集 reservation 的用例，确认原 reservation 持有期间两者都被拒绝；再终止原 owner，确认新 owner 能重新取得完整 reservation，且 CDL3/CDC3、桌面事务和 CDB1 durable 记录仍保持 pending、字节不变。Release `display_compensation_run` 首轮 **1/1 PASS，8.70 秒**，随后三轮重复均通过（**3/3，24.83 秒**）。这只验证现有 RAII/volatile 占用释放及 fail-closed 重取，不验证 helper handoff、CCO1 决策续接或设备恢复。当前代码改动限于隔离测试，真实显示/驱动/注册表/SCM/ProgramData 未操作。后续顺序：先完成 CPM1 与已选 CVD6 的只读交叉映射结果模型；再明确 saved registry mode 的目标和多事务 disposition；这些语义固定后才实现 CCO1 持久决定/进度及 helper 接续，最后在可回滚专用 Windows 环境验收真实设备。完整恢复与 W5 发布门禁仍未完成。

2026-11-30 当前收尾状态（本段优先于下文历史阶段记录）：分支 `codex/complete-workspace-2026-11-20`，实现期间基线 HEAD `7398695`（后续代码与文档提交由 Git 历史追踪）。联合恢复 reservation 与 CDB/CRI/CRR 绑定已有隔离验证；随后新增 CVD6→CUT2 完整输出映射、CPM1 双 plane 观察分类/双样本 runtime+saved mode 观察器，并将其接入明确选择的 CDB1-bound CPM1 journal：reservation 前后重验 CDB1/日志链，原子返回两 plane 分类，不选择 disposition 或授权 CCO1/helper/设备动作。Release `persistent_display_mode` 与 `display_compensation_run` **2/2 PASS，18.96 秒**；`display_installer` **1/1 PASS，83.03 秒**。以上均为隔离 backend/日志证据，不代表真实显示/注册表验收。补偿设计见[设计记录](display-uninstall-compensation-design-2026-11-29.md)，输出重建后端研究见[后端评估](display-output-recreation-backend-assessment-2026-11-30.md)。

当前后续门槛：最终状态选择与各既有事务 disposition 尚待产品明确；CPM1 runtime/saved plane 已可在选中并绑定 CDB1 的联合 reservation 中只读观察，但仍需将 saved plane 独立于 CCD 目标处置；观察结果不构成最终目标或执行授权。本地 RustDesk `master`（2026-08-22 快照）Amyuni 代码及当前可见上游 USBMMIDD 路径均是数量级 plug/unplug，不能证明精确原 PnP 实例重建；RustDesk IDD 提供 ConnectorIndex，但当前控制器每次 plug-in 生成新的 ContainerId，应用层 connector→device 映射为进程内状态，尚无跨重建/进程身份稳定契约。禁止按数量或枚举顺序猜配。下一步固定 RustDesk IDD 的 commit/包，设计并贯通持久 ContainerId 与跨进程映射，再验证实际身份；之后才考虑专用可回滚环境实验。策略与后端能力确定前保持 pending，不启动 CCO1 活动恢复。真实驱动/显示/SCM/ACL、跨登录/重启/断电、双机及完整 host_parity、Flutter/Go/W5 门禁仍待；本轮未运行驱动包或操作真实设备/注册表/ProgramData。详情见[后端评估](display-output-recreation-backend-assessment-2026-11-30.md)。

2026-11-29 Windows 虚拟显示缩容恢复推进：`enableidd 0` 使用独立 **CDD1** 删除日志，逐步保存完整 PnP 清单和安装器进程树结束证据；只有恰好一个 PnP 实例消失且相应 CCD 活动目标不再出现，删除才算确认。扫描不完整、执行结果未知或活动目标仍在时保留 pending；恢复重试再次核验 CCD，避免已删设备的旧确认过期。拓扑记录升级为 **CVD6**，保存有界有符号输出数量变化，继续读取旧 CVD5。缩容接入拓扑守护；由于 usbmmidd 数量接口不能重建已删除的 PnP 实例，失败恢复只恢复仍可用的布局，不宣称完整回滚。定向 CTest **3/3 PASS，79.64 秒**（display_installer、virtual_display_probe、display_topology_recovery），四个 Windows Release 目标及完整 `build/root` Release 构建通过；Flutter analyze 无问题、Flutter 测试 **1154 项通过**，Go `./...` 全通过；详见[精确删除恢复记录](display-removal-recovery-2026-11-29.md)。真实驱动/显示、stop/remove 包级部分失败回滚、跨会话与系统重启验收仍待；C02/H02 未整体完成。以下为此前阶段记录。

2026-11-29 卸载命令与共同生命周期完成持久身份绑定：磁盘日志升为 **CDP4**，stop/remove 每帧存储 CDL1 operation ID 并纳入校验和；创建、追加、恢复及审计重试都校验当前生命周期 ID/阶段，durable stop/remove 不能脱离 CDL1 创建。CDP1–CDP3 普通旧格式仍按原字节格式读取/追加；旧 CDP3 未知卸载命令没有 operation ID，遇到生命周期 pending 时 fail-closed，不自动猜测迁移。Release 三目标构建成功，`display_installer`、`virtual_display` **2/2 PASS，17.17 秒**；详见[生命周期专题](display-driver-lifecycle-2026-11-28.md)。真实驱动/服务、ACL、重启、跨会话以及 stop 成功而 remove 失败的安全补偿仍待；未提交/推送。

2026-11-29 未知卸载命令恢复补齐：CDP3 审计类型 2 可在命令与 CDL1 阶段/设备身份相符且两次完整扫描稳定后，记录管理员 SID、UTC 时间和决策 ID；只退役命令级未知 pending，不重放命令，生命周期另行审计。Release 定向 CTest `display_installer`、`virtual_display` **2/2 PASS，23.79 秒**，含 stop/remove 两动作和 intent/drained 两种状态及改名失败重试。详见[卸载生命周期记录](display-driver-lifecycle-2026-11-28.md)。命令日志尚未独立持久保存 CDL1 operation ID，真实驱动/服务、ACL、系统重启、跨会话及安全补偿仍待；本轮未提交/推送。

2026-11-29 虚拟显示驱动卸载现以独立 **CDL1** 生命周期记录贯穿 stop/remove，共用 operation ID，并由受保护机器状态 gate 原子协调生命周期与单命令 pending 的创建/恢复；普通显示操作在生命周期未解决时 fail-closed。新增匹配生命周期能力校验和 `--acknowledge-abandoned-uninstall` 审计恢复；只有稳定完整扫描确认已完全移除才自动完成，部分状态不重放驱动命令。Release `chast-display-installer-test`、`chast-virtual-display-test` 构建成功，相关 CTest **2/2 PASS，16.15 秒**。这是隔离文件/进程及模拟设备清单验证，不代表真实驱动、服务、ProgramData ACL、重启或自动回滚验收；stop 成功后 remove 失败仍保留 pending。若单命令 pending 仍属执行结果未知，生命周期 ack 不会越过该日志；未知 stop/remove 的安全管理员裁决流程仍待设计。详见[驱动生命周期后续记录](display-driver-lifecycle-2026-11-28.md#2026-11-29-后续卸载共同事务与跨阶段恢复)。本轮未提交/推送。

2026-11-29 驱动包卸载失败语义补充：生命周期现区分 stop/remove 工具失败与设备效果已确认/仍未知；stop 已确认但 remove 未确认时报告部分卸载并保留 pending，不自动盲目重试或执行未经证明安全的补偿。非零退出但效果已确认、以及最终状态复核失败也给出不同诊断。Release 定向 CTest `display_installer`、`virtual_display` **2/2 PASS，18.24 秒**；仅为替身测试，完整 stop/remove 回滚仍未实现。详见[安装卸载监督记录的后续补充](display-driver-lifecycle-2026-11-28.md#2026-11-29-后续部分卸载状态诊断)。

2026-11-29 卸载两阶段崩溃恢复回归：在隔离进程中先确认 stop，再令 remove 等待超时；验证 stop 终结记录与 remove pending 并存、杀死 helper 后由新进程接手，只有移除效果完整可见才退休日志，恢复不重放命令。并补充 stop 未确认时的错误诊断。Release `display_installer`、`virtual_display` **2/2 PASS，16.95 秒**。目前仍是 stop/remove 两条命令各自的日志，没有共同 operation ID，也未消除阶段间跨会话协调窗口；完整回滚和真实驱动仍待。详见[生命周期后续记录](display-driver-lifecycle-2026-11-28.md#2026-11-29-后续部分卸载状态诊断)。

2026-12-02 审计建议执行跟进（本节覆盖下方较早阶段记录中的优先级排序）：C03 保持为未定位的查看端进程退出风险，不推测修改关闭流程；`tools/test-native-runtime.ps1` 现在只在原生进程验收失败时调用 `tools/capture-native-failure-diagnostics.ps1`，收集验收时间窗内与 `chast_viewer.exe` 匹配的 Application Error/WER 事件，以及 WER 报告/转储的文件元数据，不复制可能含会话画面的 dump。复查 2026-11-22 11:30–12:30 本机事件日志未找到 1000/1001/1002 匹配项，WER/CrashDumps 也没有查看端产物；这与既有“当时没有退出码、堆栈或 dump”的证据一致，不能据此认定已定位或修复。

当前执行顺序：1）继续用新的失败诊断收口 C03；2）H01 的正式发布公钥/key id 已配置并完成发布包验签，仍需在隔离管理员环境完成正向 staged launch/UAC/SCM/SYSTEM/ProgramData ACL 验收；项目当前和长期都不购买公共 CA，键鼠 grant 继续关闭。3）H02 保留“精确恢复原 PnP 输出”既定目标；在取得可支持的稳定身份/回执后再推进执行器，先解决跨启动人工裁决、saved registry mode 处置与事务 disposition，不能以数量或枚举顺序替代原输出。4）按原门槛完成 W1 外部验收和 W5 发布候选门禁；双机仍按既定决定后置。软件编码器扩展、远程打印、共享密码等产品取舍继续按客户需求排序，不挤占核心可靠性与发布验收。

# 当前完成状态与后续计划

2026-11-29 显示恢复持久化推进：CVD5 拓扑与 CDG1 增长日志写入当前用户受保护的追加日志；父端和守护同时退出后，新进程可显式接管，损坏日志阻止拓扑/模式操作，终结改名失败保留 pending。安装器守护最终增长证据也写入同一日志。定向 `display_topology_recovery`、`display_topology_store`、`display_installer`、`host_display_topology_recovery`、`virtual_display` 分别 **1/1 PASS**（67.77、0.07、12.36、23.19、0.56 秒）；详见[拓扑持久恢复记录](display-topology-durable-recovery-2026-11-29.md)。CPM1 磁盘恢复、系统启动自动修复、跨会话/重启及真实驱动/显示验收仍待；C02/H02 未整体完成，未提交/推送。以下为此前阶段记录。

2026-11-28 安装/停止/移除的迟到设备效果已接入独立监督：新增 **CDE1** 继承日志，安装器退出后仍等待完整 PnP/devnode 确认，父端退出/超时继续持有包锁和显示占用；Local pending 标记阻止旧恢复者在效果未明时恢复。最终关联 **9/9 PASS，126.43 秒**，新增效果进程 **15/15**、原安装器 **28/28**、扫描 **177 条断言**，拓扑 **62/62**；Windows Release **129.4 秒通过**。详见[设备效果交接记录](display-driver-effects-2026-11-28.md)。网络/既有格式仍 **v84 / CVD5 / CDG1 / CPM1**，另增 CDE1，主机/helper 须配套；清单/allowlist **131/88**。下一步为受保护的持久事务、全部恢复者失效后的接班、安装归属及终结结果；跨会话、完整回滚、真实驱动/服务及双机仍待，C02/H02 未整体完成，未提交/推送。以下为此前阶段记录。

2026-11-28 安装/卸载命令监督与失败顺序已补齐：install/stop/remove 使用独立进程树监督，stop 未确认成功便停止，不再继续 remove；直接 provider 调用检查显示占用，CLI 共享原拓扑凭证，包锁跨命令及超时后的存活进程保留。专项 **3/3 PASS，5.28 秒**，关联 **5/5 PASS，114.22 秒**，共八个不同 CTest 项通过；安装器 **28/28 进程场景**、设备扫描 **172 条断言**、命令顺序 **13 个逻辑场景**，拓扑 **62/62**。Windows Release **112.3 秒通过**，详见[安装卸载监督记录](display-driver-lifecycle-2026-11-28.md)。下一步为迟到安装/停止/移除效果的日志与恢复归属、跨登录会话协调及失败回滚；当前不保证卸载完整回滚或全部恢复者丢失后的持久恢复。格式仍 **v84 / CVD5 / CDG1 / CPM1**，清单/allowlist **131/88**；真实驱动/服务及双机后置，C02/H02 未整体完成，未提交/推送。以下为此前阶段记录。

2026-11-28 显示拓扑守护接班已实现：旧守护确认退出且父端恢复失败后，替代进程继承原 CVD5/CDG1 日志与占用；正常析构也可交接，状态查询继续只收取结果，成功保留配置不回滚。关联原生 **14/14 PASS，339.74 秒**；最后补齐初次 ready 超时拒绝写入后，定向 **4/4 PASS，84.61 秒**，拓扑累计 **62/62 进程场景**（接班 **12/12**），最终 Windows Release **14.5 秒通过**。详见[守护接班记录](display-topology-guardian-replacement-2026-11-28.md)。格式仍 **v84 / CVD5 / CDG1 / CPM1**；删除/安装回滚、全部恢复者同时丢失后的持久恢复、跨主机/重启与真实环境仍待，C02/H02 未整体完成，未提交/推送。以下为此前阶段记录。

日期：2026-11-28（2026-11-18 状态基线延续）

分支：`codex/complete-workspace-2026-11-20`

2026-11-28 虚拟屏增长迟到效果已接入独立拓扑守护：创建前交接完整清单与命令阶段，安装器退出后继续等待精确 PnP 新增及对应活动 CCD 目标，未知结果保留 pending；成功配置保留，恢复重试不会要求已脱离输出重新激活。五项专项 **5/5 PASS，36.81 秒**，安装器 **19/19**、扫描/目标 **170 条断言**，详见[迟到效果交接记录](display-growth-late-effects-2026-11-28.md)。当前 **v84 / CVD5 / CDG1 / CPM1**，主机/helper 须配套；Windows Release **59.3 秒通过**；最终关联原生 **14/14 PASS，314.32 秒**，无 skip，拓扑 **50/50 进程场景**（本轮 10 项交接场景），清单/allowlist 仍 **131/88**。下一步为删除/安装生命周期、未知结果终结及守护自身失效接班；跨主机/重启与真实环境仍待，C02/H02 未整体完成，未提交/推送。以下为此前阶段记录。

完整扫描本轮最终关联原生 **14/14 PASS，294.64 秒**，完整主机 **223.12 秒**与专项 **133 条断言**通过，无 skip；Windows Release **115.9 秒通过**。测试进程无残留、差异空白检查通过，证据见下方扫描完整性专题。

2026-11-28 虚拟显示完整扫描推进：读取/枚举失败不再当成零输出，只有完整扫描发布设备清单；等待返回已核验的同一次结果，数量命令逐次核对单个设备变化，安装/卸载/检测拒绝未知扫描。专项 **133 条断言**、五项定向 **5/5 PASS，12.17 秒**，见[扫描完整性专题](virtual-display-probe-completeness-2026-11-28.md)。本机只读扫描为未安装 usbmmidd；清单/allowlist **131/88**，仍 **v84 / CVD4 / CPM1**。下一步把命令已提交但驱动效果未显现的阶段与设备清单交给独立守护；删除/安装回滚、跨主机/系统重启与真实环境仍待，C02/H02 未整体完成，未提交/推送。以下为此前阶段。

创建前保护本轮最终关联原生 **13/13 PASS，293.11 秒**，含完整主机 **221.54 秒**、安装器 **14/14** 与拓扑 **40/40 进程场景**；Windows Release **110.1 秒通过**。无 skip，测试进程无残留，差异空白检查通过，详见下方安装器与创建恢复专题。

2026-11-28 虚拟屏创建前保护：`enableidd` 启动时加入 Job，独立 helper 延续驱动包锁和显示占用到全部后代退出；拓扑恢复会等待安装器，持久增长在创建前保存布局、失败按归属恢复、成功确认保留。安装器 **14/14**、拓扑 **40/40 进程场景**，定向 **2/2 PASS，12.10 秒**，见[安装器与创建恢复记录](display-installer-growth-recovery-2026-11-28.md)。网络 **v84 / CVD4 / CPM1** 不变，helper 新增命令仍须配套；CTest/allowlist **130/87**。下一步是安装器退出后驱动迟到效果的阶段交接，删除/完整安装回滚及跨主机结果读取仍待，C02/H02 未整体完成，未提交/推送。以下为此前阶段。

持久模式本轮最终关联原生 **12/12 PASS，293.86 秒**，含完整主机 **225.80 秒**及新专项 **33/33 进程场景**，无 skip；差异空白检查通过，测试进程无残留。详细证据见下方持久模式恢复专题。

2026-11-28 持久虚拟分辨率推进：当前模式与保存配置分别记录、写入、核验和恢复；写前独立守护、确认后保留、外部修改跳过，保存恢复失败不阻塞当前画面恢复，守护退出且父端恢复失败时重新启动守护。专项 **33/33 进程场景**、定向 **4/4 PASS，12.56 秒**、Windows Release **34.3 秒通过**，见[持久模式恢复记录](persistent-display-mode-recovery-2026-11-28.md)。新增 **CPM1** helper 分支，现行网络 **v84 / 拓扑 CVD4** 不变，主机/helper 须配套；CTest/allowlist **129/86**。下一项为驱动创建/删除至附加的恢复边界，随后处理跨主机终结结果读取；跨系统重启、真实驱动/服务及物理/双机仍待，C02/H02 未整体完成，未提交/推送。以下待办和版本按历史阶段理解。

自动附加本轮最终回归 **11/11 PASS，284.73 秒**，含完整主机 **220.96 秒**和拓扑 **32/32 进程场景**，无 skip；差异空白检查通过、测试进程无残留。现行 **v84 / CVD4**，详细证据见下方附加恢复专题。

2026-11-28 自动虚拟屏附加推进：按产品定义保留 `auto/on` 成功配置，CCD 附加写入前启用独立守护，未确认事务退出后恢复，确认保留后不再回滚；修复空活动桌面起点失败，部分无头附加保留唯一可用画面。显式占用能力传递避免嵌套守护竞争，数量已够或无有效模式时仍确保附加。定向 **3/3 PASS，8.65 秒**，拓扑专项合计 **32/32 进程场景**，相关原生与 Windows Release **246.8 秒通过**，见[附加恢复记录](display-attachment-recovery-2026-11-28.md)。现行网络 **v84 / 守护 CVD4** 须配套；驱动创建/删除、持久模式写入的统一恢复事务和跨主机结果读取仍待，C02/H02 未整体完成，未提交/推送。以下旧版本与待办为历史阶段。

本轮收尾验证：全拓扑状态相关原生 **18/18 PASS，302.57 秒**，其中完整主机 **222.96 秒**、主机拓扑 **12/12** 与守护进程 **14/14** 场景均通过，无 skip；差异空白检查通过，测试进程无残留。最终日志与版本边界见下方专题。

2026-11-28 C02 全拓扑恢复已接入监听主机汇总、QUIC、主会话与独立窗口：活动/离开连接的恢复失败可见，恢复与外部跳过独立累计；停止监听后仍可只读收取守护确认结果，无完成证据的退出不能算成功。现行协议 **v84 / 守护 CVD3**，主机、查看端、探针及 helper 须配套；CTest/allowlist **128/85**。主机专项 **12/12 场景、22.12 秒 PASS**，守护 **14/14 场景**，Flutter **152/152**、六文件 analyze 和 Windows Release **341.4 秒通过**，见[全拓扑恢复状态记录](display-topology-recovery-status-2026-11-28.md)。下一项核对自动附加虚拟显示的持有/释放语义并补临时改动的独立恢复，随后处理跨主机重启的结果读取；真实驱动/服务、物理/双机与跨系统重启仍待，C02 未整体完成，未提交/推送。以下为此前各轮记录，旧版本与“下一项”描述按对应阶段理解。

2026-11-28 C02 全拓扑恢复归属已补：守护保存原始/确认/待写入布局，恢复核对显示器身份及完整模式，外部修改跳过，读取/驱动失败保留义务；输出缺席仅恢复可用原输出。生产启动器/真实子进程/内存 CCD 验证父进程写入前后退出及重试边界；原生查看端和 Flutter 不再丢弃成功释放的外部布局说明。最终原生相关 **9/9 PASS，239.15 秒**，含 **11/11** 守护进程场景；Flutter **128/128**、三文件 analyze 及 Windows Release **96.4 秒通过**，证据见[全拓扑恢复记录](display-topology-recovery-ownership-2026-11-28.md)。协议仍 v83，守护共享段改 CVD2、主机/helper 须配套；CTest/allowlist **127/84**。下一项为全拓扑待恢复及终结结果的主机汇总/跨连接展示；系统重启、真实驱动/服务、物理/双机仍待，C02 未整体完成，未提交/推送。以下为此前各轮记录。

2026-11-28 C02 恢复状态已贯通主机、QUIC、原生查看端、Flutter 主会话及独立屏幕：活动连接恢复失败也计入 pending，完成与外部跳过分别计数，独立守护只报告已知占用，不虚报恢复成功。当前协议 **v83，主机/查看端/探针须配套更新**；CTest/allowlist **126/83**。最终原生相关 **18/18 PASS，288.70 秒**，Flutter 四文件 **146/146**、八文件 analyze、十二个原生目标及 Windows Release **365.0 秒通过**，中英文窄窗口已检查。本机窗口首轮标签悬停预检失败，单独复验 **21.20 秒 PASS**，B 解码 **18→339**；完整范围及首轮未定位问题见[恢复状态专题](display-recovery-status-2026-11-28.md)。下一项核对全拓扑恢复的外部修改保护和结果传播；真实驱动/服务、跨系统重启和物理/双机仍待，C02 未整体完成，未提交/推送。以下为此前各轮记录。

2026-11-28 C02 临时模式与全拓扑恢复已接入共同占用：活动/待恢复模式与隐私/虚拟显示操作双向互斥，不同输出模式仍可并行，父进程退出后的守护继续保留占用；自动虚拟显示准备和管理 CLI 同步接入。旧行为冲突基线失败后通过，定向 **3/3 PASS，3.02 秒**，九个原生目标及依赖守护、Windows Release **24.8 秒通过**；最终十四项相关回归 **14/14 PASS，273.87 秒**，见[恢复协调专题](display-recovery-coordination-2026-11-28.md)。协议 v82、CTest/allowlist **125/82**；下一项为待恢复状态前端展示，真实驱动/服务、物理/双机及跨系统重启仍待，未提交/推送。以下为此前各轮记录。

2026-11-28 C02 临时模式独立守护已接通：Win32 写入前要求原始/预期模式确认，父端退出或崩溃后独立恢复；输出跨进程占用阻止新主机接管未恢复基准，外部修改/换显卡放弃旧恢复。新增隔离进程 **12/12 场景通过**，模式层/守护扩展 **2/2 PASS**，原生目标和 Windows Release **76.5 秒通过**，最终相关十二项均有通过证据（首轮 11/12，修正测试查询权限后守护连续 3/3）；见[独立守护证据](display-mode-independent-guardian-2026-11-28.md)。协议 v82，CTest/allowlist **125/82**。下一项为模式守护与虚拟显示/隐私恢复的占用及执行顺序协调；磁盘跨重启、真实驱动/服务和物理/双机仍待，未提交/推送。

2026-11-28 C02 离开连接后的模式恢复已接入监听主机：驱动拒绝不再丢弃原快照，空闲时仍重试；新控制连接不能覆盖旧连接或待恢复输出的模式，其他输出可继续使用。主机状态可读待恢复数量/错误，正常停机追加两秒调度预算，持续失败不虚报成功。两组失败基线修复后新增 **10/10 场景通过**，六原生目标及 Windows Release **92.3 秒通过**，最终原生相关 **11/11 PASS，272.48 秒**，见[离开连接恢复记录](display-mode-departed-recovery-2026-11-28.md)。协议 v82、CTest/allowlist 124/81；下一项为进程退出/崩溃后独立恢复及与虚拟显示恢复的顺序协调。内存队列不等于跨进程恢复，物理/双机与 C02 整体验收仍待；H01/查看端关闭路径保持原分工，未提交/推送。

2026-11-28 C02 主机模式恢复整链已补：注入系统模式边界，真实 HostServer/QUIC 复现并修复恢复失败仍切屏、订阅移除旧输出未先恢复两处问题。恢复后重新核对目标身份/几何，拒绝过期准备资源；保留输出不恢复，清空订阅先恢复，回滚失败可在后续选择时重试。有效七组基线 **5 PASS / 2 FAIL**，扩展专项 **11/11 场景通过**；最终原生相关 **11/11 PASS，246.98 秒**，Windows Release **70.5 秒通过**。详见[主机恢复整链](host-display-mode-recovery-2026-11-28.md)。协议 v82、CTest/allowlist **124/81**。下一项处理会话退出恢复失败的后续义务，再核对多连接模式协调；真实模式/物理设备/双机仍待，H01/关闭路径保持原分工，未提交/推送。下方“整链注入待做”为此前阶段记录。

2026-11-28 C02 临时分辨率模式层已补目标/外部改动保护：保存与恢复核对设备名、显卡、旋转及有效布局字段；恢复成功释放旧基准，外部修改停止恢复，驱动/读取失败保留恢复义务。修复竖屏宽高重复交换及系统写入后读回失败遗漏回滚。新增真实模式代码/内存 OS 边界回归，旧行为 **21 条失败断言**修复后零失败；最终原生相关 **10/10 PASS，225.98 秒**，Windows Release **37.5 秒通过**。证据见[模式恢复记录](display-mode-ownership-2026-11-28.md)。协议仍为 **v82**，CTest/allowlist **123/80**。下一项补主机跨输出恢复失败及可注入模式后端整链；真实模式/物理设备/双机仍待，H01/关闭路径保持原分工，未提交/推送。

2026-11-28 C02 手动选屏/关闭跟随顺序已补齐：切屏、多屏和独立窗口选择等待对应主机关闭确认，迟到通知不能替代命令回执；拒绝、超时、新选择、撤权、拓扑/连接变化均不继续旧操作。原生相关 **7/7 PASS（51.42 秒）**，Flutter **198/198**、最后方法返回先后 **2/2**、analyze 及最终 Release 通过；实际窗口 **21.29 秒 PASS**，B 解码 **20→332**。详见[执行顺序记录](display-follow-selection-order-2026-11-28.md)。协议保持 **v82**。下一项核对临时分辨率恢复的目标身份、人工改动及失败清理；C02 未整体完成，H01/关闭路径保持原分工，双机后置，未提交/推送。

2026-11-28 C02 拓扑版本与旧索引请求保护完成本机回归：屏幕重排、布局变化或同名输出更换显卡后，切屏/模式查询/分辨率/多流订阅拒绝旧版本；采集初始化后提交前再次核对，旧模式缓存和异步菜单失效。**当前协议 v82，原生主控/被控及探针须成套更新，不能混用 v79/v80/v81**。最终原生 **11/11 PASS，228.99 秒**、Flutter **162/162**、相关 analyze 和 Release 通过；配套实际窗口 **21.19 秒 PASS**，B 解码 **16→337**。完整证据见[拓扑版本记录](display-topology-request-boundaries-2026-11-28.md)。下一步处理手动切屏与关闭跟随的跨命令顺序和迟到主动通知；跨连接设备身份、物理设备/双机仍待，C02 未整体完成。H01/关闭路径保持原分工，未提交/推送。以下 v81/v80 条目为历史阶段。

2026-11-28 C02 分辨率/模式列表/跟随请求关联完成本机回归：三类命令按编号返回到原界面请求，过滤旧、重复及错误目标回执；快速跟随开关保留最新意图，本地发送失败保留主机最后确认的状态。**当前协议 v81，原生主控/被控及探针须成套更新，不能混用 v79/v80**。原生相关 **10/10 PASS**，最后修复后重跑其中 **6/6 PASS（48.99 秒）**；Flutter **154/154**、相关 analyze 和最终 Release 通过；实际双标签独立窗口 **19.73 秒 PASS**，B 解码 **17→319**。证据与边界见[本轮记录](display-mode-follow-correlation-2026-11-28.md)。下一步为拓扑稳定身份/缓存失效及切屏与跟随的执行顺序，C02 未整体完成；H01/关闭路径和物理/双机仍按原分工，未提交/推送。以下 v80 条目保留为历史阶段。

2026-11-28 切屏关联集成收尾：v80 配套主机/探针重建后，实际双标签独立屏幕窗口 **20.38 秒 PASS**，B 持续解码 **21→351**，全屏、拓扑/DPI、工作区和窗口状态字段均通过。证据 `build/native-runtime-20261128-142809-ebd9282b/`；完整范围见[切屏专题](display-switch-request-correlation-2026-11-28.md)。下一步为分辨率/跟随回执关联及拓扑归属，未提交/推送。

2026-11-28 C02 切屏回执关联完成：请求编号贯穿 Flutter、原生队列、QUIC 和主机回执，连续选择/同索引重选的旧成功、拒绝、重复及自动跟随事件不再完成当前选择；停止重连清除旧状态。协议 **v80，主控/被控及原生工具须配套升级，不能混用 v79**。有效旧行为基线为原生迟到回执断言失败、Dart **4/4 FAIL**；最终原生 **7/7 PASS，218.27 秒**、Flutter 显示 **146/146 + 新增成功场景 1/1 PASS**、最终 Flutter analyze 无问题、Release **306.9 秒通过**。完整证据/集成结果见[切屏关联记录](display-switch-request-correlation-2026-11-28.md)。下一步核对分辨率/跟随各自回执与拓扑归属；H01/关闭路径保持原分工，未提交/推送。

2026-11-28 显示边界最终集成：复验定位独立窗口最大化/最小化被父标签可见性同步恢复的问题，改为保持当前状态显示；原生新增 **6 条失败断言**修复后相关 **6/6 PASS，1.23 秒**，重建 Release 后实际窗口 **24.19 秒 PASS**。完整失败过程和证据见[显示边界专题](display-control-session-boundaries-2026-11-28.md)。本项更新此前“普通窗口状态保持”的验收边界；关闭处理/H01 未改，未提交/推送。

2026-11-28 C02 显示操作会话边界已修复：旧菜单/异步回执不能操作替换或重连后的会话，分辨率选择绑定原输出，独立窗口等待状态按请求隔离；模式列表重试随连接重置，订阅等待中的连续操作保留已接受布局。有效基线 **9 PASS / 51 FAIL**；相关八文件 **182/182 PASS**，最后补齐忙碌场景后显示七文件 **142/142 PASS，50 秒**，analyze 无问题、最终 Release **41.5 秒通过**。实现、失败分类及实际窗口证据见[显示边界记录](display-control-session-boundaries-2026-11-28.md)。下一步核对原生显示队列/主机回执与拓扑变化关联；物理设备、双机、历史关闭问题仍待。H01/原生关闭路径未改，未提交/推送。

2026-11-28 C02 普通独立窗口工作区恢复补齐：自动映射落入多屏空洞或标题栏不可达时就近迁回可用工作区，保留可操作的跨屏布局；旧保存位置恢复时尽量保留尺寸且不写偏好，单屏自动布局避开任务栏。显示变化/工作区通知接线及最大化/最小化保持完成本机验收。原生 **6/6 PASS，0.76 秒**（含 **861 个几何组合**），最终 Release **13.5 秒通过**，实际窗口联动 **20.34 秒 PASS**，见[工作区记录](display-workarea-recovery-2026-11-28.md)。下一步核对显示控制状态/失败恢复；物理拓扑、双机和关闭路径遗留问题仍待，未提交/推送。

2026-11-28 C02 全屏拓扑/DPI 恢复接线完成：显示变化后保持显示器完整边界，隐藏/最小化保持，独立屏幕普通布局不覆盖全屏；进入全屏期间嵌套尺寸变化的确定性失败已修复，DPI 变化后标签栏重新布局。原生 **6/6 PASS，0.75 秒**，Windows Release **41.6 秒通过**，实际双标签/独立屏幕消息验收连续 **3/3 轮 PASS**（20.05/20.43/18.43 秒）。证据及失败分类见[全屏拓扑记录](fullscreen-topology-recovery-2026-11-28.md)。物理热插拔/混合 DPI、全屏关闭后持久化位置仍待；下一项检查不规则显示布局下的普通窗口可见性。未提交/推送。

2026-11-28 C02/C03 全屏窗口归属修复：嵌入标签统一控制顶层容器并共享实际状态，独立屏幕窗口单独全屏；退出恢复正常/最大化位置。独立窗口按钮同步状态、提示和异常处理。旧 Release 点击全屏后容器仍为 1200×780 的失败已复现；修复后原生 **5/5**、Flutter **23/23**、analyze 通过，Windows Release **72.1 秒通过**，实际双标签/独立屏幕联动 **17.34 秒 PASS**。见[全屏记录](fullscreen-window-ownership-2026-11-28.md)。CTest 117、allowlist 74；拓扑/DPI、全屏关闭后位置持久化和物理验收仍待，关闭路径/H01 未改，未提交/推送。

2026-11-28 C03 共享采集恢复已补齐：本地采集代次让所有连接的私有队列随底层中断失效；覆盖恢复发生在取包前/后时拒绝旧包、保留新首包，过期队列在有界读取内继续排空。新增失败基线 13 条断言，修复后五个共享恢复场景、代次发布及关联原生 **14/14 PASS，63.22 秒**，Windows Release **94.2 秒通过**。实现和边界见[共享采集恢复记录](shared-audio-capture-recovery-2026-11-28.md)；真实热插拔/声学与双机仍待，未提交/推送。

2026-11-28 C03 采集恢复边界已修复：麦克风/系统声音在设备关闭及明确采集不连续时清除未编码 Opus 半包和待发送队列，保留编码配置与预测状态，新输入重新建立采集时间线。失败基线 20 条断言，修复后独立 payload 对照、丢包计数和关联原生 **14/14 PASS，63.70 秒**，Windows Release **92.7 秒通过**；见[采集恢复边界记录](audio-capture-boundaries-2026-11-28.md)。真实驱动热插拔/听感与双机仍待，未提交/推送。

2026-11-28 采集时间修复最终集成：实际双标签合成音频/awake lease **11.19 秒 PASS**，增量 Release 构建和 diff 检查通过。证据 `build/native-runtime-20261128-120311-cd8dd562/`，见[采集时间记录](audio-capture-timing-2026-11-28.md)。与下述十二项原生回归分开记录窗口集成/时间换算/合成 DSP；真实设备采集和声学效果仍待，未提交/推送。

2026-11-28 C03 采集时间对齐已接入：麦克风/loopback 保留 WASAPI 首帧 QPC 时间并补偿重采样历史，DSP 按采集时刻读取参考，时间跳变清除旧部分帧，timestamp-error 保留兼容回退。新增延迟采集回归修复前 7 条失败，修复后 480/317 分块与逻辑 oracle 逐样本一致，ERLE **27.29/27.28 dB**、按相同缓冲对齐的双讲相关性均 **0.999**。实际 QPC 和 44.1/96→48 kHz 重采样检查通过（最大时间误差 11 μs）；最终原生 **12/12 PASS，62.60 秒**，Release **106.0 秒通过**。CTest 116、安全 allowlist 74，详见[采集时间记录](audio-capture-timing-2026-11-28.md)。真实采集驱动/声学/热插拔和双机仍待，未提交/推送。

2026-11-28 播放参考最终集成：实际双标签合成音频/awake lease **10.78 秒 PASS**，Release 增量构建及 diff 检查通过。证据 `build/native-runtime-20261128-114355-c3504c98/`，见[播放参考记录](viewer-playback-reference-2026-11-28.md)。与下述十项原生回归分别覆盖窗口集成、参考接线和合成 DSP；真实设备/听感仍待，未提交/推送。

2026-11-28 C03 查看端 AEC 参考修复：系统声音改由端点实际播放回调供给参考，语音播放器补齐相同接线；两路共享时间轴且分别管理引用，静音/失效/结束一路不清除另一路，旧播放器回调拒绝。另去掉与 audible timestamp 重复的默认 120 ms 补偿；20 ms 合成回声 ERLE 从 0.03 提高到 **27.29 dB**、双讲相关性从 0.776 到 **0.994**。参考五场景修复前 22 失败、时序回归 2 失败；最终相关原生 **10/10 PASS，63.83 秒**，Windows Release **115.9 秒通过**。CTest 115 项、安全 allowlist 74，详见[播放参考记录](viewer-playback-reference-2026-11-28.md)。合成信号不代替物理音质/采集时序验收；未提交/推送。

2026-11-28 C03 语音输出跟随完成本机回归：无系统声音时预选、通话中切换、慢初始化替换及失败同设备重试已接通；本地播放失败保留通话，主/子窗口显示故障并提供长按恢复和点击结束。新增实际输出/播放状态与诊断，系统静音不影响语音。Flutter **123/123**、本地化 **7/7**、五项既有原生回归通过；新增九场景语音专项修正异步测试断言后连续 **3/3 轮 PASS**。analyze/Release（86.2 秒）及实际双标签音频/awake lease（**10.90 秒**）通过。CTest 114 项，安全 allowlist 74；失败基线、时序修正和证据见[语音输出记录](voice-output-following-2026-11-28.md)。下方旧“语音输出跟随待核对”已由本项更新；物理设备/音质、应用互通和双机仍待，未提交/推送。

2026-11-28 设备恢复集成收尾：最终 Release 构建及实际双标签合成音频/awake lease **10.99 秒 PASS**，证据 `build/native-runtime-20261128-111210-7835bb95/`。与下文原生五项/Flutter 105 项分别证明集成及故障恢复范围。下一项为语音独立播放器的输出跟随；物理设备/音质及双机仍待，详见[恢复记录](audio-device-recovery-2026-11-28.md)。未提交/推送。

2026-11-28 C03 设备选择/播放恢复：已修复慢麦克风旧配置启动及旧失败取消新选择，输出失败后无需重连即可通过选择/重试设备恢复，静音偏好随恢复保留。主/子窗口播放失败时仍可打开设备菜单；停止后拒绝设备、处理及静音旧命令。Flutter **105/105**、原生 **5/5 PASS，38.56 秒**，analyze 和 Windows Release（78.3 秒）通过。CTest 当前 113，已审核非破坏性 allowlist 74；范围见[音频设备恢复记录](audio-device-recovery-2026-11-28.md)。真实设备/音质和双机仍待，未提交/推送。

2026-11-28 C03 原生媒体生命周期已补齐：停止/取消/重开绑定请求代次，初始化返回和启动前复查授权与连接；传输层保留麦克风撤权计数，快速恢复权限不恢复旧请求；连接结束清除授权及语音活动。十二场景零失败，六项定向 CTest **6/6 PASS，36.37 秒**，Windows Release **125.3 秒通过**，实际双标签音频/租约 **10.44 秒 PASS**。CTest 当前 111 项，已审核非破坏性 allowlist 仍为 74。详见[原生媒体记录](native-media-lifecycle-2026-11-28.md)；真实音质/设备、物理显示/电源、双机及历史标签关闭退出仍待，未提交/推送。

2026-11-28 C03 媒体设置并发补齐：AEC/降噪菜单现仅提交所选字段，原生在锁内合并并以单个原子位图供采集线程读取，消除另一窗口未轮询修改被覆盖的窗口；双字段旧调用兼容，空更新拒绝。新增菜单失败基线 **4/4 FAIL**；修复后相关 Flutter **101/101**、原生 **3/3 PASS**，含 64 轮并发更新与 7,859 次一致快照。analyze/Release 构建通过，双标签音频/租约 **10.83 秒 PASS**，详见[媒体控制记录](media-control-session-boundaries-2026-11-28.md)。真实音质/设备/双机仍待，未提交/推送。

2026-11-28 C03 媒体控制归属：修复旧设备菜单/回调在换连接、同主机重连及慢 stop 期间操作当前会话，旧设备枚举/失败提示污染新会话，以及 AEC 菜单覆盖另一窗口降噪修改的问题；子窗口补列表返回/确认时的关闭与权限检查。有效基线主窗口 **10 PASS /20 FAIL**、子窗口 **3 PASS /6 FAIL**；最终相关 **132/132**、补充 **4/4 PASS**，analyze 无问题。Release 构建及双标签合成音频/租约隔离 **11.11 秒 PASS**，详见[媒体控制记录](media-control-session-boundaries-2026-11-28.md)。真实音质/AEC/设备切换与双机仍待，未提交/推送。

2026-11-28 UIA 前台异常已复现为验收时序问题：新建按钮获焦时短暂成为前台，未干预即恢复宿主/正确焦点。脚本现仅在 UIA 调用后允许精确子控件最多 500ms 过渡，连续两次稳定后继续；其他窗口和普通导航仍严格检查。模拟拒绝/超时回归 **11/11 PASS**，实际 8 轮/32 次切换及输入法/输入/录制隔离组合 **47.73 秒 PASS**，运行中再次捕获并正确等待该瞬态；Release 构建通过。详见[UIA 焦点记录](header-uia-focus-settling-2026-11-28.md)。本轮仅改验收脚本及文档，历史关闭退出根因、真实设备/应用及双机仍待，未提交/推送。以下“UIA 未定位”是此前阶段记录。

2026-11-28 C04 特殊组合键归属：修复等待键盘状态/逐个发送期间换连接、关闭再恢复控制/权限或转入聊天后仍继续发送，以及部分发送失败后仍发送后续键的问题；操作绑定连接/输入代次，失败释放当前输入，旧完成不影响新操作，阻止组合交错。另拒绝连接替换后的旧菜单选择。修复前正常四项通过而延迟/失败 11 项失败；最终专项 **22/22**、菜单相关 **66/66 PASS**（前批相关 107/107），analyze/Go vet 通过。新增 `-SpecialKeys` 和原始 trace 独立校验；最终 Release 构建及特殊键/输入法/发送文本/多标签组合 **53.84 秒 PASS**，主机 dry-run。新校验器 BOM 问题已修复并通过 9 子项，先前标签 UIA 前台异常仍未定位；全部证据见[特殊组合键记录](special-keys-session-boundaries-2026-11-28.md)。本轮未提交/推送。

2026-11-28 C04 输入保护后续：修复目标替换时旧 `stop` 未完成、迟到模式回执重新开启捕获，以及模式回执抢走聊天草稿焦点的问题。替换/重连立即释放输入并撤销捕获；模式菜单发起时恢复画面焦点，返回只遵守当前焦点。新增五项含正常菜单恢复；键盘专项 **15/15**、相关 Flutter **65/65 PASS**，analyze 与 Release 构建通过。实际窗口输入法/发送文本/多标签输入与录制隔离组合 **43.62 秒 PASS**，主机 dry-run；证据 `build/native-runtime-20261128-093733-cd392f93/run-1021632014/`，详见[键盘边界记录](keyboard-mode-session-boundaries-2026-11-28.md)。未提交/推送，实际设备/应用与双机验收仍待。

2026-11-28 C04 键盘模式异步归属修复：换目标或同主机重连后，旧成功/失败回执不再修改当前偏好、显示旧错误或恢复捕获；旧请求也不能阻塞新连接或提前结束新请求的等待。目标切换会恢复该设备保存的模式。可控延迟回归修复前 **2 PASS / 8 FAIL**，修复后专项 **10/10**，相关 Flutter **49/49 PASS**、analyze 无问题。当前源码 Release 构建通过（Flutter 33.2 秒），实际窗口输入法/发送文本/多标签输入及录制隔离组合 **47.79 秒 PASS**，主机 dry-run。证据见[键盘模式归属记录](keyboard-mode-session-boundaries-2026-11-28.md)。未提交/推送。

2026-11-28 C04 组合复验收尾：设置归属修复后，主机/探针及 Flutter Windows Release 构建通过（Flutter 32.7 秒）；实际窗口 `-LocalIme -SendText` 连同多标签输入/录制隔离 **42.46 秒 PASS**，主机保持 dry-run。证据 `build/native-runtime-20261128-091548-1a89e3b9/run-1917339859/`，详见[设置归属记录](session-view-preferences-2026-11-28.md)。本轮没有全量发布门禁、物理触控板、用户剪贴板互通或双机验收，未提交/推送。

2026-11-28 C04 设置对话框归属修复：触控板速度固定打开时的偏好键/身份代次，拒绝换目标及 A→B→A 后的旧确认；工具栏按连接身份代次重建，关闭旧 `stop` 尚未结束时缩放对话框写入新目标的窗口。新增设置回归 10/10，相关 Flutter **101/101 PASS**，analyze 无问题；详细复现、日志和边界见[设置归属记录](session-view-preferences-2026-11-28.md)。本轮未提交/推送。

2026-11-28 C04 触控板边界修复：窗口失活、显示表面/缩放或标注/控制状态变化会取消旧双指手势；后台开始的手势不能在恢复后继续，后台悬停也不能重启边缘滚动。另修复主会话/独立显示/子窗口的双指平移遗漏“反转滚轮”设置，捏合方向保持不变。修复前分别 5 项新边界与 2 项方向集成失败；最终相关 Flutter **58/58 PASS**，analyze 无问题，证据见[触控板记录](trackpad-gesture-boundaries-2026-11-28.md)。物理触控板、实际应用互通及双机最终效果仍待，未提交/推送。

2026-11-28 C04 剪贴板写入失败保护：复现多格式准备失败仍清空旧剪贴板并返回成功的问题，已改为任一原生格式分配/锁定/转换/注册失败均拒绝发布、释放暂存句柄并保留旧内容。新增真实写入器/fake Win32 所有权回归，修复前 **2/2 FAIL**，修复后两项及 `clipboard_async` 共 **3 项 PASS**；实际私有窗口站项因权限错误 5 **Skipped**。主机/探针及 Flutter Windows Release 构建通过，详见[剪贴板写入记录](clipboard-write-failure-2026-11-28.md)。CTest 总数 110、安全 allowlist 74，本轮未运行全部项目；真实应用间互通仍待。未提交/推送。

2026-11-28 C04 发送文本会话边界已修复：对话框打开/确认均检查输入权限及连接代次，控制关闭、主机撤权、更换连接和同主机重连后的旧草稿拒绝发送并保留；原生桥接入共享会话的焦点/代次/权限及持键释放检查。相关 Flutter **17/17 PASS**、analyze 与 Go vet 通过；真实窗口 `-SendText` 正式复验 **36.96 秒 PASS**，Go 独立核对主机 dry-run trace，确认预览/取消无按键，中文、emoji、换行和首尾空格准确发送。证据与复跑入口见[发送文本验收](send-text-acceptance-2026-11-28.md)。实际系统剪贴板和应用互通、双机目标应用最终效果仍待；未提交/推送，未重跑全量发布门禁。下方同日“下一步发送文本”是本项完成前的阶段记录。

2026-11-28 C04 本地输入法专项 **37.20 秒 PASS**：新增显式 `-LocalIme` 入口，在真实 Flutter→QUIC→host dry-run 链路验证快速文字/Enter 顺序、中文/emoji Unicode、德语位置/AltGr/死键、真实中文组合确认与失焦取消，12/12 场景通过，无额外非修饰物理按键；原输入布局和 IME 状态恢复通过。普通标签导航、持键释放、后台拒绝和录制隔离同时通过。最终证据 `build/native-runtime-20261128-083824-5b076915/run-3223757081/`，详见[输入法专题](local-keyboard-ime-2026-11-09.md)。前轮在 IME 已完成后的新建按钮焦点检查曾失去前台，综合 FAIL；补充诊断后未复现，原因未知，失败证据保留。本轮新增验收脚本与接线，未改输入法产品逻辑；真实双机应用效果、其他输入法/候选位置/安全桌面仍待。下一步继续 C04 剪贴板按键发送及真实应用互通；本轮未提交/推送。

2026-11-28 C04 修复后快捷键复验 **10.29 秒 PASS**：Ctrl+F7 控制开关、Ctrl+F8 本地统计、关闭控制后拒绝普通输入及关闭捕获后的 Flutter 快捷键回退均通过。证据 `build/native-runtime-20261128-082028-289af188/acceptance.log`。本轮只有受影响的 Release 构建、键盘 CTest、输入综合与快捷键专项；未运行全量发布门禁，未提交/推送。

2026-11-28 C04 Legacy 实际发送缺陷修复：真实 Flutter loopback 复现传统按键模式下 B down/up 丢失；原生钩子只把 `Key` 交给发送回调，遗漏已经由状态机产生的 `LegacyKey`。现两类键共用发送及失败释放路径。Release 构建、`keyboard` CTest **1/1 PASS**；补强后的输入综合 **30.68 秒 PASS**，覆盖 Legacy 普通 B、三种模式正反 Ctrl+Tab 六项、物理/Legacy 持键转到本地标签栏时的提前释放、回到物理模式及原后台输入/录制隔离。修复前 FAIL 和最终 JSON/trace 见[Legacy 专题](keyboard-legacy-mode-2026-11-10.md)。全部主机输入为 dry-run，真实输入法文本、双机目标应用与物理设备仍待验收。

2026-11-28 本轮收尾复验：普通 `-Flutter -MultiWindow` **55.76 秒 PASS**，确认本轮 Ctrl+Tab 修复后，单标签/失活边界、UIA/焦点遍历、三轮关闭重连及精确断开保持正常，兄弟连接未受影响。证据 `build/native-runtime-20261128-081037-449a7ba7/acceptance.log`；与下方输入 dry-run 的 **26.58 秒 PASS** 共同构成本轮定向验证。未运行全量发布门禁，未提交或推送。

2026-11-28 C03 本轮输入边界修复：远端画面拥有键盘时，Ctrl+Tab/Ctrl+Shift+Tab 保留远端语义，修复本地输入法模式错误切换本地标签；从标签或“新建连接”按钮切换会话时保留栏内焦点。Windows Release 构建及输入隔离综合 **26.58 秒 PASS**，远端 physical/local 两方向 4 项与本地栏两入口/两方向 4 项均通过，后者主机新增按键为 0；held-A 释放、后台鼠标拒绝、录制隔离通过。另修正 Go 验收把后续重新激活会话的鼠标事件误归入隐藏探针的区间错误，保留零后台输入及释放顺序要求。修复前失败、代码范围和最终证据见[多标签记录](multi-session-tabs-design-2026-11-21.md)。

真实屏幕阅读器仍未验收：官方 NVDA 便携创建在本机 Low Integrity 环境中调用 `ChangeWindowMessageFilter` 返回 WinError 5，未生成可用便携程序；启动器 exit 0 不计通过。日志与环境证据保存在 `build/screen-reader-tools/`，未改安全标签或系统设置。后续继续 C04 键盘/输入法边界的非破坏性验收，屏幕阅读器待合适环境补验；11-22 历史关闭退出根因、关闭辅助技术入口及物理/双机验收保留未完成。以下旧“下一步检查远端 Ctrl+Tab/屏幕阅读器”段落为阶段历史，以本轮结果为准。

2026-11-28 C03 快捷键边界最新结果：已修复单标签 Ctrl+Tab repeat 被吞及失活后旧 key-up 状态残留。状态现由标签宿主持有，同步失活时清理，只消费成功切换后属于本次手势的重复/释放。真实单标签正反向透传、双标签持键离开再返回、随后新快捷键和原 UIA/焦点桥接/三轮关闭重连综合 **55.81 秒 PASS**；Windows Release 构建通过，普通 Tab 导航/远端输入 dry-run 隔离复验 **21.30 秒 PASS**。证据见[多标签记录](multi-session-tabs-design-2026-11-21.md)。下一步推进屏幕阅读器播报与体验；历史关闭退出、关闭辅助技术入口和物理/双机仍待。旧快捷键缺口已由本段关闭，以下同日段落保留阶段历史。

2026-11-28 C03 最新进展：已接通 Flutter 本地控件首尾与原生标签/新建连接的双向焦点边界，保留嵌套 scope 和远端画面 Tab 处理，补齐不支持原生接口时的循环回退及迟到回执保护。定向 Flutter **26/26 PASS**、analyze 无问题、Windows Release 构建通过；真实多窗口边界/三轮关闭重连综合验收 **55.97 秒 PASS**。开启控制的 host dry-run 验收 **22.03 秒 PASS**：本地导航及内容边界返回期间主机按键数 **2→2**，前后 B 和远端 Tab down/up 正常，held-A 释放、后台指针拒绝和录制隔离同时通过。证据见[多标签记录](multi-session-tabs-design-2026-11-21.md)。下一步补强旧 Ctrl+Tab 的单标签 repeat 与失活 key-up 清理边界，再推进屏幕阅读器体验；关闭辅助技术入口、11-22 历史退出根因及物理/双机验收仍待。下方同日较早 C03 段落是阶段记录，焦点桥接和输入隔离已由本段更新。

2026-11-28 C03 键盘焦点与原生标签栏遍历：已修复方向键切换后焦点离开标签的问题并增加焦点框；继续接通原生标签→新建按钮→会话内容及 Shift+Tab 反向路径。移入内容前等待导航按键全部释放，抑制重复移动，宿主失活时取消待转移。真实 UIA/按键和 runner trace 验证本地焦点及 5 个 Tab/2 个 Shift key-up 消费；普通 Flutter 内容 Tab 未被原生导航处理器拦截。Flutter Release 多窗口综合回归 **55.90 秒 PASS**，含三轮关闭/重连和精确断开。证据见[多标签记录](multi-session-tabs-design-2026-11-21.md)。仍需 Flutter 本地控件返回原生标签栏的遍历入口、控制开启时的 host dry-run 输入帧验证及屏幕阅读器体验；关闭辅助技术入口和 11-22 历史退出根因保留，双机后置。

2026-11-28 C03 UIA 基础操作完成验收：真实 UIA 可读取两个长标签的完整名称与稳定序号，识别唯一选中项，`Select()` 往返时实际可见会话 HWND 同步切换；`新建连接` 的具名按钮支持 `Invoke()`，首页进入前台且两会话保留。验收脚本显式注册标准控件代理，解决 PowerShell 将原生标签误识别为空 Pane 的问题；无需修改标签实现或程序清单。Flutter Release 重建及 `-MultiWindow` 综合 loopback **50.74 秒 PASS**，含快捷键、三轮关闭/重连和精确断开。证据与范围见[多标签记录](multi-session-tabs-design-2026-11-21.md)。屏幕阅读器、焦点/事件、完整键盘遍历和关闭入口仍待；历史关闭退出根因未定位，关闭路径未改，双机继续后置。

2026-11-28 H01 manager IPC→HostServer Capture RPC 故障与失败响应校验：manager pipe 使用 request-correlated `ManagerCaptureFrameResult`（单字节成功/失败）；成功后才发送 PNG chunks，失败则 parent fail-closed 并执行既有 cleanup。callback 的具体错误不跨 IPC 返回，避免将 elevated child 诊断直接暴露给远端 viewer；HostServer 收到稳定通用 capture failure。集成 child 在 Capture RPC 失败后注入 cleanup 首次拒绝、第二次抛异常、第三次成功；内部断言重试及撤权，parent 验证 viewer `Failed`、Ready gate 关闭、child 退出及共享 H264 保留。另加入对抗性本机 manager peer，返回 request ID 不匹配的成功 result；parent 拒绝该回执、关闭 pipe 并撤销 forwarding gate。Release `chast-host-parity-test` 构建成功；`portable_helper_elevation --repeat until-fail:3` **3/3 PASS（总计 153.78 秒，单轮 51.21、51.37、51.20 秒）**。只覆盖普通隔离进程与合成 loopback，不是 UAC/签名 SYSTEM helper、SCM/ProgramData 或真实桌面验收；不改变 publisher pin 和输入 grant 的 fail-closed 边界。

2026-11-28 C03 关闭历史问题复查：以当前 Release Flutter 重跑 20 轮真实窗口关闭/重连 loopback，**20/20 PASS（220.94 秒）**；trace 有 20 组 close/post/prune，无窗口集归零、宿主销毁或消息循环 quit/error，精确断开收尾通过。未复现 11-22 进程退出，历史根因仍未定位，不据此宣称关闭问题已修复；未改关闭逻辑。证据和边界见[多连接标签记录](multi-session-tabs-design-2026-11-21.md)。

2026-11-28 C03 合成显示/音频/保活复验：本机只枚举一台 2560×1440 显示器，故不改 OS 拓扑；loopback 合成两逻辑显示器 Flutter `-MultiWindowDisplay` 连续两次通过（用例 11.60/11.22 秒），验证显示子窗口跟随父标签，断开 A 只关闭 A 子窗口而 B 保持可见、streaming 和解码（20→142 帧）。`-MultiWindowAudio` **11.11 秒 PASS**：两 Flutter 标签合成音频静音隔离并持续解码（A 35→794、B 119→628），首断释放目标临时电源请求且兄弟保留、末断释放最终租约。测试 fixture 补充长标签名以触发裁切 tooltip 断言；不代表物理多屏、真实音频设备或 OS 电源硬件验收。证据：`build/native-runtime-20261128-052301-636dc077/flutter-display-window-415474338/flutter-display-window-lifecycle.json`、`build/native-runtime-20261128-052211-53f5e817/flutter-tab-audio-2764425202/flutter-tab-audio-isolation.json`、`flutter-tab-awake-lease-isolation.json`。

2026-11-28 C03 快捷键释放事件消息泵验收：runner 测试 trace 在 Ctrl+Tab/Ctrl+Shift+Tab key-up 被消费、跳过窗口派发前记录事件；loopback 自动化断言实际 WM_KEYUP 数为 **Tab=2、Ctrl=2、Shift=1**，并确认合成 previous-state `WM_KEYDOWN` repeat 不触发第二次切换。Release `session_tab_model` CTest **1/1 PASS**；Flutter Release `-MultiWindow` **50.81 秒 PASS**，三轮关闭/重连、兄弟连接保持和管理台精确断开通过。证据 `build/native-runtime-20261128-050943-1987f6a4/acceptance.log`、`build/native-runtime-20261128-050943-1987f6a4/run-440958544/flutter-session-tab-keyboard-navigation.json`、`build/native-runtime-20261128-050943-1987f6a4/run-440958544/session-tabs.tsv`。该 trace 证明本地窗口消息未继续派发，不代表双机输入、屏幕阅读器/完整 UIA 或物理显示矩阵；11-22 历史进程退出根因仍未知，关闭逻辑未改。

2026-11-28 C03 键盘导航补强复验：抑制 Ctrl+Tab 自动重复，防止按住快捷键时连续循环；切换成功后拦截本次 Tab/Ctrl/Shift key-up，避免释放键传到新选中的会话；应用失焦及释放目标离开标签宿主时清理待抑制状态。真实按键切换后，验收脚本向宿主注入带 previous-state 位的合成 `WM_KEYDOWN` repeat，断言没有第二次切换，随后实际 Ctrl+Shift+Tab 返回原标签。Release `session_tab_model` CTest **1/1 PASS**，Flutter Windows Release 构建成功（LNK4098/LNK4199 警告）；`-Flutter -MultiWindow` 真实 loopback **50.90 秒 PASS**，三轮关闭/重连、兄弟连接保持与管理台精确断开收尾通过。证据 `build/native-runtime-20261128-045853-e80a13db/acceptance.log` 和 `build/native-runtime-20261128-045853-e80a13db/run-3056614658/flutter-session-tab-keyboard-navigation.json`。仍只证明本机导航/合成 repeat，不代表双机输入、屏幕阅读器/完整 UIA 或物理显示矩阵；11-22 历史进程退出根因仍未知且关闭逻辑未改。

2026-11-28 C03 本机多标签键盘导航：加入仅在多会话容器前台时处理的 `Ctrl+Tab` / `Ctrl+Shift+Tab`，循环切换复用现有会话可见性与输入停用路径；其他窗口不拦截。模型 CTest **1/1 PASS**，Flutter Windows Release 构建成功；真实 Flutter Release loopback 多窗口综合验收 **51.05 秒 PASS**，快捷键往返后恰有一个会话窗口可见，随后三轮关闭/重连、兄弟连接保持及管理台精准断开也通过。证据 `build/native-runtime-20261128-044757-de7697a1/acceptance.log` 与 `build/native-runtime-20261128-044757-de7697a1/run-2737493943/flutter-session-tab-keyboard-navigation.json`。范围只是本机 viewer 标签导航，不等同于双机键盘输入或辅助技术/完整 UIA 验收；历史 11-22 标签关闭退出根因仍未定位，关闭路径未改。

2026-11-28 H01 manager capture result 负面协议补测：扩展认证隔离 manager peer，分别返回错误 request ID、非法状态字节及双字节 result payload；父端三种情形均拒绝帧、关闭 IPC 并撤销 forwarding gate。首轮测试发现新 child 参数未加入测试进程 dispatcher，修正后 Release `chast-host-parity-test` 构建通过，`portable_helper_authorization --repeat until-fail:3` **3/3 PASS（27.18 秒）**。这只加强本机 IPC 负面协议覆盖，不代表签名/SYSTEM/SCM/桌面验收。

2026-11-28 S02 管理台浏览器断开与原生恢复链复验：运行 `tools/test-native-runtime.ps1 -BuildDirectory build\root -Browser`，真实无头 Chrome 连接隔离 loopback 管理台，按目标 connection ID 确认并断开合成 QUIC 会话。`TestWindowsNativeRuntimeAcceptance` **155.42 秒 PASS**；目标签名缺席回执获接受、非目标连接保持 active；控制面回执不可用时断开仍完成，代理重启后上传已持久化回执；另覆盖主机崩溃后的 runtime 隔离、受管 3 个会话/第 4 个拒绝及撤回后本地 2 个会话/第 3 个拒绝。证据：`build/native-runtime-20261128-021744-fcfc4817/acceptance.log`，浏览器运行目录 `build/native-runtime-20261128-021744-fcfc4817/run-647202588/`。这是一机合成账号、真实本机进程与 loopback QUIC/API 的浏览器链路复验，不是双机/跨网、真实 SCM/UAC 或桌面输入验收。

2026-11-28 H01 HostServer shutdown 与在途 Capture RPC 排空回归：原有 shutdown 用例验证 HostServer 停止会取消活跃 per-viewer helper task；新增 1.5 秒隔离 Capture RPC barrier，先确认 capture 正在执行，再停止 HostServer，断言任务先被撤权，且 `stop()` 返回前在途 capture 已结束。启动期撤权用例同时验证模拟 launcher 仍阻塞时状态立即进入 `Cancelled`，launcher 返回后不交付 grant 且子进程退出。Release `chast-host-parity-test` 重建成功，更新后的 `portable_helper_elevation` **1/1 PASS（50.13 秒）**、`host_parity` **1/1 PASS（169.54 秒）**。隔离 fixture 使用 fake task/launcher；不证明真实 manager 的 UAC/SCM/journal cleanup 成功，也不触及 ProgramData 或真实桌面输入。

2026-11-28 H01 回归合入 reviewed-nondestructive CTest 复跑：`ctest --test-dir build/root -C Release -L reviewed_non_destructive --output-on-failure --parallel 4`，**72 项中 68 PASS、4 SKIP、0 FAIL**，总耗时 152.19 秒；其中更新后的 `portable_helper_elevation` 通过（33.65 秒），`host_parity` 通过（152.18 秒）。Skip 为 `clipboard_listener`、`clipboard_listener_startup`、`machine_state_security_untrusted_owner`（缺少 `SeRestorePrivilege`）和 `viewer_clipboard_native`（private clipboard station 权限）。仍是 reviewed allowlist 的本机非破坏性门禁，不覆盖真实 UAC、SCM/ProgramData、桌面输入或双机。

2026-11-28 非破坏性全量回归与断线资源释放修复：首轮 reviewed-nondestructive CTest 暴露 `host_parity` 的 `capture failure after admission releases the request` 失败。原因是 desktop capture 首帧等待循环在无可用 capturer 时没有观察 QUIC peer 关闭，已断线 viewer 的会话级 power request 可能一直保留到 30 秒首帧 deadline。现让该循环同时检查 `session_->peer_alive()`；聚焦 `--power` 回归通过，`host_parity` 全组通过（136 秒），72 项 reviewed-nondestructive CTest 为 **68 PASS、4 SKIP、0 FAIL**。4 个 Skip 是 clipboard listener 两项、需要 `SeRestorePrivilege` 的 untrusted-owner（error 1300）和无法创建 private clipboard station 的 native clipboard（error 5）。本轮没有触及 SCM/ProgramData/真实 UAC/桌面输入；该修复只处理已断线 peer 的首帧等待与资源释放，不改变 H01 授权范围。

2026-11-28 Release/Go/Flutter 广泛验证：完整 `cmake --build build/root --config Release -- /m` 全目标成功（有现存 LNK4098/LNK4199 链接警告）；`server` 模块以 `GOTOOLCHAIN=local`、`GOPROXY=off` 执行 `go test -mod=readonly ./...` 及 `go vet -mod=readonly ./...`，全部通过，未触发依赖下载或改写 go.mod。Flutter SDK 实际位于 `D:\flutter`（此前不在 PATH，故先前误判为缺失已更正）；`flutter analyze --no-pub` 无问题，`flutter test --no-pub` **881 tests pass**，`flutter build windows --no-pub --release` 成功生成 `app/build/windows/x64/runner/Release/chast_viewer.exe`（仍有现存 C4005/C4996 与 LNK4098/LNK4199 警告）。

2026-11-28 H01 per-viewer Capture RPC 故障回退回归：扩展隔离 helper task，在已有 VP9 capture stream 中注入下一次 Capture RPC 失败及错误原因；验证 host 把 `Failed` 和 reason 送回原 viewer、撤销并回收 helper task、停止 helper capture 源并恢复该 viewer 的共享 H264 stream/IDR。Release parity-test 重建成功；`portable_helper_elevation`（含高完整度 `--elevation` 组合）`--repeat until-fail:3` **3/3 PASS**。这是 fake helper 的 HostServer 生命周期/回退语义，不证明真实 manager IPC 故障、签名 SYSTEM child 或桌面恢复。

2026-11-28 H01 cleanup IPC ACK-loss 进程级故障注入：把 cleanup worker 共享的 request→journal recovery→ACK 事务边界抽为可测 helper；production path 仍在 peer 身份校验后调用它。新增隔离子进程经 generation-scoped Named Pipe 与父端互认证，使用真实受保护 `%TEMP%` journal 和 fake cleanup effect。父端等 child 已提交 released tombstone 后关闭 pipe，再放行 child 发送；child 正确报告 ACK 丢失，父端重读 tombstone，随后启动第二个 child 重放并收到成功 ACK，effect marker 仍只有一次。Release host/service/parity/lifecycle/security targets 构建成功；`portable_helper_elevation` CTest 三轮均 PASS；`portable_helper_lifecycle` 三轮复验也 PASS，包含“publisher pin 未配置时，在提权/文件操作前拒绝 staging”的门禁。上述只证明共享 IPC transaction 的跨进程 ACK-loss/持久 tombstone 幂等和缺 pin 失败关闭，不证明签名 SYSTEM cleanup child、真实桌面输入 API、ProgramData 或 SCM。真实发布证书/publisher pin 仍为空；键鼠授权继续 fail-closed。

2026-11-28 H01 非破坏性复验：Release `chast-host`、`chast-service`、parity、lifecycle-test 与 machine-state-security-test 构建成功；`portable_helper_lifecycle`、`portable_helper_authorization`、`portable_helper_manager_lifecycle`、`machine_state_security` 各连续 **3/3 PASS**。发现单独启动 `--elevation` 时默认 `%TEMP%` 下的受保护夹具/子目录创建返回 Access denied；现将该高完整性组合加入 `portable_helper_elevation` CTest，由 CMake 提供每测试隔离 `TEMP/TMP`，并列入 reviewed-nondestructive allowlist（72 项）；该 CTest **3/3 PASS**。四项基础 CTest 加该组合共 15 次执行通过；测试只用本机隔离目录、合成媒体和进程/Named Pipe，未安装或操作 SCM 服务、SYSTEM worker、ProgramData、防火墙、真实 UAC 或桌面输入。另单独运行 `machine_state_security_untrusted_owner`，CTest 按 Skip 返回；直接输出确认 `SeRestorePrivilege` 未分配/不可启用（error 1300），owner 迁移集成仍未被覆盖。真实发布证书/publisher pin 未提供，按 fail-closed 门禁暂停正向 staged launch；不安装/启动服务、不改防火墙或机器级状态。下一步外部前置仍是取得项目真实 Authenticode 证书，并在隔离管理员验收机执行签名 staged-launch/SCM 测试；在此之前仅继续可复现的隔离代码审计/测试，键鼠 grant 保持关闭。

2026-11-28 H01 same-handle hardening 与真实 recovery 扫描/清理验证：在 `machine_state_security` 的隔离、已保护临时目录中，旧按路径 hardener 于 `WRITE_OWNER` reopen 得到 `ERROR_SHARING_VIOLATION (32)`；新 handle-based hardener 成功。真实 ACL recovery writer/reader 写入、验证并解码 intent 和 record；生产 root enumerator 与 candidate selector 验证有效记录可选中、malformed intent 对应的真实 ACL record 不被读取或选中，并能将无目录/无 record 的 durable intent 作为恢复候选。对两个实际 Flush 的 `.intent.tmp` 执行清理时，只硬化/验证/删除无冲突 orphan，保留与 malformed intent 冲突者。Release security-test 构建通过；`machine_state_security` 连续 **3/3 PASS**。验证只涉及隔离 `%TEMP%`，不代表 ProgramData/SCM/SYSTEM 产品验收；untrusted-owner 子测试因缺少 `SeRestorePrivilege` 仍 skip。

2026-11-27 H01 recovery writer 安全硬化路径修复：new temp 事务句柄以 `FILE_SHARE_READ` 打开；原来按路径调用 `harden_machine_state_file` 会因 `WRITE_OWNER` reopen 在仍持有句柄时触发 sharing violation。现提供 handle-based harden API，在可信父目录下硬化同一个 no-follow handle，并补足 `WRITE_OWNER` 权限；写入仍按 Flush→hardening→原子 write-through rename→发布后 verify 排序。隔离 recovery fixture 用注入回调；真实 ACL writer/read 集成通过证据见 2026-11-28 记录。Release host/service/parity/lifecycle 构建通过；lifecycle 与 manager-lifecycle CTest 各重复 3 次 **6/6 PASS**，`git diff --check` 通过。真实 ProgramData/SCM/SYSTEM/UAC 尚未验收。

2026-11-27 H01 recovery fixture 冲突断言补强：隔离临时目录为第二个 instance 同时建立 canonical directory、真实 `recovery.dat` 和占用 `<id>.intent` 的目录条目；生产 enumerator/decoder 读取正常实例，candidate selector 证明 malformed intent 对应的 record 根本不会被读取或选中。孤立 orphan temp 经清理分类后实际从临时目录删除；与 malformed intent 同 ID 的 temp 保留。Release lifecycle/parity 目标构建通过；lifecycle 与 manager-lifecycle CTest 各重复 3 次，共 **6/6 PASS**，`git diff --check` 通过。ACL harden/verify 回调仍注入，未验证真实 ACL/ProgramData/SCM/SYSTEM，也未安装服务或触发 UAC。

2026-11-27 H01 staging intent 与清理幂等性（最新）：staging 已在实例目录创建前原子持久化 root-level `<instance-id>.intent`，随后写 `recovery.dat` 再复制/校验镜像；启动扫描可由 intent 恢复 intent-only、record 缺失实例，且与冲突 record 失败关闭。无目录/无最终 intent 的 stale `.intent.tmp` 才可清理，先尝试 harden→verify→remove；活动 writer sharing violation/删除失败保留 pending。实例内 `recovery.tmp` 也先硬化再验证清理。修复 image 删除后目录已并发消失时可能遗留 intent 的分支：只有复核目录确实不存在才删 intent；目录删除失败时保留 intent 与可恢复 record，供下一轮重试。服务停止检查现贯穿枚举、临时文件清理、恢复记录检查与 SCM 操作，每项操作完成后不再启动后续项。新增隔离注入回归覆盖候选状态、冲突/不可用 record、stale temp 硬化/清理顺序、失败重试及取消边界；真实隔离临时目录测试了生产 Win32 root enumerator，并通过注入安全策略回调实际写/Flush/rename/read/decode intent 文件、目标冲突不覆盖和硬化失败不发布。后者不是实际 ACL/owner/DACL 验证；未扫描真实 ProgramData。Release 四目标构建通过；`portable_helper_lifecycle` 与 `portable_helper_manager_lifecycle` 各 `--repeat until-fail:3` **3/3 PASS**，`git diff --check` 通过。未触发 UAC、服务安装或双机测试。下一步按计划取得项目实际 publisher pin，并制定隔离管理员正向 staged launch/SCM 验收；键鼠 grant 继续 fail-closed。

2026-11-27 H01 grant 后启动失败及 ACK/退出等待恢复链路：追踪确认 staging 恢复记录绑定 elevated manager 的 PID/创建时间；grant 发出后 parent 关闭 pipe 会触发 manager 自己完成 bounded cleanup retry，manager 退出后 SYSTEM 服务清理残留。服务现启动扫描后每 30 秒重扫，精确身份仍存活的 manager 保留，退出后进入现有 Stop/删除流程；服务停止可中断扫描。`abort_start` 超时或 session 析构时，仍活的 manager 进程句柄会转交后台退出监视器；立即记录 pending PID，manager 退出后记录 exit code，监视器持有句柄至退出。Release `chast-service`、`chast-host`、parity 构建通过；隔离回归覆盖 grant 后启动断管、句柄转交及 Stop ACK 后延迟退出。Durable root intent 已关闭 intent/record 落盘前实例不可发现的窗口，见本文件最新记录；manager 永不退出时仍安全保留其记录且不强杀，hang 处置策略需在产品恢复/管理员验收中继续评估。publisher pin、真实 UAC/SCM/ProgramData 和桌面验收依旧待办。

2026-11-27 H01 清理重试与对象回收：修复 manager task 的 `State → session → revalidate callback → State` 强引用环；回调现在弱持有 State，后台清理仍持有其工作期间所需的状态。Stop NACK 后即使 HostServer 已释放任务，session、回调及进程句柄也能进入析构回收。manager 的退出清理改为最多三次尝试，失败间隔 100 ms，覆盖显式 Stop、host 断管及启动/数据面错误路径；失败和异常均可重试，只有清理成功才发送成功 ACK，持续失败保留失败语义。次数有上限，各次调用仍使用既有分层超时，不表示整个清理事务限时 10 秒。修复隔离测试 launcher 对局部模式参数的悬空引用，改为按值捕获模式。新增隔离多进程回归覆盖首次失败、第二次异常、第三次成功，断管后重试，持续失败三次、取消态错误与 observer、任务释放后回调对象回收；另用退出屏障验证 Stop ACK 不等于进程退出、重复等待不会重放已确认的清理。Release host/service/parity/lifecycle 四目标构建通过，三个相关 CTest **3/3 PASS**，隔离高完整性 `--elevation` 全组通过，`git diff --check` 通过。日志：`build/root/h01-cleanup-retry-ctest.log`、`build/root/test-env/h01-cleanup-retry-fb3f5b27698147f38873c8378b346a8d/elevation.log`。上述为合成媒体、普通隔离子进程及 Named Pipe，不代表真实 SCM/staging/journal 残留恢复；实际签名 pin 仍为空，真实产品验收和键鼠来源隔离依赖仍未关闭。下一步继续核查 grant 发送后启动失败/ACK 丢失的回收责任及主机退出后的恢复证据。

2026-11-27 H01 异步清理失败可观测性：复核发现 manager task 在撤权后异步 Stop 若失败，HostServer 可能已将终态取消任务释放，导致清理错误没有进入主机日志。现为 manager task 增加 cleanup-pending observer；失败时保留在 task reason 并由便携 host 的线程安全日志投递回 UI。隔离 manager 子进程通过 Stop NACK 注入验证 observer 和取消态 reason 都能看到失败。Release `chast-host`、`chast-host-parity-test` 构建成功，`portable_helper_manager_lifecycle` CTest **1/1 PASS**，`git diff --check` 通过。该切片只补失败可观测性，不证明真实 helper cleanup 成功，也未新增重试机制；失败后的持续恢复/重试仍需继续审查。未触及 UAC、SCM、SYSTEM、ProgramData 或桌面输入。

2026-11-27 H01 capture RPC 撤权竞态修复与验证：复核发现，viewer 权限撤权会在控制循环调用 manager task 的同步 `cancel()`；若 Capture RPC 正在占用 session mutex，控制循环可能等待该 RPC 最长 5 秒，再同步等待 Stop/manager exit 最长 10 秒。现改为立即关闭 task Ready gate，并由后台清理线程等待在途 RPC、执行 Stop，只有收到 ACK 且 manager 进程退出才结束清理；启动期取消仍由启动 worker 在阻止 grant 交付后回收子进程。新增隔离 manager 子进程 barrier 回归：人为延迟 Capture RPC 1.5 秒，断言 cancel 在 500 ms 内返回，且捕获事务完成后才有 Stop/进程退出；既有 per-viewer loopback 还验证授权 viewer H264→独立 VP9、兄弟 viewer 保持 H264、慢 RPC 不阻塞控制请求以及撤权后恢复本地 H264。Release `chast-host`、`chast-service`、`chast-host-parity-test`、生命周期测试构建通过；`portable_helper_authorization`、`portable_helper_lifecycle`、新增 `portable_helper_manager_lifecycle` CTest 各重复 3 次，**9/9 次执行通过**；高完整性 `chast-host-parity-test --elevation` 也重复 **3/3 通过**。CTest 共 107 项，其中经审查非破坏性 allowlist 为 71 项。测试仅用合成媒体和隔离普通子进程/Named Pipe，没有触发真实 UAC、SCM、SYSTEM worker、ProgramData 或桌面输入；Authenticode pin 仍未配置，真实产品 staged launch 仍 fail-closed。日志位于 `build/root/test-env/h01-cancel-repeat-*/elevation.log`。

2026-11-27 H01 本机 gate、后台 manager 与 per-viewer capture 接线：便携 host 使用 UI-thread `PortableHelperLocalApprovalGate`，远端请求先排队；批准前重验原 viewer、桌面模式、控制租约和实时输入权限，再把一次性 receipt 交给后台 `PortableHelperElevatedManagerTask`。便携 helper 使用独立 per-connection 状态，不调用整主机 handoff；本机文案限定为此连接读取桌面，授权 mask 只含 capture，键鼠仍 fail-closed。后台任务 WorkerReady 后返回 `HelperReady`，序列化 manager RPC/Stop；HostServer 将 task 保持到原连接断开、撤权或结束。授权 viewer 的视频线程现轮询 manager capture RPC，把 BGRA frame 接入该连接专属的 CPU 软件 VP9 编码源；其它 viewer 保持原共享编码流。撤权/manager 失败/scope 变化会撤销 helper 源并恢复原本地捕获。helper 限定主显示器、VP9、单路桌面和最高 5 FPS；查看端有独立 HelperReady 提示，host 状态日志报告 Ready/失败/停止。parity 测试源码覆盖 VP9 切换、兄弟 viewer 仍为 H264、慢 RPC 不阻塞控制处理及撤权恢复；本轮按用户要求未重跑测试。真实 UAC、SCM/SYSTEM/ProgramData/桌面验收仍未完成，publisher pin 未配置导致产品 staged launch fail-closed。后续先验证切换边界与异步 RPC/停止清理，再取得签名配置并完成隔离管理员产品验收；键鼠仍须等 source-isolated 输入后端。

2026-11-27 H01 HelperReady 与连接生命周期状态：协议从 v78 升至 v79，新增 per-connection `HelperReady`，与整主机 `Elevated/Restarting` handoff 状态分离。HostServer 把 HelperReady 当作该 viewer 的活跃 task 状态继续保留，重复请求返回 Busy，连接关闭仍取消 task；查看端使用单独标签/提示，不误报整台 host 已管理员提权。Release host/parity/protocol 构建通过；`chast-protocol-test`、`chast-host-parity-test --elevation`、Flutter elevation/status/Session 页面相关测试 **15/15** 与 `flutter analyze --no-pub` 通过。此切片只定义状态和 owner 行为，尚未接审批 gate receipt、manager runas、HostServer capture/input 路径，不能视为 H01 产品 helper 会话；publisher pin 未配置，source-isolated 输入门禁关闭，产品键鼠 grant 继续 fail-closed。下一步将本机批准产生的 receipt 送入后台 manager owner，并保持 helper task 与原 HostViewer 生命周期绑定；在数据面接入时，再通过按连接 transport delegate 延迟并转发捕获/输入操作。

2026-11-27 H01 elevated-manager lifecycle 与 RPC：新增 `PortableHelperElevatedManagerSession`，从 move-only 本机 receipt 创建 scoped grant，先建立受限 Named Pipe，再启动同映像 `--portable-helper-manager`，核对进程 PID/image/creation-time/session/user/logon 身份及 elevated token，完成 WorkerReady proof 后持有 manager 和 capture/input proxy，Stop 要求 cleanup ACK 与 manager 进程退出。默认 launcher 使用 `ShellExecuteExW(runas)`；测试以注入 launcher 启动隔离 parity 子进程，不显示真实 UAC。manager IPC 上的 capture/input RPC 仅在 Ready gate 和操作 mask 匹配时发送，PNG frame 使用有界 chunk，输入使用现有 typed `InputEvent`；越权输入发送前拒绝，RPC 失败会关闭 pipe 并撤销 parent gate。现又在启动各阶段及每次 Capture/Input 前复核原连接；新增 UAC 启动窗口断线和 Ready 后断线清理回归。Release host/parity/lifecycle-test 构建通过；`portable_helper_authorization` 与 `portable_helper_lifecycle` 各重复 5 次 **10/10 PASS**，`chast-host-parity-test --elevation` 通过，`git diff --check` 通过。断线后的主动 Stop 目前由下一次 RPC 触发，空闲断开仍需 HostServer 生命周期 owner 接线。`host/main.cc` 尚未消费 helper approval receipt 或调用此 API，也未将会话绑定原 viewer 的断线/撤权生命周期；隔离测试不代表实际 UAC、SCM/SYSTEM 或真实桌面，publisher pin 和物理输入冲突策略仍缺失，产品键鼠授权继续 fail-closed。下一步实现 helper Ready 与现有 viewer 状态分离的状态/适配层，再把 async manager transaction、RPC caller 和空闲断线 Stop 绑定到原 viewer 生命周期。

2026-11-27 H01 暂存服务实例与授权 scope 对齐：新增 `stage_portable_helper_service_image_for_instance`，允许后续授权 gate 预先签发的 instance ID 同时作为暂存目录、SCM 服务名和恢复记录 scope；原 `stage_portable_helper_service_image` 保留随机生成 ID 的兼容入口。显式暂存拒绝零 ID 并先清空输出规格；当 publisher pin 未配置时，实例绑定暂存仍在提权检查及任何机器状态文件/SCM 操作前失败。Release host、parity、生命周期测试构建通过；`portable_helper_lifecycle` 和 `portable_helper_authorization` **2/2 PASS**，`chast-host-parity-test --elevation` 全组通过，`git diff --check` 通过。该 API 是 scope 对齐的准备步骤，尚未由本机审批 UI 调用；UAC handoff、gate receipt/grant、helper lifecycle 与 worker RPC 仍未形成产品链路，键鼠 grant 继续 fail-closed。

2026-11-27 H01 host 本机提权审批接线：托盘 provider 现在把带连接 ID、request ID、peer、桌面模式和权限快照的请求包装为本机审批任务；远端请求先保持 Pending，仅向 host UI 线程排队。modeless 本机确认窗显示请求来源与 UAC 后果，每 200ms 验证同一 viewer 仍在线、处于桌面模式、持有键鼠控制租约且输入权限未撤销；批准按钮执行前再次复核，随后才调用现有 UAC handoff。拒绝、窗口关闭、3 分钟等待超时、host 停止/退出、连接断开、撤权或控制权变化均取消且不启动 UAC。HostServer 现先做连接权限/超时检查，再 poll task，避免先轮询触发 UAC 后才发现撤权。新增任务状态回归覆盖初始 Pending、非 UI 线程批准拒绝、批准前实时复核、批准后 commit/cancel 转发、失效连接和本机拒绝；Release `chast-host` 与 `chast-host-parity-test` 构建通过，`chast-host-parity-test --elevation` 全组 PASS，`git diff --check` 通过。该切片只保护现有整主机 UAC handoff；尚未接入 helper staging/SCM、审批 receipt/grant 或 worker RPC caller，也未完成签名管理员、真实桌面及输入冲突验收；键鼠 grant 继续 fail-closed。

2026-11-27 H01 提权请求携带活跃连接上下文（本机 UI 接线前的阶段记录）：HostServer 现在只在现有桌面模式、实时键鼠权限和控制租约检查通过后，向提权 provider 传递 process-local connection ID、远端地址、会话模式、当前权限和 viewer request ID；view-only follower、文件会话与无效请求不会调用 provider。Release `chast-host`、`chast-service`、`chast-host-parity-test`、`chast-viewer-probe` 构建通过；高完整性 `chast-host-parity-test --elevation` 全组 PASS，其中 loopback 断言 request context 精确匹配当前 input-owning viewer；`portable_helper_authorization` 与 `portable_helper_lifecycle` 各重复 3 轮 **6/6 PASS**。在该阶段结束时 tray provider 仍忽略上下文并直接调用既有整主机 UAC handoff；后续本机 UI 接线见本文最新记录。产品键鼠 grant 继续 fail-closed。

2026-11-27 H01 staging 清理恢复记录重试：修复恢复记录删除成功但实例目录因临时句柄等原因无法删除时，后续重试因 `recovery.dat` 缺失而永久失败的问题。目录删除失败后立即重写并校验原实例记录；若进程在此前中断，重试仅在记录确实缺失、实例目录及父目录 ACL 可信且该目录文件清单合法时重建记录。实例目录已不存在则按幂等完成处理。新增注入式回归覆盖目录删除失败后的记录恢复、下一次清理成功、记录恢复失败时合并原始/恢复错误及目录并发消失。Release `chast-host`、`chast-service`、`chast-host-parity-test`、`chast-portable-helper-lifecycle-test` 构建通过；`portable_helper_lifecycle` 与 `portable_helper_authorization` 各连续 5 轮 **5/5 PASS**（共 10 次测试执行），`git diff --check` 通过。验证未触及真实 SCM/ProgramData。后续 H01 仍受发布签名证书、WDK/VHF 及隔离管理员桌面验收条件约束；键鼠 grant 继续 fail-closed。

2026-11-27 H01 cleanup executor 计划校验：执行入口现在再次验证传入计划只包含合法释放动作，即键盘必须是带本项目 tag 的 key-up、鼠标仅限已知 button-up、touch 必须是 canceled contact-up、pen 状态需在 API 支持范围内，并拒绝重复对象和超限计划。这样即使未来调用方误构造计划，也不能借 cleanup executor 发出 key/button/contact down。增加负例验证，在任何 desktop 查询/OS 输入 API 之前拒绝键盘 down、无 tag key-up、鼠标 down、touch down 和越界 pen。Release `chast-host`、`chast-service`、`chast-host-parity-test` 构建通过；高完整性 `--portable-helper-authorization` 通过；授权与生命周期 CTest 各重复 5 次，**10/10 PASS**；`git diff --check` 通过。真实桌面/SYSTEM 验收与物理来源冲突策略仍未关闭，产品键鼠 grant 继续 fail-closed。

2026-11-27 H01 cleanup child 强杀后跨进程恢复回归：在 `chast-host-parity-test` 增加多进程文件 store 用例：独立 child 从受保护隔离 journal 恢复 possible held key，通过注入式 executor 将模拟副作用写入耐久计数文件，并在写 `released` tombstone 前暂停；父测试强杀该 child，确认 possible 状态保留。隔离目录带中文字符，验证路径经 UTF-8 参数编码后子进程仍能打开同一 store。第二个全新 child 重试副作用并成功落盘 tombstone，第三个 child 模拟 cleanup 返回结果丢失后的重放，确认不再调用 executor；计数精确为 2。Release `chast-host`、`chast-service`、`chast-host-parity-test`、`chast-portable-helper-lifecycle-test` 构建成功；高完整性直接运行 `--portable-helper-authorization` 和组合 `--elevation` 套件通过；`portable_helper_authorization` 与 `portable_helper_lifecycle` 各重复 5 次，**10/10 PASS**。此用例验证文件 journal 和注入式副作用，不启动正式 cleanup-worker mode、不走 Named Pipe、不调用桌面输入 API，也不代表 SYSTEM/SCM/ProgramData/签名映像验收。物理 VK/鼠标来源冲突仍未解决，产品键鼠 grant 继续 fail-closed；下一步仍是取得 WDK/签名与隔离环境，落地 generation-scoped source-isolated virtual HID，并在真实管理员环境验证签名 cleanup child、ACK 丢失、session/desktop 切换和恢复链路。

2026-11-27 H01 released journal 生命周期回收：发现实例目录清理只允许 helper 映像和 `recovery.dat`，而 durable input journal 的 `.dat/.tmp/.lck` 会阻止目录最终移除。现增加逐实例 journal artifact 枚举与严格 scope 解析；任何已安装记录不是空状态 `released` tombstone、格式损坏、scope 错误、未知扩展或不可信/仍占用文件时，回收失败并保留实例。所有记录先通过验证后才开始删除数据、临时和 lock 文件，并接入 `RemoveStagedImage`。Release host/service/parity/lifecycle-test 构建通过；`portable_helper_authorization` 与 `portable_helper_lifecycle` 各重复 5 次，10/10 PASS；直接以高完整性运行 `chast-host-parity-test --portable-helper-authorization`，受保护文件后端用例及“possible 保留、全 released 回收、未知 artifact 拒绝”均实际执行通过，`git diff --check` 通过。没有触及真实 ProgramData/SCM；publisher pin 仍未配置。物理 VK/鼠标冲突的安全策略尚未解决，键鼠 grant 继续 fail-closed；下一步先确定能覆盖 live worker 与异常清理路径的 source-aware 冲突方案，再做签名隔离管理员验收。

2026-11-27 H01 物理输入冲突方案核查：产品 worker 与 cleanup child 的键鼠注入/释放均调用全局 `SendInput`；`dwExtraInfo` tag 可标记本项目事件，但不能证明当前同 VK/按钮状态来自哪一来源。现有源码没有物理输入监视器、虚拟键盘/鼠标驱动或设备级注入后端。本机 Windows SDK 确实包含 `shared/vhf.h` 接口声明，但没有 WDK `km/wdf.h`、VHF driver library（如 `vhfkm.lib`）、Windows Driver build props 或项目驱动目标；单个 SDK header 不足以构建 KMDF/VHF 驱动。仅在 worker 进程中加入 Raw Input/低级 hook 监视不能覆盖 worker 崩溃后独立 cleanup child 的状态恢复。因此不能把这类进程内观察当作开放产品 grant 的安全证明。后续实现需 source-isolated 的虚拟 HID 键鼠设备，按 helper generation 绑定设备句柄及释放状态，并验证驱动缺失/卸载/服务崩溃时继续 fail-closed；获取 WDK、发布者签名与隔离验收环境后再实现。当前产品 gate 维持默认关闭。

2026-11-27 H01 cleanup tombstone 崩溃窗口回归：在受保护隔离文件 store 中模拟 cleanup executor 已成功、但旧 journal 记录句柄阻止 released tombstone 原子替换；第一次 recovery 必须返回失败并保留 possible held state，解除句柄后重试再次调用 executor 并完成 tombstone。再模拟 durable tombstone 已写入但调用方未收到结果，后续 recovery 跳过 executor，验证其幂等 ACK-loss 语义。Release parity 测试重建，高完整性 `--portable-helper-authorization` 全套通过；`portable_helper_authorization` 与 `portable_helper_lifecycle` 各重复 5 次 **10/10 PASS**，`git diff --check` 通过。这里的 ACK loss 是 transaction/store 层模拟，未强杀真实 cleanup child，也未在真实桌面执行 SendInput；这些仍待签名管理员验收。

2026-11-27 H01 独立 cleanup-worker 与 service 重试：新增同一暂存映像的 `--portable-helper-cleanup-worker` 一次性模式；scope 严格绑定 instance/connection/session/generation，Named Pipe endpoint 再包含 generation。helper 先建受 ACL 限制的端点，再以目标交互 session 的 SYSTEM token 启动 suspended child，并复核子进程句柄 PID/创建时间、映像、SYSTEM/session、broker 身份及仍有效的 WTS 用户/logon SID；child 连接后再复核 pipe peer，自己从受保护 journal 加载精确 possible 状态，执行 desktop-bound release，并仅在确认后写 `released` tombstone。正式 service 现已配置该 callback；清理失败或 ACK 丢失会保留 pending 状态，在停止 helper 前重试。新增同 generation/connection/session IPC scope 与命令行拒绝回归、清理失败一次后重试成功的隔离多进程回归；键鼠 grant 另有物理输入冲突策略门禁，产品默认仍 fail-closed。Release `chast-host-parity-test`、`chast-host`、`chast-service`、`chast-portable-helper-lifecycle-test` 构建通过；`portable_helper_authorization` 与 `portable_helper_lifecycle` 各重复 5 次，**10/10 PASS**；`git diff --check` 通过。验证没有启动签名的 SYSTEM cleanup child，也未触及 SCM/ProgramData/真实桌面；项目 publisher pin 未配置，真实 cleanup API、ACK 丢失/强杀重启和 journal 删除仍未验收。下一步先解决同一 VK/鼠标按钮与本机物理状态冲突，再在签名隔离管理员环境完成真实清理子进程与崩溃窗口验收。

2026-11-27 H01 清理核心与桌面隔离（该阶段记录，后续接线见上一条）：输入 journal 升级到 v3，持久化可能按下状态所属的 WinSta0 输入桌面。带 observer 的 live `InputInjector` 只有在注入线程确实位于当前输入桌面且 desktop name 可读时才允许 OS 调用；stateful 新事件若仍有旧桌面状态则拒绝，状态清空后才可绑定新桌面。新增精确 cleanup plan，从 `possible` 集合只生成对应的 tagged keyboard key-up、鼠标按钮 up、touch contact up 和 pen up；记录 scope 不符、无效 desktop、无项目注入 tag 的键均拒绝。新增恢复事务协调器：目标 session executor 失败/断线/抛错时保留原 journal 供重试；只有 executor 成功后才持久化 released tombstone。Release `chast-host`、`chast-service`、`chast-host-parity-test` 构建通过；`protocol`、`keyboard`、`portable_helper_lifecycle`、`portable_helper_authorization` 各重复 5 轮 **20/20 PASS**，直接运行高完整性 `--portable-helper-authorization` 也通过并实际执行受保护文件 store 回归；`git diff --check` 通过。当前新增的 executor 仍是核心接口和假实现测试，尚未实现/接入经 peer 身份认证的独立目标 session 子进程；尚未接入 helper 生命周期删除 journal，也未做真实桌面/异常进程释放。精确 injection tag 仍不能区分同一 VK 同时被本机物理键按住的情况，该冲突策略也必须在开放前解决。因此生产 service 仍不提供 EmergencyInputRelease，键鼠 grant 继续 fail-closed。下一步实现同一受信签名映像中的独立 cleanup-worker mode、受限 IPC、SYSTEM/session/image/PID/creation-time 验证、物理键冲突识别及 bounded wait/retry，并接入 service callback；在真实 target-session executor 和崩溃窗口回归闭环前不可开放输入 grant。

2026-11-27 H01 输入释放 journal 文件后端与 worker observer 验证：已新增受保护、按 instance/connection/session/generation 隔离的 Windows journal 文件存储；按原子 no-replace 初始化、同目录临时文件加固、Flush 与 write-through 原子替换持久化状态，并拒绝损坏、错 scope、旧记录覆盖和非法状态转移。`--portable-helper-worker` 已在注入前同步持久化 `InputSideEffectObserver` 的 prepare/result；发现既有 scope 记录时拒绝启动，不恢复注入。journal v2 增加持久 `released` 终态，防止清理 tombstone 被同 generation 重置。补充 released 编解码、恢复终态、同 generation 不可覆盖/重启激活测试。Release `chast-host-parity-test`、`chast-host`、`chast-service`、`chast-keyboard-test` 构建通过；`protocol`、`keyboard`、`portable_helper_lifecycle`、`portable_helper_authorization` 各重复 5 轮 **20/20 PASS**；高完整性 token 下 `chast-host-parity-test --portable-helper-authorization` 全套通过，实际运行受保护文件后端用例；`git diff --check` 通过。该测试是隔离文件存储/进程重启模拟与 dry-run 输入，不代表真实 worker 崩溃、桌面副作用释放或 SYSTEM/SCM 验收。独立、经身份认证的目标 session 清理执行端及生命周期调用仍未实现；正式 service 的 emergency-release provider 仍为空，因此产品键鼠 grant 继续 fail-closed。下一步实现清理执行端并验证 worker/helper/清理器崩溃窗口和可重试恢复，完成前不得开放输入授权。

2026-11-26 H01 输入 journal 状态核心（阶段记录）：新增 `portable_helper_input_journal.{h,cc}`，按 helper instance/connection/session/generation 建立独立状态图像，采用显式有界编码与同步持久化回调契约；覆盖按键、鼠标按钮、touch contact、pen 状态，单个未决 API intent 的写前 `possible` 状态、序号/结果关联及崩溃恢复视图。该阶段仅完成状态机与可注入持久化边界；后续 2026-11-27 文件后端和 worker observer 的实现/验证见本节最新记录。产品键鼠 grant 仍 fail-closed。


2026-11-26 H01 输入释放桥接进展：正式 `chast-service` 仍以空 `EmergencyInputRelease` 创建 session-worker controller，因此产品服务继续在启动前拒绝键鼠 grant；worker 强杀后，进程内输入状态仍无法由 broker 精准恢复。已在 `InputInjector` 的 `SendInput`、`InjectTouchInput`、`InjectSyntheticPointerInput` 边界加入同步 prepare/result observer，并修正 `submit_and_wait()`：只有至少一次 OS API 调用、该逻辑事件所有 API 均明确成功且结果回执获确认才返回 true；失败时附带即时错误码，touch 的 `ERROR_NOT_READY` 对相同 frame 有界重试。observer 仅提供调用边界，不提供持久化、跨进程 journal、身份/ACL、connection/generation 隔离或崩溃恢复；结果回执未知时必须保留未决 intent，不能把 false ACK 理解为没有副作用。dry-run 定向测试覆盖成功、API 拒绝、prepare 拒绝、结果通道丢失、touch/pen 和 touch 重试，不注入真实输入；`protocol`、`keyboard`、`portable_helper_lifecycle`、`portable_helper_authorization` 各重复 5 轮通过。下一步实现受保护、逐连接/代次的写前 journal 与独立目标 session 清理端，并验证 prepare→OS→result 的崩溃窗口、桌面切换/锁屏及清理重试。该桥接和隔离回归完成前继续 fail-closed。详见 [H01 专题设计与实现状态](h01-portable-elevated-helper-design-2026-11-25.md)。

2026-11-26 H01 本机审批 gate 核心（工作区未提交）：`PortableHelperAuthorization::BeginGrant` 现必须消费 `PortableHelperLocalApprovalGate` 签发的 move-only、5 秒有效 receipt；远端请求只能进入有界且按连接去重的 60 秒待审批队列，批准仅允许在 gate 创建线程（计划绑定本机 UI 线程）执行，并须通过调用方的实时连接/session/权限复核回调。可缩减批准操作集；拒绝、取消、过期、复核失败及重复消费均不签发能力。新增回归覆盖非法 scope/操作、重复排队、非 UI 线程审批、权限缩减、失效状态、断线取消、拒绝及 receipt 重放。Release `chast-host`、`chast-service`、`chast-portable-helper-lifecycle-test`、`chast-host-parity-test` 构建通过；`portable_helper_authorization` 单次及 `--repeat until-fail:5` 均通过，`portable_helper_lifecycle` **1/1 PASS**，`git diff --check` 通过。该 gate 尚未接入 `host/main.cc` 的真实审批 UI/连接请求；不会把测试中的模拟批准记作产品同意验收。输入释放 provider、正式签名 pin、UAC/staging/真实 SCM 与桌面验收仍是后续依赖。

2026-11-26 H01 父进程 worker RPC caller 与失败关闭强化（工作区未提交）：补齐 `PortableHelperServiceConnection` 的 helper instance 绑定，并新增 parent-side `start_portable_helper_session_worker` / `stop_portable_helper_session_worker` 与 connection-aware capture/input RPC；同一连接的请求及完整响应由 mutex 序列化。Start 校验相关 ACK 和 generation-scoped WorkerReady proof 后才进入 Ready；Stop 等待 helper 确认 worker 撤权/退出后才撤销父端 gate。捕获/输入 RPC 在本地准入失败时不发送；请求发出后若传输、响应关联或有效载荷校验失败，则关闭 forwarding gate、撤销父端授权并关闭控制 pipe。隔离多进程回归验证错误 session 拒绝、PNG/键盘请求、并发 capture 不串响应，以及负向相关 ACK 导致关闭管道/撤销 gate。Release `chast-host-parity-test` 构建通过；`portable_helper_authorization` **3/3 PASS（5.64 秒）**、`portable_helper_lifecycle` **3/3 PASS（0.13 秒）**，共 **6/6**。本轮未重跑 70 项 reviewed allowlist。此为已测试的 parent caller 组件，尚未接入 `host/main.cc` 本机批准 UI、UAC/staging/SCM lifecycle；publisher pin 仍为空，键鼠 grant 在产品服务仍 fail-closed，真实 SYSTEM/SCM/ProgramData/桌面验收未完成。下一步接入明确本机授权和生命周期编排，并先解决可信输入释放提供方。

2026-11-26 H01 service-side per-connection worker 控制链路（工作区未提交）：新增 `SessionWorkerStart` / `SessionWorkerStop` 控制消息和 `PortableHelperServiceSessionWorker`，已接入正式 helper SCM service 的已认证控制管道。Start 携带父进程本地授权后生成的完整 capability grant（仅本机 pipe）；service 检查 instance/session/connection/operation/generation，按连接创建 worker endpoint，通过产品 launcher 启动并验证 pipe peer、grant 与 WorkerReady proof，成功后才 ACK 并向父进程转发 proof。service 使用相同 grant 对每个 capture/input 请求再次 Acquire lease 后转发；Stop 绑定 connection/generation，先有界撤权/停止 worker，清理成功才 ACK。每个 helper 实例仅接受一次有效 Start，拒绝错误 session 和重放启动；没有配置紧急输入释放提供方时，service 在启动前拒绝含键盘/指针操作的 grant，避免异常结束无法释放按键。测试验证错误 grant 拒绝后仍可合法启动（测试注入 cleanup provider）、PNG 捕获/键盘 ACK 转发、缺少 cleanup provider 时输入授权拒绝、停止后再次启动拒绝及 helper 后续可清理。Release `chast-host`、`chast-service`、`chast-host-parity-test` 构建成功，`protocol`/`portable_helper_lifecycle`/`portable_helper_authorization` **3/3 PASS**，授权测试 **5/5 PASS**，隔离 `%TEMP%` 下 `--elevation` 组合回归通过。worker 为隔离普通用户子进程，不是 SYSTEM/SCM 验收；当前 host UI/UAC 仍未创建并发送 Start/grant，本机明确授权调用方和产品紧急输入释放桥接尚未接通，且 publisher pin 为空，因此没有正向 staged launch 或可用产品会话。真实 SCM/ProgramData/桌面与输入验收仍待。

2026-11-26 H01 Stop ACK 与异常退出输入释放回归（工作区未提交）：Stop ACK 仍须与 request ID 匹配且 payload 成功，用来证明 worker 已按序撤销本地 gate 并停止 InputInjector；缺 ACK 时监督者报告非协作停止，但在确认进程退出、排空在途操作后仍调用外部输入释放回调，避免异常退出留下按键。worker 尚未退出时则拒绝提前释放。新增隔离子进程回归覆盖这两个边界。Release `chast-host-parity-test`、`chast-host` 构建成功；`protocol`、`portable_helper_authorization`、`portable_helper_lifecycle` CTest **3/3 PASS**，`portable_helper_authorization --repeat until-fail:10` **10/10 PASS**，隔离 `%TEMP%` 下 `chast-host-parity-test --elevation` 组合回归通过，`git diff --check` 通过（存在既有换行符提示）。验证使用普通本机子进程，不代表真实 SYSTEM worker/SCM 或真实输入验收；publisher pin 与 host 本机 UAC/授权调用方仍未完成；service-side per-connection worker 控制流程已另记于本台账最新条目。

2026-11-26 H01 发布者 pin 缺失门禁复核（工作区未提交）：扩展 `portable_helper_lifecycle` 测试，当前未配置 `CHAST_PORTABLE_HELPER_PUBLISHER_CERT_SHA256` 时，staging 在要求提权或访问文件系统前明确拒绝并清空输出规格；对未签名测试映像和错误 thumbprint 的拒绝回归仍通过。Release lifecycle CTest **1/1 PASS**。此证据只确认失败关闭，不代表有可用的真实发布证书或正向签名链路。下一项仍需获取正式证书并接入本机 UAC/明确授权流程。

2026-11-26 H01 worker runtime 接线进展（工作区未提交）：早期 worker 入口现完成 broker PID/创建时间/image/SYSTEM/session 预检，经 connection-scoped Named Pipe 认证并导入 grant；按 grant 初始化 primary-display GDI CPU capture 与同步 InputInjector，先用 capture lease 做本地 adapter probe，再仅在授权 adapter 均就绪后发送 WorkerReady。新增 typed request loop：捕获帧以 grant/request 绑定 PNG chunk 回传，键鼠请求经逐操作 lease 同步注入并回 ACK；Stop、断管和协议失败路径先撤销 worker 本地 gate，再停止 InputInjector 释放按键。Release `chast-host-parity-test`、`chast-host` 构建成功，`protocol` 与 `portable_helper_authorization` CTest 2/2 PASS，隔离 `%TEMP%` 下 `chast-host-parity-test --elevation` 全套通过；session worker 模拟子进程完成 2×2 PNG、键盘 dry-run、Stop 与有界撤权回归。产品 CLI 探针中畸形 worker 命令返回 87，结构规范但来自普通交互进程的伪造启动返回 5（身份拒绝）。隔离子进程不是 SYSTEM worker。仍未从 helper service 控制循环调用 launcher，且缺 Authenticode 发布者 pin 和本机 UAC/本地授权调用方；因此没有正向 staged launch、真实 SYSTEM worker/SCM/ProgramData/UAC/安全桌面或真实桌面输入捕获验收。

2026-11-26 H01 SCM 控制通道与 session-worker 启动协调切片：生命周期在 SCM 启动临时 helper 后，现会连接并认证实例专属控制 Named Pipe；正式 helper service entry 接受精确父进程身份，仅处理 Status/Stop，收到 Stop 先确认再请求 SCM 停止。新增 session-worker 启动协调器：先创建 connection-scoped pipe，再调用注入式 launcher，核对返回进程句柄对应 PID、session、映像与身份信息，完成 pipe peer 认证、CapabilityGrant 和 WorkerReady；失败时撤权并有界终止子进程，无法确认退出则把句柄交还调用方重试清理。隔离普通本机子进程覆盖成功握手、错误 session 和伪造 WorkerReady fail-closed；Win32 撤权回调覆盖已认证 pipe/进程句柄的有界停止与释放顺序。Release `chast-host-parity-test`、`chast-portable-helper-lifecycle-test` 构建通过，CTest `portable_helper_lifecycle` 与 `portable_helper_authorization` **2/2 PASS**。上述 worker launcher 仍由调用方提供，尚未接入 helper service 控制消息、真实 SCM worker/session token 策略或桌面捕获/输入适配；测试子进程不是 SYSTEM worker。未创建/启动真实服务、触发 UAC、写 ProgramData/防火墙或注入输入。下一步先完成产品侧调用接线与真实 token/session 策略设计，再单独规划隔离管理员环境验收。

2026-11-26 H01 per-connection worker IPC 接线前置切片：`PortableHelperPipe` 新增由 helper 实例 ID + connection ID 派生的独立 session-worker endpoint；wire framing 仍绑定原 helper instance ID，不接受任意 pipe path。控制面与 worker 面可分别使用同一 helper 的不同管道、各自的序号状态和 peer 身份校验；空 connection scope 被拒绝，其他 connection ID 无法连接当前 worker endpoint。Release `chast-host-parity-test` 构建通过，`--portable-helper-authorization` 通过；新增隔离本机双子进程并行通道往返验证。该切片仅提供独立 IPC endpoint，尚未从 SCM 启动 session worker、转发 capability/WorkerReady，也未接入真实捕获、输入或撤权回调；未安装服务、触发 UAC、写 ProgramData/防火墙或注入输入。

2026-11-26 H01 capability/WorkerReady 核心切片：新增每连接代次授权状态机，HMAC-SHA256 proof 绑定随机 challenge、helper 实例、连接 ID、Windows session、代次和操作白名单；WorkerReady 还要求预期桌面 worker 所属 session 与 grant 目标 session 一致，worker PID/创建时间/映像/SID/logon SID 不完全匹配或 proof 错误时保持 fail-closed。定长 grant/WorkerReady 交换已通过已认证 Named Pipe 与隔离本机子进程实际往返；管道只在校验 peer 身份后开放收发，并保存 OS 查询到的 peer 身份供 WorkerReady 校验。随后新增严格类型化的 `CaptureFrameRequest` / `InputEventRequest`：固定连接/代次/session envelope，输入体复用现有 24 字节 InputEvent schema；worker gate 拒绝未知消息、越权操作、错连接/代次/session 及畸形长度，并要求调用方持有 operation lease 到捕获/注入结束。撤权新增拆分的 Begin/Wait/Finish API：先关闭授权并清除 capability、调用取消回调；监督者可限时等待在途 lease，超时后先强制终止 worker，再排空 lease 并释放输入。便利 `Revoke` API 保留等待排空的语义。Release `chast-host-parity-test --portable-helper-authorization`、独立 CTest `portable_helper_authorization` 与 `protocol` **2/2 PASS**；授权 CTest `--repeat until-fail:10` **10/10 PASS**；隔离 `%TEMP%` 下 `chast-host-parity-test --elevation` 组合回归通过，日志 `build/test-temp/h01-revocation-api-c8c97e6e19d54d199e1660cd730888d5/acceptance.log`。测试未连接真实 SCM service worker、远程会话权限或桌面输入/捕获，未触发真实 UAC；没有创建服务、写 ProgramData/防火墙。H01 仍未闭环，真实 worker 的取消/超时/强制终止回调和产品接线仍待。新增该测试后，CTest 清单为 **106 项**，经审查的 `reviewed_non_destructive` allowlist 为 **70 项**，剩余需隔离环境审查/运行的 36 项未变。

2026-11-26 CTest 可重复安全门禁：首次批次对当时经副作用审查的 69 项加 `reviewed_non_destructive` label 并顺序执行，结果 **69 项：65 PASS、4 SKIP、0 FAIL**，234.10 秒。4 个 skip 为 `clipboard_listener`、`clipboard_listener_startup`、`machine_state_security_untrusted_owner`、`viewer_clipboard_native`，均由既有权限/Window Station 环境限制触发；未计为 PASS。随后加入 `portable_helper_authorization` CTest，当前 CMake fail-closed allowlist 要求 **70 项**、当前 CTest 清单 **106 项**，其中剩余 36 项仍需隔离环境审查/运行；该新测试已有独立定向运行及重复运行证据，但尚无覆盖当前 70 项的完整 allowlist 批次记录。原始 69 项日志：`build/test-temp/isolated-ctest/reviewed-nondestructive-20261126-LastTest.log`。历史 69 项批次和定向 H01 测试均不等于全量 106 项门禁。

2026-11-25 本机自动化门禁复跑：Flutter `test --no-pub` **881/881 PASS**、`analyze --no-pub` 无问题；`server` 全量 `go test ./...` 与 `go vet ./...` PASS；管理台 Node `app_session_test.cjs` **53/53 PASS**，浏览器断开脚本 `node --check` PASS；CMake Windows Release 全目标构建 `cmake --build build/root --config Release --parallel 4` PASS；定向 CTest **10/10 PASS**（host settings/strategy、Firewall 规则与 fake transaction、SCM install/uninstall fake transaction/stop、host parity、锁屏策略与 tunnel 参数）。`host_parity` 本地回环运行 124.84 秒。测试没有安装/卸载真实服务、写防火墙或 ProgramData，也不是全量 105 项 CTest、部署浏览器/屏幕阅读器、双机、生产 PostgreSQL/SMTP、外部设备或复杂网络验收；这些门禁继续待验收。

2026-11-26 H01 有界 worker 撤权监督切片：新增 `portable_helper_supervisor.{h,cc}`，将 Begin/Wait/Finish 撤权 API 封装为有序监督流程：先关 capability gate 并请求协作取消；在有界时间内同时要求 operation lease 排空、worker 正常退出，任一超时才强制终止；确认进程退出并再次排空 lease 后才释放输入；任一强制终止/退出/排空环节失败时关闭 IPC、保留 Revoking 状态且不释放输入，允许后续重试。Release `chast-host-parity-test` 构建通过，CTest `portable_helper_authorization --repeat until-fail:10` **10/10 PASS**（覆盖协作退出、无在途操作但 worker 不退出、在途操作超时、终止失败时 fail-closed 与排空后重试）。协作/强制终止分支使用假回调与测试线程；另一个隔离子进程用真实本机 Named Pipe 和 Win32 进程句柄验证 Stop、退出等待及输入释放顺序，但尚未绑定 SCM 返回的 SYSTEM helper worker 身份；未创建服务、触发 UAC、写 ProgramData/防火墙或注入真实输入。构建仍有既有 `LNK4098` 警告。

2026-11-25 非破坏性 CTest 补充筛选：新增 **22/22 PASS**。纯逻辑/协议组 7 项（cursor、remote_cursor、annotation_paint、protocol、session_tab_model、keyboard、protocol_fuzz）；隔离临时目录、合成媒体或本机回环组 15 项（recording_upload_queue、service_log、platform_process、file_snapshot、rollback_stack、desktop_stream、recording_disk、host_voice、display_layout、host_i18n、audio、audio_forwarder、audio_dsp、audio_playout、carrier）。CTest 为每项配置 `build/root/test-env/<test>` 独立 TEMP/TMP；host_voice 使用合成麦克风/播放器及本机回环，desktop_stream 使用测试替身。第一次调用未指定多配置构建所需的 `-C Release`，因此仅报告 Not Run；随后带 `-C Release` 重跑的两组测试均通过。此筛选不是 105 项完整 CTest，也未涉及真实服务/防火墙/ProgramData、当前桌面捕获、摄像头、显示拓扑或用户 Downloads；这些项目继续逐项审核副作用后再决定是否运行。

2026-11-25 非破坏性 CTest 第二轮：再运行 **12/12 PASS**（video_qos、decoder_padding、decode_rejects_vp9、quic_microphone_reference、quic_weak_link_budget、access_ticket、host_live_connection、shared_loopback、file_transfer、mp4_recorder、host_security、host_tunnel）。这些用例分别为纯逻辑/协议、合成音频或只在构建/CTest 临时目录写入文件；host_tunnel 使用测试子进程而非真实隧道部署。`host_tunnel` 已包含在此前 10 项定向门禁中，因此本轮增加 11 个不同的 CTest 覆盖。未运行读取当前桌面的宿主/捕获测试、真实摄像头/麦克风、改动剪贴板/显示拓扑、向用户 Downloads 写文件或触碰 SCM/防火墙/ProgramData 的用例；全量 CTest 仍未执行。

2026-11-25 非破坏性 CTest 第三轮：10 项中 **9 PASS、1 SKIP**（cursor_hint、display_window_access、display_subscriptions、display_video、viewer_display_streams、machine_state_security、machine_state_security_untrusted_owner、display_privacy、managed_access、host_ticket_lease）。显示隐私用例使用 fake backend，不调用 `SetDisplayConfig`；多显示器协议用例使用假 decoder/本机 loopback；managed access 与 ticket lease 均为无视频的 loopback 会话。`machine_state_security_untrusted_owner` 仅在 CTest 临时目录构造 ACL fixture；因当前 token 未分配 `SeRestorePrivilege`（错误 1300）按设计 SKIP，真实 owner 迁移集成路径仍待有权限的隔离环境验收。

2026-11-25 clipboard CTest 副作用核对：`clipboard_oledata` **PASS**（进程内 IDataObject，不交接系统剪贴板）；`clipboard_listener`、`clipboard_listener_startup` 与 `viewer_clipboard_native` **SKIP**。前者和 native probe 明确因创建私有 Window Station 返回访问拒绝（错误 5）；startup probe 在私有 station 初始化阶段返回 CTest 配置的 skip code。它们均未在操作者剪贴板执行写入。后续依据实际副作用逐项判断，不以被跳过的用例记作通过。

2026-11-25 补充纯合成与文件会话用例：`capture_transform`、`png_writer`、`viewer_files_only`、`viewer_files_only_denied` **4/4 PASS**。前两项使用合成纹理/WIC 并将产物限制在构建测试目录；后两项通过本机 loopback 验证文件专用会话，fixture、下载和上传均位于 `build/root/test-temp`，会话断言为 0 显示器、0 帧，不读取宿主桌面或用户 Downloads。另运行 `desktop` **1/1 PASS**：只读确认当前 Default 输入桌面，并把 DPI awareness 设在该测试子进程内；未切换桌面或改变系统显示设置。

2026-11-25 `viewer_clipboard_native` 私有站探针复核：CTest 按设计标记 **SKIP**；日志明确为创建私有剪贴板 Window Station 被当前进程 token 拒绝（错误 5），因此未执行剪贴板读写。此项与两项 listener 的 skip 属同一环境策略限制，不能计为功能通过。

2026-11-25 纯本机/fake-fixture CTest 补充：`reference_counted_lease`、`portable_helper_lifecycle`、`virtual_display` **3/3 PASS**。helper lifecycle 只用假 SCM backend，并在 `%TEMP%` 创建/清理测试映像；virtual display 使用 fake 安装流程、临时 ProgramData 覆盖及只读 `status` 探针，未安装驱动、触碰真实 `%ProgramData%` 或改变显示拓扑。

2026-11-25 C01 电源租约补充：`viewer_awake_request` **1/1 PASS**。默认测试即时 acquire/release 两个进程级 lease，并验证最后一次 release 清除 Windows awake request；未使用延迟保持参数或改动持久电源计划。

2026-11-25 标签窗口可见性 CTest 补充：`session_tab_visibility` **1/1 PASS**。用例创建并短暂显示两个 100×100 测试窗口，通过 `SW_SHOWNOACTIVATE` 切换可见性，不请求焦点，结束前销毁窗口；属于短暂 UI 可见性验证，不代表实机多显示器验收。

2026-11-25 `security` CTest **1/1 PASS**（0.64 秒；日志 `build/test-temp/isolated-ctest/security-20261125.log`）。CurrentUser DPAPI 仅对合成字符串/entropy 做往返；device-key 与损坏文件夹具位于 CTest 专属 TEMP/TMP `build/root/test-env/security`，测试后无残留。DPAPI Protect 目录运行前已存在，运行前后条目名相同；测试未访问应用配置或持久设备身份文件。

2026-11-25 `window_focus` 隔离化：测试现在创建唯一的私有 Windows Desktop，在该 desktop 上创建/聚焦临时窗口，绝不调用 `SwitchDesktop`；销毁窗口后恢复原 desktop 并关闭私有 desktop。不可创建/附着时以 CTest skip code 77 报告。Release 目标构建通过，CTest 使用 `--repeat until-fail:3` **3/3 PASS**（0.36 秒）；日志 `build/test-temp/isolated-ctest/window-focus-repeat-20261125.log`。此项现在不再需要用户桌面抢焦点。

本轮筛选累计涉及 **69/105 个不同 CTest 条目：65 PASS、4 SKIP、36 未运行**（前序重复执行的 `host_tunnel` 按不同条目去重）。4 个 skip 是 `machine_state_security_untrusted_owner`（当前 token 缺少 `SeRestorePrivilege`）及三项私有 Window Station clipboard 测试（当前策略拒绝创建/访问）。余下未运行项中仍有真实桌面捕获、摄像头/音频设备、OS 输入/电源或副作用尚未厘清的场景；不会将部分筛选表述为完整 CTest 门禁。

2026-11-25 对剩余 36 项做源码/CTest 命令副作用盘点（本次未运行）：其中 **36 项依赖真实桌面会话或宿主捕获流**。Host/viewer 组为 `shared_capture`、`shared_capturer`、`host_multi`、`host_control`、`clipboard_async`、`host_login`、`block_input`、`multi_session`、`viewer_session_isolation`、`viewer_recording_revocation`、`viewer_audio_video_isolation`、`viewer_clipboard_files`、`viewer_clipboard_files_up`、`viewer_file_conflict`、`viewer_directory_upload`、`viewer_folder_download`；其 HostServer 配置未替换默认桌面捕获器。另有 20 项 `chast-quic verify` 场景：`quic_loopback`、`quic_port_forward`、`quic_port_forward_denied`、`quic_port_forward_local`、`quic_terminal`、`quic_terminal_denied`、`quic_camera`、`quic_camera_denied`、`quic_stream_options`、`quic_idle_disconnect`、`quic_file_browse`、`quic_file_compression`、`quic_loopback_ffmpeg`、`quic_stream_options_ffmpeg`、`quic_merged`、`quic_carrier_tcp`、`quic_carrier_ws`、`quic_recording`、`quic_recording_hevc`、`quic_weak_network`；`run_sender` 未注入捕获替身，采用宿主默认捕获路径。其中特定用例还会启动 ConPTY、可能打开可用摄像头、执行 privacy 场景或录制文件。`viewer_folder_download` 的测试端实际把接收目录指定为构建目录下的 `test-temp/chast-viewer-probe-<pid-tick>/downloads` 并在结束时清理；CTest 注释中“用户 Downloads”已过期。该用例仍未运行，因为 HostServer 未替换默认桌面捕获器，且测试会启动 ConPTY 并验证捕获的桌面截图。

2026-11-25 隔离环境盘点：当前执行环境未发现可用的 Windows Sandbox、VMware/VirtualBox 管理 CLI、Docker CLI 或 Hyper-V `Get-VM` 命令；虽有 WSL，但它不是隔离的 Windows 桌面，不能作为这些 Win32 CTest 的安全替代环境。因此这 36 项继续不在当前交互式主机运行。下一步需先准备一次性 Windows 测试 VM/账户，再在其中逐项运行并保留真实桌面/设备/用户 profile 测试的独立结果；4 项受 token/Window Station 策略限制的 skip 仍须单独报告，不折算为通过。当前登记的 105 项仅为 `ctest -N` 清单数，不代表全量运行或全量通过。

2026-11-25 C03 tooltip 回归根因修复：主消息循环每次 dispatch 后都会调用 `PruneClosed()`，而该函数即使没有已关闭子窗口也无条件重建标签并隐藏 tooltip。诊断 trace 在没有 `prune-child` 的情况下记录到 6,699 次无效标签重建，且 tooltip show 后立即 hide；证据 `build/native-runtime-20261125-213212-645ec9cd/run-1492538567/session-tabs.tsv`。现仅在实际移除子窗口时重建标签并同步可见性。先完成 3/3 轮定向 loopback，随后固定 Windows Release 构建再做 20/20 轮关闭/重连；初次及每轮重连的长标题 tooltip 文本和移出隐藏断言通过，兄弟连接全程 active，末尾精确断开通过。20 轮轨迹记录 20 个 request/post/prune 和 142 条 runner 事件，未见消息泵 quit/error、宿主销毁或窗口集归零；验收 `build/native-runtime-20261125-214349-19e1a47e/acceptance.log`，耗时 220.99 秒。该修复解释并消除本次 tooltip 空文本回归；11-22 历史进程退出根因仍未定位，不能据此宣布关闭生命周期整体收口。

2026-11-25 C03 失败回滚回归复验：在同一 Release 多标签 loopback 中，将一次真实 `PostMessageW` 目标替换为无效 HWND，观察到 `ERROR_INVALID_WINDOW_HANDLE (1400)` 后恢复标签数/选中项/可见窗口且进程仍存活；其后 3/3 轮关闭/重连的 tooltip、兄弟连接及末尾精确断开均通过。证据 `build/native-runtime-20261125-214844-e6397beb/acceptance.log`，50.87 秒。该注入只覆盖无效 HWND，不模拟消息队列满载，也没有复现 11-22 的进程退出。

2026-11-25 C03 历史退出诊断能力复核：现有测试构建可记录 runner 窗口集、标签宿主与消息循环终止事件；Go 验收器在关闭 UI 验收失败时最多等待 2 秒并附查看端退出码（十进制/十六进制）及 `Wait` 错误。`TestNativeProcessExitStatusIncludesCode` 本轮重跑通过（退出码 37 格式断言）。这只证明未来故障的诊断路径可用，不回溯解释 11-22 退出，也未证明会自动收集 crash dump 或 Windows/WER 事件；历史根因仍未定位，关闭路径不做推测性修改。

2026-11-25 C03 WM_QUIT 诊断补强：runner 在测试 trace 开启时会于即将执行 `PostQuitMessage` 前记录 `window-post-quit`，用于把发起 WM_QUIT 的窗口与主循环退出轨迹关联。当前 Release loopback 3/3 轮关闭/重连通过，3 组 request/post/prune 均完整且没有该事件或 runner 终止事件；这不是历史故障复现，不能据此关闭 11-22 未定位问题。详见[多连接标签页记录](multi-session-tabs-design-2026-11-21.md)。

2026-11-25 W1/C01 本机配置语义定向复验：Flutter `view_prefs_test`、`session_start_polling_test`、`lan_discovery_test`、`session_viewer_strategy_test`、`viewer_strategy_test` 合计 **43/43 PASS**；host `host_settings`/`host_client_strategy`/`host_tunnel` CTest **3/3 PASS**；Go `server/internal/strategy` 与 `server/internal/lan` 均 PASS，其中 LAN 包测试实际用回环 UDP 验证 responder/discover 往返及过滤/合并行为。覆盖按设备隔离的默认仅查看偏好、查看端会话保活租约获取/释放、LAN 发现结果合并、host 本地设置/显式偏好与 tunnel 参数传递、服务端 Strategy 覆盖/回执，以及 viewer Strategy locked/default 优先级与会话快照语义。仅为本机定向自动化与回环证据；不代表真实物理局域网扫描、Windows 电源行为或双机验收。

2026-11-25 21:51 只读设备盘点：当前仅有一个活动逻辑显示器 `2560×1440`；PnP 另列多个状态为 Unknown 的显示器节点。音频端点中 ToDesk 虚拟设备与显示器音频为 OK，Realtek USB 麦克风/耳机端点为 Unknown，无法据此确认独立物理设备可用。未改变显示拓扑、打开/采集麦克风或修改系统设置；混合 DPI/多屏及真实音频验收继续待设备确认。

账号安全代码提交前基线为 `dc63487`；本分支依次包含 `34e5a9b`、`4d3cd2b`，C03 tooltip 修复代码提交为 `3bd1214` 并已推送至远端。`688638a` 和 `172516e` 为更早开发基线。本页下方按日期保留的历史状态仍按当时证据理解。

本文作为当前状态入口；2026-11-21/22 审核后的源码修复、验证结果及剩余问题见 [分支审核问题修复](review-fixes-2026-11-21.md)，阶段明细见 [W1 状态与后续计划](w1-status-and-next-plan-2026-11-19.md)。下文按日期保留较早证据，不把历史音频样本或 widget 回归等同于当前原生桥及播放验收。

2026-11-25 C03 关闭/重连复验：当前 Windows Release 构建通过单机 Flutter loopback **20/20** 个选中标签关闭/重连周期；每轮兄弟连接保持 active，末尾管理台精确断开也通过。轨迹 `build/native-runtime-20261125-094542-a80c0caa/run-1612339926/session-tabs.tsv` 记录 20 个 `close-tab-request`、20 个 `close-tab-post`、20 个 `prune-child` 和 142 条 runner 生命周期事件；无 `runner-window-set-empty`、`runner-empty-tabs`、宿主销毁或消息泵退出/错误事件。此次没有复现 11-22 历史进程退出；测试未进入 `PostMessage(WM_CLOSE)` 失败分支，因此 C03 根因仍未定位，不将 20 轮通过作为缺陷已修复的依据。既有 49 轮后续通过记录之外，本轮另增加 20 轮通过。验收日志同目录 `acceptance.log`，总耗时 221.13 秒；构建日志 `build.log`、`flutter-build.log`。

2026-11-25 20:55 融合后 C03 tooltip 回归未通过：Release loopback 初始长标题及第一轮重连通过，第二轮重连后 `#4` 标签提示返回空文本，窗口下仍为 tab-control；用例退出 1。证据 `build/native-runtime-20261125-205510-fa1339bf/run-2331120209/`。本轮包含同步重绘改动；提示窗口在重连路径的生命周期/显示时序仍待定位，未降低断言。该问题与 11-22 历史查看端进程退出根因分别跟踪。

2026-11-24 C03 标签体验与回归：长标签悬停提示的自动化文本/显隐断言通过；同名标签按经校验的 Host ID 短尾号或稳定会话序号消歧，跨进程 caption 唯一断言通过。对应 Flutter Release loopback 分别通过；Flutter 全量 871/871、analyze 无问题。专项截图捕获不可靠（画面显示底部工具栏而非提示文本）；随后增加的同步重绘改动尚未回归，因此 tooltip 视觉证据仍待补。详见[多会话标签设计](multi-session-tabs-design-2026-11-21.md)。这些单机证据不替代双机、屏幕阅读器或物理显示验收。

2026-11-24 验收环境：仅枚举到一台 `IDV10bit2K144` 显示设备（是否物理显示器未确认），未枚举到独立物理麦克风；物理多屏/热插拔和真实麦克风/AEC 场景仍待实机验收，未改变显示拓扑或打开麦克风。

2026-11-25 H01 IPC 与生命周期首片：源码复核确认已有本机 UAC 一次性主机接管和固定名 SYSTEM SCM 服务；缺口是与正式服务隔离、会话期间复用的受控特权桌面辅助服务。新增独立版本化本地 IPC framing：固定 header、随机 128-bit helper instance ID、单向连续序号、request ID、1 MiB 负载上限；错误版本/类型/flags、畸形长度、尾随数据、超限负载、重放、跳号和跨实例均拒绝。Named Pipe 使用 SYSTEM/管理员 ACL 和调用方从已授权交互用户 token 显式传入的 logon SID，并拒绝远程客户端；管道双方核对预期 PID、映像、用户 SID、logon SID、Windows session 和进程创建时间。Release `chast-host-parity-test --elevation` 重建后通过同用户隔离子进程双向帧收发、logon SID 不匹配拒绝、accept/receive 超时清理、断连封闭、非法授权 SID 拒绝及本地拒绝帧不消耗序号回归，旧 UAC 接管/撤权取消/身份回滚/DPAPI-TOTP 连续性也通过。生命周期协调器及 Win32 SCM adapter 代码已加入；服务名和 ProgramData 暂存映像路径按 instance ID 限定，校验 SCM 服务类型/启动方式/账户/映像/控制 DACL，并向服务传递父进程身份。fake 后端回归覆盖正常启停、冲突隔离及失败回滚，但**未调用 Win32 adapter 或真实 SCM**。专用 helper service entry、staging/copy 工具和父进程崩溃恢复仍待实现；`Running` 仅指 SCM 状态，不代表 IPC worker 已认证就绪。帧序号和消息类型不是桌面操作授权；generation capability 和消息级允许操作表均未实现。真实 SCM worker、SYSTEM 桌面能力及 UAC/安全桌面仍待接线与验收。本轮未写入 SCM/ProgramData/防火墙，也未触发真实 UAC。详见[H01 设计与实现状态](h01-portable-elevated-helper-design-2026-11-25.md)。

2026-11-25 H01 独立服务入口切片：`chast-host.exe --service-name <实例名>` 现可直接进入 SCM dispatcher，并在 UI/网络初始化前分流。服务入口只接受完整、无额外项的实例与父进程身份参数；校验服务名、实例 ID、Session 0 LocalSystem 身份、本实例暂存映像受保护 ACL、父进程 PID/创建时间/session/image/user SID/logon SID，并在父进程退出或收到 SCM stop/shutdown 后结束。生命周期回归新增参数解析、损坏参数和跨实例拒绝覆盖。Release `chast-host`、生命周期测试和 `chast-host-parity-test` 构建通过，`portable_helper_lifecycle` CTest 1/1 PASS，`chast-host-parity-test --elevation` 通过；普通进程启动 dispatcher 探针按预期以 2 退出。服务入口没有初始化 IPC/桌面 worker，`SERVICE_RUNNING` 不等于 worker-ready；本轮没有创建 SCM 服务、写入 ProgramData、触发 UAC 或防火墙。受保护 staging/copy、恢复记录、真实 SCM 生命周期及 IPC capability/桌面桥接仍待。详见[H01 设计与实现状态](h01-portable-elevated-helper-design-2026-11-25.md)。

2026-11-25 H01 受保护暂存/copy 实现切片：新增 `stage_portable_helper_service_image` elevated-only API，内部生成随机实例 ID，源映像限定为当前进程 image path；共享机器状态目录只在首次创建时硬化，已存在目录必须通过受信 ACL 检查；随机实例目录拒绝碰撞，PE 复制拒绝 reparse、多硬链接、坏 header、超限映像及覆盖目标，复制后硬化并校验 ACL，失败只尝试清理本实例文件/目录。隔离临时目录回归通过当前测试映像字节一致复制、现存目标保留、非法 PE/硬链接源拒绝，生命周期另覆盖非零随机 ID。Release 三目标构建、生命周期 CTest 1/1 及 `chast-host-parity-test --elevation` 均通过。staging API 尚未接入 UAC/授权流程，本轮没有调用它或写 ProgramData；代码还未校验 Authenticode 发布者/签名，生产接线前须明确发布者固定策略。真实管理员 ACL、真实 SCM 生命周期、崩溃恢复、worker-ready/授权 IPC 与桌面桥接仍待。详见[H01 设计与实现状态](h01-portable-elevated-helper-design-2026-11-25.md)。

2026-11-25 H01 服务与映像清理生命周期：协调器清理已扩展为先停服务、删准确的实例 SCM 项，再确认 SCM 中该服务完全不可打开后，删除受保护的本实例映像并移除空目录。仍在运行/仍注册/marked-for-delete 的服务都会阻止映像删除；文件路径、ACL、reparse 和 hard-link 状态在删除前复核。服务删除失败或映像清理失败进入 `CleanupPending`，后续可重试；创建失败回滚同样保留名称冲突服务使用的映像。fake backend 覆盖服务先于映像的顺序、映像清理失败重试和名称冲突不误删映像，`portable_helper_lifecycle` CTest 1/1 PASS。此 Win32 SCM/ProgramData 清理代码尚未在真实管理员环境调用，H01 仍未端到端接线。

2026-11-25 H01 持久恢复记录切片：新增版本化 `recovery.dat`，记录绑定实例 ID、服务/映像派生路径及父进程创建时间和交互身份；独占临时写入、Flush、受保护 ACL 硬化后原子改名。SCM 服务启动和映像清理要求记录完整且与参数/规格相符；异常文件、reparse、硬链接、坏版本/长度或身份错配均失败关闭。定向 CTest 覆盖编码往返、错误 magic、截断/尾随数据和非规范规格，`portable_helper_lifecycle` 1/1 PASS；Release `chast-host`/生命周期/提权回归构建及 `chast-host-parity-test --elevation` 通过。**该切片完成时**尚无开机/启动扫描器自动发现并恢复孤儿实例，也没有真实 ProgramData/SCM 管理员环境证据；记录不是 UAC 授权凭证，staging 仍未接入本地授权流程。

2026-11-25 H01 启动恢复扫描接线：正式 `chast-service` 在报告运行后以独立后台线程调用受保护 ProgramData 恢复扫描；单实例恢复失败只记录日志，不阻断正式服务。服务停止/关机后，线程在当前 SCM 操作结束后停止继续处理记录，正式服务等待扫描线程退出并持续报告 STOP_PENDING。恢复 API 增加可注入取消检查，fake backend 验证取消后不触碰后续实例。Release `chast-service` 与生命周期测试构建通过，`portable_helper_lifecycle` CTest 1/1 PASS，`git diff --check` 通过；`--run` 在 SCM 外按预期拒绝。尚未在真实已安装服务下观察日志，也未创建/清理 ProgramData 或 SCM 实例，因此仍需隔离管理员实机验收。UAC/本地授权接线、真实 SCM lifecycle、IPC worker-ready/capability、桌面桥接、升级回滚和安全桌面验证仍待。详见[H01 设计与实现状态](h01-portable-elevated-helper-design-2026-11-25.md)。

2026-11-25 S05/S06/v33 代码检查点：当前分支已接入 schema v29–v33 的安全告警、邮箱验证、邀请和登录设备白名单。S05 有独立事件、去重/留存、分页筛选/CSV、权限范围管理台查询及带数据库租约和退避重试的邮件队列；S06 有邮箱验证和一次性邀请流程；v33 的用户签名设备证明已接入密码、LDAP、OIDC、WebAuthn，Windows 安装密钥由 DPAPI 保护。管理台账号列表补上管理员设备恢复 UI，支持查看、登记公钥、启停白名单和撤销设备；读取要求全局 `accounts.read`，更改要求 `accounts.write`，启停和撤销会话影响有明确确认，无受信设备时不能启用。

2026-11-25 融合后门禁复跑：`go test ./... -count=1 -timeout 10m`、`go vet ./...`、Flutter `flutter test --no-pub` 881/881、`flutter analyze --no-pub`、管理台 Node 53/53、`session_tab_model` CTest 1/1 及 `cmake --build build/root --config Release --parallel 4` 均通过；Windows Flutter C03 Release loopback 因第二轮重连后的 tooltip 空文本失败（见上方记录），因此 C03 端到端门禁未通过。安全密钥回归测试使用无设备证明测试 provider 隔离既有 WebAuthn 流程，设备证明接口有独立覆盖。`CHAST_TEST_POSTGRES_DSN` 未设置；PostgreSQL 实库、真实 SMTP、部署浏览器和双机设备恢复仍待验收。S05 的告警目录、风暴/重复投递语义和生产留存值待运维确定。详情见[账号安全与企业治理计划](account-security-priority-and-next-plan-2026-11-24.md)和[S05 告警状态](s05-alarm-status-2026-11-24.md)。

2026-11-23 状态归档：本次快照涵盖 C03 多连接标签/媒体隔离与关闭失败回滚、C04 剪贴板/触控板/快捷键、H03 查看端队列恢复及主机入站录制归档整链、O01 活动连接快照 CAS，以及相关测试和设计记录。现有记录中的 Flutter 870/870、音视频/窗口 loopback、H03 Release CTest 4/4 与 Go 定向测试均按各自日志和范围成立；归档操作不代表重新运行全量门禁。C03 历史查看端退出根因仍未定位，Win32 关闭消息失败注入待做。C04 真实应用剪贴板、键盘/IME、触控板和音视频/物理显示场景待实机验收。H03 正式服务/生产部署、双机及源 MP4 清理策略待定。W1 正式 SCM/安全桌面/防火墙回滚与双机/生产数据库验收仍未关闭；W3 A01–A03、S04–S06，W4 H01–H02/O01–O04 及 W5 发布候选门禁仍按路线图待实施或验收。测试夹具和构建产物不属于源码快照。

2026-11-23 A01 安全设计复核：现有密码同步设计已补充密钥目录认证/主动服务端边界、密文上下文与回滚检测、恢复包 KDF、元数据泄露和撤权限制。尚未决定端到端不可恢复或服务端托管可恢复；协议、数据库和 UI 均未实现，等待产品取舍及安全评审。

2026-11-23 O01 核对：活动连接快照已加数据库条件写入（CAS），拒绝跨 Store 的迟到写入；SQLite 双 Store 的快照及录制配额回归均通过。新增 PostgreSQL 快照回归因未配置 `CHAST_TEST_POSTGRES_DSN` 而跳过；PostgreSQL 跨 Store 录制配额并发尚缺实库回归，不能用 SQLite 结果替代。录制分片 offset、配额预留和文件提交仍由各实例的文件目录和进程内锁协调；共享数据库不能替代共享存储及跨实例写入协调，当前不应让多个服务进程共同写入同一个录制目录。

2026-11-23 H03 主机入站归档本机链路完成：服务端签名分片 API、Go worker、C++ 封口回调/原子任务 producer、默认关闭的 opt-in/队列接线，以及真实 `chast-host`→C++ `TunnelProcess`→`chast-tunnel`→服务端整链均已实现并通过隔离 loopback。整链用合成画面和真实软件 VP9，确认探针收帧、会话结束时 MP4 封口、归档 owner/大小/SHA-256 正确且源文件保留；测试不会捕获真实桌面，并只读取已有用户证书。较早 E2E 另连续两轮验证编译态 tunnel、私有 TLS CA、CONNECT 代理、父进程强杀后的子进程回收和 4 MiB offset 恢复；Release CTest 4/4、Go agent/tunnel 测试和 vet 通过。正式服务/ProgramData/防火墙、生产部署、双机验收及源 MP4 清理策略仍待。详见 [H03 主机归档](host-recording-archive-design-2026-11-23.md)。

2026-11-22 20:30 C04 SVG 剪贴板：CCLB v5 / 协议 v78 和 Windows `image/svg+xml` 已实现，静态 SVG 通过 XmlLite 检查，活动内容、外部引用和超限数据拒绝；双向 ViewerEngine/HostServer/QUIC 回环、CCLB 恶意输入拒绝及私有原生剪贴板探针通过。探针还发现活动 SVG 与有效文本/PNG 共存时错误地使整个剪贴板读取失败；现改为只略过无效 SVG、保留有效文本/PNG，并在私有窗口站真实回归通过。协议与剪贴板定向 CTest 2/2、Flutter 全量 861/861、`flutter analyze --no-pub` 与 Windows Release 产品构建均通过；Release 用同一 CMake clipboard target 成功链接 XmlLite（构建日志 `c04-svg-flutter-release.log`，237.6 秒）。真实应用间 SVG 粘贴仍待本轮外部/交互验收；不会把 native 探针等同于应用兼容性验收。剪贴板格式与预算历史页见[PNG 专题](clipboard-images-2026-11-13.md)。

2026-11-22 22:43 C04 快捷键 Release loopback 复验通过，覆盖 Ctrl+F7 开关远控、原生捕获开启时 Ctrl+F8 切换统计、关闭远控后普通 A 不发往主机，以及关闭原生捕获后 Ctrl+F8 经 Flutter 回退切换统计。最终结果字段均为 true，证据 `build/native-runtime-20261122-224253-d0c0572b/acceptance.log` 与 `run-1962698155/flutter-input-results.json`；快捷键相关 Flutter 定向测试 12/12、`flutter analyze --no-pub`、键盘 CTest 1/1 通过，Windows Release loopback 完成。随后在最终工作区重跑 `D:\flutter\bin\flutter.bat test --no-pub`，**870/870 PASS**。22:04 的失败已由本次复验覆盖，但仍保留为历史诊断。物理键盘/IME、真实应用间剪贴板及触控板验收仍待。

2026-11-22 23:48 C03 标签关闭三批 trace 压测：在 23:41 trace-disabled 三轮通过后，启用详细生命周期 trace 连续三批 Release loopback；每批三轮关闭/重连、兄弟连接保持及末尾管理台精确断开全部通过。三批验收各 51–58 秒 PASS，每份轨迹均记录 3 个 `close-tab-request`、3 个 `prune-child` 和 6 个 `viewer-bridge-close`；累计 27 个后续实际关闭周期通过。最新证据目录分别为 `build/native-runtime-20261122-234512-64332027/run-4193874309/`、`build/native-runtime-20261122-234624-b6c7a031/run-406761616/`、`build/native-runtime-20261122-234730-8cc8cf40/run-4281782606/`。12:05/12:08 的历史查看端进程退出仍未解释；未复现不能视作修复，关闭行为未改。失败时会采集查看端退出码，`GetMessage` 错误以失败码退出。另一次前置 access token 认证失败未进入关闭步骤，不计入。完整边界见[标签页拆分记录](multi-session-tabs-design-2026-11-21.md)。

2026-11-23 C03 关闭消息投递失败回滚：`CloseTab` 现在在 `PostMessage(WM_CLOSE)` 失败且子 HWND 仍有效时恢复关闭前的模型状态、选中项和可见性；失效 HWND 继续交由 prune。Release 模型 CTest 1/1 及 Flutter Windows runner Release 构建通过。追加正常关闭回归 3 轮通过，累计 49 个关闭/重连周期；真实 Win32 失败注入未做，历史 12:05/12:08 查看端进程退出原因仍未定位，该窄修复不代表关闭冲突整体解决。

2026-11-22 22:04 C04 快捷键 Release loopback 首轮失败：Ctrl+F7 开启/关闭远控、原生捕获期间 Ctrl+F8 切换统计、远控关闭后阻止普通 A 输入均通过；关闭原生捕获后 Ctrl+F8 未经 Flutter 回退切换统计。临时诊断观察到会话 Flutter 焦点为主焦点，但该次 F8 没有进入 Flutter `KeyEvent`；焦点恢复试改未解决且已撤回。该失败已由 22:43 复验覆盖，证据仍保留在 `build/native-runtime-20261122-220340-4c69e343/`，具体见[审核修复记录](review-fixes-2026-11-21.md)。

2026-11-22 20:00 C04 边缘滚动/样式：视图设置提供滚动条、自动滚动、边缘滚动三种模式；边缘感应范围 20–150 px、默认 100 px。自动/边缘平移后，鼠标命中位置重新按当前画布位置映射，正常滚轮仍只发往远端，不会同时滚动画布；设置按连接目标保存，主窗口和显示子窗口共用。新增滚轮路由、自动定位、静止指针连续边缘平移、偏好回退/保存及显示子窗口设置回归。原全量 Flutter **861/861**、`flutter analyze --no-pub`、Windows Release 构建通过。此后 C04 SVG 与可配置快捷键也已实现，最终总门禁/构建结果见快捷键本轮记录；真实触控板/触摸设备、键盘及应用剪贴板输入仍待物理验收。

2026-11-22 C04：主会话“发送文本”支持显式读取本地纯文本剪贴板，预览/编辑后确认发送；触控板速度、边缘/自动滚动、滚动条样式、SVG 剪贴板及五项可配置会话快捷键均已实现。快捷键可录制/保存/清除，原生 hook 和 Flutter 焦点回退闭环接通；Windows Release 编译、键盘 CTest 和快捷键 UI/桥接测试通过。物理键盘/IME、真实应用剪贴板互通和触控板验收仍待，具体切片结果见[审核修复记录](review-fixes-2026-11-21.md)。

2026-11-22 11:53 C03 显示子窗口生命周期：Flutter Windows Release 单机 loopback PASS。两个标签各打开一个显示子窗口，窗口随父标签切换显隐；断开 A 后 A 子窗口关闭且 A 状态为 ended，B 子窗口及兄弟标签保留，B 仍 streaming 且解码计数 1→115。fixture 使用合成双逻辑显示器并将两者映射到同一只读本机桌面捕获，不改变系统显示拓扑。首轮发现测试 TSV 未写终态快照，已在测试门控下补写并复验通过。证据 `build/native-runtime-20261122-115352-3e16ff0f/flutter-display-window-163144787/flutter-display-window-lifecycle.json`。这关闭合成拓扑下的父子窗口生命周期 loopback 项，不代表物理多屏/DPI/热插拔或双机；标签关闭逻辑未改。

2026-11-22 12:08 C03 标签关闭诊断：`-Flutter -MultiWindow` 当前构建再次失败；原生轨迹确认关闭请求已投递，随后 Flutter 查看端进程退出，15 秒后的进程快照无顶层窗口。两次新运行均未记录 child prune/host-close。失败产物 `build/native-runtime-20261122-120816-e7534627/run-32384536/` 与 `build/native-runtime-20261122-120536-a19d6fdb/run-2777428185/`。退出调用来源仍未定位；没有修改标签关闭路径，问题继续作为 C03 阻断项。

2026-11-22 H03 查看端恢复验证：主会话与显示子窗口在 native 开始录制前持久化 intent；显示子窗口接收非令牌上传归属，父会话按录制路径认领并沿用任务 ID。首页无会话冷启动会 drain，按当前账号/Viewer Strategy 授权，worker lease 防止多进程并行上传。真实 Flutter Windows 进程在 PATCH 响应挂起时被强杀，重启后实际 HTTP GET 恢复 offset、完成归档并清空本地队列；服务端校验 44 字节及 SHA-256 `c88cc81a20a6afbbe8905c05522cb1e6545bcf573bdde9273c149ef02d895546`。未封口 MP4 现显示首页提示；intent 和媒体文件均无限期保留，不自动上传或删除，封口后自动恢复；扫描使用非阻塞锁且不延迟 drain。Flutter 全量 **848/848**、analyze 及当前产品 Windows Release 构建通过。证据：`build/test-temp/chast-upload-app-e3ff6e4998fc45279fcd19ea5aee56a1`。这关闭的是 H03 查看端恢复延伸；原计划中的主机入站集中归档、服务端部署及双机验收仍未完成/后置。详见[审核修复记录](review-fixes-2026-11-21.md)。

2026-11-22 C03 显示子窗口归属回归：将标签会话的子窗口可见性/归属注册器独立为 Win32 组件，修正同一 HWND 重新注册到另一会话时旧归属不更新的问题。新增 `session_tab_visibility` 测试覆盖 A/B 切换、唯一活动归属、窗口重新分配、旧 owner 删除不影响新 owner、失效 HWND 清理及清除活动会话后隐藏全部窗口。显示归属与标签模型、显示准入、焦点及防休眠租约定向 CTest 6/6 PASS；Flutter Windows Release 构建通过（18.3 秒）。这仍不是实际多显示器窗口随父标签关闭的 Release 验收。防休眠引用计数和 Windows PowerRequest 测试本轮各 1/1 通过，但仍缺真实双标签连接/断开生命周期联测。标签关闭流程未改。

2026-11-22 C01 保活租约：原生桥现仅允许 connecting/handshaking/streaming 会话获取；已持有租约不重复计数，ended/failed/idle 拒绝迟到获取，释放不受会话状态限制。另修复 Flutter 页面首次观察会话终态后未及时释放租约的问题，结束卡片仍可保留用于重连。`viewer_awake_request` 策略测试及窗口/租约 CTest 6/6 PASS；双 Flutter Release loopback 证实初始 2 个 lease，首会话 ended 后为 1 个、兄弟仍 streaming，末会话 ended 后为 0 个。Flutter 全量测试 829/829、`flutter analyze --no-pub` 和双标签原生进程验收均通过。物理 OS 电源行为、长时实机及双机仍待验收；证据见审核修复记录。

2026-11-22 10:20 C03 真实 Flutter 双标签音频 UI 路由：Release loopback 专用 fixture 对两会话发送合成静音 Opus；接收端启用测试专用丢弃型播放器，不打开物理音频输出。实际操作工具栏音量按钮并逐会话检查原生快照：静音 A 不影响 B，静音 B 不影响 A，取消 A 静音后 B 仍静音；两路在切换过程中持续解码。连续 3/3 PASS（10.02、9.97、10.04 秒）；首次记录解码 A/B=36→669、46→468，最终状态为未静音/静音。最近证据 `build/native-runtime-20261122-102955-c7e0c926/flutter-tab-audio-3261278057/flutter-tab-audio-isolation.json`，另两轮证据在 `build/native-runtime-20261122-102052-69d33a82/`、`build/native-runtime-20261122-102701-8db1c64a/`。这证明 Flutter 按钮到选中会话的静音状态路由，不证明真实声音、物理设备切换或音质/AEC；标签关闭冲突仍单独保留，未改关闭逻辑。

2026-11-22 C03 标签页基础验收：同一 Release Flutter 进程内建立两条 loopback 会话，真实切换原生标签 `1 -> 0 -> 1` 并逐次确认只有一个会话子窗口可见；按 connection ID 精确断开 A 后 B 仍 active。验收 PASS，证据 `build/native-runtime-20261122-062558-0470e5b3/run-3045181632/`。不覆盖按键释放/后台输入拒绝、切换期间持续收流、标签级音频与录制 UI、标签关闭/重连或多显示器子窗口生命周期。

2026-11-22 08:31 C03 双标签输入/媒体连续性补验：Release loopback 证明切出 A 时远端按键释放先于物理清理、隐藏标签鼠标输入不抵达主机；返回 A 后 B 隐藏运行 1,867 ms，收包/解码/发布各 253→309、录制样本 220→276，状态仍为 streaming/recording。证据 `build/native-runtime-20261122-083058-21a139b0/run-1332851354/`。选中标签关闭 07:07 曾通过，但 07:59、08:04 两次后续验收出现标签/窗口计数归零；关闭结果冲突，当前不判通过，也未改关闭逻辑。逐标签媒体 UI/音频隔离、关闭失败回滚及其它 C03 实机/显示场景继续待验。

2026-11-22 08:59 C03 逐标签录制状态隔离补验：Release loopback 新增 A/B 独立快照断言，A streaming 且 `recording=false`/样本 0，B streaming 且 `recording=true`；B 隐藏 1,863 ms 时收包/解码/发布各 248→304、录制样本 215→271，B 结束快照样本 279。输入释放和隐藏输入拒绝同轮通过。证据 `build/native-runtime-20261122-085831-bf256fe4/run-381049699/flutter-tab-recording-isolation.json`。这证明原生会话录制状态隔离，不证明录制按钮 UI 或音频播放/静音隔离。关闭问题仍单独保留、不改关闭逻辑。

2026-11-22 09:29 C03 逐标签录制 UI 与媒体连续性补验：Release loopback 通过，A 保持 streaming 且不录制，B 保持 streaming/录制；B 隐藏 1,913 ms 时收包、解码、发布各 247→312，录制样本 209→273。A/B 工具栏截图的录制按钮高亮像素分别为 0/126，Go 验收强制断言 A≤4、B≥20，并验证截图文件存在。切换按键释放、隐藏输入拒绝同轮通过；Flutter `display_menu_test.dart` 42/42 通过。证据 `build/native-runtime-20261122-092823-23ee1ae7/run-166595522/flutter-tab-recording-isolation.json`。UI Automation 仍无法枚举 Flutter 控件；按钮状态由截图像素断言验证。此轮不证明音频隔离：本机 loopback fixture 的主机配置为 `audio=false`。

2026-11-22 09:51 C03 原生双会话音频隔离：扩展 `viewer_audio_video_isolation`，两条 ViewerEngine 连接同一 loopback host 的合成静音 Opus 源，各使用独立内存播放器。A 静音/B 播放、反向切换后各自的播放器状态与输出块计数均独立；静音不停止解码，慢视频 5 FPS 下两路音频持续，断开 A 后 B 继续，重连正常。CTest 1/1 PASS（7.94 秒），日志显示解码 A/B=220/224 包、重连 117/117 包、视频帧 A/B=12/12、错误 0；测试未打开物理音频输出。Flutter Windows Release 构建 PASS（58.1 秒）。该轮只证明 ViewerEngine 级隔离；真实 Flutter 标签音量按钮路由由 10:20 专项验收补齐。

2026-11-22 录制撤权提示：主会话和显示子窗口现将旧 native 错误文本 `the host revoked recording` 归类为权限撤销，而非录制失败；其余录制错误仍保留原提示。两个页面的 widget 回归、错误分类测试、英语翻译回归通过；Flutter 定向 10/10、全量 828/828、analyze 无问题、`l10n_test.dart` 7/7。当前没有新增 Release 实际弹窗采证，详见[审核修复记录](review-fixes-2026-11-21.md)。

2026-11-21 21:30 补充（当时状态）：已修复录制撤权后仍继续写入，以及 Flutter 显示子窗口初始化期间无障碍查询导致进程崩溃。新录制回归保留修复前失败、修复后 3/3 通过；Flutter 定向 10/10、analyze、最终 Release 构建及双 engine 初始化回归通过。真实隔离窗口已验证子窗口创建、开始录制、撤权停止、恢复权限不自动录制及子窗口关闭后主窗口存活。撤权提示当时仍显示通用“录制失败”及英文原因；2026-11-22 的分类/本地化修复和 widget 证据见上段。完整设备/重连/多会话释放及物理显示验收仍缺；多连接标签页现有基础实现和切换证据，但完整输入/媒体/关闭重连隔离仍待验收；H03 队列持久化和 C04 尚未实现。证据及边界见审核修复记录；代码仍未提交、推送。

2026-11-21 20:50 最新结果：持续迟到播放重锚、拥塞降码率反升及 AVC 隐含最低码率已修复。候选 C 固定构建的干净/弱网各五轮组合门禁 10/10 PASS；干净 skew +7.5～+33.6 ms，弱网最大视频帧龄 962～1801 ms。原生单测 9/9、集成 4/4、AVC 重配置/解码三场景、Flutter 定向 6/6 和 Release 构建均通过。弱网仍有 140～305 ms 最大设备断档，实验通过不代表真实音质达标。C03 的实际窗口/设备/显示验收及多连接标签页尚未完成；下文候选 A/B 与后续失败均保留为历史证据。逐轮指标、哈希和日志见审核修复记录。

2026-11-20 分支核对：通过指定 SOCKS5 代理同步后，确认当前分支完整包含 `main` 与 `codex/s03-role-console-2026-11-17`，本地/远端 HEAD 均为 `172516e`；现有未提交改动保留。后续使用此分支，具体拆单与退出条件见 [分支基线与下一步执行计划](branch-baseline-and-next-actions-2026-11-20.md)。

## 1. 当前结论

项目尚未达到“功能与性能全面对齐 RustDesk”的完成条件。当前为 **W1 外部验收待收口，W2 本机功能已大体实现、场景验收继续推进**：审核发现的明确缺陷已修复，S01、S02、S03 的必要代码链路已接通，并取得本地 SQLite、PostgreSQL、浏览器和 Windows 原生进程证据；安装/卸载事务与防火墙 COM 后端已继续加固并通过 fake/隔离回归，但 W1 的双机、正式 SCM 服务、真实 COM 写入回滚和生产环境验收尚未完成。C01–C04 已有主要实现和本机自动化/loopback 证据；C03 标签关闭的历史进程退出原因仍未定位，物理显示、音频、输入设备等场景验收继续待做。W3 企业治理与 W4 生产能力仍有明确实现缺口。

S05 告警、S06 邮箱验证/邀请及 v33 登录设备白名单的功能状态曾以 `34e5a9b` 为基线；当前分支之后还包含后续开发提交。上述功能仍缺 PostgreSQL 实库、真实 SMTP、部署浏览器及双机设备恢复验收，告警运营语义亦待确认。

## 2. 已完成的修复与实现

| 范围 | 完成情况 | 当前证据与剩余边界 |
| --- | --- | --- |
| F1 地址簿旧缓存覆盖 | 已完成代码修复 | 字段级编辑标记、基准修订和迟到确认保护已纳入回归；真实双客户端离线编辑与升级验收待补 |
| F2 退出后旧同步恢复账号 | 已完成代码修复 | 账号代次、串行写入和旧响应隔离已通过回归；慢网络真实换号待补 |
| F3 过期令牌导致录制不归档 | 已完成代码修复 | 完成录制先入队、上传时取有效凭证、失败保留重试；超过令牌寿命的长录制待实测 |
| F4 管理台换号与刷新竞态 | 已完成代码修复 | 操作绑定账号身份，旧刷新不恢复旧账号；真实浏览器主要流程已补验证 |
| R1–R5 S03 审核缺陷 | 已修复 | 已关闭账号提权、应急权限混用、设备删除权限错配、作用域入口/列表缺失和机器令牌断开回归；SQLite/PostgreSQL 权限矩阵通过 |
| S01 通用 Strategy | 代码闭环完成 | 配置目录、版本/摘要、服务端分配、签名投递、主机与查看端逐键回执、管理台、撤销及重启语义已接通；本地 PostgreSQL、浏览器和实际主机进程已有验证 |
| S02 活动连接与精确断开 | 代码闭环完成 | 快照、指令状态机、幂等重试、回执持久化、代理恢复、旧 runtime 隔离、管理台确认语义及按连接 ID 定向断开已接通；实际托盘、tunnel 和独立 QUIC 文件查看端联动通过 |
| S03 自定义 Admin Role | 代码闭环完成 | 稳定权限键、命名角色、global/group/object 绑定、服务端鉴权、权限上限、最后管理员保护及角色 revision 并发保护已接通；本地 PostgreSQL 24 项无跳过及主要浏览器场景通过 |
| S05 安全告警 | 代码与自动化门禁已通过；实环境验收待完成 | schema v29 告警事件、v31 持久邮件任务及偏好已接通；PostgreSQL 实库、真实 SMTP/部署浏览器、事件目录、风暴/重复投递语义及生产留存值待确认/验收 |
| S06 本地邮箱验证与用户邀请 / v33 登录设备白名单 | 代码与本地门禁已通过；外部验收待完成 | 邮箱验证、一次性邀请和管理员设备登记/恢复/启停/撤销已提交；PostgreSQL、真实 SMTP、部署浏览器及双机设备恢复仍待验收 |

Windows 原生进程综合验收于 2026-11-17 首次通过（151.68 秒），并于 2026-11-18 在当前工作区复跑通过（152.82 秒）；随后启用真实浏览器管理台步骤复验通过（161.13 秒）。最新一轮覆盖实际管理台页面精准断开目标 QUIC 会话、目标签名缺席回执确认、非目标会话保持活动、同一 request key 幂等重试，以及受管上限 3/本地上限 2 的准入边界。另有单机原生桌面流验收通过：DXGI 1920×1080、MFX HEVC 硬编、D3D11VA 解码收到 39 帧，文件操作和双终端通过。Flutter `analyze` 通过、814 项测试通过，Windows Release 构建成功；主机策略定向 CTest 重建后 5/5 通过（49.61 秒）。`chast-service` Release 目标也已构建且 `--help` 正常，但没有安装或启动 SCM 服务。最新综合验收目录为 `build/native-runtime-20261118-051723-6d6be834/`，浏览器联测运行目录为 `run-1261003824/`；更早 152.82 秒复跑目录为 `build/native-runtime-20261118-044608-f9561864/`。详细范围与边界见 [原生进程验收](native-runtime-acceptance-2026-11-17.md)。本轮另以隔离 `APPDATA` 启动 Windows Release 查看端，实测 800×600 首页侧栏滚动及服务设置对话框滚动/Tab；将窄窗口回归固定为 `home_page_test.dart` 800×600，首页测试 60/60 通过，`flutter analyze` 无问题，Release 重建成功。

2026-11-18 Flutter 回环补测：真实 Release `SessionPage` 在隔离配置下连接仅绑定 `127.0.0.1` 的主机，完成密码认证和首次主机指纹核对/确认后持续约 266 秒；分辨率 1920×1080、目标 30 FPS，主机发送 7869 帧、查看端收到并解码 7868 帧，发送错误为 0。主机启用 `--input-dry-run`，未发送键鼠或文件操作，输入计数为 0。该证据覆盖单机正常 Flutter 视频会话，不代表键鼠/文件或双机验收。日志位于 `%TEMP%\chast-w1-cert-20261118-f32caa63185c4ac785d419455ce08090\host-final.stdout.log`。单机双查看端并发及非目标端继续收流已有补测；Flutter 视频会话中的管理台精准断开已于本轮通过，双机、SCM 服务及真实网络故障仍待验收。

2026-11-18 Flutter 双查看端单机补测：在隔离 `APPDATA` 下同时启动两个真实 Release 查看端，均通过密码认证及首次指纹确认并显示同一主机桌面流。两端同时在线采样 10 秒，主机/A/B CPU 增量分别约 3.27/2.25/1.70 秒。结束 B 后，主机审计记录其已认证会话正常结束（`success=true`，约 294.8 秒）；A 仍运行，置前后的 2 秒画面样本中 12,040 个采样像素有 11,034 个变化（91.64%）。随后本地结束 A，但审计未出现 A 的成功会话结束记录；因此这项并发补测只证明单机并发收流和 B 结束后 A 仍持续出图，不证明 A 正常关闭，也不单独作为管理台断开证据。管理台精准断开已由下方独立的真实页面/API/主机联测通过。测试未执行键鼠/文件操作，也不是双物理机验收。证据目录为 `%TEMP%\chast-w1-multiviewer-confirmed-20261118-91e2ee0796264b2a81f30f6937e3f083`，主机审计为其中的 `host.audit.jsonl`。

2026-11-18 原生键盘回环探针复验：`chast-keyboard-test.exe` 输出 `keyboard failures=0`；`chast-viewer-probe.exe --keyboard` 退出码为 0。探针通过真实 loopback QUIC、`ViewerEngine` 与主机输入注入，将按键送入本进程拥有的前台编辑框，并核对 US `Chast1`、German `zy/@`（含 AltGr）、Legacy `VK_Y`、Unicode 中文提交及 Microsoft Pinyin `你好`。这验证了 Windows 原生远端键盘注入链路；不等同于 Flutter 窗口、双机输入或文件操作验收。

2026-11-18 当前工作区门禁复跑：Flutter `flutter test` **814/814 通过**、`flutter analyze` 无问题；Go `go test ./...` 与 `go vet ./...` 通过；管理台 `app_session_test.cjs` **47/47 通过**；Windows 原生进程验收启用浏览器步骤后 **161.13 秒通过**。该浏览器步骤是真实管理台页面/API/主机/QUIC 文件模式会话的单机联合验收；不替代 Flutter 视频会话交互、双机及生产环境验收。

2026-11-18 管理台真实断开补测：隔离无头 Chrome 登录内嵌管理台，在活动连接列表打开并核对目标 connection ID，页面提交断开后显示“已确认断开”。真实主机接受命令并签署目标已不存在的回执；目标连接消失、非目标连接保持活动；重用页面实际提交的 request key 重试得到同一 command ID。测试使用两个独立 QUIC 文件模式查看进程，故证明真实管理台页面到 API、主机执行及幂等确认链路，不证明 Flutter 视频会话或跨机网络行为。日志首段记录目标 `35355a54a17bcd169a80881df0f0f856` 与非目标 `98016280833d8bd84916f1915993fa86`；产物在 `build/native-runtime-20261118-051723-6d6be834/run-1261003824/`。

上述“代码闭环完成”不等于功能已完成。只有代码、自动化、实机或生产证据全部满足发布门槛后，才能改为“已完成”。

2026-11-18 Flutter 视频会话管理台断开验收：将窗口自动化从不确定前台的 `SendKeys` 改为直接向目标 Flutter HWND 发送输入，并保存输入前/后的窗口截图。隔离 Release Flutter 查看端通过真实主机认证、首次指纹固定并收到 1920×1080 HEVC GPU 帧后，管理台页面按 connection ID 请求断开；页面显示“已确认断开”，主机签名 `confirmed_absent` 回执被接受，Flutter 窗口进程仍存活，另一个 QUIC 文件模式会话保持 active。随后同一用例完成控制面故障、回执恢复、代理重启、主机崩溃/runtime 隔离及受管 3/4、本地 2/3 会话上限。总耗时 161.32 秒；日志在 `build/native-runtime-20261118-180527-cd863944/acceptance.log`，运行证据在 `build/native-runtime-20261118-180527-cd863944/run-2795422946/`。非目标仍活动的会话为文件模式，未证明其持续视频收流；本轮也不替代真实键鼠/文件交互或双机验收。

2026-11-18 双 Flutter 视频会话管理台断开补测：隔离启动两个独立 Release 查看端，均接收真实 1920×1080/30 FPS HEVC 桌面流并显示统计面板。管理台页面对目标连接执行断开并收到主机签名 `confirmed_absent` 回执；非目标连接仍为 active，查看端进程保持运行。断开页面操作期间，以 250 ms 间隔对非目标 Flutter 会话窗口采样 56 张 PNG，统计面板区域有 50/55 组相邻图像变化；首末截图中接收/解码帧计数从 173 增至 707。该测试没有启用远程键鼠或执行文件操作，也仅是同机 loopback。Go 用例耗时 43.08 秒；日志在 `build/native-runtime-20261118-185528-4b34fb51/acceptance.log`，运行目录为 `build/native-runtime-20261118-185528-4b34fb51/run-1266503374/`。

2026-11-18 本轮补充修复：首页令牌输入框按回车时，使用地址框内容发起连接，避免将令牌作为地址。新增页面回归同时核对目标主机、端口与令牌；测试设备存储覆盖 `touch`，避免写入真实用户配置。修复后首页测试 61/61、Flutter 全量测试 815/815 通过，`flutter analyze` 无问题；管理台 Node 回归 47/47、脚本语法检查及 `git diff --check` 通过。全量 Flutter 日志为 `build/w1-flutter-full-20261118-final.log`。

2026-11-18 最新 W1 本机组合验收：修复管理台连接详情快速切换竞态，旧详情的异步 `close` 事件不再清空已打开的新连接；管理台页面回归 **48/48** 通过。原生验收配置此前把不接受的 `tunnel_listen=127.0.0.1:0` 写入主机，解析器会退回默认通配监听；测试现改为分配独立回环 UDP 端口，实测 tunnel 监听在 `127.0.0.1`。Release Flutter 文件浏览器实际上传、下载 **524325 字节**，源文件、主机接收副本和保留下载副本 SHA-256 均为 `7F942F752AD9EEE5ED89B3EE510E50B5A7A0684B33D07943C315A55F0CE36446`。随后以真实管理台页面断开目标 Flutter 会话；双 Flutter 组合中的非目标连接保持 active，55 张窗口样本里统计区有 46/54 组相邻样本变化。单 Flutter 全流程（含故障恢复、runtime 隔离及连接上限）177.05 秒通过；双 Flutter、文件传输与管理台断开组合 54.66 秒通过。当前工作区 Go `go test ./...`、`go vet ./...` 通过，管理台 Node 回归 48/48，`host_settings` CTest 1/1 通过。证据目录：`build/native-runtime-20261118-214914-882e8a81/` 与 `build/native-runtime-20261118-215415-dbfc4d4a/run-369350478/`。这些都是单机 loopback 验收，不是双物理机、键鼠或跨网验收。

2026-11-18 Flutter viewer 策略真实投递、更新及撤回补测：`tools/test-native-runtime.ps1 -Flutter -ViewerStrategy` 通过（Go 用例 50.90 秒）。首个真实 Flutter 会话的五项 viewer 设置在 revision 1 全部收到 `applied`；保持该会话 active 并更新策略后，第二个会话实际取得 revision 2、五项均 `applied`，首会话原 delivery context 的回执仍保持 revision 1。删除策略分配后，后续第三个会话取得 revision 3 空配置并回报空结果 `applied`。三阶段证据位于 `build/native-runtime-20261118-222855-69bd0658/`。这是单机 loopback 实际 delivery/receipt 及下一会话更新、撤回证据；双机/跨网及 Flutter 键鼠的跨机实机验收仍待完成。

## 2.1 2026-11-19 最新结论

`tools/test-native-runtime.ps1 -BuildDirectory build\root -Flutter -InputInjection` 已完成单机真实 Flutter 键鼠释放验收：控制开关状态、鼠标与 A-down 下行、主机收到 `InputRelease`、release barrier 入队和 `release_all()` 注入 A-up 均有轨迹证据；A-up 位于物理清理边界之前，边界之后没有第二条远端 A 事件。Go 验收通过，耗时 12.391 秒。范围仅为 loopback + dry-run，不代表双机或真实桌面输入注入。

证据目录：`build/native-runtime-20261119-180114-107055db/run-2803120376/`，主机轨迹为 `input-events.jsonl`。修复前失败目录保留于 `build/native-runtime-20261119-001020-ef1059e1/run-2160080674/`。完整状态与验收边界见 [2026-11-19 状态文档](w1-status-and-next-plan-2026-11-19.md)。

临时 SYSTEM 服务监督验收已有全 PASS 日志，但仅证明临时服务监督路径，不证明正式 SCM `--install`、`--run`、`--worker`、服务身份或安全桌面。

2026-11-19 SCM 只读预检：Release `chast-service` 重建、`--help`、SCM 外 `--run` 拒绝启动，以及 `service_log`、`host_parity`、`host_security`、`host_settings`、`host_multi`、`host_i18n`、`lock_after_session`、`host_ticket_lease` CTest 共 8/8 通过。检查时本机没有 chast 服务注册或 `%ProgramData%\chast\host.ini`。正式安装会写机器配置、创建自动启动服务并调整防火墙，尚未确认本机是可回滚测试环境，因此未执行；范围与后续门槛见 [W1 状态文档](w1-status-and-next-plan-2026-11-19.md)。

## 2.2 2026-11-20 最新结论

SCM 安装/卸载编排新增快照、逆序回滚及 fake SCM/防火墙事务覆盖；停止请求失败时也会查询当前 SCM 状态，并尽力恢复安装/卸载前的运行或暂停状态。防火墙规则创建改用 Firewall COM `INetFwRule`/`Rules.Add`，owner 信任判定有独立纯策略测试。Release `chast-host`、`chast-service` 与 P1 测试目标构建通过；最新完整 P1 CTest 为 18 项中 17 项 PASS、`machine_state_security_untrusted_owner` 因无法启用 `SeRestorePrivilege`（错误 1300）单独 Skipped，总耗时 188.52 秒，`host_parity` 用时 124.10 秒。该 Skipped 不是通过，6 项合成 SID 策略断言也不等同于真实 NTFS owner 集成验收。

本轮未执行正式 `--install`/`--uninstall`、真实 SCM 生命周期、Firewall COM 写入、真实 ProgramData ACL 修改或双机测试；测试前后确认无产品服务/进程、机器配置及产品防火墙规则。真实 SCM/COM 失败回滚、owner 集成分支、生产 PostgreSQL 拓扑和双机/跨网验收仍待专用环境。具体证据与限制见 [2026-11-20 W1 状态文档](w1-status-and-next-plan-2026-11-19.md)。

补充验证：Firewall COM 规则属性现先设协议再设端口；真实 `INetFwRule` 内存对象的 UDP/TCP 配置与读回测试通过。SCM 停止超时的回滚路径现会按查询到的状态等待/恢复原状态，并避免对仍运行的服务重复启动。`chast-host`、`chast-service` Release 重建通过；完整 P1 CTest 复跑为 17 项 PASS、owner 专项因错误 1300 Skipped，总耗时 188.52 秒。测试未调用 `INetFwRules::Add`，不代表真实防火墙规则写入/回滚已验收；只读复查确认无 chast 服务/产品进程、无 `%ProgramData%\chast\host.ini`、无四条产品防火墙规则。

2026-11-20 W2 C01/C02 本机门禁复验：C01 `reference_counted_lease` 与 `viewer_awake_request` Release CTest 重建后 2/2 PASS；Flutter `analyze --no-pub` 无问题、全量测试 825/825 PASS、Windows Release 构建成功。C02 当前工作区包含按设备持久化的视图/光标倍率控制，并覆盖主视图、桌面多显示器布局及独立显示器窗口；新增测试验证变焦输入映射、独立光标热点、普通滚轮远端转发与 Shift+滚轮本地横向平移，并在固定逻辑窗口尺寸下模拟 DPR 从 1 到 2，确认相对输入倍率同步更新。上述均为代码/单机自动化证据，真实混合 DPI、旋转、全屏与多屏视觉验收尚未完成。未启动远端会话、未更改持久电源设置、SCM、ProgramData 或防火墙；双机验证继续后置。

2026-11-20 W2 C03 首个实现切片：独立远端显示器窗口首次打开时，会将远端虚拟桌面布局等比例映射到本机虚拟桌面；单屏远端使用本机主显示器区域。已有按设备/远端显示索引保存的手动窗口位置继续优先。几何边界的 Release CTest 1/1 通过，Flutter analyze、全量测试 825/825 和 Windows Release 构建通过。该切片没有实现多连接标签页、音频/录制状态隔离，也未做真实混合 DPI/显示器热插拔验收；双机验证仍后置。

2026-11-20 W2 C03 本机显示拓扑恢复与隔离回归：独立显示窗口收到 `WM_DISPLAYCHANGE` 后检查当前矩形；可用交集不足 320×240 时，按远端屏幕拓扑重新映射，并在系统显示拓扑尚未稳定时每 250 ms 重试、最多约 10 秒。关闭时及下次恢复时均忽略可用交集不足 320×240 的旧位置。几何/当前显示器及位置持久化 Release CTest 均通过，`display_layout` 连续 10 次通过；位置测试验证 peer/display 索引隔离与更新保留，不模拟显示拓扑变化。没有实际拔插显示器，因此不代表物理热插拔验收。架构审计确认每个独立会话窗口创建自己的 `SharedViewerSession`/`ViewerEngine`；新增 `viewer_session_isolation` CTest 1/1 通过：双 ViewerEngine loopback 的会话音频选项状态、本地录制目录与停止行为彼此隔离，停止一个 viewer 后另一个仍收流/录制，两份 VP9 MP4 均通过重开校验。同进程双 Flutter 窗口 loopback 验收也通过，精确断开其中一条连接后另一条仍 active。真实逐窗口录制/音频 UI、实际 DSP、物理热插拔或双机尚未验证；多连接标签页仍未实现。

2026-11-20 录制文件名并发冲突修复：发现查看端默认文件名只有秒级时间戳，且 FFmpeg 写入会截断同名文件；两个同秒启动的会话可能覆盖录制。`Mp4Recorder` 现只在首个关键帧到达时用 Windows CRT `O_CREAT|O_EXCL` 原子占用候选文件名，冲突时递增编号；首个关键帧前不创建文件，初始化失败则删除本次占位文件。新增并发录制器/分段回归，验证四个 MP4 均可重开、路径互异、既存哨兵内容不变、无关键帧不留下空文件。Release `chast-mp4-recorder-test`、`chast-viewer-probe`、`chast-quic` 构建通过；MP4 专项测试及 `viewer_session_isolation` loopback 探针通过。测试产物仅在隔离目录 `build/test-temp/mp4-exclusive-run-b95d76d7b21c4b9a9d0af6c7b9a394f1/`；保留既有 LNK4098/LNK4199 链接警告。此为单机文件协调和回环证据，不替代双机验收。

2026-11-20 C03 无弱网 WASAPI 播放基线：重建当前源码的 `chast-quic` 后运行 `build\Release\chast-quic.exe verify --audio --play --seconds 25`。QUIC loopback 通过，Opus 48 kHz 立体声收发 2499 包且无缺口/解码错误，解码 24.99 秒；实际 WASAPI 播放 1176960 frames，2 次 underrun、400 ms starved、42 dropped，audio-latency 30.0 ms、A/V skew +22.8 ms。该单次稳定链路 skew 满足既有 ±40 ms 目标；需重复测试评估波动。

2026-11-20 C03 弱网 WASAPI 播放验收：同一重建版本运行 `build\Release\chast-quic.exe verify --netem --audio --play --seconds 25`，使用默认弱网配置（80 ms 基础延迟、20 ms 抖动、3% 丢包、1000 kbps，4–12 秒劣化窗口）。弱网整体验收通过，音频发送 2500 包、接收 2494 包（0.24% 丢包），解码 24.94 秒，无 CRC/解码/协议错误；实际 WASAPI 播放 804960 frames，2 次 underrun、8170 ms starved、812 dropped，audio-latency 26.1 ms、A/V skew +18.0 ms。与单次无弱网样本相比，弱网多出约 7770 ms 空转和 770 个丢弃帧；验收断言并未限制这两项播放连续性指标，因此不能据整体验收通过判定听感质量合格。

2026-11-20 C03 真实麦克风 loopback：构建 `chast-viewer-probe` 后运行 `build\Release\chast-viewer-probe.exe --real-microphone`。ViewerEngine 打开默认 `麦克风 (USB Audio Device)`，实际 WASAPI 采集并通过仅绑定 loopback 的 QUIC 发送；174 个上行包中主机解码 173 个，收到 83160 个采样，RMS 0.4、峰值 27；AEC/降噪处理计数分别为 39840/41280 帧。撤销会话麦克风权限后采集停止，视频又收到 15 帧；全程没有保存录音或播放麦克风数据。该结果证明设备打开、采集、编码、传输、解码和撤权路径；输入电平很低且没有下行播放参考，不能证明可懂语音或 AEC/降噪效果。

## 3. 仍待完成

### 3.1 W1 外部验收

1. 使用第二台 Windows 实机完成跨机 Flutter 查看端、键鼠操作和复杂网络验收。真实 Release Flutter 文件浏览器已在单机 loopback 下完成上传/下载并逐字节核对 SHA-256；键鼠释放序列现已在本机 loopback + dry-run 下通过，跨机文件传输、双机键鼠和复杂网络仍未验收。双 Flutter 组合中，管理台断开目标会话时非目标连接仍 active，55 张样本的统计区域有 46/54 组相邻变化。
2. 自动化覆盖已验证 host 的 default/locked/本地恢复/未知键准入，以及 viewer 的 default/locked/显式本地偏好/未知键回执和会话快照。`SessionPage` 集成回归覆盖五项 viewer 设置：默认建议只在新会话应用、续票收到新建议不改当前快照、下一会话读取新策略，以及本地显式路由/WebSocket/录制/剪贴板/视图偏好优先。真实 Release Flutter 单机已验证五项逐键回执、策略更新由下一会话取得新 revision、分配撤销后下一会话取得空策略；双机/跨网复验仍待完成。受管三连接准入上限边界已完成单机原生进程验收。
3. 在 Windows SCM 服务/worker 路径验证启停、崩溃恢复、账号切换、锁屏和安全桌面；便携托盘运行不能替代服务安装验收。
4. 验证真实断网、重连、跨 NAT、IPv6、代理/CDN、旧回执重放和较长故障窗口；当前 503 只覆盖本机回环控制面。
5. 完成全管理台响应式、键盘和辅助技术覆盖，以及生产 PostgreSQL 拓扑、整库灾备、目标 RPO/RTO 和故障切换验收。本轮修复 tab 键盘导航/ARIA 关联、表格滚动区键盘访问及窄屏双列溢出；Node DOM 契约回归 47 项通过。Chromium 实际检查了 320/375/768/1280px、12 个面板和 18 个表格滚动区，未发现页面/双列溢出或无名称交互控件，并实测 tab 与表格键盘导航；屏幕阅读器和生产数据库验收仍待完成。

### 3.2 W2 日常使用连续性

| 任务 | 状态 | 后续实现 |
| --- | --- | --- |
| C01 | 部分完成 | 连接前默认仅查看偏好、主机 LAN 发现设置及查看端会话期间的 Windows 防休眠请求均已实现；请求由进程级引用计数共享。双 Flutter Release loopback 已验证首会话结束释放单个租约、兄弟租约保留，以及末会话结束后租约归零；迟到获取竞态和 Flutter 终态释放也已修复。物理电源行为、长时实机及双机验收仍待完成 |
| C02 | 已实现，单机自动化通过；场景验收待完成 | 按设备保存 5–1000% 视图倍率和 25–400% 光标倍率，支持自适应/原始大小基准；主会话、桌面多显示器布局及独立显示器窗口已接入。自动化覆盖源画面输入映射、光标热点/独立倍率、普通滚轮远端转发与 Shift+滚轮本地平移，并覆盖逻辑窗口尺寸固定时 DPR 从 1 到 2 的相对输入倍率更新。真实混合 DPI、旋转、全屏及多屏人工验收仍待完成 |
| C03 | 多连接基础已实现；历史关闭退出风险仍未关闭 | 已实现窗口布局恢复、连接/录制隔离、多连接标签、输入释放/后台拒绝、逐标签录制/静音和合成多显示器子窗口归属；本机 `Ctrl+Tab` / `Ctrl+Shift+Tab`、重复消息防连切及 runner trace 验证的 WM_KEYUP 消费均有真实 Flutter loopback 证据；真实 UIA 已验证长标题及稳定序号、唯一选中、Select 往返对应可见会话，以及新建连接 Invoke 回首页并保留会话；已修复方向键切换后焦点离开标签的问题，验证左右箭头往返、基础选中/焦点事件并检查焦点框；原生标签栏 Tab/Shift+Tab 遍历、释放后移入内容及失活取消也已通过；2026-11-28 又接通 Flutter 本地控件首尾返回标签栏的双向边界，控制开启的 host dry-run 证明本地导航不发送按键且远端 Tab 仍正常。2026-11-28 以合成双逻辑显示器两次复验子窗口跟随标签/父连接断开隔离；合成音频静音与 session-scoped awake lease 也通过 Release loopback。2026-11-25 已修复 `PruneClosed()` 每条消息重建标签导致 tooltip 隐藏的问题；固定 Release loopback 关闭/重连 20/20 轮通过，tooltip 文本/移出隐藏、兄弟连接持续 active 和末尾精确断开均通过。真实无效 HWND 注入使 `PostMessageW` 返回 1400，回滚保留标签/选中项/可见窗口并通过。仍未定位 11-22 历史关闭后查看端进程退出根因，也未模拟消息队列满载；真实语音/AEC/降噪、物理音频/电源/多屏、热插拔、混合 DPI/全屏及屏幕阅读器、关闭辅助技术入口仍待。旧 Ctrl+Tab 单标签 repeat/失活 key-up 清理已修复，真实本地焦点正反向回归通过；远端 physical/local/legacy Ctrl+Tab 已通过实际捕获 dry-run，Legacy 钩子发送遗漏已修复；本地栏 Ctrl+Tab 保留原生焦点。完整证据见[多连接标签记录](multi-session-tabs-design-2026-11-21.md) |
| C04 | 主要功能已实现，本机分项验收通过；真实设备/应用验收待完成 | 已有文本预览/按键发送、触控板速度、边缘滚动/样式、SVG（CCLB v5，协议 v79）和五项可配置快捷键。2026-11-28 发送文本旧草稿、设置对话框、键盘模式迟到回执/慢停止/聊天焦点、特殊组合键归属/失败释放/旧菜单、剪贴板准备失败、触控板旧手势/方向映射均有修复和定向回归；设置相关 101/101、键盘生命周期相关 65/65、特殊键菜单相关 66/66 为各自切片证据。当前源码 analyze、Release 构建及实际窗口特殊键/输入法/发送文本/多标签输入与录制隔离组合 **53.84 秒 PASS**，主机 dry-run。详见本页顶部专题；本轮未运行全量发布门禁。真实系统剪贴板/应用间 SVG、双机目标应用键入、其他 IME/候选窗、物理触控板仍待 |
| H03 查看端与主机归档 | **本机实现与整链 loopback 验收完成** | 查看端真实 Flutter Windows 进程强杀后可恢复服务端 offset、哈希归档并清空队列；主/显示子窗口 intent、账号/服务器隔离、编号分段幂等恢复、无会话冷启动 drain 和未封口提示均有覆盖。主机入站归档已由真实便携 `chast-host` 加载 opt-in 设置、合成画面 VP9、封口 MP4，并经其 `TunnelProcess` 启动的真实 tunnel 完成 owner 绑定归档和哈希核对；源文件保留。正式服务/ProgramData/防火墙、生产部署、双机及源文件自动清理策略仍待 |

### 3.3 W3 企业协作与治理

| 任务 | 待实现范围 |
| --- | --- |
| A01–A03 | 地址簿密码端到端加密设计，个人与共享簿密钥封装、恢复、轮换、撤权；独立命名共享地址簿；跨设备密文同步，服务端不得保存地址簿明文密码 |
| S04 | Control Role 命名角色及继承/启用/禁用三态覆盖，明确与 Strategy、访问票据和权限上限的求值顺序 |
| S05 | 独立告警、管理台查询/筛选、schema v31 持久邮件任务与后台 worker 已实现；待确定事件目录/风暴策略、重复投递语义和生产留存值，并完成 PostgreSQL、真实 SMTP 与浏览器验收 |
| S06 / v33 | 邮箱验证、一次性邀请、用户设备白名单及管理员登记/启停/撤销界面已实现；Go 全量、vet、Flutter 880/880 与 analyze、管理台 Node 53/53 通过；PostgreSQL、SMTP、部署浏览器和双机设备恢复仍待验收 |

### 3.4 W4 主机与生产部署

| 任务 | 待实现范围 |
| --- | --- |
| H01 | 部分完成：helper/session-worker、service handler、manager runtime、本机 approval receipt、原 viewer 生命周期 owner 与 per-viewer capture 视频路径已接线；授权 viewer 使用独立 CPU BGRA→software VP9 源，兄弟 viewer 保持原 codec，限主显示器/VP9/单路/最高 5 FPS，grant 仅含 capture。撤权立即关闭 Ready gate，在途 RPC 后台排空，再执行 Stop/ACK/进程退出。Capture 失败已有 fake-task 回退回归；manager IPC 使用 request-correlated 泛化结果，失败时 fail-closed、不转发 child 诊断；集成覆盖 cleanup 首拒绝/异常/成功重试、错误 request ID 回执拒绝，并经 `HostServer` 验证 viewer 失败终态、gate 关闭及共享 H264 保持（`portable_helper_elevation` 连续 3/3）。2026-11-27 staging 新增创建目录前 durable root intent；恢复扫描选择支持 intent-only、缺失 record 和 legacy record，冲突失败关闭；intent 临时文件及目录/intent 清理失败可保留重试。隔离回归覆盖候选/临时文件边界与目录删除重试；Release host/service/lifecycle/parity 构建通过，lifecycle 与 manager lifecycle CTest 各重复 3/3。2026-12-03 起发布真实性改为项目自管 Ed25519 清单（不再购买公共 CA）；当前构建未配置发布公钥/key id，正向 staged launch 仍 fail-closed。真实 ProgramData 文件扫描/ACL、UAC、SCM/SYSTEM、桌面/安全桌面和崩溃恢复仍未实机验收。键鼠来源冲突未解决，grant 继续关闭，需 WDK/source-isolated HID。下一步配置发布公钥/key id，再在隔离管理员环境进行正向产品链路验收。 |
| H02 | 扩展虚拟显示后端、自定义分辨率、驱动签名/分发条件及多 GPU、HDR、热插拔回退 |
| H03 | 本机集中上传、断点续传和幂等归档已实现并通过真实便携主机 loopback 整链；生产服务/部署与双机验收后置，源 MP4 自动清理/保留策略仍待定义 |
| O01 | 活动连接与指令已落库，快照 CAS 已修复且有 SQLite 双 Store 回归；仍需 PostgreSQL 双 Store 验证、共享限流、录制存储和跨实例写入协调，以及实际两实例指令投递与故障接管验收 |
| O02 | 已有 PostgreSQL 后端和本地集成证据；生产 TLS、最小权限、数据库与录制文件一致恢复、故障切换、滚动升级和监控仍待。先确定 RPO/RTO 和既有会话连续性目标，再做生产拓扑演练 |
| O03 | 面向受限网络的自有协议 API 回退通道；需求若是 RustDesk 官方代理协议，则另立条件项目 |
| O04 | 定制客户端配置/品牌管理、构建产物关联、签名、下载、升级与回滚 |

### 3.5 W5 发布候选验收

完成真实 Windows 功能矩阵、双机及复杂网络、RustDesk 同条件 A/B、PostgreSQL 多实例容量和故障接管，以及完整 Flutter、Go、Windows Release、原生 CTest 和浏览器门禁。缺少的硬件、网络或生产环境继续明确标为待验收，不以本地回环或模拟回执替代。

### 2026-11-30 Windows 显示卸载补偿进度快照

CRI1 身份、CRR1 文件前缀引用后，新增内部 CDB1 将用户桌面恢复引用绑定到原 CDL3/CDC3 operation 与管理员 decision；基线关联回归 **9/9 PASS，220.63 秒**。本轮进一步明确冲突矩阵：活跃 topology/mode 绑定不能由同用户/同 BootId 推导因果关系或恢复顺序；新增回归确认两份活跃记录绑定后仍被 Terminal-only 门槛拒绝，六份隔离证据不变，`display_compensation_run` **1/1 PASS，8.92 秒**。并新增现有补偿准备 session 在 lease 取得、helper 交接前 owner 被终止的隔离进程回归：确认 lease/包锁释放、两份驱动日志不变，但 durable lifecycle 继续阻止普通显示变更；此前 `display_installer` **1/1 PASS，82.56 秒**。本轮又实现内部只读联合 reservation：独占保留指定 CDL3/CDC3、活动桌面 journal 与 immutable CDB1，安装 gate 后建立 topology 排他标记，重验记录身份；覆盖双/单依赖、错误身份、未选依赖、冲突、活动 installer Job 及 owner death，Release `display_compensation_run` **1/1 PASS，10.19 秒**。该 reservation 仍非活动多事务协调器：语义目标与 DAG、CCO1 持久决策/进度、worker/helper 精确句柄交接、设备效果重验及产品入口均未实现；本轮扩展后的 `display_installer` 全量进程回归 **1/1 PASS，82.62 秒**。实机驱动、显示、跨登录/重启及 W5 门禁仍未完成。详情见[补偿设计记录](display-uninstall-compensation-design-2026-11-29.md#2026-11-30-多事务依赖语义与冲突矩阵)。

### 2026-11-30 CPM1/CVD6 只读语义解析进度

新增 CPM1/DPM1 纯解码器、CVD6 只读语义解码器及 CPM1→CUT2→CVD6 输出身份映射器；确认 CPM1 保存的是 monitor device-interface path 而非 PnP instance，唯一映射后才返回 CUT2 PnP instance 和 CCD target。隔离 Release CTest：`persistent_display_mode` **1/1 PASS（8.79 秒）**、`display_compensation_run` **1/1 PASS（10.38 秒）**、`display_topology_recovery` **1/1 PASS（75.44 秒）**。当前只证明语义解析/身份关联与 fail-closed 分类；尚未比较模式目标与布局最终态兼容性，也未决定多事务目标选择、实现 CCO1/DAG/helper 接班或真实恢复。相关设计与限制见[补偿设计记录](display-uninstall-compensation-design-2026-11-29.md#2026-11-30-cpm1cvd6-只读语义解析与身份映射)。

### 2026-11-30 CPM1 runtime mode / CCD 兼容性

新增只读兼容性评估器：要求先有唯一 CUT2 输出映射，并复核候选 CVD6 path 的 monitor interface、adapter LUID、target ID；再只比较 CPM1 管理的 runtime 尺寸、色深和可精确确认的刷新率。确定不一致返回 Conflict；分数/矛盾刷新率或未知 pixel format 返回 InsufficientEvidence，不四舍五入。测试另覆盖 CUT2/CVD6 目标一致、CVD6 expected 与 CPM1 冲突及合法 source-only 目标。Release `chast-display-topology-recovery-test` 构建通过，`display_topology_recovery` **1/1 PASS（75.14 秒）**。这不决定采用卸载前 CUT2 还是旧事务目标，也未解决未被 CCD 表示的 saved registry mode；CCO1 与活动多事务恢复仍未实现。详见[补偿设计记录](display-uninstall-compensation-design-2026-11-29.md#2026-11-30-cpm1-runtime-mode-与-ccd-布局目标兼容性)。

### 2026-11-30 CVD6 完整输出集合映射

新增只读映射，要求 CVD6 original、expected、pending（若存在）的每个输出都通过 monitor interface + target adapter LUID + target ID 唯一对应 CUT2；同时保留双方 source 路由信息但不把 source ID 差异误判成显示器身份冲突。支持 target timing 未选择的 source-only 路径。缺输出、错配、歧义或证据无效时报告快照/输出索引并清空所有部分映射。Release `chast-display-topology-recovery-test` 构建通过，`display_topology_recovery` **1/1 PASS（74.78 秒）**。映射不选择最终目标、不排序事务，也不授权 CCO1/helper/设备动作；相关详细约束见[补偿设计记录](display-uninstall-compensation-design-2026-11-29.md#2026-11-30-完整-cvd6-输出集合映射到-cut2)。

### 2026-11-30 CPM1 runtime 与 saved mode 独立观察

新增纯语义分类器，按 CPM1 plane 0（runtime）或 plane 1（saved per-user registry mode）分别将独立观察值分类为匹配 original、wanted、两者或两者皆非；字段掩码不完整/不规范时拒绝证据。它不从 CCD 推断 saved mode，也不把数值匹配解释为写入成功、事务完成或执行授权。Release `chast-display-topology-recovery-test` 构建通过，`display_topology_recovery` **1/1 PASS（75.08 秒）**。真实 saved registry 观测和最终处置策略仍待；详见[补偿设计记录](display-uninstall-compensation-design-2026-11-29.md#2026-11-30-cpm1-双模式面独立观察分类)。

### 2026-11-30 CPM1 runtime 候选兼容性矩阵

新增只读矩阵，分别比较 CPM1 runtime original 与 CUT2 基线、CVD6 original/expected/pending；要求 CPM1 输出和 CVD6 整体输出集合均先完成 CUT2 唯一身份映射，映射失败不发布部分候选。输出在某一或全部 CVD6 快照缺席时单独标记，同时保留 CUT2 比较，不误报为兼容或冲突。矩阵仅供候选比较，不选择最终状态，也不覆盖 saved registry mode。Release `chast-display-topology-recovery-test` 构建通过，`display_topology_recovery` **1/1 PASS（75.37 秒）**；最终目标政策、saved mode 处置、CCO1/DAG/执行仍待。详见[补偿设计记录](display-uninstall-compensation-design-2026-11-29.md#2026-11-30-cut2cvd6--cpm1-runtime-只读候选矩阵)。

### 2026-11-30 CPM1 runtime 证据严格性

runtime 模式比较现在拒绝缺少必需字段、未知字段、越界值和不规范布局字段；单测确认布局旋转/桌面位置变化不会被误报为 CPM1 mode 冲突，因为该事务不写这些字段。Release `chast-display-topology-recovery-test` 构建通过，`display_topology_recovery` **1/1 PASS（74.99 秒）**。这是单输出 mode 关系，不替代完整布局验收；未触碰真实显示、驱动或注册表。详见[补偿设计记录](display-uninstall-compensation-design-2026-11-29.md#2026-11-30-cpm1-runtime-证据严格性复核)。

### 2026-11-30 CPM1 输出映射纳入联合只读观察

新增独立 CUT2-only 映射：仅选中 CPM1 时不再要求伪造/提供 CVD6 语义；唯一映射以单独的 `UniqueBaselineMatch` 分类，将卸载前输出索引、PnP instance、CCD target adapter LUID/ID 写入 `DisplayDriverRecoveryPersistentModeObservation`，避免与“也在 CVD6 出现”的 `UniqueOutputMatch` 混淆。缺失、错 adapter、重复身份或 CUT2 证据不完整均拒绝并清空整份观察。CVD6 仍由原完整映射器单独交叉核验 interface + target tuple，回归覆盖一致、错 target 和无交集分类；联合观察目前只附带 CUT2 身份映射，不把已选择的 CVD6 隐式提升为 CPM1 目标或授权。Release 三个相关目标构建成功；`persistent_display_mode` **1/1 PASS（8.74 秒）**、`display_compensation_run` **1/1 PASS（10.08 秒）**、`display_topology_recovery` **1/1 PASS（74.96 秒）**、`display_installer` **1/1 PASS（82.60 秒）**。仅隔离日志和合成拓扑；未触碰真实显示、驱动或注册表。下一步先评估是否需将“同时选中时的 CVD6 交叉映射”也纳入联合观察结果，再处理 saved-plane 目标政策；不启动 CCO1/活动恢复。详见[补偿设计记录](display-uninstall-compensation-design-2026-11-29.md#2026-11-30-cpm1-输出映射与联合观察)。

### 2026-11-30 usbmmidd 精确输出重建能力复核

只读重新核对已固定 SHA-256 的本地供应商包 `build/usbmmidd-reference-20261129.zip`（`629b51e9944762bae73948171c65d09a79595cf4c771a82ebc003fbba5b24f51`）内 `idd_instructions.txt`：文档化的虚拟输出启停接口是 `enableidd 1/0` 数量增减，没有逐实例创建键、请求 ID 或可查询的持久操作回执。对包内 `deviceinstaller64.exe` 只做内存字符串静态检查，看到通用 DevCon 类 PnP install/remove/enable 功能；这不证明创建的 USBMMIDD 逻辑输出能复用原 PnP instance，隐藏/未文档化语义未验证。这里只能得出“现有受支持接口不足以证明精确重建”，不宣称未公开接口绝对不存在。未提取或执行包内程序，未安装驱动/改注册表。精确 PnP 输出恢复仍不得用数量、枚举顺序或近似模式冒充成功；继续保持 pending，直到取得供应商支持的稳定映射/回执契约或产品明确改变目标。

## 4. 执行顺序

执行拆单沿用 [分支基线与下一步计划](branch-baseline-and-next-actions-2026-11-20.md)，账号安全功能的产品优先级和验收计划见[账号安全与企业治理计划](account-security-priority-and-next-plan-2026-11-24.md)，最新退出条件以 [2026-11-21/22 审核修复记录](review-fixes-2026-11-21.md) 为准。标签关闭冲突已复现为关闭子标签后查看端进程退出，但退出来源未定位；按既定约束不改关闭路径，保留为未解决项。H03 查看端 HTTP 强杀重启及主机入站录制真实 `chast-host`/tunnel 整链均已有单机 loopback 证据；正式服务、生产部署及双机后置，源 MP4 自动清理策略尚未定义。C04 已实现剪贴板按键发送、触控板、SVG 和可配置快捷键；按设备条件继续补物理键盘/IME、真实应用剪贴板、触控板、显示、音频和电源验收。W1 环境验收继续保留，双机按既有安排后置。

1. 完成 W1 外部验收并汇总剩余缺口；环境未就绪时继续补齐可验证的测试工具、失败路径和文档，不虚报发布门槛通过。
2. W1 外部验收仍未收口；按 2026-11-20 用户决定，双机验证后置。C01 默认仅查看偏好、查看端会话保活租约、LAN 发现与 host/viewer Strategy 配置优先级已完成本机定向测试及 UDP 回环复核（本节 2026-11-25 记录）。仍保留真实 OS 电源行为、长时实机及 W1 外部验收待办；不把单测/回环当作物理设备或双机证据。
3. C03 最新固定构建已通过干净/弱网各五轮组合门禁，保持原有 ±40 ms 稳定链路 skew、3000 ms 弱网帧龄及默认码率。标签切换输入安全、兄弟持续收帧/录制、A/B 原生录制状态隔离、合成静音源下 Flutter 音量按钮路由、双标签首断/末断 lease 释放及合成双显示器拓扑下父子窗口关闭/兄弟存活均已有 loopback 证据。标签关闭仍作为独立问题不改关闭逻辑；真实语音/AEC/降噪、物理音频设备与电源行为、物理混合 DPI/旋转/热插拔依环境单列。
4. 并行开展 A01 密码同步安全设计和 O01/O02 生产部署设计；设计通过评审后再实现共享地址簿、多实例协调和生产数据库能力。
5. 随后按[账号安全与企业治理计划](account-security-priority-and-next-plan-2026-11-24.md)完成 S05/S06/v33 的 PostgreSQL、SMTP、部署浏览器和双机设备恢复验收；再实施 A02/A03、S04、H01/H02、O03/O04 和 H03 源文件保留策略，最后执行 W5 发布候选门禁。

新发现的账号隔离、越权、数据丢失、错误断开或核心连接阻断问题优先于功能扩展。

## 5. 范围决定

macOS、Linux、Android、iOS 完整产品化，官方 RustDesk hbbs/hbbr 无修改客户端兼容，远程打印、Switch Sides、AV1 4:4:4、软件 VP8/AV1、静默自动更新、MaxMind 自动地理选路和 LDAP 组同步不进入当前默认范围。改变这些取舍需要先更新产品决定并单独立项。

## 6. 证据入口

- [分支基线与下一步执行计划（2026-11-20）](branch-baseline-and-next-actions-2026-11-20.md)
- [功能完成情况与后续计划](feature-status-and-plan-2026-11-16.md)
- [RustDesk 对照审核执行方案](rustdesk-execution-plan-2026-11-16.md)
- [W1 2026-11-20 当前状态与后续计划](w1-status-and-next-plan-2026-11-19.md)
- [W1/S01–S02 原生进程验收](native-runtime-acceptance-2026-11-17.md)
- [W1/S01–S02 管理台联动验收](strategy-connection-console-acceptance-2026-11-17.md)
- [S03 角色管理台完成状态](s03-role-console-status-2026-11-17.md)
- [S03 PostgreSQL 验收](postgres-console-acceptance-2026-11-17.md)
- [S03 角色并发保护验收](role-concurrency-acceptance-2026-11-17.md)
- [S03 删除、解绑与交互验收](role-actions-acceptance-2026-11-17.md)

## 2026-12-03 证书前提修正

2026-12-04 更新：正式 Ed25519 发布公钥已配置为
`6R6irdomMXUFSCSC6xgN3l6H9PbCd0uG1ywlDvJdEY4`（key id
`90ac8e6837028857`），私钥 seed 保存在仓库外。`dist\chast-0.1.0-setup.exe`
（65,358,605 字节，SHA-256
`b5e2a498226054e39c949226b56e184828fd996e3fcae8ec0237b173bed355ae`）的
host 清单、安装器清单和发布记录验签均通过，错误公钥、缺失边车、篡改
EXE/清单/签名均被拒绝。已配置公钥构建的 H01 lifecycle、authorization、
elevation、manager lifecycle 四项通过；独立 `build-nopin` 验证了无公钥
构建仍 fail-closed。真实机器级安装、SCM/SYSTEM 服务身份、ProgramData
ACL、UAC、安全桌面和崩溃恢复仍未验收，H01 仍保持“部分完成/环境待验”
状态。详见[不依赖公共 CA 的发布与设备信任方案](release-signing-without-ca-2026-12-03.md)。

项目当前和长期都不购买公共 CA 证书。H01 不再以 Authenticode 发布证书或
`CHAST_PORTABLE_HELPER_PUBLISHER_CERT_SHA256` 为前置条件，改为项目自管
Ed25519 发布清单（`chast-release.manifest` + `.sig`）。公钥/key id 编译进
tray；源映像必须位于 `%ProgramFiles%` 且不可被普通用户修改；清单签名、
名称、大小和 SHA-256 在暂存前后及 lifecycle/service/worker 每次使用前校验。
未配置发布公钥/key id 时继续 fail-closed。

不买 CA 的代价仍然存在：Windows 显示“未知发布者”，SmartScreen、
AppLocker、WDAC 和部分 EDR 可能拦截。QUIC 继续自签 + 指纹 pin；服务端 TLS
使用自签证书 + 客户端预置 CA 或企业内部 CA；更新包继续使用项目 Ed25519
密钥；虚拟显示驱动仍必须依赖厂商/Microsoft 已签名包或 Microsoft 驱动签名
流程。完整策略见
[不依赖公共 CA 的发布与设备信任方案](release-signing-without-ca-2026-12-03.md)。

### 2026-12-03 托管更新端到端验收

隔离环境以临时 Ed25519 密钥和真实 `chast-server.exe` 完成托管更新链路：缺失
或错误 `.pubsig` 时服务拒绝进入运行态；合法签名后服务启动并由 `/v1/server`
发布与安装器版本、URL、大小、SHA-256 和发布者签名一致的通告。真实主机更新
测试读取该通告，下载约 65 MB 安装器及 `.release-manifest`/`.sig`，验证服务端
通告、发布者签名和文件摘要，再把暂存路径交给模拟启动器；未实际执行安装器。
专项测试、`go vet ./internal/agent`、相关服务端/发布工具测试和 vet，以及本轮
`go test ./...`、`go vet ./...` 均通过。临时密钥只用于隔离验收，生产发布密钥
已于 2026-12-04 配置；H01 正向链路仍需在隔离管理员机完成 UAC、SCM/SYSTEM、
ProgramData ACL 和真实 helper staged launch 验收。正式发布密钥与此前的临时
托管更新密钥不同，托管更新的生产部署仍需重新用正式密钥生成并核对通告。
