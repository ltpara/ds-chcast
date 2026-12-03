# H01 便携特权辅助服务设计

更新日期：2026-11-28
分支：`codex/complete-workspace-2026-11-20`

> **2026-12-03 证书前提修正。** 项目当前和长期都不购买公共 CA 证书。
> 下文中 11 月记录的 Authenticode publisher pin、WinVerifyTrust 和“等待
> 真实发布证书”均为历史阶段；现行 H01 使用项目自管 Ed25519 发布清单，
> 见[不依赖公共 CA 的发布与设备信任方案](release-signing-without-ca-2026-12-03.md)。

2026-11-28 H01 Capture RPC failure result、相关性与 cleanup 重试：manager IPC 使用 request-correlated `ManagerCaptureFrameResult`，payload 严格为单字节 success/failure；失败时 parent fail-closed 并开始既有 cleanup，成功后才读取 PNG chunks。callback 原始错误不跨 pipe 传输，parent 映射为稳定通用文案，避免将 elevated child 诊断内容送至远端 viewer。集成 manager child→HostServer 故障回归经 event barrier 确认 callback 进入；Capture 失败后 cleanup 首次拒绝、第二次抛异常、第三次成功，child 内检查尝试次数及最终 revoked 状态，parent 验证 viewer `Failed`、Ready gate 关闭、child 退出及共享 H264 保持。另用认证过的隔离 manager peer 返回错误 request ID 的成功 result，parent 拒绝回执、fail-closed 并撤销 forwarding gate。增强故障路径时修正旧 fake-task 回退测试的偶发 IDR 等待波动：恢复 codec 后显式请求 keyframe，最多等待 8 秒。Release `chast-host-parity-test` 构建通过；`portable_helper_elevation --repeat until-fail:3` **3/3 PASS（总计 153.78 秒，单轮 51.21、51.37、51.20 秒）**。manager child、批准 receipt 和媒体均为隔离 fixture，不是 UAC、签名 SYSTEM/SCM worker、ProgramData ACL 或真实桌面采集验收。

2026-11-28 H01 per-viewer Capture RPC 失败与共享流恢复回归：隔离 helper task 先提供 VP9 帧，再注入一次 capture failure 并返回明确 reason；HostServer 将 `Failed` 与 reason 送给原 viewer，撤销 helper task、停止该 capture 源并将 viewer 恢复到共享 H264/IDR。Release parity-test 重建成功，`portable_helper_elevation` CTest（高完整度 `--elevation` 场景）`--repeat until-fail:3` **3/3 PASS**。这证明 fake helper 场景的 host 状态传播和源回退，不证明真实 manager pipe、签名 worker 或桌面恢复。

2026-11-28 H01 cleanup-worker Named Pipe ACK-loss 故障注入：production peer/process identity 检查后与测试共享 request→recovery→ACK 事务函数。隔离 child 与父端使用实际 generation-scoped cleanup Named Pipe 并校验各自进程 identity；journal 是真实受保护临时文件 store，cleanup executor 为只向隔离 marker 写一次的 fake。child 已持久化 `released` tombstone 后在 ACK 前暂停，父端关闭 pipe，放行 child 后确认事务返回失败；再启动新 child，读取 tombstone 后发成功 ACK，marker 计数仍为 1。Release host/service/parity/lifecycle/security 目标构建成功，`portable_helper_elevation` CTest **3/3 PASS**。另将 `portable_helper_lifecycle` 连续复跑 **3/3 PASS**，确认当前空 publisher pin 会在任何提权或 staging 文件操作前失败关闭。这补足的是跨进程 IPC ACK-loss 与 durable retry 语义及缺 pin 门禁，不是签名 SYSTEM cleanup-worker 启动或真实 desktop effect；不访问 ProgramData/SCM。真实 publisher pin 仍未提供，键鼠授权保持 fail-closed。

2026-11-28 H01 HostServer shutdown 与 in-flight Capture RPC 排空：扩展 loopback helper fixture，让 Capture RPC barrier 保持 1.5 秒；确认请求已进入后调用 `HostServer::stop()`，回归验证 stop 撤销 per-viewer task，并在 HostServer 返回前 join 完成当前 capture。此项区分“取消标记已设置”和“在途 RPC/资源真正排空”。同套件还验证 launcher 阻塞期间撤权立即进入 `Cancelled`，launcher 返回后不交付 grant 且子进程退出。Release `chast-host-parity-test` 重建成功；`portable_helper_elevation` CTest **1/1 PASS（50.13 秒）**，全 `host_parity` CTest **1/1 PASS（169.54 秒）**。均为隔离 fake task/launcher/合成媒体，不证明真实 elevated manager Stop/journal cleanup 或 UAC/SCM 产品链路成功。

2026-11-28 H01 lifecycle regression 后 reviewed-nondestructive 全集复验：`ctest --test-dir build/root -C Release -L reviewed_non_destructive --output-on-failure --parallel 4` **68 PASS、4 SKIP、0 FAIL（72 项；152.19 秒）**；更新后的 `portable_helper_elevation` **PASS（33.65 秒）**，`host_parity` **PASS（152.18 秒）**。4 项 Skip 仍是两项 clipboard listener、缺少 `SeRestorePrivilege` 的 untrusted-owner 和 private clipboard station 权限；未把 Skip 折算为通过。没有真实 UAC、SCM、ProgramData、桌面输入或双机操作。

2026-11-28 H01 本机非破坏性复验：Release 重建 `chast-host`、`chast-service`、`chast-host-parity-test`、`chast-portable-helper-lifecycle-test` 与 `chast-machine-state-security-test` 成功。`portable_helper_lifecycle`、`portable_helper_authorization`、`portable_helper_manager_lifecycle`、`machine_state_security` 使用 `--repeat until-fail:3` 各 **3/3 PASS**（12 次测试执行通过）。直接运行 `chast-host-parity-test --elevation` 时，默认 `%TEMP%` 下的受保护 journal/loopback 夹具创建返回 Access denied；将 `TEMP/TMP` 指向 CMake 的隔离 `build/root/test-env/host_parity` 后整组通过。为固定这一环境要求，新增 `portable_helper_elevation` CTest，继承每测试独立的隔离 `TEMP/TMP` 并加入 reviewed-nondestructive allowlist（数量由 71 调整为 72）；该 CTest 连续 **3/3 PASS**。该整组只使用合成媒体和隔离子进程/Named Pipe，未触发真实 UAC、SCM、SYSTEM worker、ProgramData 或桌面输入。另单独运行 `machine_state_security_untrusted_owner`：CTest 标记 Skip；直接运行输出确认 `SeRestorePrivilege` 未分配/不可启用（error 1300），因此真实 owner migration 分支仍未被此机验证。真实 publisher pin 仍为空，所以正向 signed staged launch、SYSTEM/SCM 与 ProgramData 验收继续等待真实发布证书及隔离管理员机；键鼠授权保持 fail-closed。

2026-11-28 H01 same-handle hardening 与真实恢复扫描/临时清理回归：扩展 `machine_state_security` 测试，在隔离且已 harden 的临时目录内创建 no-follow recovery file，并 Flush 后对比旧路径 hardener 与新 handle API。旧 `harden_machine_state_file(path)` 在原事务 handle 仍以 `FILE_SHARE_READ` 打开时，按 `WRITE_OWNER` 重开确实返回 `ERROR_SHARING_VIOLATION (32)`；新 `harden_machine_state_file_handle` 对同一已打开 handle 设置并复核 DACL 成功，handle 与关闭后的路径 trust check 均通过。随后 production recovery writer 用真实 harden/trust callback 写入有效 intent/record，并为另一实例准备有真实 ACL recovery.dat、但 `<id>.intent` 是目录的冲突情形；production root enumerator/decoder 找到有效 intent，candidate selector 不读取冲突记录，仍只选择有效实例。第三个实例仅有真实 ACL 的 durable intent（无目录、无 recovery.dat），恢复选择仍接受它。另实际创建已 Flush 的 orphan 与冲突 `.intent.tmp`，cleanup classifier 配真实 ACL harden/verify 后只删除 orphan，保留冲突文件。Release security-test 构建及 `machine_state_security` CTest 连续 **3/3 PASS**。测试实际操作的是 `%TEMP%` 隔离目录，不是 ProgramData/SCM/SYSTEM；独立 untrusted-owner 子测试仍因 `SeRestorePrivilege` 不可用而 skip。

2026-11-27 H01 recovery writer 安全硬化句柄修复：复核发现 recovery temp 以 `FILE_SHARE_READ` 独占写入时，若安全回调再按路径打开并请求 `WRITE_DAC/WRITE_OWNER`，会与事务句柄的 share mode 冲突，生产 staging 可能无法发布记录。新增 handle-based machine-state harden API：在可信父目录下直接硬化同一个 no-follow 打开句柄；writer 明确请求 `WRITE_OWNER`，完成 Flush→同句柄硬化→关闭→write-through rename→发布后验证。隔离 lifecycle 事务测试注入策略；真实 `%TEMP%` harden/write/read 集成证据见本文件 2026-11-28 记录。Release host/service/parity/lifecycle 构建成功；lifecycle 与 manager-lifecycle CTest 各重复 3 次 **6/6 PASS**，`git diff --check` 通过。真实 ProgramData ACL/owner/DACL 和签名管理员路径仍未验收。

2026-11-27 H01 recovery 文件测试补强：真实隔离临时目录现在同时包含两个 canonical instance directory、分别真实写入并 Flush/原子发布的 intent 与 `recovery.dat`，其中一个 instance 的 `<id>.intent` 被目录条目占用且配有 recovery record。生产 root enumerator 和文件 decoder 实际读取有效 intent；候选 selector 必须跳过 malformed intent 对应的 record（读取计数证明只读有效实例）。另建 orphan `.intent.tmp` 经生产候选清理逻辑、注入 harden/verify 回调后实际删除，同时保留与 malformed final 冲突的 temp。Release lifecycle/parity 目标构建通过；`portable_helper_lifecycle` 与 `portable_helper_manager_lifecycle` 各 `--repeat until-fail:3` **3/3 PASS**，`git diff --check` 通过。ACL harden/verify 回调仍为注入策略，不证明真实 NTFS ACL/owner/DACL；未访问 ProgramData、SCM/SYSTEM，也未做 UAC 或双机验收。

2026-11-27 最新清理边界：manager task 的 revalidator 改为弱持有 State，打破失败后 `State → session → callback → State` 引用环。manager 的退出清理最多三次尝试、失败间隔 100 ms，处理返回失败和异常；显式 Stop、host 断管和其它终止分支共享此行为，重试期间不再派发桌面请求。成功 ACK 仍要求 cleanup 成功，父端还须确认进程正常退出。次数上限不改变每层已有超时，也不承诺全事务 10 秒内结束。隔离回归覆盖“失败→异常→成功”、断管后重试、持续失败三次、取消态/observer、失败任务释放后回调对象回收；退出屏障另证明 ACK 后仍存活时返回失败、可再次等待退出且不重放清理。测试 launcher 的局部模式参数同时修正为按值捕获。Release host/service/parity/lifecycle 构建、三个相关 CTest 3/3、隔离高完整性 `--elevation` 全组通过；日志见[状态入口](current-status-and-next-plan-2026-11-17.md)。

