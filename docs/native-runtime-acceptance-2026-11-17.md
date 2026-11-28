# W1 / S01–S02 Windows 原生进程联动验收

2026-11-28 安装/停止/移除的迟到设备效果已接入独立监督：新增 **CDE1** 继承日志，安装器退出后仍等待完整 PnP/devnode 确认，父端退出/超时继续持有包锁和显示占用；Local pending 标记阻止旧恢复者在效果未明时恢复。最终关联 **9/9 PASS，126.43 秒**，新增效果进程 **15/15**、原安装器 **28/28**、扫描 **177 条断言**，拓扑 **62/62**；Windows Release **129.4 秒通过**。详见[设备效果交接记录](display-driver-effects-2026-11-28.md)。网络/既有格式仍 **v84 / CVD5 / CDG1 / CPM1**，另增 CDE1，主机/helper 须配套；清单/allowlist **131/88**。下一步为受保护的持久事务、全部恢复者失效后的接班、安装归属及终结结果；跨会话、完整回滚、真实驱动/服务及双机仍待，C02/H02 未整体完成，未提交/推送。以下为此前阶段记录。

2026-11-28 安装/卸载命令监督与失败顺序已补齐：install/stop/remove 使用独立进程树监督，stop 未确认成功便停止，不再继续 remove；直接 provider 调用检查显示占用，CLI 共享原拓扑凭证，包锁跨命令及超时后的存活进程保留。专项 **3/3 PASS，5.28 秒**，关联 **5/5 PASS，114.22 秒**，共八个不同 CTest 项通过；安装器 **28/28 进程场景**、设备扫描 **172 条断言**、命令顺序 **13 个逻辑场景**，拓扑 **62/62**。Windows Release **112.3 秒通过**，详见[安装卸载监督记录](display-driver-lifecycle-2026-11-28.md)。下一步为迟到安装/停止/移除效果的日志与恢复归属、跨登录会话协调及失败回滚；当前不保证卸载完整回滚或全部恢复者丢失后的持久恢复。格式仍 **v84 / CVD5 / CDG1 / CPM1**，清单/allowlist **131/88**；真实驱动/服务及双机后置，C02/H02 未整体完成，未提交/推送。以下为此前阶段记录。

2026-11-28 显示拓扑守护接班已实现：旧守护确认退出且父端恢复失败后，替代进程继承原 CVD5/CDG1 日志与占用；正常析构也可交接，状态查询继续只收取结果，成功保留配置不回滚。关联原生 **14/14 PASS，339.74 秒**；最后补齐初次 ready 超时拒绝写入后，定向 **4/4 PASS，84.61 秒**，拓扑累计 **62/62 进程场景**（接班 **12/12**），最终 Windows Release **14.5 秒通过**。详见[守护接班记录](display-topology-guardian-replacement-2026-11-28.md)。格式仍 **v84 / CVD5 / CDG1 / CPM1**；删除/安装回滚、全部恢复者同时丢失后的持久恢复、跨主机/重启与真实环境仍待，C02/H02 未整体完成，未提交/推送。以下为此前阶段记录。

2026-11-28 增长迟到效果交接：三项首轮 **3/3 PASS，35.70 秒**，扩展五项 **5/5 PASS，36.81 秒**。安装器 **19/19**、扫描/目标 **170 条断言**，拓扑新增安装器退出后的 8 个延迟生效进程场景；另补正常单次/连续两次增长，Windows Release **59.3 秒通过**；最终关联原生 **14/14 PASS，314.32 秒**，无 skip，拓扑 **50/50 进程场景**（本轮 10 项交接场景），清单/allowlist 仍 **131/88**。真实测试进程配合内存 PnP/CCD，未修改真实驱动或显示，日志与范围见[专题](display-growth-late-effects-2026-11-28.md)。当前 **v84 / CVD5 / CDG1 / CPM1** 配套；删除/安装回滚、未知终结/守护接班与实环境仍待，未提交/推送。以下为此前阶段记录。

2026-11-28 完整扫描最终关联原生 **14/14 PASS，294.64 秒**，完整主机 **223.12 秒**、扫描 **133 条断言**及既有安装器/拓扑/模式进程场景通过，无 skip；Windows Release **115.9 秒通过**。日志 `build/display-probe-final-native-tests-20261128.log` 与 `build/display-probe-final-ctest-detail-20261128.log`。测试进程无残留、差异空白检查通过，详见[扫描完整性专题](virtual-display-probe-completeness-2026-11-28.md)。

2026-11-28 虚拟显示扫描：生产扫描代码加内存 SetupAPI/CM/注册表、注入等待时钟及生产 provider 拒绝路径，最终 **133 条断言**通过，含 **26 类读取/数据故障**。五项定向 **5/5 PASS，12.17 秒**，日志 `build/display-probe-provider-tests-20261128.log` 与 `build/display-probe-provider-detail-20261128.log`；本机额外只读扫描为未安装 usbmmidd。首次构建 GUID 重复定义属测试 include 问题，已修正，详见[专题](virtual-display-probe-completeness-2026-11-28.md)。清单/allowlist **131/88**，未运行真实安装器或修改显示，尚不证明驱动异步交接/删除回滚或实环境验收，未提交/推送。

2026-11-28 安装器与创建恢复最终关联原生 **13/13 PASS，293.11 秒**，完整主机 **221.54 秒**、安装器 **14/14**、拓扑 **40/40**、持久模式 **33/33 进程场景**均通过，无 skip；Windows Release **110.1 秒通过**。日志 `build/display-growth-final-native-tests-20261128.log` 和 `build/display-growth-final-ctest-detail-20261128.log`。测试进程无残留，差异空白检查通过，完整范围见[安装器与创建恢复专题](display-installer-growth-recovery-2026-11-28.md)。

2026-11-28 安装器与增长恢复：测试程序自己的安装器/后代/守护验证 **14/14 场景**；内存 CCD 加真实拓扑守护新增 **8 场景**，包含父进程退出后安装器继续创建、恢复须等待其结束，拓扑合计 **40/40**。最终定向 **2/2 PASS，12.10 秒**，日志 `build/display-growth-focused-tests-20261128.log`。此前启动前注入夹具错误与 Job 失去全部监督者的真实失败分别记录于[专题](display-installer-growth-recovery-2026-11-28.md)。清单/allowlist **130/87**；没有运行真实安装器/驱动或修改显示，尚不能证明异步 PnP 完成、删除回滚或真实环境验收，未提交/推送。

2026-11-28 持久模式最终关联原生 **12/12 PASS，293.86 秒**，完整主机 **225.80 秒**、持久模式 **33/33 进程场景、4.30 秒**，无 skip；日志 `build/persistent-mode-final-native-tests-20261128.log`。差异空白检查通过，测试进程无残留，完整范围见下方持久分辨率专题。

2026-11-28 持久分辨率双状态恢复：旧算法内存后端基线 **5 条失败断言**及守护退出/父端恢复拒绝 **1 个失败场景**已修复。真实测试父/守护进程与内存显示后端最终 **33/33 场景**，四项定向 **4/4 PASS，12.56 秒**，相关原生与 Windows Release **34.3 秒通过**。新增 CTest 后清单/allowlist **129/86**，网络 **v84**、拓扑 **CVD4**、持久模式 **CPM1**，见[专题与完整日志](persistent-display-mode-recovery-2026-11-28.md)。本轮没有操作真实显示/驱动/服务，也未重复 Flutter 单测、实际窗口或全量门禁；真实环境验收继续保留，未提交/推送。

2026-11-28 自动附加最终关联原生 **11/11 PASS，284.73 秒**，其中完整主机 **220.96 秒**、拓扑专项 **32/32 进程场景**均通过，无 skip。日志 `build/display-attachment-final-native-tests-20261128.log`；差异空白检查通过、测试进程无残留，见[附加恢复专题](display-attachment-recovery-2026-11-28.md)。

2026-11-28 自动附加事务：旧空桌面起点 **1 条失败基线**修复；内存 CCD/provider 与真实守护进程新增 **18 场景**，连同既有 **14 场景**共 **32/32 PASS**。首轮两条临时 owner 场景中托管写入次数夹具预期错误，修正后定向 **3/3 PASS，8.65 秒**。相关原生及 Windows Release **246.8 秒通过**；硬件验收工具只构建，未运行。网络 **v84 / CVD4** 配套，日志和剩余范围见[专题](display-attachment-recovery-2026-11-28.md)。本轮无 Dart UI 修改，未重跑 Flutter 测试/实际窗口或全量门禁；未改真实显示/驱动/服务，未提交/推送。

