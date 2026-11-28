# 持久虚拟分辨率的双状态恢复

日期：2026-11-28；分支：`codex/complete-workspace-2026-11-20`；基线 HEAD：`971f841`；未提交/推送。

承接[自动虚拟屏附加事务](display-attachment-recovery-2026-11-28.md)。本轮处理 `UsbmmiddProvider::select_mode` 的持久模式设置：当前运行模式与用户已保存模式可能不同，分别记录、写入、核验和恢复。成功配置仍按 `auto/on` 产品定义保留，不随会话结束撤销。

## 已实现

- 新增 `src/win/persistent_display_mode.{h,cc}`，生产 provider 调用此模块。确认唯一 usbmmidd 输出的接口身份和 adapter，分别读取 `ENUM_CURRENT_SETTINGS` / `ENUM_REGISTRY_SETTINGS`，并核对请求是枚举支持的 32bpp 非隔行模式。默认刷新率优先选当前已支持的频率。预检失败不写模式；两份状态均满足时不启动守护、不重复写入。
- 任何模式写入前显式共享调用方的完整拓扑能力，启动生产 `chast-display-guard.exe --persistent-mode` 并等待 ready。父端与守护通过继承的共享段、父进程句柄、事件和占用句柄协作，不依赖原主机继续存活。
- 先以 flags=0 修改当前模式，核验当前模式与未动的保存配置；再以 `CDS_UPDATEREGISTRY | CDS_NORESET` 写入保存模式，重新核验两份状态和显示器身份。每次写前发布阶段位。API 返回成功而无效果、仅修改部分状态、返回 RESTART 或写入后失败都不能报告成功。
- 两份快照独立保留各自的位置、旋转、显示标志。提交给 Win32 的 DEVMODE 重新清零，只设置尺寸、刷新率和位深；不携带未使用的旧布局字段。保存配置旋转与当前模式相差奇数个直角时，目标保存尺寸交换宽高，保留原旋转；实际驱动行为仍需专用环境验收。
- 两份状态核验成功后原子发布 retained，再通知守护释放。发布前父进程退出按记录恢复，发布后退出保留配置。守护的共享终态、退出码必须一致；异常退出码 0 不能充当成功。保留决定后无法确认 helper 释放会报告错误，但不撤销已保留模式。
- 未提交事务按保存配置、当前模式顺序分别恢复其原基线。每份只恢复本次阶段位已发布且仍精确等于本次目标的状态；外部变化/输出替换保留并报告跳过。读取/驱动拒绝每 500 ms 重试，保存配置失败也会继续尝试恢复可用的当前画面。
- 守护异常退出时父端先尝试恢复；若仍未完成，在释放现有占用前把剩余阶段、跳过与恢复记录交给新守护。新守护在原调用返回、父进程结束后继续重试。若重新启动也失败，则报告具体错误，不能宣称已有后台恢复保障。
- `host/display_guard_main.cc` 新增 **CPM1** 共享段分支；既有拓扑仍 **CVD4**，网络仍 **v84**。主机与 helper 必须成套发布，旧 helper 不支持本分支时在写入前拒绝。

## 非破坏性验证

`tests/persistent_display_mode_test.cc` 直接编译生产事务/启动器实现，明确注入内存显示后端。父进程与守护是真实子进程，故障只修改共享内存，终止的也是测试自己创建的进程；不调用系统显示写入，不修改真实注册表保存模式。

- 旧模式算法抽取后的故障基线有 **5 条失败断言**，日志 `build/persistent-mode-before-20261128.log`：返回成功但未生效、只改变当前模式、RESTART 已保存却未恢复、失败后局部修改未恢复。它是算法和内存后端证据，不是真实驱动测试。
- 首轮 **27 个进程场景**通过，相关 `persistent_display_mode` / `virtual_display` **2/2 PASS，3.49 秒**，日志 `build/persistent-mode-focused-tests-20261128.log`。
- 加入保存恢复/读取拒绝、仅一份需写入及不同旋转后，**32/32 场景**通过，四项定向 **4/4 PASS，12.14 秒**，日志 `build/persistent-mode-focused-complete-20261128.log`。
- 新增守护异常退出且父端恢复被拒绝的场景，修复前 **1 个场景失败，3.89 秒**，日志 `build/persistent-mode-rearm-before-20261128.log`；重复的 FAIL 行是同一断言抛出后的报告，不是两个独立缺陷。
- 修复后最终专项 **33/33 进程场景**，四项定向 **4/4 PASS，12.56 秒**，日志 `build/persistent-mode-rearm-focused-20261128.log`。场景覆盖正常保留、无效果/局部效果、失败读回、外部改动/换屏、缺 helper、无操作、无有效模式、写入和提交前后父进程退出、守护异常退出、失败重试与重试中外部修改。断言包含独立布局保留、Win32 未使用字段清零、恢复占用延续和最终释放。
- 相关原生目标构建通过，日志 `build/persistent-mode-final-build-20261128.log`、`build/persistent-mode-viewer-regression-build-20261128.log`；模式层与临时模式守护也已重建。Windows Release **34.3 秒通过**，日志 `build/persistent-mode-flutter-release-20261128.log`，仍有现存 LNK4098/LNK4199 警告。本轮无 Dart 改动，未重复 Flutter 单测/analyze 或实际窗口联动。
- 新增 CTest `persistent_display_mode`，与其他显示恢复专项共用 `display_change_lease` 资源锁。实测 CTest 总清单 **129**、reviewed_non_destructive 清单 **86**；这是清单数量，不是全量测试通过数。
- 最终关联原生 **12/12 PASS，293.86 秒**，无 skip，日志 `build/persistent-mode-final-native-tests-20261128.log`。其中完整主机 **225.80 秒**，持久模式 **33/33 进程场景、4.30 秒**；另含主机模式/拓扑恢复、模式层/临时守护、两类查看端回执、虚拟显示、隐私、拓扑守护和文案。差异空白检查通过，显示恢复测试进程无残留；HEAD 仍为 `971f841`，暂存区为空，未提交/推送。