2026-11-27 H01 grant 后启动失败、ACK 丢失与 manager 退出等待恢复：staging recovery record owner 是 elevated manager PID/创建时间。grant 发出后 parent 关闭 pipe 会令 manager 自行执行 cleanup retry；manager 退出后 SYSTEM service 按精确 owner identity 判断 stale 并清理。service recovery worker 启动先扫描、之后每 30 秒重扫；活动 manager 保留，service stop 可中断等待。`abort_start` 超时及 session 析构时，仍运行的进程句柄转交后台退出监视器，先报 pending PID，退出后报 exit code；覆盖 Stop ACK 已到但进程退出延迟、task/session 已释放的情况。新增隔离 IPC 启动断管、句柄转交和 ACK 后延迟退出析构回归；Release service/host/parity/lifecycle-test 构建通过，两个 lifecycle CTest 通过，manager lifecycle 连续 **3/3 PASS**，`git diff --check` 通过。测试没有启动真实 SCM/SYSTEM、访问 ProgramData 或等待真实 30 秒调度。若 manager 永不退出，监视器继续持有句柄，服务扫描安全保留记录；不能在 durable recovery record 是否建立未知时强杀。基于持久启动阶段标记的产品级挂起恢复、真实签名、UAC、SCM/ProgramData 仍待设计和验收。

状态：截至 2026-11-27，H01 的 helper 生命周期、service/worker runtime、授权 IPC、cleanup journal 与 per-viewer capture 链路已接入代码；本机审批 receipt 交后台 elevated manager，WorkerReady 后仅向获批 viewer 提供主显示器 capture，独立 CPU 软件 VP9 源最高 5 FPS。撤权立即关闭 task Ready gate，后台按序完成在途 RPC、Stop ACK 与 manager 进程退出。键鼠 grant 仍 fail-closed；真实发布签名、UAC、SCM/SYSTEM、ProgramData 和桌面验收尚未完成。
2026-11-27 H01 Capture RPC 撤权竞态修复与验证：发现同步 cancel 会在 viewer 控制循环等待最长 5 秒 Capture RPC，再等待 Stop/manager exit；现改为 Ready gate 立即关闭、后台线程串行清理。隔离 manager 子进程以 1.5 秒 Capture barrier 验证 cancel 小于 500 ms，且先完成在途 RPC 再完成 Stop ACK/进程退出。Release host/service/parity/lifecycle 构建通过；authorization、manager lifecycle、lifecycle 三个 CTest 各重复 3 次，共 9/9 次通过；高完整性 --elevation 套件重复 3/3 通过。该测试使用合成媒体、隔离普通子进程及 Named Pipe，未触发真实 UAC/SCM/SYSTEM/ProgramData/桌面输入。回归日志：build/root/test-env/h01-cancel-repeat-*/elevation.log。
2026-11-27 H01 异步 cleanup-pending 可观测性：manager task 新增失败 observer；Stop 未获确认时同时将错误保存在 task reason，并由便携 host 的 UI-safe `server_log` 投递到主机日志，使 HostServer 即使已丢弃终态 elevation task，仍能看到后台清理失败。隔离 manager 子进程通过 Stop NACK 注入验证 observer 和 task reason；Release host/parity 构建通过，`portable_helper_manager_lifecycle` CTest **1/1 PASS**。只验证失败报告，不代表清理成功或补齐重试策略；真实产品日志/UI、持久化清理及 manager 存活失败恢复仍待验收。
当前主要外部依赖与验收缺口：项目当前和长期都不购买公共 CA 证书；H01 使用项目自管 Ed25519 发布清单，当前构建尚未配置发布公钥/key id，因此真实 staged launch 仍失败关闭。真实 UAC、SCM/SYSTEM worker、ProgramData ACL、桌面/安全桌面与异常恢复仍待隔离管理员环境。键鼠输入还缺 WDK 支持的 generation-scoped source-isolated virtual HID；在设备级输入来源隔离及其清理验收通过前，不开放产品键鼠 grant。查看端已有独立 HelperReady 提示，HostServer 有 Ready/失败/停止日志，暂未提供单独的主机托盘诊断面板。

2026-11-27 H01 elevated-manager IPC 与 parent transaction API：新增独立、按 instance 派生的 manager Named Pipe endpoint 和 ManagerStart/Ready/Stop/Stopped typed contract。原 host 消费本机 approval receipt 生成 scoped grant，再经已认证端点发送；manager readiness 携带相关 WorkerReady proof，parent 验证后才开放 Ready gate，停止以成功 ACK 和 manager 进程退出为条件。新增 `PortableHelperElevatedManagerSession`：准备 ACL pipe、构造严格 canonical `--portable-helper-manager` 参数、默认以 `ShellExecuteExW(runas)` 启动同映像 manager，检查精确 PID/image/creation-time/session/user/logon 身份和 elevated token，完成 grant/proof 交换，并拥有 parent capture/input proxy 与 Stop 生命周期。`Start` 必须由后台线程调用，避免在 UI 线程等待 UAC。manager runtime 持有 `StartAuthorizedGrant` session 并经独立 IPC 转发 capture/input。隔离测试使用注入 launcher 启动 parity 子进程，覆盖 receipt→grant、elevation 身份门禁、Ready proof、fake PNG/input proxy、Stop ACK 与 manager 进程退出；Release host/parity 构建通过，授权套件连续 5/5 PASS，`--elevation` 组合回归通过。测试没有触发 `ShellExecuteExW(runas)` UAC 对话框，也未启动真实 SCM/SYSTEM worker 或调用桌面捕获/输入 API；`host/main.cc` 尚未把事务 API 接入审批 UI 与原 viewer，publisher pin 缺失，正向产品 staging 仍 fail-closed。

2026-11-27 H01 elevated-manager per-connection RPC proxy：manager IPC 新增严格类型的 capture/input 请求。parent proxy 将请求/响应事务串行化，只在本机 authorization gate 仍处于 Ready 且 grant 包含对应操作时发送；capture 响应沿用绑定 instance、grant scope、request ID 的有界 PNG chunk 格式，输入只承载现有 typed `InputEvent` schema。manager runtime 将请求交给持有已授权 grant 的 `PortableHelperApprovedSession`，输入 ACK 只在 helper 返回成功后发送；未知/损坏请求、callback 失败、断管或 RPC response 校验失败都会关闭管道并尝试清理/撤销 parent gate。隔离 Named Pipe 子进程回归覆盖 2×2 fake PNG chunk relay、键盘事件转发、越权鼠标事件在 IPC 前拒绝、相关 Ready/Stop 和 gate 撤销。Release `chast-host` 与 parity 构建通过；`chast-host-parity-test --portable-helper-authorization` 连续 5/5 PASS，`--elevation` 组合回归通过，`git diff --check` 通过。该测试没有通过 ShellExecute 实际显示 UAC，也未启动正式 SCM/SYSTEM worker或调用桌面捕获/输入 API；host UI 尚未创建/消费 approval receipt 或调用事务 API，发布者 pin 与物理输入冲突策略仍缺失，产品键鼠授权继续 fail-closed。下一步将后台 parent transaction 接入审批 gate receipt 和 viewer connection 生命周期，再接产品 capture/input caller。

2026-11-27 H01 原 viewer 生命周期复核：`PortableHelperElevatedManagerSession::Start` 在消费 receipt 后、manager pipe 认证后发送 grant 前及 WorkerReady 后复核原连接；每次 Capture/Input RPC 前也复核，连接失效时拒绝转发、发起 manager Stop 并等待 cleanup ACK/进程退出。新增 manager 子进程回归覆盖 UAC 启动窗口断线和 Ready 后断线：两种情况下均不得继续使用授权，Ready 后探测会完成清理并确认 manager 正常退出。Release `chast-host`、`chast-host-parity-test`、生命周期测试构建通过；授权与生命周期 CTest 各重复 5 次 **10/10 PASS**，`chast-host-parity-test --elevation` 通过，`git diff --check` 通过。这里的断线检测在 Start 或下一次 RPC 时触发；manager 仍未由 `host/main.cc` 持有，因此空闲连接断开时的主动 Stop 尚待 HostServer 生命周期 owner 接线。测试仍使用隔离子进程和 fake desktop callbacks，没有显示 UAC、启动正式 SCM/SYSTEM worker 或调用桌面 API；viewer 现有 `Elevated/Restarting` 语义对应整主机 handoff，不能直接用来表示 per-connection helper Ready。publisher pin 未配置、物理输入冲突门禁关闭，产品键鼠 grant 继续 fail-closed。

2026-11-27 H01 per-connection HelperReady 状态基线：现有 `Elevated` 和 `Restarting` 都绑定整主机 handoff；协议 v79 增加独立 `HelperReady`，定义为仅指定 viewer 的 helper 已通过 Ready，不能表示整个 host 提权。HostServer 收到该状态后保留 `IElevationTask` 作为连接生命周期 owner，不会把它当作终态取消；重复请求仍返回 Busy，连接收尾时仍调用 cancel/Stop。Flutter 按独立状态和文案显示，不将其显示为“主机已取得管理员权限”，且不允许重复请求。Release `chast-host`、parity 与 protocol test 构建通过；原生 `chast-protocol-test`、`chast-host-parity-test --elevation`、Flutter 相关 3 个测试文件及 `flutter analyze --no-pub` 通过。该切片仅建立协议/UI 状态与生命周期语义，host UI 尚未创建 helper gate receipt 或 manager；实际 capture/input 数据面、空闲期主动监视及 manager/service 生命周期仍待接线。没有调用真实 UAC、SCM/SYSTEM worker 或桌面 API，publisher pin 未配置且物理输入冲突门禁仍关闭。

2026-11-27 H01 host 本机审批 UI 第一切片：`host/main.cc` 现在通过 `LocalElevationApprovalTask` 将原连接上下文送入 UI 线程队列；modeless 本机确认窗持续检查原 viewer 在线状态、桌面会话、实时键鼠权限和控制租约，按钮批准时再次检查后才启动旧 UAC handoff。拒绝、窗口关闭、超时、撤权、断线、停止共享或退出均取消；HostServer 的 poll 顺序已调整为先检查当前权限和超时。Release host/parity 构建通过，`chast-host-parity-test --elevation` 全组通过，`git diff --check` 通过。该确认尚未使用 `PortableHelperLocalApprovalGate` receipt/grant，UAC 后也未创建 helper staging/SCM 服务或启动 per-connection worker；当前仍是整主机 handoff，键鼠授权继续 fail-closed。

2026-11-27 H01 授权实例 ID 与 staging 对齐准备：新增 `stage_portable_helper_service_image_for_instance`，让后续 approval gate 中签发的随机 helper instance ID 可以原样绑定 staging 目录、派生 SCM 服务名和恢复记录；原无参 staging 入口继续自行生成随机 ID。显式入口拒绝零 ID，且 publisher pin 缺失时在 elevated 检查/机器状态文件写入前失败。Release lifecycle/parity/host 构建、授权与 lifecycle CTest **2/2 PASS**，`--elevation` 组合测试通过，`git diff --check` 通过。该入口当前只有测试与 API 暴露，本机 UI 还没有创建 gate pending token/receipt，也没有使用已授权 ID 创建服务；项目 publisher pin 缺失，不能正向 staging。

2026-11-27 H01 ElevationRequest 连接上下文（本机 UI 接线前的阶段记录）：在 `HostServerConfig::request_elevation` 回调中新增 `ElevationRequestContext`，携带当前非零 process-local connection ID、已鉴权 peer 地址、桌面会话模式、即时生效权限和 viewer request ID。构造发生在现有实时键鼠权限/控制权检查之后。loopback 断言 view-only follower 与 files-only session 不触发 provider，获控制连接收到的上下文精确对应当前 `HostViewer` 且保留消息 request ID。该阶段当时的 tray provider 接受但未使用上下文；后续本机审批 UI 已见本文件最新记录。helper staging/SCM lifecycle 与 RPC/data-plane forwarding 仍未接线。此为待 UI/provider 使用的上下文边界，不可视作已批准 capability 或 H01 产品会话。产品键鼠授权继续 fail-closed。