2026-11-28 全拓扑状态最终关联原生 **18/18 PASS，302.57 秒**，包含完整主机 **222.96 秒**、主机拓扑 **12/12** 和守护进程 **14/14** 场景，无 skip。最终日志 `build/display-topology-status-final-native-tests-20261128.log`；差异空白检查通过，测试进程无残留。完整范围见[专题](display-topology-recovery-status-2026-11-28.md)。

2026-11-28 全拓扑恢复状态：真实 HostServer/QUIC 加内存显示/媒体后端覆盖隐私/托管、恢复/跳过、显式/离开/停机 **12/12 场景 PASS，22.12 秒**；生产 CCD 恢复与真实守护子进程扩展为 **14/14**，新增无完成证据的退出码 0 拒绝成功及只读结果收取。首轮七项专项 **7/7，20.58 秒**；Flutter **152/152，77 秒**、六文件 analyze 和 Windows Release **341.4 秒通过**，中英文窄窗口截图已检查。协议 **v84 / CVD3**、CTest/allowlist **128/85**，完整日志及验收范围见[专题](display-topology-recovery-status-2026-11-28.md)。本轮未重跑实际窗口联动或全量门禁，未操作真实显示/驱动/服务，物理/双机仍待，未提交/推送。以下旧数字和版本为历史证据。

2026-11-28 全拓扑恢复：旧实现分辨率/位置/旋转读回不一致误报成功的三条有效失败基线已修复。新增生产 CCD 代码/内存系统边界及真实守护进程验收，包含父进程写入前后退出、外部修改/换显示器、失败重试/重试中修改和父端恢复。早期五项专项 **5/5**、首轮关联原生 **9/9，241.09 秒**；扩展后最终 **9/9 PASS，239.15 秒**，新全拓扑专项含 **11/11** 进程场景；七个原生目标及 Windows Release **96.4 秒通过**。Flutter 新增成功释放说明/断开边界，夹具状态名错误修正后相关 **6/6**，最终两文件 **128/128，71 秒通过**；三文件 analyze 通过。CTest/allowlist **127/84**，协议 v83、守护 CVD2；完整证据及剩余范围见[专题](display-topology-recovery-ownership-2026-11-28.md)。本轮未操作真实显示/驱动/服务，未跑全量门禁或物理/双机，未提交/推送。以下为此前各轮记录。

2026-11-28 显示恢复状态：活动连接切屏/订阅两种恢复失败的有效基线失败后修复，最终原生相关 **18/18 PASS，288.70 秒**；Flutter 四文件 **146/146 PASS，87 秒**，八文件 analyze 无问题，中英文窄窗口截图已检查。十二个原生目标及 Windows Release **365.0 秒通过**；新增原生查看端恢复消息专项，CTest/allowlist **126/83**，协议 **v83**。本机窗口首轮 **9.36 秒 FAIL**（标签悬停预检、原因未定），原生回归后单独复验 **21.20 秒 PASS**，B 解码 **18→339**，产物 `build/native-runtime-20261128-184732-82c8cce3/`；窗口验证不替代恢复故障验收。完整证据与失败分类见[专题](display-recovery-status-2026-11-28.md)。未改真实显示/驱动/服务/安全配置，未运行全量门禁，物理/双机仍待，未提交/推送。以下为此前各轮记录。

2026-11-28 显示恢复协调：旧实现全拓扑占用期间仍允许模式写入的隔离进程基线失败，接入共同占用后通过；扩展三项定向 CTest **3/3 PASS，3.02 秒**，含十三种守护进程场景、32 次同时获取竞争和假 provider 零调用检查。九个原生目标及依赖守护构建通过，Windows Release **24.8 秒通过**；最终十四项相关回归 **14/14 PASS，273.87 秒**。日志 `build/display-recovery-coordination-native-tests-20261128.log`，完整边界见[专题](display-recovery-coordination-2026-11-28.md)。CTest/allowlist **125/82**、协议 v82；未改真实显示、未运行实际安装/卸载/隐私或全量门禁，真实驱动/服务/物理/双机仍待，未提交/推送。以下为此前各轮记录。

2026-11-28 临时分辨率独立守护：真实子进程/匿名管道/内核占用/生产模式层，内存显示后端 **12/12 场景通过**，含写入前后强制终止隔离 owner、移交、外部变化、重试及争用；扩展 CTest **2/2，2.10 秒**。七个显式原生目标及依赖守护构建通过，Windows Release **76.5 秒通过**，最终相关十二项首轮 **11/12（272.12 秒）**，仅守护退出码检查缺查询权限；修正测试后专项 **3/3 轮 PASS（5.83 秒）**，生产实现未变；日志 `build/display-mode-guardian-native-tests-20261128.log`，详细证据和未验收范围见[专题](display-mode-independent-guardian-2026-11-28.md)。CTest/allowlist **125/82**、协议 v82；未改真实显示或运行全量门禁，真实驱动/服务/物理/双机仍待，未提交/推送。

2026-11-28 模式恢复队列/多连接归属：两组有效生产主机故障基线均失败，最终新增 **10/10 场景通过**（真实 HostServer/QUIC、内存 OS/媒体）；模式专项连同此前十一组共 21 场景，亦在完整 host_parity 内，重叠不累加。六原生目标构建及 Windows Release **92.3 秒通过**，最终原生相关 **11/11 PASS，272.48 秒**（完整主机 196.52 秒、模式恢复专项 24.08 秒），日志 `build/host-mode-ownership-native-tests-20261128.log`。失败分类、握手修正和证据见[专题](display-mode-departed-recovery-2026-11-28.md)。CTest/allowlist 124/81、协议 v82；未重跑 Dart/实际窗口或全量门禁。停机预算不包含 QUIC 握手且无法中断阻塞驱动；跨进程恢复、物理/双机仍待，未提交/推送。

2026-11-28 主机分辨率恢复使用真实 HostServer/QUIC/生产模式层与内存系统/媒体边界：七组基线 **5 PASS / 2 FAIL**，修复后七组通过，扩展专项 **11/11 场景通过**；最终原生相关 **11/11 PASS，246.98 秒**，完整 host_parity **183.33 秒**、新恢复专项 **11.50 秒**。六个原生目标构建及 Windows Release **70.5 秒通过**，日志 `build/host-mode-recovery-native-build-20261128.log`、`host-mode-recovery-native-tests-20261128.log`、`host-mode-recovery-flutter-release-20261128.log`。详细基线、场景与范围见[主机模式恢复专题](host-display-mode-recovery-2026-11-28.md)。CTest/allowlist **124/81**，协议 v82；专项也在完整 host_parity 内，重叠场景不累加。未重跑 Flutter/实际窗口或全量门禁，不改变真实显示模式；会话退出持续恢复、物理/双机仍待，未提交/推送。

2026-11-28 临时分辨率恢复原生相关 **10/10 PASS，225.98 秒**，完整 host_parity 174.08 秒、新 display_mode 0.01 秒。新增测试直接编译生产模式代码、仅替换显示枚举/Win32读写边界，不改变物理输出；覆盖身份、外部模式/布局、竖屏、旧基准、驱动失败及读回失败，旧行为 21 条断言失败后修复为零失败。Windows Release **37.5 秒通过**；证据 `build/display-mode-ownership-native-tests-20261128.log`、`display-mode-ownership-complete-details-20261128.log`、`display-mode-ownership-flutter-release-20261128.log`，范围见[专题](display-mode-ownership-2026-11-28.md)。CTest/allowlist **123/80**，协议保持 v82。未重复 Flutter、未新增窗口或全量门禁，不以常规生产主机回归替代尚待的模式故障整链注入或物理/双机验收，未提交/推送。

2026-11-28 手动选屏/关闭跟随顺序最终集成：最终源码 Flutter Release **41.0 秒通过**，`-Flutter -MultiWindowDisplay` **21.29 秒 PASS**，B 解码 **20→332**、十八个窗口布尔检查全部 true。证据 `build/native-runtime-20261128-155758-da767eb5/`。原生相关 **7/7 PASS，51.42 秒**；Flutter 八文件 **198/198，88 秒**，最后 mounted 补充后两项回执先后 **2/2**、analyze 无问题。跟随延迟/拒绝/超时由 Dart 和真实 loopback QUIC 原生专项覆盖；窗口项为逻辑双屏只读捕获，不代表物理显示或双机。协议保持 **v82**，CTest/allowlist 仍为 **122/79**，未运行全量门禁；失败过程及下一项模式恢复边界见[专题](display-follow-selection-order-2026-11-28.md)，未提交/推送。

