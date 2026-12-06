# S04：原目录身份与持久清理边界

后续文件组件见 [原文件与发布阶段](control-role-file-object-cleanup-2026-12-06.md)；原父 HANDLE 借用及持久 lineage 随后已补，见 [树与借用阶段](control-role-tree-lineage-2026-12-06.md)。含借用 scope 使用 `CTT1`，同时核实目录、文件、lease 及原 aggregate；没有借用时保留 `CFT1`。根句柄仍持有 DELETE 且拒绝共享删除，子对象相对原父 HANDLE 操作。后续 [暂存寿命阶段](control-role-staging-lifetime-2026-12-06.md)已补 Staging 和退出 barrier，[命名目录阶段](control-role-named-tree-2026-12-06.md)已补原父 HANDLE 下的指定名称创建。实际树构建器、receiver/reader 和 HostServer 完整持久树仍待；下方“文件子对象待补”和 107 项描述为目录阶段历史，最新 allowlist 为 110 项。

日期：2026-12-06；基线 `61760d8` 加当前未提交工作区。承接 [持久清理阶段](control-role-durable-journal-2026-12-06.md)。本阶段实现空目录根的原所有者、逐操作日志和协调器接线，同时修复 legacy 暂存目录创建后打开失败时丢失清理义务的问题。完整暂存树、文件子对象和 HostServer 持久暂存路径仍待；S04 与 H02 整体没有完成。

## 实际目录所有者

`create_observed_directory()` 在初始化前把原 backend 交给调用者保留；保留确认失败或初始化前退役，不启动目录操作。原 SID、PID/创建时间和 Windows session 来自实际进程，线程冒充身份被拒绝。父路径从根到父目录逐个打开并核对，祖先句柄不允许共享删除，拒绝 reparse ancestor。

新目录使用 `chast-directory-<32 位小写十六进制 nonce>`。`NtCreateFile` 相对于原父句柄执行 `FILE_CREATE`，直接取得本次实际创建的目录句柄；名称碰撞不打开既有目录。后续身份读取和删除使用该原句柄，未验证的路径不提供删除权限。身份保存 64 位卷号、128 位 file ID、创建时间、属性及链接数；HANDLE 只描述原进程的原句柄，不能被新进程接管。

原目录暂时非空时，只记录删除失败并等待子对象收尾，不递归清除未知文件。成功的删除请求及原根句柄关闭仍不足以完成：必须探查原路径的实际状态，确认缺失或出现不同身份的替代对象，并完成探查句柄、父锚点句柄的原关闭。替代对象及其文件保留。

`close_admission()` 只关闭普通入口；`status()` 和重复 `cleanup()` 在另一个目录调用进行中时使用 try-lock，报告 calling，不等待文件系统。实际清理可能阻塞，交给保留原 backend 的独立资源 runner。析构不暗中删除目录、关闭尚未记账的原句柄或制造终态；原进程死亡后的 OS 关闭也不能补造缺失的原 API 返回值。

## 日志及原结果协调

`ControlCleanupDirectoryJournal` 在原 ClipboardStaging、FileReceive 或 FileSource scope 的应用意图已发布后，分配独立实际资源 ID（≥64）和 nonce。ClipboardStaging 父 scope ID 是 20。日志包含：

- `CDA1`：原父 scope、对象 nonce、进程身份、父路径/叶名称，以及逐个原父句柄/身份。
- `CDI1`：独立操作序号、Create、QueryIdentity、Delete、CloseRoot、Probe、CloseProbe 或 CloseAnchor、原句柄及清理用途。
- `CDR1`：原执行掩码、返回值及错误、实际句柄输出、Create 的 NTSTATUS/IO_STATUS_BLOCK 信息，身份查询的原输出。Probe 分别保留 Open、两次身份查询和 Close 的结果。
- `CDE1`：原 nonce、最终序号、是否实际创建及原身份；原结果协调、根/探查/父句柄关闭、删除和命名空间处置全部核实后才允许写入。

准备时独立预留 `64 + 4 × 父锚点数` 条清理记录。普通效果耗尽容量不会占用这部分额度；持续失败耗尽预留仍保持 pending。

意图未确认，不调用对应 API。原 backend 缓存确切未执行意图，退役后保存明确 `NotSubmitted`；实际调用已开始却没有返回，保持 unknown。已取得的原返回值先缓存，再持久保存；Written/Published 故障和确认丢失后只协调同一返回值，不重复成功的 Create/Delete/Close。准备尚未发布、没有任何命名空间效果时，关闭实际已取得的只读锚点，再核实未使用。

失败 Create 没有返回句柄时，确切名称碰撞说明没有创建新对象；其他失败要继续核查不确定性。若路径上已有无法归属的对象，保持 pending，不采用其身份、不删除它。只有其独立消失后，原所有者才能收尾未创建的义务。

## 原 admission 与后台 runner

`ControlCleanupAdmission::prepare_directory()` 注册每个实际目录的 typed journal；observer 在初始化前保留原 backend。`accept_directory()` 核对工厂返回对象必须是该原 backend，错误对象保持协议失败并阻止 scope 结案，但不妨碍实际原目录清理。