2026-11-27 H01 staging 恢复记录删除事务重试：最终移除实例目录前，先删除已校验的 `recovery.dat`；若 `RemoveDirectoryW` 失败，立即按原规范规格重建并验证恢复记录，同时保留原始目录错误。若进程在记录删除后、目录删除前退出，重试只在恢复记录缺失、目录和父目录 ACL 可信且释放 journal 清理完成、实例文件清单通过校验后重建该记录；记录损坏、错实例或未知文件仍拒绝覆盖。目录已不存在则幂等视为清理完成。注入式测试覆盖失败后恢复、再次重试成功、恢复失败错误合并及目录已消失；Release `chast-host`、`chast-service`、`chast-host-parity-test`、生命周期测试构建通过；`portable_helper_lifecycle` 与 `portable_helper_authorization` 各重复 5 轮 **5/5 PASS**。没有访问真实 ProgramData/SCM；签名 SYSTEM child、物理键冲突、真实桌面与安全桌面验收继续待办，产品键鼠授权保持 fail-closed。

2026-11-27 H01 cleanup executor 输入计划校验：在实际 desktop 操作前再次校验 cleanup plan 仅含已知鼠标 button-up、带本项目 tag 的键盘 key-up、取消态 touch contact-up 和范围有效的 pen release；拒绝 down 事件、未标记键、重复 release、未知类型与超限状态。parity 回归通过直接调用 executor 的畸形计划负例验证它在 desktop 查询和 OS API 前拒绝错误动作；Release host/service/parity 构建通过，高完整性授权套件通过，授权/生命周期 CTest 各重复 5 次 **10/10 PASS**。测试不调用真实桌面 API，也不替代来源隔离与 SYSTEM cleanup worker 验收。

2026-11-27 H01 cleanup child 崩溃恢复故障注入：新增 `portable_helper_cleanup_journal_child` 测试模式，以独立 parity-test 进程重新打开受保护 journal，并用耐久文件计数模拟 cleanup 副作用；中文隔离目录验证了 Windows 路径参数的 UTF-8 子进程往返。首次 child 在 effect 已记录、tombstone 尚未提交时被测试父进程强杀；possible journal 仍可由新 child 恢复；重试 child 执行一次补偿并写 released，第三个 child 对已 released 记录执行 recovery 时不再调用 executor。Release 四个 H01 目标构建成功，高完整性 `--portable-helper-authorization` 与 `--elevation` 组合套件通过，`portable_helper_authorization` 与 `portable_helper_lifecycle` 各连续 5 轮 **10/10 PASS**。这是受保护文件 store + fake executor 的多进程模拟；没有启动正式 cleanup worker、丢弃真实 pipe ACK、调用 `SendInput`、安装/控制 SCM 服务或访问 ProgramData。

2026-11-27 H01 独立 cleanup-worker 与 retry 接线：同映像新增严格参数化的 `--portable-helper-cleanup-worker`；独立 pipe endpoint 和 `InputCleanupExecute` 按 instance/connection/generation 隔离，消息另核 session 与 generation。child 验证签名 staged image、SYSTEM 目标 session、broker PID/创建时间/image、受保护 recovery record 和 pipe peer，随后自己从受保护 store 加载 possible journal 状态，按记录的 input desktop 执行精确 cleanup；只有释放 API 成功且 `released` tombstone 耐久写入后才发正 ACK。helper service 已配置该 emergency-release callback。若 cleanup 执行或响应失败，journal pending 保留；`PortableHelperServiceSessionWorker` 在进程句柄回收后保留 cleanup-pending 并在 ACK service Stop 前重试。cleanup token 路径允许原父进程已退出，但要求 WTS 用户和 logon SID 仍精确匹配 recovery record；普通 session worker 仍要求 parent 存活。因 physical VK/鼠标状态冲突策略未通过，新增的 `physical_input_conflict_policy_validated` gate 默认关闭，正式 product 仍拒绝键鼠 grant。Release host/parity/service/lifecycle-test 构建通过；授权与 lifecycle CTest 各重复 5 次，10/10 PASS，覆盖 cleanup 命令行/IPC scope、端点 generation 隔离和首次 cleanup 失败后重试。未启动真实签名 SYSTEM cleanup child，也未触及 SCM/ProgramData/真实桌面；publisher pin 缺失使真实进程链路无法正向验收。下一项先解决物理输入冲突，再安排签名隔离管理员测试与 cleanup child 强杀、ACK 丢失、重启和 journal 生命周期恢复回归。

2026-11-27 H01 released journal artifact teardown：生命周期最终 `RemoveStagedImage` 现先扫描匹配本 helper instance 的 `.dat/.tmp/.lck`，使用严格的 connection/session/generation 文件名解析并通过受保护 store 解码每条已安装记录；只有记录已持久化 `released`、没有 pending 且 committed/possible/desktop 均为空时才开始删除。所有 `.dat` 先整体验证，任何 possible/损坏/错 scope/未知 artifact 都会阻止回收；数据、临时文件和 lock 文件按安全删除器清理，仍持有 lock 的进程会导致失败并留待重试。隔离受保护目录回归覆盖可能状态拒绝删除、所有代次 released 后删除完整及未知 artifact 拒绝。Release host/service/parity/lifecycle-test 构建通过，授权与生命周期 CTest 各重复 5 次 **10/10 PASS**，高完整性 `--portable-helper-authorization` 直接执行通过。没有真实调用 SCM/ProgramData，因此产品生命周期正向验证待签名隔离管理员环境。

2026-11-27 H01 cleanup 持久化失败与 ACK-loss 回归：新增 file-store failure injection：cleanup executor 返回成功后，测试保留旧 journal record 的不共享删除句柄，令 `MarkReleased` 的 write-through atomic replace 失败。断言首次调用失败且 journal 仍含 possible key；句柄关闭后再次恢复会再次执行 cleanup、成功写 `released` tombstone。再调用 recovery 模拟 durable tombstone 写入后的 ACK 丢失，确认 executor 不会重复执行。Release `chast-host-parity-test` 重建；高完整性 `--portable-helper-authorization` 通过；`portable_helper_authorization`/`portable_helper_lifecycle` 各重复 5 次 **10/10 PASS**，`git diff --check` 通过。该测试验证 journal transaction/store 语义，不代表实际 cleanup 子进程强杀、命名管道 ACK 丢弃、SendInput 或真实桌面物理键冲突验收。

2026-11-27 H01 输入释放 journal 文件后端与 worker observer：新增受保护、按 helper instance/connection/session/generation 派生路径的 Windows 文件存储。初始化采用原子 no-replace；更新通过同目录临时文件、ACL/单硬链接/no-follow 校验、Flush 与 write-through 原子替换；跨进程锁有界等待，损坏、错 scope、已有记录覆盖及非法状态转移均拒绝。`--portable-helper-worker` 已在创建 InputInjector 前加载该 generation 的 journal，若已有记录则拒绝启动；新 generation 先耐久初始化，再将同步 `InputSideEffectObserver` prepare/result 接入注入边界。编码升至 v2 并增加持久 `released` tombstone；测试验证 released round-trip、恢复后不接受输入、同 generation 新 store 无法覆盖 tombstone，并用隔离受保护目录模拟文件 store 重启恢复及 dry-run key-down/key-up。Release `chast-host-parity-test`、`chast-host`、`chast-service`、`chast-keyboard-test` 构建通过；`protocol`、`keyboard`、`portable_helper_lifecycle`、`portable_helper_authorization` 各重复 5 轮 **20/20 PASS**；高完整性 token 下 `chast-host-parity-test --portable-helper-authorization` 全套通过（受保护文件后端用例实际执行），`git diff --check` 通过。此证据不包含真实桌面输入、真实 SYSTEM worker/SCM、独立清理 executor 或 worker/helper/清理器崩溃恢复；产品键鼠 grant 继续 fail-closed。

2026-11-26 H01 输入 journal 状态机/编码核心：新增 `portable_helper_input_journal.{h,cc}`，scope 固定绑定 helper instance、connection、Windows session 与 generation；显式版本化有界编码承载 committed/possible 状态和至多一个未决 OS API intent。prepare 对可能改变 held state 的操作先经同步 persist seam 持久化 before/after 保守并集；成功结果按序提交，失败结果、结果回执持久化失败及恢复中的 pending 均保留可能状态并要求外部清理，绝不继续同代注入。`MarkReleased` 仅供独立清理端在确认目标 session 输入释放后调用，可清空并终结该 journal 对象。键鼠按键/按钮、touch 与 pen 状态机和格式损坏/边界检查已有测试。Release 定向构建成功；`protocol`、`keyboard`、`portable_helper_lifecycle`、`portable_helper_authorization` 各重复 5 轮 **20/20 PASS**，`git diff --check` 通过。**未实现/未验收：**生产受保护原子文件存储及其 ACL/flush/原子更新、worker `InputSideEffectObserver` 接线、独立且认证的目标 session 清理执行端、崩溃/重启实际恢复及桌面切换/锁屏行为；回归持久化层使用内存 callback，不是耐久性证据。helper 对键鼠 grant 继续 fail-closed。

2026-11-26 H01 本机 approval gate 核心：移除可直接用任意 scope 调用的 `BeginGrant` 入口，改为必须消费 `PortableHelperLocalApprovalGate` 签发的 move-only receipt。远端请求只会加入有界（最多 64 项）、按 connection ID 去重、60 秒过期的待审批队列；批准/拒绝只能在 gate 创建线程（产品应在本机 UI 线程创建）执行。批准要求调用方提供即时连接/session/权限复核回调，批准操作集只能是请求集的非空子集；receipt 最长 5 秒有效且只能消费一次。拒绝、撤销连接、过期、复核失败、线程不匹配或重放均不产生 grant。测试覆盖无效 scope/操作、重复排队、非 UI 线程、权限缩减、复核失败、断线取消、显式拒绝和 receipt 重放。Release `chast-host`、`chast-service`、`chast-portable-helper-lifecycle-test`、`chast-host-parity-test` 构建通过；`portable_helper_authorization` 单次及 `--repeat until-fail:5` 通过，`portable_helper_lifecycle` **1/1 PASS**，`git diff --check` 通过。回归通过测试 UI 线程模拟本地点击，不是产品 UI 授权证据；当前 gate 尚未接入主机窗口/远端请求路径，也未接通输入释放 provider、真实 UAC、签名 staged image 或 SCM worker。

2026-11-26 H01 父进程 worker RPC caller 与失败关闭强化：`PortableHelperServiceConnection` 保存并随连接生命周期清除 helper instance ID；新增 `start_portable_helper_session_worker` / `stop_portable_helper_session_worker` 与 connection-aware capture/input RPC，同一连接的 request/response 全程串行化。Start 校验随机 request ID 对应的 ACK 和 generation-scoped WorkerReady proof 后才进入 Ready；Stop 先等待 helper 确认 worker 撤权/退出，再撤销父端 gate。捕获/输入请求在本地授权构造失败时不发送；一旦已发送，若 transport、request correlation、ACK 或 PNG chunk 校验失败，则撤销父端 forwarding gate 并关闭控制 pipe，促使 helper 侧清理。隔离 helper/worker 多进程回归覆盖错误 session 拒绝、成功 Start/WorkerReady 后 PNG/键盘转发、两个并发 capture 不串响应、负向相关 ACK 后父端 gate 撤销/管道关闭、Stop 确认和重放 Start 拒绝。Release `chast-host-parity-test` 构建通过；`portable_helper_authorization` **3/3 PASS（5.64 秒）**、`portable_helper_lifecycle` **3/3 PASS（0.13 秒）**。本轮未重跑完整 70 项 reviewed allowlist。测试仍是普通本机子进程、使用注入式 cleanup provider；不代表 host UI 已做本机同意，也不代表真实 UAC/签名 staged launch/SCM SYSTEM worker 或真实输入释放已验收。下一步是将 caller 接入明确的本机批准状态与 helper 生命周期，同时保持 publisher pin 和输入释放提供方缺失时 fail-closed。