2026-11-28 v82 拓扑版本保护最终集成：配套主机/live probe/显示夹具重建及脚本内 Flutter Release **9.0 秒通过**，`-Flutter -MultiWindowDisplay` 实际窗口 **21.19 秒 PASS**；B 解码 **16→337**，父子隔离、全屏、拓扑/DPI、工作区和窗口状态十八个布尔检查全部 true。证据 `build/native-runtime-20261128-154026-35640e05/`。最终原生相关 **11/11 PASS，228.99 秒**（完整 host_parity 176.06 秒、新拓扑请求专项 1.90 秒），Flutter **162/162**、analyze 及最终独立 Release **314.3 秒通过**；CTest 注册 **122**、非破坏性 allowlist **79**，未运行全量门禁。**当前协议 v82，原生端及探针须成套更新，不能与 v79/v80/v81 混用**。窗口项为本机逻辑双屏只读捕获，旧请求/采集中重排另由原生/Dart 故障注入覆盖；不替代物理热插拔、真实分辨率或双机验收。失败分类与下一项跨命令顺序见[本轮专题](display-topology-request-boundaries-2026-11-28.md)，未提交/推送。以下 v81/v80 为历史记录。

2026-11-28 v81 分辨率/模式列表/跟随关联切片最终集成：配套 host/探针重建及 Flutter Release **24.3 秒通过**，`-Flutter -MultiWindowDisplay` 实际窗口 **19.73 秒 PASS**，B 解码 **17→319**，父子隔离、全屏、拓扑/DPI、工作区和窗口状态字段全部 true。证据 `build/native-runtime-20261128-150440-ad95e5ae/`。相关原生首次 **10/10 PASS（224.37 秒）**；本地发送失败修复及处理屏障加强后重跑其中 **6/6 PASS（48.99 秒）**，不能合计为十六个独立用例。Flutter **154/154**、相关 analyze 通过；CTest 注册 **121**、非破坏性 allowlist **78**，未跑全量门禁。当前协议 **v81，原生主控/被控及探针须成套更新**。本机逻辑双屏只读捕获不代替物理分辨率/双机验收，完整证据与剩余事项见[本轮专题](display-mode-follow-correlation-2026-11-28.md)，未提交/推送。

2026-11-28 v80 切屏切片实际窗口 **20.38 秒 PASS**：`build/native-runtime-20261128-142809-ebd9282b/`，B 解码 **21→351**，双标签独立窗口的父子隔离、全屏、拓扑/DPI、工作区及窗口状态字段均 true。脚本重建配套 host/探针后增量 Flutter Release **9.6 秒通过**，完整失败分类、回执专项与集成边界见[专题](display-switch-request-correlation-2026-11-28.md)。本机逻辑双屏只读捕获，不替代物理/双机，未运行全量门禁。

2026-11-28 切屏回执关联：最终相关原生 **7/7 PASS，218.27 秒**，其中新 `viewer_display_switch_replies` **7.97 秒**，真实 pinned loopback QUIC 配合假解码器覆盖迟到/重复/未知/错目标、自动跟随及停止重连；生产 HostServer helper 断言成功/拒绝编号回传。Flutter 七文件 **146/146**，另一个新增成功场景 **1/1 PASS**，最终 Flutter analyze 与 Windows Release **306.9 秒通过**。协议升至 **v80，原生端须成套更新**；实际窗口及工具失败分类见[专题](display-switch-request-correlation-2026-11-28.md)。CTest **118**、非破坏性 allowlist **75**，未跑全量门禁。

2026-11-28 显示边界最终窗口 **24.19 秒 PASS**：复验先出现普通位置丢失/最小化被恢复，经六条原生失败断言定位为可见性同步恢复窗口状态；修复后原生 **6/6 PASS，1.23 秒**，重建 Release 后窗口所有字段通过。产物 `build/native-runtime-20261128-135810-5aa19a0c/`，完整失败分类见[专题](display-control-session-boundaries-2026-11-28.md)。没有用额外等待掩盖失败，没有修改关闭路径；物理显示/双机与全量门禁仍待。

2026-11-28 显示操作会话边界：有效 Flutter 基线 **9 PASS / 51 FAIL**，相关八文件 **182/182 PASS**；最后补齐订阅忙碌时新窗口/跟随两场景后，显示七文件 **142/142 PASS，50 秒**，analyze 无问题、最终 Release **41.5 秒通过**。第一轮实际双标签/独立窗口 **24.14 秒 PASS**，证据 `build/native-runtime-20261128-134751-81348a80/`，B 解码 **21→327**；最终窗口复验结果及完整失败分类见[显示边界专题](display-control-session-boundaries-2026-11-28.md)。模拟延迟方法通道覆盖旧请求，实际窗口覆盖编译/集成，两者不替代真实显示模式/虚拟驱动验收。未新增 CTest 注册/allowlist 项，未跑全量门禁。

2026-11-28 普通独立窗口工作区最终回归：原生 **6/6 PASS，0.76 秒**（含 **861 个几何组合**），Release **13.5 秒通过**，实际双标签/独立窗口 **20.34 秒 PASS**。标题栏离屏经显示变化及工作区通知恢复、保留 640×480 和容器位置，最大化/最小化/还原状态保持；此前全屏及父子隔离字段均 true，B 解码 **20→326**。证据 `build/native-runtime-20261128-132938-67c81e7e/`，旧 Release **27.08 秒失败**及几何/脚本状态等待失败分别记录于[专题](display-workarea-recovery-2026-11-28.md)。未修改系统显示配置或任务栏；CTest 117、allowlist 74，未跑全量门禁。

2026-11-28 全屏拓扑/DPI 最终回归：原生 **6/6 PASS，0.75 秒**，Release **41.6 秒通过**，实际双标签/独立屏幕 **20.05 秒 PASS** 后，同一构建追加两轮 **20.43/18.43 秒 PASS**，合计连续 **3/3 轮通过**。新增容器/独立窗口拓扑恢复及 DPI 保持四项字段均 true，原父断开/兄弟解码也通过。证据 `build/native-runtime-20261128-131643-7cb37aa6/`、`build/fullscreen-topology-window-repeat-20261128/`；8 条原生失败基线、实际 640×480 失败和自动化前置失败分开记录于[专题](fullscreen-topology-recovery-2026-11-28.md)。未改物理显示设置、系统缩放或关闭路径；CTest 117、allowlist 74，未跑全量门禁。

2026-11-28 全屏窗口归属最终验证：原生 **5/5 PASS，0.59 秒**，Flutter **23/23 PASS**、analyze 无问题，Windows Release **72.1 秒通过**。旧 Release 全屏后容器保持原尺寸的 **22.79 秒失败**基线修复后，`-Flutter -MultiWindowDisplay` **17.34 秒 PASS**：跨标签全屏/退出/恢复位置、独立屏幕全屏隔离及原父连接断开/兄弟解码检查均通过，B 解码 **20→279**。证据 `build/native-runtime-20261128-125732-a21416cf/`，失败分类和范围见[全屏记录](fullscreen-window-ownership-2026-11-28.md)。CTest 117、allowlist 74；未修改关闭路径、未跑物理拓扑/DPI 或全量门禁。

2026-11-28 共享采集恢复原生定向 **14/14 PASS，63.22 秒**。旧行为下 `audio` 2 条、`shared_loopback` 11 条断言失败；修复后代次发布、无新包时双订阅清理、取包恢复前/后两种竞态、短过期前缀及长过期队列有界排空通过，原有转发/媒体恢复/会话隔离继续通过。Windows Release **94.2 秒通过**、diff 检查通过；日志 `build/shared-capture-generation-final-tests-20261128.log`、`shared-capture-generation-final-details-20261128.log`、`shared-capture-generation-flutter-release-20261128.log`，详见[共享恢复记录](shared-audio-capture-recovery-2026-11-28.md)。使用真实共享层与内存采集源，实际 WASAPI 接线经编译；物理驱动恢复仍待。本轮无新增窗口专项或全量门禁。

2026-11-28 采集恢复边界原生定向 **14/14 PASS，63.70 秒**。新增真实 libopus/合成 PCM 回归在旧行为下 20 条失败，修复后单/双声道、短/长/倒退时间边界、独立 payload 对照、队列计数和 flush 终态均通过；共享采集/转发及原媒体生命周期、设备恢复、语音/播放参考/会话隔离回归继续通过。Windows Release **92.7 秒通过**，diff 检查通过；日志 `build/capture-boundary-final-tests-20261128.log`、`capture-boundary-final-details-20261128.log`、`capture-boundary-flutter-release-20261128.log`，详见[恢复边界记录](audio-capture-boundaries-2026-11-28.md)。CTest 116、安全 allowlist 74，实际驱动中断/热插拔仍待；没有把下方此前的窗口结果计作本切片新验收。