## 未完成与下一步

后续进展：已补 `enableidd` 进程树监督、拓扑恢复等待和持久创建前快照，见[安装器与创建恢复记录](display-installer-growth-recovery-2026-11-28.md)。下面的创建待办为本模式切片完成时状态；驱动异步效果、删除/安装回滚及跨主机结果仍未完成。

1. `deviceinstaller64 enableidd` 创建/删除输出的生命周期仍未纳入统一恢复事务。当前模式事务从已存在、已附加的输出开始；不能把它与上一轮 CCD 附加相加后称为“驱动创建至模式设置全程原子化”。下一项应先梳理外部安装器仍运行、部分创建/删除和父进程退出时的归属与恢复边界，再在内存 provider/隔离子进程中实现及验证。
2. 持久日志和显式新进程接管已覆盖 CPM1、CVD5/CDG1；系统启动时自动恢复服务、跨连接结果汇总与跨主机恢复状态读取仍未实现。实际系统重启/断电尚未做环境验收。
3. Win32 的读回检查与后续写入不是原子的，外部显示程序仍存在竞争窗口。已知非目标状态会保留并报告跳过，不把所有未知修改当作本程序所有；硬件/API 差异仍需真实环境验证。
4. 真实 usbmmidd 驱动、混合旋转/布局、物理热插拔/无头主机、服务桌面权限及双机验收仍待。C02/H02 未整体完成。

本轮仅非破坏性验证，没有安装服务/驱动、修改真实显示、ProgramData、防火墙/安全配置或注入远端输入；H01/账号安全和原生标签/窗口关闭路径按原分工保留。未运行全量发布门禁，未提交/推送。

## 2026-11-29 后续记录

拓扑共享格式现已从本篇记录时的 CVD4 推进到 CVD5，并新增 CVD5/CDG1 当前用户磁盘日志与显式新进程恢复；详情和范围见[拓扑持久恢复记录](display-topology-durable-recovery-2026-11-29.md)。本日又为 CPM1 增加独立 DPM1 磁盘日志和 `--vdisplay recover` 新进程接管，覆盖父进程与守护同时退出后的持久模式恢复。

### 2026-11-29 CPM1 磁盘恢复补充

- 独立日志位于 `%LOCALAPPDATA%\\Chast\\DisplayRecovery\\persistent-mode.pending`，复用有序校验帧存储，模式快照、写入阶段和 retained 提交决定均在关键操作前刷盘。持久模式日志与 CVD5 拓扑日志分文件，避免把两个恢复事务混为一个快照。
- `--vdisplay recover` 按驱动日志、CPM1 持久模式、CVD5 拓扑的顺序恢复。pending 存在、损坏或不可检查时，新的拓扑/模式操作失败关闭；恢复结果先形成终结帧并刷盘，再把日志改名为 `.last`。终结帧写入成功但改名暂时失败时，恢复者会重试退役；有效 retained 记录在原守护意外退出时仍优先于共享段旧状态。
- 修复守护启动失败时未写入模式却遗留永久 pending 的路径；若启动失败且确定没有子守护创建，则以 `Unchanged` 终结并退役初始日志。守护等待期间只在恢复阶段状态发生变化时追加记录，避免无效轮询持续增长日志。
- `tests/persistent_display_mode_test.cc` **38/38 进程场景通过**，覆盖新进程从临时用户配置目录恢复、运行/保存模式写入中断、retained 提交持久化、日志损坏失败关闭及终结退役受阻后的重试。Release `persistent_display_mode` 专项通过，测试使用内存显示后端和测试子进程，不写真实显示模式。
- 关联 Release CTest `host_display_mode_recovery`、`host_display_topology_recovery`、`display_mode`、`display_mode_guard`、`persistent_display_mode`、`display_installer`、`virtual_display_probe`、`virtual_display`、`display_topology_recovery`、`display_topology_store` **10/10 PASS，135.85 秒**；最后一次 CPM1 守护状态追加优化后，`persistent_display_mode` / `virtual_display` 再次 **2/2 PASS，6.82 秒**。为使底层显示占用库独立链接，拓扑日志实现归入 `chast.dxgi`；`chast-host` 和相关测试目标 Release 构建通过。
- 保留已有 LNK4098/LNK4199 链接警告。以上是内存后端、临时日志和进程退出模拟的自动化证据，不等于真实管理员 CLI、真实 usbmmidd、服务桌面、Windows 重启/断电或双机验收；本轮未操作真实显示、驱动或服务。