2026-11-26 H01 service-side per-connection 控制切片：新增 `SessionWorkerStart` 和 `SessionWorkerStop` 类型化控制消息，Start 携带父进程在本机授权后创建的固定大小 grant；helper 按 instance/session/connection/generation/operation 校验并仅接受本服务实例一次有效 Start。helper 在其已认证父进程控制管道中创建逐连接 worker endpoint，调用产品 `CreateProcessAsUserW` launcher，经 OS 查询进程身份、peer 身份、CapabilityGrant 与 WorkerReady proof 验证后，才确认 Start 并将 proof 回给父进程。后续捕获/输入请求先在 broker gate 获取 lease 再转发；Stop 校验 connection/generation，有界撤权、等待进程退出后返回相关 ACK。产品未配置紧急输入释放提供方时拒绝含键鼠能力的 grant。`portable_helper_authorization` 集成回归使用隔离 helper/worker 进程覆盖错误 session grant 拒绝后合法启动、WorkerReady gate、2×2 PNG capture、键盘 dry-run ACK、无 cleanup provider 时拒绝输入 grant、Stop 后复用 Start 拒绝及 helper 清理；协议/生命周期/授权 CTest **3/3 PASS**，授权 CTest 重复 **5/5 PASS**，Release `chast-host`、`chast-service`、`chast-host-parity-test` 构建通过，隔离 `%TEMP%` 下 `--elevation` 组合回归通过。测试没有安装真实 SCM 服务，worker 不是 SYSTEM，且 host 产品入口尚未发送 Start/grant；本切片不代表 UAC/本机授权 UI、签名发布或可用产品会话完成。后续仍需接通 host 用户授权调用方和输入释放桥接，并在配置真实 publisher pin 后做隔离管理员 SCM/桌面验收。

2026-11-26 H01 Stop ACK 与异常退出输入清理：Win32 supervisor 验证 Stop ACK 的 request ID 和成功 payload，以识别 worker 是否按序撤销本地 capability gate 并停止 InputInjector。缺少 ACK 时仍将停止结果报告为失败；但在确认 worker 进程退出、操作 lease 排空后，监督者继续执行外部输入释放回调，避免异常退出留下按键。若 worker 仍可能注入则拒绝提前释放。新增隔离子进程回归覆盖无 ACK 退出、释放时序和失败状态。Release `chast-host-parity-test`、`chast-host` 构建成功；`protocol`、`portable_helper_authorization`、`portable_helper_lifecycle` CTest **3/3 PASS**，授权 CTest 连续 **10/10 PASS**，隔离 `%TEMP%` 下 `chast-host-parity-test --elevation` 组合回归通过，`git diff --check` 通过。测试 peer 是普通本机进程；真实 SYSTEM/SCM worker、签名映像和桌面输入仍未验收。当前下一步是接通 service-side per-connection 控制循环，并保持其只能在本机明确授权与签名门禁通过后启动 worker。

2026-11-26 H01 session-worker runtime 切片：专用 worker 入口现把固定命令行、broker live PID/创建时间/image/SYSTEM/session 复核、按 instance/connection 派生 pipe 连接和 grant 导入接到一起。入口按 grant 创建 primary display 的 GDI CPU capture 和/或同步 InputInjector；capture grant 先在 operation lease 下完成本地 adapter probe，输入 adapter 也必须成功创建，之后 request loop 才发送 WorkerReady。loop 只接受 CaptureFrameRequest、InputEventRequest 和 Stop：capture 经 lease 捕获并编码为 PNG chunk，输入沿固定 InputEvent schema 同步注入后返回关联 ACK；Stop/断管/协议失败先撤销 worker 本地 gate，再停止 InputInjector 释放已按下状态。隔离本机子进程验证 2×2 PNG chunk 往返、键盘 dry-run、Stop 与外部撤权顺序；Release `chast-host-parity-test` / `chast-host` 构建通过，`protocol` 与 `portable_helper_authorization` CTest **2/2 PASS**，隔离 `%TEMP%` 下 `chast-host-parity-test --elevation` 全套通过。产品 CLI 畸形参数返回 87；规范参数由普通交互进程伪造时因 worker/broker 身份不符返回 5。此模拟 peer 不是 Session 0 SYSTEM broker 或 SYSTEM desktop worker，未触发真实输入。当前源映像未配置 Authenticode publisher pin，helper service 尚未调用 per-connection launcher，因此产品正向启动仍 fail-closed；service-side 启停/撤权回调、本机 UAC/本地授权入口和真实 SCM/桌面验收继续待完成。

2026-11-26 H01 发布者 pin 缺失回归：扩展 `portable_helper_lifecycle`，在未配置 `CHAST_PORTABLE_HELPER_PUBLISHER_CERT_SHA256` 时直接验证产品 staging 在提权检查与文件系统操作之前失败，并清空输出规格；签名测试仍验证无 pin、格式错误 pin 和未签名映像均失败。当前 Release lifecycle CTest **1/1 PASS**。此测试证明本构建的负向门禁，不能替代真实证书的正向签名验证；项目发布证书仍未提供。

2026-11-26 H01 token/session 策略决策：正式 `chast-service` 已在 `host/service.cc::start_worker` 使用目标 session 中 `winlogon.exe` 的 token，以 SYSTEM 身份在 `winsta0\default` 启动交互桌面 worker；`host/service_manager_startup.cc` 则通过 `WTSQueryUserToken` 读取目标交互用户并核对 session/logon SID。H01 沿用这两个可审计的系统边界，但不复用现有完整 HostServer worker：便携 helper 保持 Session 0 LocalSystem，session worker 由该 helper 从**授权父进程绑定的同一 Windows session** 中启动，使用该 session 的 `winlogon.exe` SYSTEM token，并运行单独的早期分流 worker 模式。启动前必须重新查询 `WTSQueryUserToken(session)`，确认 User SID、logon SID 仍与恢复记录中的父进程一致；再从该 session 的 `winlogon.exe` 进程句柄复制 primary token，确认 token User 为 LocalSystem 且 TokenSessionId 已等于目标 session。H01 不改写 TokenSessionId、不回退到当前 console/其他 session，也不因原用户 token 或 winlogon token 获取失败而降级启动。

worker 命令行只携带实例/连接定位和非秘密进程绑定数据；CapabilityGrant 与 challenge secret 仍只经身份认证后的 per-connection pipe 传递。worker 入口不得初始化 HostServer、tunnel、设备密钥或普通主机设置，只能处理严格类型化的 capture/input 请求，并在每个副作用期间持有 operation lease。由于该 worker 在目标交互 session 中持有 SYSTEM token，实施时还必须保持窄入口、固定暂存映像、发布者 pin 和最小操作面；若无法提供这些边界，不得启动它。现有正式 `--worker` 的启动成功只证明该 OS 启动模式已用于产品，不能证明 H01 的窄权限 worker 安全。

此策略当前是实现决策，不是已验收能力。token duplicate、目标用户换号/注销竞态、父进程退出、session ID 重用，以及桌面切换后的撤权都必须由具体 launcher/监督器 fail-closed 处理。`winsta0\default` 的启动策略不代表已支持 UAC Winlogon secure desktop；只有在隔离管理员环境真实证明捕获、输入和撤权后才可宣称覆盖，否则继续使用既有提权整机接管路径或明确拒绝该场景。

2026-11-26 token selector 审核与 Win32 launcher：`open_portable_helper_session_worker_token` 限定仅实例专属暂存映像、Session 0、LocalSystem helper 可用；重新核验授权父进程创建时间和身份、WTS 用户 session/User SID/logon SID、唯一目标 session 中系统目录下精确 `winlogon.exe` 的身份和 SYSTEM token，复制 primary token 后再次确认用户及进程仍有效。新增 `launch_portable_helper_session_worker_process`，先核对发布者 pin 与受保护 staged image，再创建 SYSTEM worker 的 environment block 和严格参数；使用 `winsta0\default` 与 `CREATE_SUSPENDED` 启动，绑定进程句柄/创建时间验证 worker 映像、SYSTEM primary token 和目标 session，二次核验父进程及 WTS 用户后才恢复首线程。启动失败会在 5 秒期限内尝试终止并确认退出；若不能确认，保留进程句柄交由监督者清理。授权 grant secret 不进命令行，仅在后续连接专属 Named Pipe 交换。**该 launcher 切片当时**产品 worker CLI 仍明确返回 `ERROR_NOT_SUPPORTED`，launcher 不在 service 控制循环中调用；普通交互进程拒绝 token 与拒绝启动回归通过。Release `chast-host-parity-test`、`chast-host`、`chast-service` 构建通过；三个定向 CTest 和高完整性 token 下 `--elevation` 组合回归通过。项目尚未配置发布者 SHA-256 pin，正向签名、SYSTEM 启动、真实 SCM/UAC、桌面 adapter 和输入撤权仍未验收。

2026-11-26 worker-side grant gate：新增 `PortableHelperAuthorization::AcceptWorkerGrant`，供 worker 在 per-connection pipe 已完成 OS peer 身份认证并接收定长 capability 后，将该 grant 固定为本地 Ready gate；拒绝错 session、未知/空操作集合、空 secret/challenge 和替换现有授权。worker 可复用现有 typed request 解码与 `OperationLease`，因此 capture/input 适配器可在实际副作用期间持有本地 lease，撤权后不再接受新操作。Release `portable_helper_authorization` 定向回归覆盖 grant 导入、错 session、重复 grant、键盘请求 lease 和 revoke 后拒绝操作。该 API 不认证 pipe、不签发授权，也不表示产品 worker 已接通；**在该 gate 切片完成时**`--portable-helper-worker` 仍 fail-closed，真实 capture、同步 input injection 和 service-side 控制循环待实现。

2026-11-26 桌面适配器原语：`InputInjector` 新增同步 `submit_and_wait`；`apply_portable_helper_worker_input_request` 先验证固定 InputEvent envelope 并取得本地 capability lease，再等待 injector 线程完成 OS 输入尝试后才释放 lease。释放键状态仍由撤权回调负责。`capture_portable_helper_worker_frame` 通过 capture gate 验证请求、取得 lease，在 lease 生命周期内调用现有 `IDxgiCapturer`、处理一次 ReinitNeeded、校验 CPU-readable BGRA 长度、使用 WIC 编成 PNG，frame raw/encoded 均限制在 64 MiB。合成 capturer 回归验证 2×2 BGRA 到 PNG 与尺寸/序号；阻塞 dry-run observer 回归验证撤权等待实际输入尝试，`keyboard` 与 H01 定向用例均通过。**该原语阶段**尚未由 `--portable-helper-worker` 调用，也未建立捕获 frame 响应协议/分块传输；当时正式 worker CLI 仍返回 `ERROR_NOT_SUPPORTED`。Release 相关目标构建通过；`protocol`、`keyboard`、`portable_helper_lifecycle`、`portable_helper_authorization` CTest **4/4 PASS**。

2026-11-26 H01 CaptureFrameChunk 有界响应传输：协议新增消息类型 13；每块 metadata 固定绑定 helper instance、request ID、connection ID、generation、Windows session、画面宽高、frame number、PNG 总长及 chunk index/count，chunk 数据长度精确且单帧不超过 64 MiB。新增 split/send/receive/reassemble API；接收端拒绝错 scope、错序、缺块/重复块、长度不符、超限尺寸和非 PNG 签名。Release `chast-host-parity-test`、`chast-host`、`chast-service`、`chast-keyboard-test` 构建通过；4 项定向 CTest **4/4 PASS**；高完整性 token 下 `chast-host-parity-test --elevation` 全套通过。隔离子进程通过真实本机 Named Pipe 往返一个大于 1 MiB 的有效 PNG，并验证乱序、跨连接和截断块被拒绝。该传输原语切片完成时 worker CLI 仍 fail-closed，helper service 尚未调用 capture adapter 或发送帧响应。没有启动真实 SYSTEM worker、创建 SCM 服务、触发 UAC、写 ProgramData/防火墙或向真实桌面注入输入；链接仍有既有 `LNK4098` 警告。
2026-11-26 H01 worker 命令行契约切片：新增严格解析器，要求 launcher 固定顺序传入 helper instance ID、connection ID、broker PID 和 broker creation time；拒绝缺项、额外参数/开关、非小写规范 hex、空 ID、非规范十进制及溢出值。**在此语法切片时**，结构合法命令仍由 `ERROR_NOT_SUPPORTED (50)` fail-closed，没有进入普通托盘主机；后续 runtime 切片已接入身份/pipe/grant/adapter/request loop，当前产品 CLI 的畸形探针返回 87，普通交互进程伪造规范参数因身份不符返回 5。Release `chast-host-parity-test` 与 `chast-host` 构建通过，`portable_helper_authorization` 和 `protocol` CTest **2/2 PASS**，`chast-host-parity-test --elevation` 全套通过。该切片本身尚未有 broker PID/创建时间/image/SYSTEM/session 运行时核验、pipe/grant 握手或桌面 request loop；未配置发布者 pin，未启动 SYSTEM worker/SCM/UAC。

