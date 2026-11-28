# 临时模式与全拓扑恢复的共同占用

日期：2026-11-28；分支：`codex/complete-workspace-2026-11-20`；未提交/推送。

承接[独立模式恢复守护](display-mode-independent-guardian-2026-11-28.md)。此前每输出模式守护与全拓扑隐私守护使用各自的占用标记，无法阻止另一类操作把临时状态作为基准或在恢复期间覆盖显示配置。本轮统一占用获取规则，不改变两类恢复算法。

## 行为与实现

- `src/win/display_change_lease.h/.cc` 提供共同获取入口。短时协调 mutex 串行化“检查对方占用并登记自己”的过程，等待上限两秒；原持锁线程异常退出后可接管 abandoned mutex。无法确认占用状态时拒绝操作。
- 模式操作持有共享组标记和独占的每输出标记。不同输出可并行；同输出大小写变体仍冲突。全拓扑操作持有原有 `Local\chast-display-privacy-v1` 标记，获取时要求模式组不存在。活动模式或待恢复模式阻止全拓扑修改，全拓扑活动或恢复期间拒绝新的模式修改。冲突直接返回错误，不排队或偷偷撤销另一连接的显示设置。
- 两类守护均继承占用句柄，父端也保留自己的句柄。父进程消失后，模式守护重试期间仍阻止全拓扑修改；恢复结束且最后一个持有者释放后才能进入下一类操作。模式组用句柄存续表示占用，不依赖共享计数或进程退出清理脚本。
- 全拓扑父端的占用持续至恢复成功，包括守护异常退出后由父端执行的快照恢复，避免子进程退出后、父端尚在恢复时出现空窗。恢复失败继续保留占用。
- `WindowsDisplayPrivacy::arm` 在读取快照和设备探测前获取共同占用；自动 `prepare_virtual_display` 在任何 provider 调用前获取；虚拟显示管理 CLI 的修改动作在提权判断、状态目录加固和设备修改前获取。CLI 的只读 Status 路径保持可用。本轮没有实际运行安装、卸载、set-count 或真实隐私启用。
- 模式 helper 内部参数由四个继承句柄改为五个，新增组标记；主机和 `chast-display-guard.exe` 须使用同一构建。网络协议仍为 **v82**。旧版本模式进程不认识新组标记，不能保证新旧版本混跑的互斥；原拓扑标记保留以识别已有全拓扑占用。

## 非破坏性证据

有效失败基线使用现有全拓扑标记，另起隔离 owner，通过真实生产模式层/launcher/管道尝试修改共享内存中的显示。旧实现仍写入，`--coordination` 场景失败；统一获取后拒绝写入并通过。日志中的内外层重复 FAIL 是同一个失败，不计成两个场景：

- `build/display-recovery-coordination-baseline-build-20261128.log`
- `build/display-recovery-coordination-before-20261128.log`
- `build/display-recovery-coordination-build-20261128.log`
- `build/display-recovery-coordination-after-20261128.log`

扩展验证复用三个既有 CTest：

| 测试 | 本轮覆盖 |
| --- | --- |
| `display_mode_guard` | 原十二种进程场景加全拓扑占用拒绝，共十三种；活动模式、父进程被终止后的持续重试均排斥全拓扑，其他输出可用；完成后释放占用 |
| `display_privacy` | 原假后端生命周期及合成 CCD 检查；双向冲突、同输出大小写、不同输出并行、最后一个输出释放、父/恢复句柄副本存续、32 次同时获取竞争、abandoned 协调锁恢复 |
| `virtual_display` | 原只读探测/临时目录/假 provider 检查；模式占用期间自动准备的 status、modes、count、mode 四类 provider 调用均为零，释放后可正常准备 |

模式进程测试仅在共享内存后端执行显示写入，只终止自行创建并持有句柄的隔离测试进程；共同占用测试只操作内核对象。没有调用真实隐私 backend 来“试探是否会拒绝”，避免接线回归时触及真实显示。CLI 接线与全拓扑父端 fallback 的真实系统路径由源码检查和编译验证，尚非驱动实测。

三个定向 CTest **3/3 PASS，3.02 秒**；日志 `build/display-recovery-coordination-expanded-build-20261128.log`、`display-recovery-coordination-expanded-tests-20261128.log`。三个测试声明同一 CTest RESOURCE_LOCK，避免并行运行时争用生产命名对象导致伪失败；未新增测试注册项。

九个显式原生目标及依赖守护构建通过，日志 `build/display-recovery-coordination-native-build-20261128.log`；Windows Release **24.8 秒通过**，日志 `build/display-recovery-coordination-flutter-release-20261128.log`。构建仍报告已有 LNK4098/LNK4199 链接警告。

主机、模式、订阅、视频、查看端及虚拟显示相关十四项最终回归 **14/14 PASS，273.87 秒**；其中完整 `host_parity` **195.04 秒**、21 场景的主机模式专项 **24.35 秒**、十三场景的模式守护 **1.93 秒**。主机模式专项亦在完整主机中运行，重叠场景不重复累加。完整输出 `build/display-recovery-coordination-native-tests-20261128.log`。实测 CTest 注册 **125 项 / 非破坏性 allowlist 82 项**；本轮没有重跑 Dart、实际窗口或全量发布门禁。

最终工作区差异与新增文件空白检查通过，隔离测试及正式守护无遗留进程。主机与守护在 root Release 和 Flutter 子构建的 `chast/Release` 中分别配套生成；Flutter runner 目录不作为这两个工具的输出位置。未进行安装包部署验收。

## 边界与后续

占用位于 Windows 会话命名空间，仅协调遵循该规则的本项目进程；不阻止用户、系统或其他程序改显示配置。模式层已有身份/外部状态检查继续有效。守护自身同时被终止、注销/关机、跨系统重启、真实驱动阻塞、服务与交互桌面权限仍需独立处理和验收。

后续已接通[显示恢复状态传递与界面提示](display-recovery-status-2026-11-28.md)，使用 v83 消息传递本主机恢复计数及跨进程占用；其他进程/独立守护只能确认占用，不能以队列为零推断所有显示已恢复。下一项核对全拓扑恢复的外部修改保护与结果传播。真实物理分辨率、竖屏/混合 DPI、虚拟驱动/服务及双机验收继续后置，**C02 未整体完成**。

未安装服务、修改真实 ProgramData/防火墙/系统安全配置或真实显示模式，未注入远端输入；H01/账号安全和查看端原生关闭路径保持原分工。未提交/推送。