2026-11-28 采集时序修复后 `-Flutter -MultiWindowAudio` **11.19 秒 PASS**，静音/解码及 awake lease 隔离通过；证据 `build/native-runtime-20261128-120311-cd8dd562/`，脚本内增量 Release 构建 7.9 秒。与下述十二项原生时序/媒体测试分别证明集成和模拟故障范围，见[采集时间专题](audio-capture-timing-2026-11-28.md)。

2026-11-28 C03 采集时序定向 **12/12 PASS，62.60 秒**，Windows Release **106.0 秒通过**。新增 `audio_capture_timing` 验实际 QPC 配对、错误标志回退、纯换算及真实 libswresample 44.1/96→48 kHz；DSP 延迟处理新增 7 条失败基线后通过逐样本 oracle/ERLE/双讲与不连续检查。日志 `build/capture-timing-final-tests-20261128.log`、`capture-timing-final-details-20261128.log`，详见[采集时间记录](audio-capture-timing-2026-11-28.md)。CTest 116 项、安全 allowlist 74；无实际音频端点/录音/播放，未跑全量门禁。

2026-11-28 播放参考修复后 `-Flutter -MultiWindowAudio` **10.78 秒 PASS**，静音隔离/持续解码和 awake lease 首断/末断通过；证据 `build/native-runtime-20261128-114355-c3504c98/`，脚本内增量 Release 构建 7.9 秒。该项与下述原生参考/DSP 测试范围分开，完整记录见[播放参考专题](viewer-playback-reference-2026-11-28.md)。

2026-11-28 C03 播放参考原生定向 **10/10 PASS，63.83 秒**：新增 `viewer_playback_reference` 五场景，检查实际播放才供给 AEC、双路混合、静音独立、失败/切换/停止及迟到回调；另补默认时序的短回声/双讲可失败回归。Windows Release **115.9 秒通过**；日志 `build/playback-reference-final-tests-20261128.log`、`playback-reference-final-details-20261128.log`。失败前 22 条参考断言及 2 条时序断言、修复后 ERLE 27.29 dB/双讲相关性 0.994 见[播放参考记录](viewer-playback-reference-2026-11-28.md)。CTest 115 项、安全 allowlist 74，使用合成信号/内存设备，不等于物理声学或全量发布验收。

2026-11-28 C03 语音输出专项：新增 `viewer_voice_output` 九场景，修正两处异步即时断言后连续 **3/3 轮 PASS，28.98 秒**；五项既有会话/媒体/设备/音视频回归通过。原六项批次语音曾失败，不能写成同批 6/6 PASS，原日志和最终复验见[语音记录](voice-output-following-2026-11-28.md)。Flutter **123/123**、本地化 **7/7**、analyze 和 Windows Release（86.2 秒）通过；实际 `-Flutter -MultiWindowAudio` **10.90 秒 PASS**，证据 `build/native-runtime-20261128-112833-a187ab67/`。语音故障/切换用合成静音和内存端点，实际窗口项仅证明正常音频/租约隔离。CTest 114 项、安全 allowlist 74，未跑全量发布门禁或物理设备/双机验收。

2026-11-28 设备恢复最终窗口复验：`-Flutter -MultiWindowAudio` **10.99 秒 PASS**，静音隔离、持续解码及 awake lease 首断/末断检查通过。证据 `build/native-runtime-20261128-111210-7835bb95/`，实际脚本内 Release 构建 52.6 秒通过。该项仍使用合成静音与丢弃输出 sink，九种设备更新/失败场景由下述原生专项独立验证。

2026-11-28 C03 设备选择/输出恢复定向 **5/5 CTest PASS，38.56 秒**，新增 `viewer_media_device_updates` 四场景及 `viewer_audio_output_recovery` 五场景，使用内存端点/合成静音，不操作真实音频设备。Flutter **105/105 PASS**、analyze 无问题，Windows Release **78.3 秒通过**。日志 `build/media-device-final-tests-20261128.log`、`build/media-device-final-details-20261128.log`；失败基线见[恢复记录](audio-device-recovery-2026-11-28.md)。CTest 113 项，安全 allowlist 74，未跑全量门禁。

2026-11-28 原生媒体修复后的实际双标签复验 **10.44 秒 PASS**：静音隔离、持续解码及 awake lease 首断/末断释放通过。证据 `build/native-runtime-20261128-105616-c1775f75/`；脚本首轮 PATH 缺少 Flutter 的环境失败已在进程内修正后重跑，未改系统 PATH。该 UI 专项与下述十二场景原生假端点测试分别证明集成及取消边界，不能替代真实麦克风/音质验收。

2026-11-28 C03 原生媒体生命周期定向 **6/6 CTest PASS，36.37 秒**；新增 `viewer_media_lifecycle` 用内存采集器/播放器覆盖十二场景，检查旧设备不启动、正常新请求仍可用、重连保持关闭及 Stop 清理。传输层计数回归覆盖被最新权限合并的撤权历史。Windows Release **125.3 秒通过**，CTest 总数 111，安全 allowlist 仍为 74。证据 `build/media-lifecycle-final-tests-20261128.log`、`build/media-lifecycle-final-details-20261128.log` 和 `build/media-lifecycle-flutter-release-20261128.log`；失败基线和范围见[专项记录](native-media-lifecycle-2026-11-28.md)。未运行全量发布门禁。

2026-11-28 C03 单项媒体设置补齐后，`viewer_session_isolation` 新增同引擎 64 轮并发单开关合并、成组更新期间 7,859 次一致快照、空更新/停止后拒绝和兄弟状态保持；与 `audio_dsp`、`display_window_access` **3/3 PASS**。Flutter 相关 **101/101**、analyze 通过，Release 构建 78.3 秒；`-Flutter -MultiWindowAudio` **10.83 秒 PASS**。证据 `build/media-patch-native-details-20261128.log` 与 `build/native-runtime-20261128-102809-41203fee/`；菜单、原生并发和实际静音生命周期分别验证，范围见[媒体专题](media-control-session-boundaries-2026-11-28.md)。真实声学/物理设备与双机仍待。

2026-11-28 C03 媒体菜单归属修复后，`-Flutter -MultiWindowAudio` **11.11 秒 PASS**：A/B 静音互不串用、合成音频持续解码、首断保留兄弟 awake lease 和末断释放全部租约通过。主机/探针/音频夹具及 Flutter Release 构建通过（Flutter 35.4 秒）。证据 `build/native-runtime-20261128-101932-a9092710/acceptance.log`、`flutter-tab-audio-1020729040/`。菜单迟到/撤权/重连边界由 Flutter fault injection 验证，相关 **132/132** 加补充 **4/4**；范围见[媒体专题](media-control-session-boundaries-2026-11-28.md)。合成 audio sink 丢弃输出，真实声音/AEC/设备切换仍待。

2026-11-28 UIA 焦点等待修正：`CHAST_NATIVE_HEADER_FOCUS_REPETITIONS=1..8`（默认 1）重复本地栏两入口/两方向检查；不改变既有 60 秒超时。仅 UIA 调用后允许目标子控件的短暂前台过渡，最终须连续两次确认宿主前台及精确焦点；模拟拒绝/超时回归 **11/11 PASS**。重复数 8 与 `-Flutter -MultiWindow -MultiWindowInput -LocalIme` 组合 **47.73 秒 PASS**，真实捕获一次瞬态并恢复，32 次快捷键零主机按键；Release 构建通过。失败基线、范围与复跑说明见[焦点记录](header-uia-focus-settling-2026-11-28.md)，最终证据 `build/native-runtime-20261128-100601-fcb6e8b8/`。主机 dry-run，未运行全量发布门禁。

2026-11-28 C04 新增 `-SpecialKeys`：要求 `-Flutter -MultiWindow -MultiWindowInput`，点击实际菜单验证 Win、Alt+Tab、Alt+F4、Ctrl+Shift+Esc，不向本机注入这些 OS 组合。Go 按原始 host dry-run trace 独立核对四组 HID 按下/松开及修饰位。最终与 `-LocalIme -SendText` 组合 **53.84 秒 PASS**，Release 构建通过；证据 `build/native-runtime-20261128-095617-25cd80a4/acceptance.log`、`run-1855478973/`。前轮标签 UIA 前台异常仍未定位，新校验器 BOM 失败已修复并有 9 子项回归；详情见[特殊组合键记录](special-keys-session-boundaries-2026-11-28.md)。主机始终 dry-run，实际设备/应用和双机验收仍待。