2026-11-26 SCM 控制通道与 session-worker 启动协调：`PortableHelperServiceLifecycle::CreateAndStart` 在 SCM 启动后要求建立已认证控制通道，失败会回滚本次拥有的临时服务；停止先请求控制通道 Stop，再走 SCM Stop/Delete。正式 helper entry 持续校验父进程身份，只提供 Status/Stop，并在确认 Stop 后退出服务。独立 session-worker 协调器负责创建连接专属 endpoint、调用外部 launcher、核验进程身份与 session、认证 pipe peer、发送 CapabilityGrant 并验证 WorkerReady；启动中任一步失败都会关闭通道、撤销待处理授权并尝试有界终止进程，终止失败时保留句柄供调用方清理。Release `chast-host-parity-test` 和 `chast-portable-helper-lifecycle-test` 均构建成功；`portable_helper_authorization` 与 `portable_helper_lifecycle` CTest **2/2 PASS**。回归 launcher 是隔离普通本机子进程，Win32 进程句柄/pipe 撤权路径也不代表 SCM SYSTEM worker；launcher 由调用方注入且尚未接入服务控制循环，没有用户 token/session 选择策略、UAC 授权调用方或真实桌面 capture/input adapter。未安装/启动真实服务、触发 UAC、写 ProgramData/防火墙或注入输入。后续先接通产品控制流程与明确的 token/session 设计，再安排隔离管理员真实 SCM 验收。

2026-11-26 H01 session-worker IPC endpoint 切片：`PortableHelperPipe` 新增 `CreateSessionWorkerServer` / `ConnectSessionWorkerClient`，endpoint 由 helper instance ID 与非零 connection ID 派生，framing 继续绑定 helper instance ID；控制 endpoint 与 session worker endpoint 可并行存在且各自独占。Release `chast-host-parity-test` 构建成功，直接运行 `--portable-helper-authorization` 通过；隔离本机两个子进程分别连接控制和 worker endpoint，并验证精确 PID 身份、独立双向帧序号/请求往返以及错误 connection ID 拒绝。此为真实本机 Named Pipe 传输证据，不是 SYSTEM/SCM worker 验收；endpoint 尚未接入 `run_portable_helper_service_control_channel`、服务进程启动流程或桌面回调，未创建服务、触发 UAC、修改 ProgramData/防火墙或注入真实输入。下一步应实现服务侧 session-worker 启动与两管道协调，并让 worker 完成 grant/WorkerReady 和有界撤权；随后再将真实 capture/input adapter 接入，并保持真实 SCM 验收后置。

2026-11-26 capability 与桌面请求门禁切片：新增 `host/portable_helper_authorization.{h,cc}`，以 BCrypt 生成每次授权独立的 secret/challenge，WorkerReady proof 使用 HMAC-SHA256 绑定 helper 实例、连接 ID、Windows session、代次和操作掩码；WorkerReady 明确要求预期桌面 worker 的 session 等于 grant 目标 session，且 PID、创建时间、映像、用户 SID、logon SID 全部匹配和 proof 正确，状态才从 AwaitingWorkerReady 进入 Ready。新增严格类型化的 `CaptureFrameRequest` / `InputEventRequest`，输入体复用现有 24 字节 InputEvent schema，固定绑定连接/代次/session，禁止通用命令；操作 gate 核验每条请求，返回的 RAII lease 必须覆盖捕获/注入副作用。撤权提供 Begin/Wait/Finish 拆分：先关闭新请求并清除 capability、调用取消回调；监督者可限时等待在途 lease，超时后强制终止 worker，再等待 lease 排空并释放输入。`Revoke` 便利 API 保持阻塞排空后释放输入的行为；取消/释放失败仍保持撤权并要求关闭通道。该拆分和 typed-request authorization 已有非破坏性 CTest 覆盖；定长 grant/WorkerReady 与 typed request 经隔离子进程往返验证。`portable_helper_authorization` 和 `protocol` 2/2 PASS，授权 CTest 连续 10 次通过。使用隔离 `%TEMP%` 的 `chast-host-parity-test --elevation` 全套回归通过；首次默认 TEMP 运行因用户 LocalAppData Temp 访问拒绝未能创建测试目录，随后隔离到 `build/test-temp` 重跑通过。没有触发真实 UAC、创建服务或写 ProgramData/防火墙。该模块仍**未连接**实际 SCM worker、远程会话权限或桌面捕获/输入注入；`BeginGrant` 没有 UAC 授权调用方，因此不能宣称 H01 授权功能已接通或可用于生产。真实 SCM/桌面操作均未触发。

2026-11-26 有界撤权监督核心：新增 `host/portable_helper_supervisor.{h,cc}`，把取消、有界 lease drain 与 worker 正常退出等待固化为可注入顺序；任一有界等待超时才强制终止，确认进程退出并再次 drain 后才释放输入；若终止/退出/二次 drain 失败，会关闭通道但不释放仍可能被按住的输入，授权保持 Revoking，可在 lease 后续排空后重试。Release 构建后运行 `ctest --test-dir build/root -C Release -R '^portable_helper_authorization$' --repeat until-fail:10 --output-on-failure`，**10/10 PASS**；回归验证协作退出、无操作但 worker 不退出时强制结束、在途 lease 超时、终止失败时不提前释放输入及后续重试。Win32 回调现已在隔离同用户子进程上真实绑定进程句柄和已认证 Named Pipe 并完成 Stop/退出等待；但尚未从真实 SCM `SERVICE_STATUS_PROCESS` 获取 SYSTEM helper PID/身份，未接入正式服务 pipe 循环或真实桌面注入回调；因此仍未形成产品 worker 闭环。验证未安装服务、触发 UAC、写 ProgramData/防火墙或注入真实输入；Release 链接仍显示既有 `LNK4098`。

## 目标与当前差距

当前主机并非缺少提权入口：`host/elevation_handoff.cc` 使用本机 UAC 启动同映像的提权子进程，通过随机命名管道校验 PID、进程创建时间、会话和映像，传递原用户身份句柄及内存配置；提权主机报告同一设备指纹并监听就绪后，旧主机才退出。失败时旧主机恢复监听。这是一次性进程接管，仍会断开所有现有会话。

当前已安装的 `chast-host` SCM 服务运行于 SYSTEM；服务通过 `WTSQueryUserToken` 启动普通交互用户的 `chast-host` 管理器，并从目标 session 的 `winlogon.exe` token 启动 SYSTEM `--worker`。它使用固定服务名 `chast-host`、机器设置和正式服务生命周期，不是可按需创建、可重复承接桌面切换的便携辅助服务。H01 只沿用其目标 session 的 SYSTEM token 启动机制，不复用其网络主机 worker。

H01 要补的是**会话期间可复用、由本机用户明确授权的特权桌面辅助能力**。普通查看会话仍由交互用户主机持有网络连接、设备身份、认证和远程权限；辅助进程只提供为当前授权会话所需的桌面能力，不成为第二个网络主机或新的认证主体。

## 安全边界

1. 只有已认证的桌面会话、持有有效键鼠控制权且未被撤权时，远端才能请求本机提示本地用户授权。远端请求不得静默创建服务或绕过本机 UAC。
2. Windows 管理员凭据不得通过远控协议、命令行、普通配置文件、日志或崩溃转储传递。每次新授权均由本机用户在系统 UAC 界面完成。
3. 辅助进程绑定到唯一的 Windows logon SID、Windows session、父进程创建时间、主机实例身份和会话代次。重连、换账号、换设备身份或授权撤销后，旧 capability 立即失效。
4. IPC 使用拒绝远程客户端的单实例命名管道；ACL 仅授予 SYSTEM、管理员和本次授权的 logon SID。连接后再次校验客户端 SID、PID、会话、映像和进程创建时间。随机端点值只作定位，不代替身份认证。
5. IPC 仅提供具名桌面操作和有界数据帧。禁止通用命令执行、任意进程启动、任意文件/注册表访问、通用句柄复制和跨会话转发。每条输入仍由正常主机按实时会话权限检查。
6. 辅助服务只在显式批准后运行，不新增开机启动项，不改变正式 `chast-host` 服务配置、防火墙或机器策略。拒绝、超时、断线、用户注销、父进程异常退出和辅助进程崩溃均撤销本次授权并停止辅助工作进程。
7. 辅助二进制必须从受保护的暂存目录运行；服务名、管道端点和暂存目录均使用本次启动的随机实例 ID。清理只允许删除本实例创建且映像路径与实例记录匹配的服务和文件，不能按通配符清理或触碰已安装服务。

## 架构决策与实现顺序

保持现有 `ElevationHandoff` 作为“将整个主机切换到管理员令牌”的独立能力，不把它改造成后台 broker。新辅助服务使用独立的服务入口和版本化 IPC，避免和固定服务名 `chast-host` 的安装、升级、卸载流程互相修改。提权服务负责生命周期、SYSTEM 身份及用户会话绑定；会话 worker 只在被授权的交互会话中提供桌面捕获/输入适配。网络连接和设备密钥仍留在原主机，辅助 worker 不接入注册或中继。

实现分为四个垂直切片：

1. **生命周期外壳**：随机服务实例标识、显式创建/启动/停止/删除状态机、父进程与 logon SID 绑定、幂等清理及进程崩溃恢复。服务安装失败时不启动 worker；删除失败必须留下可识别的待清理状态，不吞掉错误。
2. **认证 IPC**：加入具名消息版本、随机挑战、实例 ID、能力票据和连接身份复核；拒绝重放、跨会话客户端、过期代次、超限消息和未授权操作。凭据、访问令牌、TOTP 密钥和主机设置不放进命令行或普通持久化文件。
3. **桌面能力桥接**：将当前捕获/输入桌面边界接入 helper worker，仅转发获准的桌面帧与输入操作；会话权限撤销时先停止输入并清除按键状态，再关闭帧通道。主机 UI 明确显示辅助服务状态和本地授权状态。
4. **升级与退出**：新版本先在受保护目录暂存并校验，旧 worker 仍可服务；新 worker 完成身份确认和桌面能力探测后才切换。切换失败恢复旧 worker。正常退出、崩溃和系统重启均删除临时 SCM 项并停止对应进程；不能删除其他实例或正式服务。

先完成第 1、2 切片及其隔离测试，再接入桌面能力；不得把“成功创建临时服务”报告为 UAC/安全桌面功能完成。

## 验收门槛

- 自动化：服务生命周期的成功、重复启动、拒绝、超时、父进程强杀、helper 强杀、服务删除失败；IPC 的错误 SID/PID/session/image、重放挑战、旧 generation、权限撤销、畸形/超限消息；主机网络身份和现有服务配置保持不变。
- 单机 Windows：标准用户批准/拒绝 UAC，已提权管理员，UAC 安全桌面进入/退出，锁屏/解锁，RDP 与控制台会话变化，多会话并发，管理员注销，辅助进程异常退出，主机更新与回滚。
- 每项记录辅助进程令牌身份、session/logon SID、服务实例 ID、设备指纹、连接代次、服务/进程退出码和桌面恢复结果；凭据和访问令牌不得进入日志。
- 发布门槛：无残留临时服务/worker/暂存文件；撤权后不能注入输入或继续采集；原有连接在支持范围内保持，超出能力时明确断开并可按原指纹重连；真实安全桌面和双机证据单独记录。