退役先关闭所有原目录普通入口，再退役各日志。每个目录有独立 runner，同一目录的重复 retry 不并发执行；某个文件系统调用尚未返回时，其他目录和其他用户仍可协调自己的义务。查看者离开后 coordinator 保留原 admission 与目录，继续收尾。

原 scope 的 `CDT1` 证据必须同时包含本 scope 所有目录的独立 ID/nonce、全部目录的核实状态，以及原 aggregate 退出证据。仅有空目录清理完成不能代替接收器、文件/哈希句柄、访问 token、worker 或剪贴板发布屏障。其他用户的成功也不能代替原用户的目录。

这次只接入协调器的目录原对象接口，**没有把 HostServer 的 legacy 暂存树切换到此持久路径**。后续须先补逐子目录/文件的效果、locator/generation 和原 worker/句柄/发布屏障，再接完整暂存树。

## Legacy 创建失败保留

`ClipboardStaging::create()` 现在在 CreateDirectory 前准备原 wrapper、路径及观察结果；创建已成功，但后续打开/身份捕获失败时，返回有错误的原 pending 对象。身份未知时不启动猜测路径删除或后台重试。HostServer 收到非空创建错误后取消本次接收，把原观察结果留在清理账本，并拒绝继续使用该目录。

回归同时覆盖初始化后置 veto 和实际独占目录句柄导致原 Open 失败。该修复仍是进程内 legacy 清理义务；跨进程未知目录裁决没有完成。

## 验证记录

日志均在 `test-temp/review-61760d8-20261206/`，失败证据保留，重叠测试不累加为不同测试。

- `directory-boundary-build.log`：CMake 枚举增加目录测试后，旧 106 项计数断言失败；修正 guard 和错误文本为当前 **107 项**。
- `directory-boundary-corrected-build.log`、`directory-boundary-tests.log`：目录/legacy staging 构建及 **2/2（4.07 秒）**通过。
- `directory-fault-build.log`、`directory-fault-tests.log`：准备/六类操作结果 Written/Published、确认丢失及 legacy 实际 Open 失败扩展后 **2/2（7.53 秒）**通过。
- `directory-recovery-build.log`、`directory-recovery-tests.log`：意图 Written/Published、实际外部持有者、替代目录、junction/碰撞、配额及独立子进程未知 Delete 返回扩展后 **1/1（9.01 秒）**通过。新读者核对原子进程 PID，原进程已退出仍不把 unknown 改成 NotSubmitted 或 verified。
- `directory-final-boundary-build.log`、`directory-final-boundary-tests.log`：新增 CloseProbe 故障后 **1/2（11.60 秒）**通过；发现 Probe 已确认替代身份但关闭失败时，仍提交 CloseAnchor，导致原序号协调失败。已改为先等待原 Probe 句柄关闭，再允许父锚点关闭。失败夹具保留独立随机目录，避免一例的未关闭锚点污染后续 fixture。
- `directory-probe-order-build.log`、`directory-probe-order-tests.log`：修正后 **1/1（10.89 秒）**通过，含 CloseProbe 意图/结果 Written/Published、实际调用进行中非阻塞查询、未知既有路径及初始化前保留/退役。
- `directory-admission-build.log`、`directory-admission-tests.log`：目录/admission **2/2（46.54 秒）**通过。实际隔离目录覆盖同 scope 两个独立目录、另一原用户目录、一个调用进行中仍可完成其他 owner、调用者离开后的原 Delete、原发布屏障、错误工厂及退役-before-factory。扩展后 admission 超时上限为 60 秒，实际 35.55 秒。

- `directory-final-build.log`：当前 Windows Release 主机及九个受影响测试可执行文件构建成功。`directory-final-tests.log`、`directory-final-full-output.log`：host_control、clipboard_staging、journal/input/power/BlockInput/wallpaper/directory/admission、实际持久准入主机和共享壁纸主机共 **11/11 通过，246.91 秒**，完整输出没有 FAIL/SKIP。该批次包含目录及协调器新增断言，不重复累计前面的两项。
- 当前 `ctest -N -L reviewed_non_destructive` 明确枚举 **107 项**；本轮没有运行完整集合。最终 `git diff --check`、**33 个**新增源码/文档的尾部空白检查和**九份文档的 84 条**本地链接检查通过；五个原探针/测试产物保留。

真实文件系统操作仅在测试所有者的独立目录树内；平台桌面、输入、电源等使用合成边界，没有实际壁纸、BlockInput、驱动、SCM、UAC、重启或物理输入/剪贴板修改。这里验证的是本阶段组件及受影响主机路径，不替代完整暂存树、跨进程效果恢复或生产验收。

## 后续边界

仍须实现文件/子目录、接收器与发布的持久所有权及 HostServer 完整树接线；然后继续媒体/helper/display 的逐资源证据、机器 producer/SYSTEM broker、旧进程/登录/开机恢复、异常日志授权裁决、签名回执及持久 ACK/压缩、绑定/UI，最后推进 H02 精确重建与最终归档。生产持久路径没有启用，未重新打包、签名、安装或部署；源码及文档尚未提交到 GitHub。C03 继续最后处理。