2026-11-28 C04 慢停止/聊天焦点修复后的组合：`-Flutter -MultiWindow -MultiWindowInput -LocalIme -SendText` **43.62 秒 PASS**，主机/探针与 Flutter Release 构建通过（Flutter 33.2 秒）。正常三模式、输入法/发送文本和多标签输入/录制隔离同次通过，布局/IME 状态恢复，主机 dry-run。证据 `build/native-runtime-20261128-093733-cd392f93/acceptance.log`、`run-1021632014/`。慢停止及聊天焦点由 widget 故障注入覆盖，详见[键盘边界记录](keyboard-mode-session-boundaries-2026-11-28.md)。未完成物理设备、应用互通和双机验收。

2026-11-28 C04 键盘模式归属修复后的最新组合：`-Flutter -MultiWindow -MultiWindowInput -LocalIme -SendText` **47.79 秒 PASS**。主机/探针及 Flutter Release 构建通过（Flutter 33.2 秒）；正常模式切换、输入法/发送文本、多标签输入与录制隔离均通过，主机始终 dry-run。证据 `build/native-runtime-20261128-092655-53c16860/acceptance.log`、`run-1750023413/`。迟到回执/交叠请求由 widget 回归覆盖，详见[键盘模式归属记录](keyboard-mode-session-boundaries-2026-11-28.md)。物理设备、实际应用互通及双机验收仍待。

2026-11-28 C04 设置归属修复后的实际窗口组合回归：`-Flutter -MultiWindow -MultiWindowInput -LocalIme -SendText` **42.46 秒 PASS**，同次验证输入法、发送文本、标签焦点/持键释放/后台输入拒绝和逐标签录制隔离。主机及探针 Release 构建通过，Flutter Windows Release **32.7 秒**。证据 `build/native-runtime-20261128-091548-1a89e3b9/acceptance.log`、`run-1917339859/`；主机始终 dry-run，未读写用户剪贴板。设置连接替换本身由 widget 回归覆盖，见[设置归属记录](session-view-preferences-2026-11-28.md)。不代表物理设备、实际应用剪贴板或双机验收。

2026-11-28 C04 新增 `-SendText` 显式专项：`tools/test-native-runtime.ps1 -BuildDirectory build\root -Flutter -MultiWindow -MultiWindowInput -SendText`。真实发送文本对话框的预览/取消和 Unicode/换行/空白确认通过，正式入口 **36.96 秒 PASS**；Go 按事件区间独立核对主机 dry-run trace，同时通过既有多标签输入/录制隔离。系统剪贴板保持未读写，不执行主机 OS 输入。运行证据、会话边界修复及剩余应用互通范围见[发送文本验收](send-text-acceptance-2026-11-28.md)。

2026-11-28 新增 C04 本地输入法专项入口：`tools/test-native-runtime.ps1 -BuildDirectory build\root -Flutter -MultiWindow -MultiWindowInput -LocalIme`。要求已有 US/German/中文布局及 Caps Lock 关闭，只切换隔离查看端线程并恢复原布局/IME 状态。真实 Flutter→QUIC→host dry-run 验证文字/Enter 顺序、中文/emoji、德语 AltGr/死键、中文确认和失焦取消；不执行主机 OS 输入注入。场景、通过/失败证据与边界见[本地输入法记录](local-keyboard-ime-2026-11-09.md)。未加 `-LocalIme` 时原输入验收不增加布局依赖。

原记录日期：2026-11-17；补测日期：2026-11-18。原记录分支 `codex/s03-role-console-2026-11-17`、基线 `202a228`；Flutter 补测在 HEAD `f4e5d3b` 的当前工作区执行，未提交、推送或切换分支。

2026-11-28 在当前工作区以 `tools/test-native-runtime.ps1 -BuildDirectory build\root -Browser` 复验。真实无头 Chrome 进入隔离内嵌管理台，按 connection ID 操作目标 QUIC 会话并确认断开；真实本机托盘主机/tunnel 完成断开，签名 `confirmed_absent` 回执被接受，另一 QUIC 会话仍 active。之后同一运行还通过控制面回执不可用时完成断开、代理重启上传持久回执、主机崩溃后的 runtime 隔离、受管 3/4 与策略撤回后本地 2/3 会话上限检查。`TestWindowsNativeRuntimeAcceptance` 155.42 秒 PASS。日志：`build/native-runtime-20261128-021744-fcfc4817/acceptance.log`；运行产物：`build/native-runtime-20261128-021744-fcfc4817/run-647202588/`。这是合成账号与 loopback QUIC/API 的一机验收，不证明 Flutter 视频会话、双机/跨网、真实 SCM/UAC 或桌面输入。

## 1. 结论与范围

本轮完成本机真实 Windows 托盘主机、隧道代理和独立 QUIC 查看端的联动验收，补上 [上一轮浏览器模拟回执](strategy-connection-console-acceptance-2026-11-17.md) 未覆盖的实际进程执行证据。精确断开、另一连接保持、控制面中断、回执上传失败后代理恢复、带连接的主机异常退出、新 runtime 隔离、策略应用及撤回均通过。后续补测又确认受管上限 3 时三个真实会话获准、第四个拒绝；策略撤回后本地上限 2 生效。

2026-11-18 使用当前工作区复跑 `tools/test-native-runtime.ps1`：`TestWindowsNativeRuntimeAcceptance` 通过，耗时 152.82 秒（Go 包含初始化 154.407 秒）。再次确认真实目标 QUIC 会话被精确断开并获得 signed absence receipt，非目标会话保持 active；控制面故障、回执恢复、runtime 隔离及受管 3/4、本地 2/3 会话上限场景通过。该次用例直接调用真实 API，不经过管理台浏览器页面，单独不构成管理台 UI 端到端验收；后续浏览器联测见下一段。产物见下文。

2026-11-18 随后以 `tools/test-native-runtime.ps1 -Browser` 启用真实浏览器联测，`TestWindowsNativeRuntimeAcceptance` 通过，耗时 161.13 秒（Go 包含初始化 161.172 秒）。隔离无头 Chrome 登录真实内嵌管理台，从活动连接列表按 connection ID 打开目标详情、确认并提交断开；页面显示“已确认断开”。测试读取页面真实提交的 request key，再以该 key 重试并确认返回同一 command ID。真实托盘主机/tunnel 执行了断开，目标 QUIC 文件模式会话消失且签名 `confirmed_absent` 回执被接受，另一条 QUIC 会话仍 active。此次将此前“管理台精准断开完全未验收”更新为“真实页面/API/主机单机联测通过”；仍未覆盖 Flutter 视频流中的管理台断开、双物理机或跨网行为。

另运行现有 `chast-viewer-probe` 桌面会话验收：实际 DXGI 主机捕获、硬件 HEVC 编码、Viewer D3D11VA 解码和 QUIC 回环链路均工作，收到 39 个解码帧；文件收发和两个独立终端也通过。这是单机 `ViewerEngine`/原生链路证据，不是 Flutter 窗口验收。

2026-11-18 补充 Flutter Release 回环验收：使用隔离 `APPDATA` 启动真实 `chast_viewer.exe`，通过 `127.0.0.1` 连接仅回环、启用 `--input-dry-run` 的 `chast-quic serve`。主机接受测试密码；查看端显示的完整 SHA-256 指纹与主机日志逐字节一致后，确认首次信任。DXGI 捕获 `1920x1080`，MFX 硬编 HEVC，目标 30 FPS；指纹确认后的会话持续约 266 秒，主机发送 7869 帧，查看端收到并解码 7868 帧，发送错误为 0。实际桌面画面在查看端可见。没有发送键鼠或文件操作；输入计数为 0，主机配置为 dry-run。该结果证明本机完整 Flutter 会话的密码认证、首次证书信任、视频接收与解码路径，不代表双机或跨网验收。

2026-11-18 补充 Flutter 双查看端单机并发验收：在隔离 `APPDATA` 下启动两个独立 Release `chast_viewer.exe`（A PID 6808、B PID 14932），均连接隔离主机 `127.0.0.1:49213`，完成密码认证和首次指纹确认并显示真实桌面流。两端同时在线采样 10 秒，主机/A/B CPU 增量约为 3.27/2.25/1.70 秒。结束 B 后，A 进程仍运行且主机仍存活；将 A 置前后的 2 秒画面样本中，12,040 个采样像素有 11,034 个变化（91.64%）。主机审计确认 B 的会话成功结束：`success=true`，开始时间为本地 2026-11-18 02:15:29.852，结束时间为 02:20:24.661，持续约 294.8 秒。随后本地结束 A，但没有观察到 A 对应的成功会话结束审计；本轮因此证明了同机双 Flutter 查看端并发收流，以及 B 结束后 A 仍持续出图，不证明 A 的正常会话关闭。管理台精准断开由后续独立的文件模式页面/API/主机联测证明，不是本轮并发测试的证据。未执行键鼠或文件操作，非双物理机/跨网测试。证据目录为 `%TEMP%\chast-w1-multiviewer-confirmed-20261118-91e2ee0796264b2a81f30f6937e3f083`，审计文件为 `host.audit.jsonl`；审计中另有早期无密码连接拒绝记录，不计作已认证会话。