## 依赖与限制

- 当前固定名服务及现有服务 worker 不能直接复用为随机临时服务实例；需要独立入口或独立 helper 二进制，并确认服务控制、日志、安装包和更新清单都不会误操作正式服务。
- 真实安全桌面结果取决于 Windows 版本、会话类型及服务/worker 桌面 ACL。自动化 mock、默认桌面测试或一次普通 UAC 重启都不能证明安全桌面覆盖。
- 当前已新增生命周期协调器和 Win32 SCM adapter 代码，但未调用 SCM API、创建 staging 文件、写入 ProgramData/防火墙或触发本机 UAC。实现仍以 fake backend 和代码路径校验为主；独立 helper service entry、受保护 staging/copy 与恢复记录完成后，再在隔离机器上验收真实服务。

## 现有提权链路基线

2026-11-25 在当前分支重建并运行 `build/Release/chast-host-parity-test.exe --elevation`，专项通过。覆盖远端权限/控制权准入、同一时间仅一个 UAC 请求、撤权/断线取消、实际同映像子进程、私有管道父子身份校验、原用户 DPAPI/TOTP 认证材料继续可用、身份不匹配时恢复旧监听、提交前取消不抢占端口。

该回归使用可注入的 UAC launcher，不弹出真实 UAC；测试主机使用隔离 loopback，不能证明 SYSTEM helper、服务安装/清理、UAC 安全桌面、锁屏或跨管理员账户行为。它是本次 H01 新实现前的基线，不替代新增服务生命周期和 IPC 的专门回归。

## IPC 实现切片：帧协议和本机 Named Pipe

`host/portable_helper_protocol.{h,cc}` 增加独立于现有一次性 handoff 的版本化本地帧格式：固定 magic/header、16 字节随机 instance ID、消息类型、单向 sequence、request ID、payload 长度和保留 flags。payload 上限为 1 MiB；解码严格拒绝未知版本/类型/flags、错误长度、尾随数据、截断帧及空 instance ID。`PortableHelperSequence` 对每个方向独立检查 instance ID 和从 1 开始的连续序号，拒绝重复、跳号或跨 helper 实例的消息。

`PortableHelperPipe` 创建拒绝远程客户端、仅 SYSTEM/管理员/显式授权 logon SID 可访问的单实例 message-mode 命名管道。创建者必须从已授权的交互用户 token（例如 SYSTEM 服务用 `WTSQueryUserToken` 取得的 token）导出 logon SID；不能从 SYSTEM 服务自己的 token 推断授权用户。客户端在打开后核对服务端 PID、Windows session、映像路径、进程创建时间、用户 SID 和 logon SID；服务端在接受后对客户端执行同样核对。收发使用 overlapped I/O 和调用方时限，不将管理员凭据放入端点或命令行；端点由随机 instance ID 派生。peer 身份核对是双向的，但它仍不等于 Authenticode 发布者验证，也不允许仅凭同属 SYSTEM 就接受未知映像；服务端调用者必须将 SCM 启动记录中的确切 worker 进程身份作为 expected peer 传入。

帧的 type、request ID、instance ID 和连续序号只提供协议边界与防重放序号，不单独代表一次本地授权。2026-11-26 新增 `CaptureFrameRequest` / `InputEventRequest` 严格类型消息：载荷固定包含连接 ID、generation、Windows session；输入体复用现有 24 字节 InputEvent 编码和解析器，按 Key/LegacyKey 与 Mouse/Touch/Pen/Gesture 映射到独立键盘/指针 capability。授权模块只接收这两种桌面操作类型，拒绝通用命令、错 scope、错操作及畸形/多余载荷。每个获准请求返回 RAII operation lease；撤权先关闭新请求、调用取消回调并等待在途副作用结束，随后清除输入；监督者可使用限时 drain API 决定是否终止卡住的 worker，drain 后再调用输入释放。清理失败仍要求关闭 IPC。该消息级授权核心已有非破坏性自动化覆盖，但尚无正式 SCM worker 调用方，不能把它视为桌面能力产品闭环；真实 worker 仍需接入有界取消/强制终止策略。

Release `chast-host-parity-test --elevation` 已重建并通过新增帧往返、版本/类型/flags/长度错误、超限 payload、重放、跳号和跨实例回归；还通过隔离子进程实际打开受 ACL 限制的 Named Pipe，核对双方 PID/session/映像/创建时间/用户 SID/logon SID，并完成双向帧收发。补充的传输失败回归确认：本地拒绝超限发送不消耗序号；accept/receive 超时会取消 I/O 并关闭端点；对端断开或预期 logon SID 不匹配后通道不可复用；非法授权 SID 会被拒绝。管道 ACL 的 logon SID 现由调用方显式传入，避免 SYSTEM 服务错误地使用自身服务 token 的 logon SID。该验收只运行同用户测试子进程；它没有创建 SCM 服务、启动 SYSTEM helper worker 或验证 UAC 安全桌面。既有 UAC handoff 全套用例也通过。下一切片需接入唯一临时服务实例、将 SCM 启动记录中的确切 worker 身份注入管道两端，再按会话撤权/父进程断开停止该 worker。

## 生命周期协调器实现切片

`host/portable_helper_lifecycle.{h,cc}` 加入可注入后端的单实例状态协调器和 Win32 SCM adapter。服务名由安全随机生成的非零 128-bit instance ID 派生为 `ChastPortableHelper-<hex-id>`，与固定名 `chast-host` 分离；服务规格要求固定的每实例 ProgramData 暂存路径及带进程创建时间、用户 SID、logon SID 和交互 session 的父进程身份。Win32 adapter 只创建 demand-start、own-process、LocalSystem 服务；启动前核验暂存映像 ACL、当前父进程身份、服务映像路径/类型/启动方式/账户及服务控制 DACL；停止和删除也先核验实例名和配置。`StartService` 参数只带 instance ID 与父进程身份，不带凭据。协调器状态 `Running` 只表示 SCM 报告 SERVICE_RUNNING，不能替代经过 IPC 验证的 worker-ready 状态。

状态覆盖 NotCreated、Created、Running、CleanupPending、Removed。启动失败会尝试停止并删除本实例；停止失败时不删除仍可能运行的服务；删除失败保留 CleanupPending，后续可重试；重复 start/cleanup 不创建或删除其他实例。新增 `chast-portable-helper-lifecycle-test` fake-backend 覆盖正常启停、名字冲突、非法服务名/映像路径、启动失败回滚、停止失败阻止删除及删除失败重试。独立 SCM service entry 已在后续切片实现，但受保护 staging/copy 工具和目标暂存文件仍不存在；本轮没有调用 Win32 adapter，因此 fake 测试不证明真实 SCM 可创建、运行或清理。父进程崩溃后的跨进程恢复记录、SYSTEM worker、桌面桥接和 UAC/安全桌面仍待实现/验收。下一步实现受保护 staging/copy 和恢复记录，再在隔离环境实际验收 Win32 SCM 生命周期；在 worker readiness 经 IPC 确认前不得开放 capability。

## 独立 SCM 服务入口实现切片

2026-11-25 新增 `host/portable_helper_service.{h,cc}`，并在 `chast-host.exe` 中加入提前分流的 `--service-name <instance-derived-name>` 服务入口。该入口直接进入 `StartServiceCtrlDispatcherW`，不创建托盘窗口或普通主机服务；SCM `StartService` 参数必须恰好包含实例 ID、父进程 PID/创建时间/session/image/user SID/logon SID。解析器拒绝缺项、额外参数、非十进制数字、溢出、非十六进制实例 ID 和服务名/实例不匹配。

服务入口启动后核对自身为 Session 0 的 LocalSystem 进程、自身映像等于本实例 ProgramData 路径且文件 ACL 受信、父进程身份与创建时间完全匹配；随后等待 SCM stop/shutdown 或该父进程退出。没有桌面、网络、设置读取或 IPC worker 初始化。`SERVICE_RUNNING` 仅说明参数和进程身份通过检查、父进程仍存活；不能作为 helper 已认证就绪的信号。

Release `chast-host`、`chast-portable-helper-lifecycle-test` 和 `chast-host-parity-test` 构建通过；`portable_helper_lifecycle` CTest 1/1 通过，覆盖精确参数解析及损坏参数/跨实例拒绝；`chast-host-parity-test --elevation` 全套既有提权回归也通过。普通进程直接启动该服务入口时，`StartServiceCtrlDispatcherW` 按预期返回“未由 SCM 启动”，探针退出码为 2；没有安装 SCM 服务或写入 ProgramData。这个入口尚未通过真实 SCM 启停回归，且暂存映像尚不存在。

## 受保护暂存与复制实现切片

2026-11-25 新增 `host/portable_helper_staging.{h,cc}`。`stage_portable_helper_service_image` 自行生成密码学随机的非零实例 ID，要求当前进程具有本地 elevated administrator token 和交互 session，源映像固定取当前进程身份中的 image path，不接受外部任意路径；它按实例 ID 派生 ProgramData 目标，已存在的 `Chast`/`PortableHelper` 目录必须先通过机器状态 ACL 信任检查，新建目录使用受保护 DACL 并逐层硬化。每个实例目录独占创建，遇到同名目录立即失败，不触碰已有实例。

复制器通过禁止写入/删除共享的 no-follow 句柄打开源映像，拒绝目录、reparse point、多硬链接、非 PE 文件、截断 header 和超过 512 MiB 的映像；目标以 `CREATE_NEW` 创建，逐字节流式复制并 Flush，完成后再硬化/核验目标文件 ACL。复制或核验失败时仅删除本次创建的目标文件及本实例空目录；共享根目录不会递归清理。该 API 尚未接入本地授权/UAC 编排，因此本轮没有调用它，也没有创建 ProgramData 文件或目录。

当前复制器把“当前进程的映像路径”作为源选择边界，但尚未校验 Authenticode 发布者或签名哈希；目标 ACL 校验只证明落盘文件不可被普通用户替换，不证明该文件来自预期发布者。接入 UAC 流程前须明确签名/发布者固定策略；本 API 不能单独作为生产 SYSTEM 服务的映像真实性验收。

2026-11-25 补充发布者策略：CMake 配置项 `CHAST_PORTABLE_HELPER_PUBLISHER_CERT_SHA256` 固定发布者签名证书的 SHA-256 thumbprint，必须恰好 64 位十六进制；未配置时 elevated staging 和 Win32 SCM adapter 均失败关闭。暂存前在禁止源文件写入/删除共享的句柄仍持有期间调用 WinVerifyTrust，要求整条签名链可信并执行整链吊销检查，然后精确比较叶签名证书 SHA-256；复制并硬化目标后再验证一次。当前工作区的 `build/Release/chast-host.exe` 是未签名文件，`build/CMakeCache.txt` 的 pin 为空，因此这台构建不能创建 helper 服务。发布流水线必须用实际代码签名证书指纹重新配置并签名；离线且系统未缓存撤销材料时会按失败关闭处理。尚未获得项目发布证书，故没有填入或臆造 pin，也没有正向有效发布者链路的真实签名样本。

Release 生命周期 CTest 的隔离临时目录回归验证当前测试映像逐字节复制、已有目标不被覆盖、非法 PE 在创建目标前拒绝及硬链接源拒绝；现有生命周期用例另覆盖随机实例 ID 非零。`chast-host`、生命周期测试和提权回归构建通过，`portable_helper_lifecycle` 1/1 PASS，既有 `chast-host-parity-test --elevation` 通过。此测试不验证管理员 token、真实 ProgramData ACL、UAC 时序或实际 SCM 生命周期。