2026-11-18 原生键盘回环探针复验：`chast-keyboard-test.exe` 输出 `keyboard failures=0`；`chast-viewer-probe.exe --keyboard` 退出码为 0。该探针使用真实 loopback QUIC、`ViewerEngine` 和主机 `InputInjector`，将输入送入本进程拥有的前台编辑框，并核对 US 布局 `Chast1`、German 布局 `zy/@`（含 Shift/AltGr）、Legacy `VK_Y` 的 `y`、Unicode `直接提交文字` 及 Microsoft Pinyin `你好`。因此验证的是单机 Windows 原生键盘注入和文本结果，不是 Flutter 窗口、双机或管理台断开验收。

2026-11-18 早期 `-Browser -Flutter` 尝试四次未完成：首次自动化未取得 Flutter 主窗口；之后虽提交按键但主机快照没有会话。复核发现夹具依赖 `AppActivate`/`SendKeys`，没有确认目标 Flutter HWND 获得前台焦点；窗口被其他前台应用遮挡时，输入目标不确定。改为向目标 `FLUTTERVIEW` HWND 发送鼠标/字符消息并保存窗口截图后，Flutter 会话成功出现在服务端快照，确认此前问题在自动化输入，不是产品连接链路。历史失败日志保留于 `build/native-runtime-20261118-061235-0bcc1b79/run-2153063024/` 及 `055953-d1b7c3d1`、`060437-c70527d7`、`060957-4b0d39bc` 对应目录。

2026-11-18 Flutter 视频会话管理台联测通过：Release 查看端经隔离 APPDATA 启动，服务端快照确认真实 Flutter 会话；查看端日志确认密码准入、指纹核对、UDP 连接及 1920×1080 HEVC D3D11VA 首帧。真实无头 Chrome 管理台按 connection ID 确认并请求断开，页面显示“已确认断开”；主机对目标连接执行断开并签署 `confirmed_absent` 回执，服务端接受回执，Flutter 进程仍运行。另一个 QUIC 文件模式会话保持 active；其持续视频收流未在此用例验证。之后控制面故障、回执不可用与代理重启恢复、主机崩溃/新 runtime 隔离、受管 3 个准入/第 4 个拒绝及策略撤回后本地 2 个准入/第 3 个拒绝均通过。总耗时 161.32 秒。完整日志为 `build/native-runtime-20261118-180527-cd863944/acceptance.log`；运行目录 `build/native-runtime-20261118-180527-cd863944/run-2795422946/` 保存 Flutter 窗口输入前/后截图、Flutter 日志及原生状态文件。

2026-11-18 双 Flutter 视频流单机断开验收：隔离启动两个独立 Release Flutter 进程，服务端快照确认两个连接均 active。管理台页面按目标 connection ID 断开其中一个视频会话，页面显示“已确认断开”，主机签名 `confirmed_absent` 回执被接受；目标 Flutter 进程仍运行，非目标 Flutter 会话仍 active。断开操作开始前启动第二窗口统计区采样器，直到页面确认后停止；250 ms 间隔共保存 56 张 1120×720 PNG，统计面板区域有 50/55 组相邻样本检测到像素变化。首末截图可见接收/解码帧数从 173 增至 707。此为单机 loopback 证据，主机仍禁用键鼠注入；未验证实际 Flutter 输入、文件传输或跨机行为。Go 用例耗时 43.08 秒。完整日志为 `build/native-runtime-20261118-185528-4b34fb51/acceptance.log`；运行目录 `build/native-runtime-20261118-185528-4b34fb51/run-1266503374/`，包含 56 张会话采样图和两个查看端独立日志。

2026-11-18 修复管理台连接详情切换竞态并补充真实浏览器回归：连续切换连接时，前一 `<dialog>` 排队的 `close` 事件可能在新详情打开后到达；旧处理器会无条件清空新连接状态，使确认框可选但断开按钮仍禁用。现在仅在对话框确实关闭时重置状态，新增回归覆盖旧关闭事件迟到及随后请求精确断开；Node 页面回归 **48/48 通过**。同时修正原生验收主机无效的 `tunnel_listen=127.0.0.1:0`：该值会被配置解析器拒绝并落到默认通配监听；测试现在为主机和 tunnel 分配不同的动态 UDP 回环端口。通过运行实际观察到 tunnel 监听 `127.0.0.1:57908`，未使用固定公网/通配监听。

2026-11-18 Flutter 文件浏览器、管理台和双 Flutter 组合验收通过：运行 `tools/test-native-runtime.ps1 -Browser -Flutter -DualFlutter -FileTransfer`，两份独立 Release Flutter 会话连接隔离 Windows 托盘主机。目标 Flutter 通过真实文件浏览器上传和下载 524325 字节，源文件、主机接收文件和测试保留的下载副本均独立核验为 SHA-256 `7F942F752AD9EEE5ED89B3EE510E50B5A7A0684B33D07943C315A55F0CE36446`。随后隔离无头 Chrome 经管理台确认并提交目标 connection ID；目标收到主机签名 `confirmed_absent` 回执，非目标 Flutter 连接仍 active。断开期间采样 55 张非目标窗口 PNG，统计区有 46/54 组相邻样本变化。用例 54.66 秒通过。日志位于 `build/native-runtime-20261118-215415-dbfc4d4a/acceptance.log`，证据目录 `build/native-runtime-20261118-215415-dbfc4d4a/run-369350478/`；包含源、接收副本、保留下载副本、传输结果 JSON、两端日志和 55 张采样图。此证据仅代表本机 loopback，不代表双机、键鼠或跨网验收。

2026-11-18 Flutter 文件操作与完整原生恢复链路组合复验：运行 `tools/test-native-runtime.ps1 -Browser -Flutter -FileTransfer`，真实 Flutter Release 文件浏览器上传/下载同一 524325 字节夹具并核对上述 SHA-256；管理台页面断开 Flutter 目标会话、目标签名缺席回执、另一文件模式会话保持活动，以及控制面故障、代理重启恢复、异常退出/runtime 隔离和受管/本地连接上限均通过。`TestWindowsNativeRuntimeAcceptance` 177.05 秒通过，日志位于 `build/native-runtime-20261118-214914-882e8a81/acceptance.log`，运行目录 `build/native-runtime-20261118-214914-882e8a81/run-1386584130/`。下载副本另存于 profile 清理目录之外，以便验后复核。

2026-11-18 Flutter 查看端策略投递、更新和撤回实机补测：运行 `tools/test-native-runtime.ps1 -Flutter -ViewerStrategy`，用隔离账号创建 all-scope 策略，并由真实 Windows Release `chast_viewer.exe` 通过 host lookup 获取 delivery。revision 1 的五项设置均收到同 revision/digest 的 `applied` 回执。保持首个会话 active 时修改 `viewer.view_fit`，第二个真实 Flutter 会话经新的 lookup 收到 revision 2，五项结果均 `applied`；首会话原 delivery context 下的 revision 1 回执仍保持不变。关闭这两个测试会话并删除策略分配后，再启动第三个 Flutter 会话；实际 lookup 返回 revision 3 空 settings，空结果回执为 `applied`。完整验收 50.90 秒通过，日志为 `build/native-runtime-20261118-222855-69bd0658/acceptance.log`，三阶段逐项证据为 `build/native-runtime-20261118-222855-69bd0658/run-3522303953/flutter-viewer-strategy-results.json`。初次仅验证 revision 1 的运行记录仍留在 `build/native-runtime-20261118-221923-d18d06a3/`。以上是单机 loopback 的真实 Flutter delivery/receipt 及下一会话更新/撤回证据；双机/跨网行为仍未验证。

早期原生进程验收新增的是测试工具、显式启用的集成用例、构建目标和执行脚本。后续 Flutter 自动化排查另发现并修复首页令牌框回车误将令牌当作地址的问题：现在始终使用地址框内容连接，并以页面回归核对目标主机、端口和令牌。修复后首页测试 61/61、Flutter 全量 815/815、`flutter analyze` 和管理台 Node 47/47 通过。全量 Flutter 日志为 `build/w1-flutter-full-20261118-final.log`。协议和 schema 保持 v26。

验收边界：

- `chast-host.exe` 为实际托盘程序，以隔离 `--portable --tray --config` 启动，实际消费策略、发布连接快照并执行断开；没有使用 FakeHost。
- `chast-tunnel.exe` 为实际 Go 程序，初始由托盘启动，故障后另行启动同一程序，签名上传生产协议快照/回执并持久化命令。
- 原生进程联动验收中的每个查看端为独立 `chast-live-viewer-probe.exe` 进程，使用生产 `QuicSession`、固定证书指纹和实际握手。该项连接是文件模式，不采集屏幕、不传文件、不注入输入，也没有启动 Flutter UI；Flutter Release 回环补测单独记录于下文。
- 管理 API 通过 `testutil` 启动真实处理器、SQLite、身份/注册与中继组件；HTTP 故障由仅回环的测试代理注入。未启动独立 `chast-server.exe` 或生产数据库。
- 受管连接上限场景配置隔离的访问票据签名密钥，探针为每次连接申请新票据并提交持有证明；撤回策略后的本地上限场景不带受管票据。
- 所有程序运行在同一台 Windows，网络为 loopback；未安装 Windows 服务、修改已有主机配置或防火墙。测试设备/密钥均为虚构数据，LAN 发现关闭。

这些是 Windows 单机验收，不能扩大为双物理机、跨 NAT、SCM 服务、完整 Flutter 功能矩阵验收或完整发布验收。

## 2. 实际执行结果

| 场景 | 操作与判据 | 结果 |
| --- | --- | --- |
| 实际主机注册 | 启动托盘，等待其实际 tunnel 注册设备与指纹，并产生原生快照 | 通过 |
| 多查看端 | 分别启动 A/B 两个进程，完成固定指纹的 QUIC 握手，API 收到两条不同连接 | 通过 |
| 精确断开 | HTTP 创建 A 的指令，等待 A 的实际传输断开、原生连接消失及服务端接受 applied + confirmed_absent | 通过；B 的传输和 API 活动态保留 |
| 同一次请求重试 | A 结束后以相同 request key 再发请求 | 返回同一个 command ID |
| 控制面暂时不可用 | 代理返回 503，再创建 B 的断开请求；保持 6 秒并确认真实 B 仍连接 | 指令保持 queued，不误报成功 |
| 原生已执行但回执上传失败 | 恢复其他 API，只阻断 receipts；B 实际断开，原生文件留下明确回执 | 服务端保持 delivered、未确认；连接消失不替代签名回执 |
| agent 异常退出并恢复 | 只终止该托盘的 tunnel 子进程，重启同一实际二进制并复用原文件 | 恢复上传已落盘回执，原 command ID 变为 applied + confirmed_absent |
| 带活动连接的主机异常退出 | 再连一个查看端，强制终止测试托盘；查看端从传输检测断开 | 通过；探针 idle timeout 为 15 秒，生产查看端超时未改 |
| 主机重启 | 用同一个隔离配置启动实际托盘，重新连接查看端 | runtime ID 更新，新连接正常到达 API |
| 非空旧 runtime 指令 | 暂停控制面，注入旧 runtime 的非空命令文件，并特意指向当前新连接、使用未来截止时间 | 新连接仍在，原生没有产生该命令回执；不是空队列测试 |
| 策略应用 | 向 nativebox 分配 `host.max_viewers=3` locked 策略 | 实际监听器重启，runtime 更新，当前查看端结束；服务端收到对应当前 revision/digest 的真实 applied 回执 |
| 受管连接上限 | 策略应用后使用访问票据依次建立 3 条 QUIC 文件会话，再尝试第 4 条 | 3 条完成握手并出现在服务端活动列表；第 4 条未建立会话 |
| 策略撤回与本地上限 | 正常结束三个受管探针，撤回分配并等待当前版本回执；随后建立 2 条本地会话并尝试第 3 条 | applied；空覆盖恢复，本地配置仍为 `max_viewers=2`；2 条获准，第 3 条拒绝，未把受管值写成本地偏好 |
| 本机桌面流 | `chast-viewer-probe` 启动真实主机和 ViewerEngine，经 loopback 建立桌面会话 | DXGI 捕获 `1920x1080`，Intel MFX 硬编 HEVC，Viewer 使用 D3D11VA 并收到 39 帧；文件操作和两个终端窗口通过 |
| Flutter Release 视频回环 | 隔离 `APPDATA` 启动真实查看端，密码认证后核对并确认首次主机指纹，连接仅回环、`--input-dry-run` 主机 | 会话持续约 266 秒；主机发送 7869 帧，查看端收到/解码 7868 帧，目标 30 FPS、发送错误 0；主机输入计数 0 |
| Flutter 视频会话管理台精准断开 | Release Flutter SessionPage 建立视频会话；隔离 Chrome 管理台按 connection ID 断开 | 页面显示已确认；真实主机签名 `confirmed_absent` 回执被接受；Flutter 进程仍存活，非目标文件模式 QUIC 会话保持 active；完整用例 161.32 秒通过 |
| 双 Flutter 视频会话断开期间持续收流 | 两个独立 Release Flutter 查看端同时接流；管理台页面断开目标，采集非目标统计面板 | 目标签名缺席回执被接受；非目标 API 状态 active；56 张 250 ms 样本中统计区 50/55 组相邻样本持续变化，首末接收/解码计数 173→707；43.08 秒通过 |
| Flutter UI 文件传输及双 Flutter 精确断开 | 真实 Release Flutter 文件浏览器上传/下载夹具，然后经管理台断开目标；同时采集非目标 Flutter 窗口 | 三份文件均为 524325 字节且 SHA-256 一致；目标签名缺席回执被接受、非目标连接 active；55 张样本统计区 46/54 组相邻变化；54.66 秒通过 |
| 原生键盘回环探针 | `chast-viewer-probe.exe --keyboard`，使用真实 loopback QUIC/ViewerEngine 并注入到受控编辑框 | US、German `zy/@`/AltGr、Legacy `VK_Y`、Unicode 中文及 Microsoft Pinyin `你好` 文本断言通过；退出码 0；键盘单测 `keyboard failures=0` |
| 两个 Flutter Release 查看端并发 | 两个独立隔离配置均完成密码和指纹确认；同时收流，结束 B 后观察 A 画面变化 | 并发采样约 10 秒；主机/A/B CPU 增量约 3.27/2.25/1.70 秒；B 有 `success=true` 结束审计（约 294.8 秒），B 结束后 A 仍有 91.64% 采样像素变化；A 本地结束后没有对应成功结束审计，故不作为 A 正常关闭或管理台精准断开的证据 |
| 管理台页面精准断开 | 隔离无头 Chrome 登录嵌入式管理台，按目标 connection ID 打开详情并在页面确认断开；由页面真实发起 API 请求 | 页面显示“已确认断开”；目标签名缺席回执被接受，目标文件模式 QUIC 会话消失，另一会话仍 active；页面 request key 重试返回同一 command ID；真实浏览器/页面/API/主机单机联测通过 |

三/四及二/三连接边界由实际独立进程和 QUIC 握手验证，不只是单元测试。管理台真实页面已对文件模式 QUIC 会话和 Flutter 视频会话分别完成单机精准断开，均收到签名 `confirmed_absent` 回执。双 Flutter 单机补测还证明断开一个目标时非目标连接保持 active，Flutter 统计面板帧计数继续增长。真实 Flutter 文件浏览器上传/下载已在本机 loopback 通过；Flutter 窗口实际键鼠注入、双物理机及跨机文件传输仍待验。原生键盘回环探针已验证 Windows 布局映射、AltGr、Unicode 及主机拼音文本输入。策略变更会重启监听器并结束现有连接；撤回前先正常结束三个受管探针。

桌面流探针与受管连接上限测试是两项不同验收。桌面流探针的 `FrameSink` 只记录真实解码帧数；截图 API 使用确定性合成像素，因此不把探针 PNG 作为真实画面内容证据。桌面流与连接上限两项原生探针没有启动 Flutter UI，也没有注入键鼠。独立原生键盘探针使用真实输入注入，但目标是本进程创建的受控编辑框。Flutter 补测使用真实 Release 应用并完成首次指纹确认；未发送输入事件，dry-run 配置确保即使收到输入，也不会注入操作系统。

旧 runtime 场景是主动构造本地缓存反例：保留旧 runtime、使用新连接 ID 和未来 deadline，使运行实例校验成为必要条件。它不代表通过了远程攻击者伪造服务器签名；签名与授权校验另有现有 API/agent 回归。

## 3. 运行证据

环境：Windows `10.0.26200.0`、Go `go1.27.4 windows/amd64`、CMake Release 原生构建。完整最终执行目录：

2026-11-18 管理台浏览器联测目录：`build/native-runtime-20261118-051723-6d6be834/`，运行目录：`run-1261003824/`。