2026-11-25 随后将 staging 清理接入生命周期：正常清理顺序现为停止服务、删除本实例 SCM 项、确认 SCM 已不再能打开该服务，然后通过受保护 ACL/no-follow 文件句柄删除单链接映像并移除空实例目录。若 SCM 项仍运行、仍存在或处于 marked-for-delete 状态，暂存映像会保留；服务删除或映像删除任一步失败都会显示 `CleanupPending`，重试时重新确认 SCM 与文件身份。启动/创建失败后的暂存回滚也遵循同样的服务不存在检查，遇到同名服务冲突时绝不删掉它的映像路径。fake backend 新增服务删除后映像清理、映像清理失败/重试和服务名冲突保留映像覆盖，Release `portable_helper_lifecycle` CTest 1/1 PASS。Win32 SCM/ProgramData 清理路径尚未在真实管理员环境运行。

## 跨进程恢复记录实现切片

2026-11-25 新增 `host/portable_helper_recovery.{h,cc}`，在实例目录中以 `recovery.dat` 保存版本化、定长头加有界 UTF-16 字段的非秘密记录，内容绑定随机实例 ID、派生服务名/映像路径及父进程 PID、创建时间、session、映像、用户 SID 和 logon SID。记录写入采用独占临时文件、Flush、硬化文件 DACL 后原子改名；读取核对受保护目录/文件、无 reparse、单硬链接、大小、格式、版本和规范实例规格。服务入口必须让 SCM 参数与恢复记录一致后才继续；服务和映像清理也先读取并核对该记录，清理顺序保留记录至映像删除完成。

隔离回归覆盖记录往返、错误 magic、截断、尾随数据和非规范规格拒绝，合并生命周期/复制测试 `portable_helper_lifecycle` CTest 1/1 PASS；Release `chast-host` 构建及既有 `chast-host-parity-test --elevation` 通过。记录受机器状态 ACL 保护，不保存凭据/访问令牌；记录文件不是 UAC 批准凭证，仍由后续本地批准流程控制创建服务。

## 正式服务启动恢复扫描接线

2026-11-25 将 `scan_and_recover_portable_helper_instances` 接入正式 `chast-service`：服务报告 `SERVICE_RUNNING` 后启动独立后台线程，扫描受保护的 ProgramData 实例根目录。恢复失败不会中止正式服务；日志记录扫描失败，或 inspected/active/cleaned/pending/invalid/interrupted 汇总。停止/关机信号会阻止扫描线程开始处理后续记录；若正在执行 SCM 停止等单实例操作，则完成当前操作后退出。正式服务在退出前等待线程结束并继续更新 STOP_PENDING 状态，不在产品服务主循环中同步执行全量恢复。

恢复 API 增加可注入的继续检查；fake backend 回归确认可在首个操作前取消，也可在停止服务后暂停当前实例的后续删除，供下一轮扫描安全重试。Release `chast-service`、`chast-portable-helper-lifecycle-test` 构建通过，`portable_helper_lifecycle` CTest 1/1 PASS，`git diff --check` 通过；`chast-service --run` 在 SCM 外按预期拒绝运行。尚未在已安装的真实 SCM 服务中观察扫描日志，也未在真实 ProgramData/服务目录创建或清理实例。本地验证证明的是构建和注入式生命周期语义，不证明机器启动后实际服务执行成功。

### 2026-11-27 staging 事务顺序与残留窗口复核（历史记录，已由下文修正）

本次复核初始时，staging 已在复制前写 `recovery.dat`，但目录创建前后的崩溃窗口仍未封闭。此处当时计划实现 durable staging intent；该待办已在下文“durable staging intent 与幂等回收”完成，不再是当前阻塞项。该阶段最初的构建/CTest 记录不能替代下文最新验证记录。

### 2026-11-27 durable staging intent 与幂等回收（覆盖上段待办）

staging 现在先在受保护的 helper root 原子写入 `<instance-id>.intent`，再独占创建实例目录、写入 `recovery.dat`，最后才复制/校验镜像。intent 绑定完整 owner/service/path 规格并保留至最终实例目录删除；因此目录创建前后、record 写入/rename 中断都能由扫描器恢复。扫描器可从有效 intent 重建 intent-only、目录存在但 `recovery.dat` 缺失的候选；intent 与现存 record 冲突时失败关闭。孤立 `.intent.tmp` 仅在对应目录与最终 intent 均不存在时清理：对可能在 ACL 硬化前遗留的 crash temp，扫描器先在可信父目录下硬化文件、复核文件信任后才删除；活动写入句柄的 sharing 约束会使硬化失败并保留 pending，等待下轮。实例内 `recovery.tmp` 使用相同 harden→verify→remove 顺序。正常与异常 staging rollback 只处理本实例并在清理不完整时保留 owner intent。

复核并修正清理竞态：若 staged image 删除后发现实例目录已被并发移除，现在会再次确认目录缺失后删除 root intent；若目录仍在、无法确认缺失或 intent 删除失败，则保留/报告 pending。目录删除失败时既有事务恢复 `recovery.dat`，且 intent 仍保留；后续重试成功移除目录后才删除 intent。服务停止检查现贯穿 root entry 枚举、stale intent temporary 清理、recovery record 检查及 SCM recovery 操作；停止到达时完成当前文件/SCM 操作后不再开始下一项。新增隔离回归覆盖 intent-only、缺失 record、有效 legacy record、intent/record 冲突、不可用记录、无冲突 stale `.intent.tmp` 删除、临时文件冲突/失败保留、crash temp 的 harden→verify→remove 顺序、清理/候选遍历的取消边界，以及目录未删不删 intent、重试后清理 intent。另将 root entry 枚举提取为可注入 helper：生命周期测试在真实隔离临时目录创建实例目录、intent 文件、intent 临时文件和非法条目，经生产 Win32 enumerator 验证分类与 malformed intent fail-closed。恢复文件 writer/reader 也在同一临时目录实走真实 `CREATE_NEW`、写入/Flush、write-through rename 和实际读取/解码，覆盖硬化回调失败不发布、目标冲突不覆盖旧 intent；安全回调为注入 stub，故这些测试不证明 ProgramData ACL/owner/DACL、真实 intent 路径或 SCM backend。

2026-11-27 Release `chast-host`、`chast-service`、`chast-portable-helper-lifecycle-test`、`chast-host-parity-test` 构建通过；`portable_helper_lifecycle` 与 `portable_helper_manager_lifecycle` 经 CTest 各重复 **3/3 PASS**，`git diff --check` 通过。测试验证候选选择和幂等状态机，不等同于真实 ProgramData 文件扫描、ACL/原子落盘或 SCM/SYSTEM 恢复；真实签名 pin、UAC、SCM/SYSTEM、桌面与管理员环境验收仍待。下一步按计划先取得实际 Authenticode publisher pin，并在隔离管理员环境验收真实 staged launch/服务链路；键鼠 grant 继续 fail-closed，双机继续后置。

## 输入释放桥接与 journal 状态（更新至 2026-11-27）

产品输入 grant 仍按设计 fail-closed：`host/portable_helper_service.cc` 已配置 `EmergencyInputRelease`，由独立 authenticated cleanup-worker 读取精确 journal 并清理；`host/portable_helper_service_worker.cc` 还要求 `physical_input_conflict_policy_validated` 显式通过，而正式 service 当前使用默认 false。测试 callback 仅模拟 executor 成败与重试，不代表已启动签名 SYSTEM cleanup child 或操作真实桌面。桌面 worker 在 `host/main.cc --portable-helper-worker` 分支内自行创建 `InputInjector`，只在正常请求循环结束时由对象停止/析构释放其进程内跟踪的按键与指针；worker 被强杀或崩溃时，这份状态随进程消失。helper broker 位于 Session 0，不能把自身的全局 `SendInput` 或旧 `HostServer` 输入阻断回调冒充为目标交互 session 的精准释放。

2026-11-26 已完成低层 side-effect observer 切片：`InputInjector` 在 `SendInput`、`InjectTouchInput`、`InjectSyntheticPointerInput` 前同步发送包含具体 API payload 的 intent；调用后回报 `SendInput` 插入计数或 touch/pen 的归一化 BOOL 结果、失败时即时捕获的 `GetLastError` 及成功状态。touch 遇到 `ERROR_NOT_READY` 会对完全相同的 frame 做最多两次 1 ms 间隔重试；失败不再一概清空 contact 状态，仅按 API 明确的 `ERROR_INVALID_PARAMETER` 清除全部触点，其余失败保留原已接受状态。prepare 被拒绝/抛错时不调用 OS API并永久 fail-closed；结果 callback 未确认/抛错时保留未决 intent 语义并阻断该 injector 后续副作用。`submit_and_wait()` 现在仅在至少发生一个 API 调用、该逻辑事件的所有 API 调用均明确成功且 observer 完成回执均获确认时返回 true；键鼠同步可能包含多次 API 调用，任一失败则 ACK 为 false。测试用 dry-run result seam 模拟成功、API 拒绝、prepare 拒绝、结果通道丢失、touch/pen API 和 touch `ERROR_NOT_READY` 重试，不触碰真实桌面输入。

observer 本身只提供同步回调和具体 API 结果边界，不单独提供持久化、跨进程身份认证或崩溃恢复；当前 worker 调用方已将回调接到受保护文件 journal，且 prepare 只有在文件 Flush/原子更新成功后才允许 OS 调用。结果回调失败后，OS 副作用可能已经发生，调用方必须保留此前 intent 为未决/可能仍按下，不能把 `submit_and_wait()==false` 当作“没有副作用”。2026-11-27 Release 构建与四项重复 CTest、完整 `--portable-helper-authorization` 定向套件通过；验证为隔离文件和 dry-run，不构成真实桌面、SYSTEM worker 或异常退出释放验收。

journal 状态机、v3 desktop binding、v2 released tombstone、受保护文件后端及 worker `InputSideEffectObserver` 接线已实现并通过本机隔离回归。v3 将持久输入状态绑定到输入发生的 WinSta0 desktop；live observer 在 API 前确认注入线程位于当前输入桌面，并记录 desktop name。旧桌面仍有 possible held state 时，新桌面的 stateful 输入拒绝进入 OS；只有状态已清空才允许下一 desktop 绑定。cleanup core 可从 `possible` 构建精确有界释放集合，键盘要求保存项目注入 tag，按键盘、按钮、触控 ID 和笔状态生成对应的 up/cancel；desktop 不匹配时清理执行函数拒绝在新桌面发送旧事件。恢复事务加载既有文件后调用 authenticated target-session cleanup executor；失败、异常或断线保持可能状态供重试，只有 executor 返回成功才可持久化 `MarkReleased`。Release host/service/parity 构建、四项重复 CTest 20/20 以及高完整性隔离文件后端回归通过。

**尚未完成：**cleanup executor 已有算法/事务核心、独立 cleanup-worker mode、peer 身份认证、service callback/retry 和最终 staging teardown 前的 released journal artifact 清理接线；隔离测试覆盖 executor 失败、成功 effect 后 tombstone 写失败并重试、tombstone 后 ACK 丢失幂等，以及现新增的 generation-scoped Named Pipe 多进程 ACK-loss：child 提交 durable tombstone 后断管，重启 child 收到幂等成功 ACK 且 fake effect 不重复。尚未验收签名 SYSTEM child 的真实启动与 desktop effect，也未在真实 ProgramData/SCM 验证最终目录回收；cleanup child 在真实 input API/持久化边界被强杀、SYSTEM/session/desktop 切换及 journal 最终回收仍需真实或具有 production child 身份/行为的验收。真实键鼠/touch/pen desktop effect 与 session/desktop 切换仍待实现或验收。产品 service 已传入 cleanup provider，但物理输入冲突策略门禁仍关闭键鼠 grant。键鼠冲突需要 generation-scoped source-isolated virtual HID backend；WDK/发布签名/隔离验收资源就绪后继续实现。之后在有效 publisher pin 的签名映像下做隔离管理员真实子进程、desktop effect 和有界失败/重试验收。