- `acceptance.log`：真实页面记录 `browser UI confirmed target disconnect 35355a54a17bcd169a80881df0f0f856`；随后目标签名缺席回执被接受，非目标 `98016280833d8bd84916f1915993fa86` 保持活动；最终 `TestWindowsNativeRuntimeAcceptance` **通过，161.13 秒**（Go 包含初始化 161.172 秒）。
- 本运行目录含主机、代理、两个查看端及连接上限探针日志；管理台浏览器为隔离无头 Chrome 临时配置，关闭后清理。

2026-11-18 当前工作区复跑目录：`build/native-runtime-20261118-044608-f9561864/`，运行目录：`run-83640320/`。

- `build.log`：本次复建主机、tunnel 依赖和原生查看端探针通过。
- `acceptance.log`：`TestWindowsNativeRuntimeAcceptance` **通过，152.82 秒**；Go 包含初始化共 154.407 秒。实际目标断开、非目标保持、故障恢复、runtime 隔离及受管/本地会话上限均通过；测试经真实 API 直接发起命令，不覆盖管理台页面。
- 本轮另复跑 `server` 目录的 `go test ./...` 与 `go vet ./...`，均通过；管理台 `node --test internal/webadmin/app_session_test.cjs` 为 47/47 通过。Flutter 全量测试 814/814、`flutter analyze` 通过，键盘探针结果见上文。

原综合验收详细目录（2026-11-17）：`build/native-runtime-20261117-215546-103b969b/`，运行目录：`run-3792090675/`。

- `build.log`：重建 `chast-host`、依赖 `chast-tunnel` 和 `chast-live-viewer-probe` 成功；保留既有运行库冲突及未使用延迟导入链接警告。
- `acceptance.log`：`TestWindowsNativeRuntimeAcceptance` **通过，151.68 秒**；Go 包含初始化共 153.516 秒。该结果是一项跨进程综合用例，不是独立功能测试的数量汇总。
- `run-3792090675/`：探针连接/拒绝日志、原生当前快照/命令文件、策略缓存/回执，以及注入的 `replayed-old-runtime.json`；包含 `managed-cap-1..3`、`managed-cap-fourth` 和 `local-cap-1..2`、`local-cap-third` 的独立进程记录。
- `%TEMP%\chast-w1-cert-20261118-f32caa63185c4ac785d419455ce08090\host-final.stdout.log`：Flutter Release 回环主机日志，记录密码准入、首次指纹确认后的 DXGI/MFX 会话、7869/7868 帧统计和 0 个输入事件。测试令牌已随主机退出失效。

本轮 `flutter analyze` 通过，`flutter test` **814 项通过**；`flutter build windows --release` 成功，产物为 `app/build/windows/x64/runner/Release/chast_viewer.exe`，耗时约 353 秒。构建保留现有 MSVC `LIBCMT`/`d3dcompiler_47.dll` 链接警告及 Unicode 宏重定义警告。CMake Release 原生目标重建成功；新增 Go 验收用例可编译，并由上述原生进程验收实际运行。

后续无副作用的服务构建检查：`cmake --build build --config Release --target chast-service -j 4` 成功，`.\build\Release\chast-service.exe --help` 退出码为 0。构建保留 `LIBCMT` 默认库冲突警告。未执行 `--install`、`--run` 或 `--worker`，因此不构成 SCM 生命周期、服务身份或 worker 桌面验收。

随后补充的 Flutter 策略定向验收：`flutter test test/session_viewer_strategy_test.dart` **5/5 通过**，全量 `flutter test` **814/814 通过**，`flutter analyze` 无问题。页面级用例验证未配置项采用 default 建议；续票取得新 revision 不改变当前会话的五项设置；下一会话应用新建议；持久化显式本地 tunnel mode、WebSocket、录制归档、初始剪贴板和 view fit 偏好覆盖 default。策略 delivery、tunnel 和 native session 均由测试注入；这不是服务器策略撤回、双机或完整 Flutter 实机验收。

桌面流补充命令：

```powershell
cmake --build build --config Release --target chast-viewer-probe -j 4
ctest --test-dir build -C Release -R "^viewer_folder_download$" --output-on-failure
& .\build\Release\chast-viewer-probe.exe
```

Release 构建成功；CTest `viewer_folder_download` 通过（4.74 秒），直接运行退出码为 0，输出确认 DXGI、MFX HEVC、D3D11VA、`1920x1080` 和 39 个解码帧。

补充验证（`server` 目录）已运行：

```powershell
go test ./internal/api -run '^$' -count=1
```

通过。`go vet ./internal/api` 通过。依照用户要求，本轮未查看 Git 状态或差异，也未运行 `git diff --check`。

2026-11-18 最新工作区门禁：`go test ./...`、`go vet ./...` 通过；`node --test server/internal/webadmin/app_session_test.cjs` **48/48 通过**，`node --check server/internal/webadmin/native_disconnect_browser.cjs` 通过；Release 原生验收构建中的 Flutter 与 CMake 目标通过；`ctest --test-dir build -C Release -R '^host_settings$' --output-on-failure` **1/1 通过**。Go 全量测试未设置原生进程验收环境变量，桌面进程验收以本节列出的 opt-in 命令单独执行。

日志中的 `proxy error: context canceled` 出现在故意终止/重启代理的阶段，测试没有失败。结束后确认本轮 host/tunnel/probe 进程均为 0；临时服务由测试清理。测试产物留在 build 目录。没有重跑上一轮 Node 45 项、Go 全量、PostgreSQL 或原生全量 CTest；Flutter 静态分析和 814 项测试已在本轮执行并单独记录。

## 4. 后续复跑

已配置好 CMake 构建树的 Windows 开发机执行：

```powershell
.\tools\test-native-runtime.ps1
# 启用隔离无头 Chrome 的真实管理台页面断开步骤：
.\tools\test-native-runtime.ps1 -Browser
# Flutter 视频会话的管理台精准断开验收：
.\tools\test-native-runtime.ps1 -Browser -Flutter
# 两个 Flutter 视频会话，其中一个经管理台断开，验证另一个持续更新帧统计：
.\tools\test-native-runtime.ps1 -Browser -Flutter -DualFlutter
# Flutter UI 文件上传/下载后，由管理台断开目标会话：
.\tools\test-native-runtime.ps1 -Browser -Flutter -FileTransfer
# 组合双 Flutter 收流、文件上传/下载及管理台精确断开：
.\tools\test-native-runtime.ps1 -Browser -Flutter -DualFlutter -FileTransfer
# 真实 Flutter viewer 获取五项策略并上报逐键回执：
.\tools\test-native-runtime.ps1 -Flutter -ViewerStrategy
# 使用其他已有构建树：
.\tools\test-native-runtime.ps1 -BuildDirectory D:\path\to\build
```

脚本构建当前代码，每次创建独立产物目录，运行后恢复原有环境变量。用例在未设置 `CHAST_NATIVE_BIN_DIR` 时明确跳过，默认 `go test` 不会启动桌面主机。`CHAST_NATIVE_ARTIFACT_DIR` 用于保留运行目录；未设置则使用自动清理的测试目录。二进制清单见脚本。清理只针对测试启动并持有的 PID 和子进程树。

## 5. W1 后续工作

1. 第二台可连接 Windows 测试机上运行完整 Flutter 查看端，与本机主机组成跨机拓扑，并验证实际键鼠操作、跨机文件传输及复杂网络。单机真实 Flutter 文件浏览器已完成上传/下载并核验 SHA-256；双 Flutter 补测确认管理台断开目标期间，非目标 Flutter 连接保持 active 且统计面板持续更新。跨机行为与 Flutter 窗口键鼠注入仍待验。
2. 自动化层的 host/viewer default、locked、显式偏好、未知键及下一会话快照已有对应回归；真实 Release Flutter 单机补测已验证五项 viewer key 的逐项回执、更新策略由下一会话采用新 revision，以及撤销分配后下一会话取得空策略。双机/跨网复验仍待完成。受管三连接准入边界已由本机进程验收覆盖。
3. 在明确的服务验收环境验证 SCM 服务/worker 启停、账号切换和安全桌面；本轮便携托盘不能替代服务路径。
4. 验证真实链路断网、重连、跨 NAT/代理、旧回执重放及较长故障窗口；本轮 503 故障只覆盖 HTTP 控制面。
5. 最后汇总 W1 缺口，执行发布所需完整门禁；生产数据库、灾备及性能对照继续按既定后续阶段安排。

当前环境没有已连接的第二台 Windows 验收主机，跨机项仍标待验收；不提前宣称 W1 发布完成或转入 C01/P2。