## 物理键鼠冲突的技术结论与实现前置条件

2026-11-27 对当前输入路径的核查结果：`src/win/input.cc` 通过 `SendInput` 注入键盘和鼠标；`host/portable_helper_input_cleanup.cc` 也通过 `SendInput` 释放 journal 中的键鼠状态。`KEYBDINPUT.dwExtraInfo` 可用于给本项目注入的事件加 tag，但它不是 Windows 键状态的来源隔离机制。同一 VK/鼠标按钮同时有物理与合成状态时，cleanup child 不能仅凭 journal tag 判断应否发送 up。

单独在 live worker 启动 Raw Input 或低级 hook monitor 可观察该进程存活期间的物理事件，却无法证明 cleanup child 在 worker 已崩溃后启动时的当前物理状态；`GetAsyncKeyState` 一类合并状态查询也不能从一个 down 位还原来源。因此不把该 monitor、普通 stop 或更精细的 `dwExtraInfo` 检查作为授权条件。

满足异常退出释放要求的实现方向是 source-isolated 的虚拟 HID keyboard/mouse 设备：每个 helper generation 经授权绑定到设备实例/句柄，键鼠状态和 key-up 仅作用于该虚拟设备；journal 增加设备身份，cleanup 重新认证设备实例后针对同一设备释放。驱动不存在、设备身份变化、卸载、打开失败或 cleaner 无法认证时必须保持 pending 并拒绝新输入。该方案会增加需发布签名、安装/升级/卸载和实机验收的驱动组件。

本仓库目前没有键鼠 HID 驱动或设备级注入后端；当前机器有 Windows SDK 10.0.26100.0，其中 `shared/vhf.h` 提供 VHF 接口声明，但没有 WDK `km/wdf.h`、VHF driver library（如 `vhfkm.lib`）、Windows Driver build props 或驱动目标。两个当前 CMake build cache 的 publisher thumbprint 均为空，仓库也未找到签名证书文件。SDK 头文件单独不能构建/链接 KMDF/VHF 驱动。故本轮没有创建一个未经 WDK/签名/管理员环境验证的驱动，也不开放现有产品 gate。后续实现次序：准备 WDK 与项目发布签名链；设计按 generation 隔离的 VHF virtual keyboard/mouse INF/driver/runtime protocol；在 worker-ready 前核验设备实例与能力；让 journal/cleanup 绑定并释放同一设备；在隔离管理员机器覆盖物理同键/按钮、worker/helper/driver 强杀、设备重启/更换、journal 恢复及回滚。此路径通过前继续 fail-closed。

provider 不能无条件返回成功，也不能在崩溃后盲目发送所有按键的 key-up（会误释放用户物理键状态）。独立 target-session cleanup-worker 已接上 instance/connection/session/generation 隔离、ACL/peer identity 验证、bounded wait 与可重试 journal transaction，并能在 worker 异常退出后读取权威 possible 状态；但该 child 尚未用发布签名映像在 SYSTEM session/真实桌面正向验收。journal 记录 VK/scan-code、鼠标按钮、触控/笔状态，并用写前 possible-state union 覆盖记录与注入间崩溃窗口；cleanup child 自身崩溃后的重启、session/desktop 切换、锁屏仍需验证。更关键的是注入 tag 不能区分远端同一 VK/鼠标按钮与本机物理状态；该冲突策略通过前产品继续拒绝键鼠 grant。不以正常 Stop ACK、普通进程测试或直接调用 `InputInjector::release_held()` 作为异常退出释放证明。

## 当前未完成项与顺序

2026-11-28 manager capture result 负面协议补测：认证隔离 peer 对 Capture RPC 分别返回错误 request ID、非法状态字节及双字节 result payload；三种畸形/过期响应均被 parent 拒绝，manager channel 关闭且 forwarding gate 撤销。修正测试 child dispatcher 注册后，Release `chast-host-parity-test` 构建成功，`portable_helper_authorization --repeat until-fail:3` **3/3 PASS（27.18 秒）**。该项仅补足本机 IPC fail-closed 覆盖，不改变实际 publisher pin 缺失、WDK/VHF 不可用、键鼠 grant 关闭及真实 SYSTEM/SCM/桌面验收待办。

1. **per-viewer capture 路径的本机边界已验证，产品运行验收待完成**：本机审批、receipt、后台 manager、原 viewer 生命周期 owner、HelperReady 与授权 viewer 专属 capture→BGRA→软件 VP9 网络帧路径已接线。隔离回归覆盖 H264→VP9 切换、兄弟 viewer 保持原 codec、慢 Capture RPC 时控制请求可处理、权限撤销后恢复本地捕获；fake-task 注入错误原因的失败/回退回归验证 `Failed` 与 reason 到达 viewer、helper task/source 回收及共享 H264/IDR 恢复；authenticated manager IPC 子进程→HostServer 故障回归覆盖显式相关失败状态、稳定通用错误原因（不转发 child 诊断）、cleanup 首拒绝/异常/重试成功，以及错误 request ID result 的拒绝/撤权；共享 H264 保持及 child 退出。in-flight RPC 撤权测试还证明 task Ready gate 立即关闭且后台先排空当前 capture，再等 Stop ACK 和 manager 退出。当前只支持主显示器、VP9、单路、最高 5 FPS，授权仅 capture。`portable_helper_elevation` 集成测试连续 **3/3 PASS（153.78 秒）**；这些是本机合成媒体/隔离进程证据，不是签名产品或真实桌面验收。
2. **验证自管 Ed25519 发布清单的正向链路**：发布策略使用 CMake 配置
   `CHAST_PORTABLE_HELPER_RELEASE_PUBKEY`、`CHAST_PORTABLE_HELPER_RELEASE_KEY_ID`
   和 `CHAST_PORTABLE_HELPER_RELEASE_NAME`，或用
   `CHAST_PORTABLE_HELPER_RELEASE_KEYS` 固定最多 8 把的
   `key_id:public_key` 轮换集合；未配置时 staging 与 Win32 SCM 必须
   失败关闭，集合中任一 key id 不能由其公钥派生时也整体失败关闭。需用发布
   密钥生成 `chast-release.manifest` 与 `.sig`，验证
   Program Files ACL、清单签名/名称/size/SHA-256、stage→SCM→cleanup 正向流程；
   不购买公共 CA，也不得用伪造 thumbprint 或放宽门禁替代。
3. **真实 helper 产品链路验收**：只有有效签名映像可用后，才在隔离管理员机器验证本机批准/UAC、staging、SCM SYSTEM worker 启停、精确 PID/image/token/session 身份、授权桌面 capture、撤权/Stop、失败回滚和残留清理；同时验收恢复扫描在父/子进程强杀、SCM marked-for-delete、重启和损坏记录时的日志与可重试行为。不得以 fake backend 或普通子进程测试替代。
4. **键鼠授权前置：source-isolated virtual HID**：当前全局 SendInput 与 dwExtraInfo tag 不能分辨远端合成键和用户物理同键状态；进程内 Raw Input/hook 也不能覆盖 worker 崩溃后的清理。需具备 WDK 与发布签名后，设计 generation-scoped 虚拟键盘/鼠标设备，让 live worker 和 cleanup child 绑定并认证同一设备实例；驱动缺失/更换/卸载时继续 fail-closed。完成设备级同键冲突、强杀、恢复和卸载验收前，键鼠 capability 保持关闭。
5. **输入清理与持久恢复实机验证**：journal、cleanup-worker、peer 校验、service retry 和 released artifact 回收已有隔离实现；ACK 丢失现有跨进程 generation-scoped Named Pipe + durable test-store 故障注入，验证 tombstone 后断管及新 child 幂等重试。仍需签名 SYSTEM child 在真实目标 session/desktop 执行 release，覆盖真实输入注入后崩溃、API/持久化边界强杀、cleanup child 重启、session/desktop 切换及最终 journal 清理，并证明失败保留 pending、不误释放物理输入。
6. **授权状态与 Windows session 矩阵**：异步 manager Stop 失败现已通过 cleanup-pending observer 进入便携 host 日志，task reason 保留失败原因；隔离回归覆盖启动 launcher 阻塞期间撤权即时进入 Cancelled、断线后不交付 grant、HostServer shutdown 撤销活跃 task 并等待已开始的 Capture RPC 排空，以及 viewer 撤权/断开。该 shutdown 用例使用 fake task，不证明真实 manager stop ACK、worker/journal 清理或进程退出。真实 UAC 拒绝/取消/超时、shutdown 时实际 manager Stop 失败后的日志/恢复，以及管理员/标准用户、RDP/console、多 session、锁屏/安全桌面仍待隔离管理员验收。远端网络身份仍由原 host 鉴权，不把 per-connection HelperReady 表述为整机已提权。
7. **升级、回滚与发布候选门禁**：实现新旧 worker 升级切换、失败回滚与重启清理；本机已完成 CMake 全目标 Release 构建、72 项 reviewed-nondestructive CTest（68 PASS、4 项因系统权限/clipboard station 条件 SKIP）、Go `test`/`vet`，以及 Flutter analyze、881 项 tests 和 Windows Release build；H01 Capture RPC 故障回退新增后，其 `portable_helper_elevation` 再单独 3/3 PASS。仍需在发布签名可用后核对无临时服务/进程/staging/journal 残留，完成真实 Windows 功能矩阵、双机/复杂网络（按既定计划后置）、RustDesk 同条件对比及浏览器验收。

## 2026-12-03 证书前提修正

本文上方关于 `CHAST_PORTABLE_HELPER_PUBLISHER_CERT_SHA256`、等待
Authenticode 发布证书、WinVerifyTrust 正向链路的内容已被本节取代，仅保留为
历史记录。项目当前和长期都不购买公共 CA 证书。

H01 现改为项目自管 Ed25519 发布清单：`chast-release.manifest` +
`chast-release.manifest.sig`，公钥和 key id 编译进 tray；需要无 CA 轮换时
用 `CHAST_PORTABLE_HELPER_RELEASE_KEYS` 固定新旧多把密钥，清单 key id 必须
命中其中一把并由该把公钥验证签名。暂存时从同一打开句柄校验
`size`/`SHA-256`，复制到 ProgramData 后再次校验。安装源额外要求
位于 `%ProgramFiles%`；该根目录通过 Windows Known Folder API 解析，不读取
可被环境变量覆盖的路径。映像到根目录之间的每一级目录以及映像本身都必须
不是重解析点，写权限只属于 SYSTEM、Administrators 或 TrustedInstaller。
未配置任何发布公钥时继续 fail-closed；配置了集合但任一条目与公钥不一致
时同样 fail-closed。轮换顺序为：同时固定旧钥+新钥的过渡版本仍由旧钥签名；
部署后后续版本改由新钥签名；确认旧版本退出后再移除旧钥。

2026-12-03 轮换实现复验：`chast-portable-helper-lifecycle-test` 覆盖双钥
集合接受旧钥/新钥签名的清单、集合外 signer 拒绝、重复 key id、key id 与其
公钥不匹配以及旧单 key 参数兼容；带 `CHAST_PORTABLE_HELPER_RELEASE_KEYS`
宏的 `chast.host.tray` Release 编译通过，CMake 在集合重复或与旧单 key 冲突
时拒绝配置。Release 全量构建与 `reviewed_non_destructive` **96/96 PASS、
0 SKIP（352.81 秒）**通过。当前工作区仍未配置真实发布密钥，未执行真实
UAC/SCM/SYSTEM/ProgramData 正向验收。

Windows 仍会显示“未知发布者”，SmartScreen/AppLocker/部分 EDR 仍可能拦截；
这是不购买 CA 的已知代价。QUIC、服务端 TLS、更新签名和虚拟显示驱动的边界见
[不依赖公共 CA 的发布与设备信任方案](release-signing-without-ca-2026-12-03.md)。
