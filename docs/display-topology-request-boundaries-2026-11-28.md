# 显示拓扑版本与请求目标保护

日期：2026-11-28；分支：`codex/complete-workspace-2026-11-20`；工作区未提交/推送。

后续：[手动选屏与关闭跟随的执行顺序](display-follow-selection-order-2026-11-28.md) 已补主机确认屏障及迟到通知归属；本文“下一项”保留为该轮结束时的历史计划。线协议仍为 v82。

承接[分辨率、模式列表与跟随请求关联](display-mode-follow-correlation-2026-11-28.md)。本轮继续 C02：回执编号能识别操作，却不能证明显示索引仍指向原来的输出。旧实现重新枚举后直接使用旧索引；屏幕重排、移除或同名输出更换显卡时，操作可能转向另一输出。

## 实现范围

- 生产桌面主机维护连接内单调拓扑版本；比较有序设备名、显卡 LUID、几何、旋转、主屏与颜色状态。相同列表不递增，发生变化后不会复用旧版本；版本耗尽时拒绝后续控制。它不是跨重连的永久设备 ID，也不能识别系统未向枚举结果暴露的物理面板替换。
- `HelloAck` / `StreamInfo` 和多流描述携带当前版本。传统单流也定期发布拓扑变化，因此仅索引重排、不触发采集重建时，查看端仍会收到更新。合并屏幕画布尚未重建时不发布与其尺寸冲突的成员列表。
- 切屏、模式查询、分辨率设置、多流 add/sub/set 请求携带操作时的版本。Dart 快照、原生准入和排队请求保留它，QUIC 发送前不得换成更新的版本。未显式传版本的底层诊断调用在发送时取当前公告；生产主机拒绝缺失或过期版本。
- 主机执行前把版本和刚枚举的输出布局一起核对，过期请求返回带原请求编号的 `Busy`，并刷新拓扑。分辨率设置的目标对比也补齐显卡身份。切屏和订阅准备采集/编码器后、提交前再次检查；分辨率在应用系统模式前再次检查。拒绝后释放准备中的资源，保留原订阅。系统显示 API 和热插拔不是原子事务，本机模拟不证明物理驱动层所有竞态已消除。
- 分辨率缓存记录查询所属拓扑，版本变化清空缓存，旧代次结果不能重新填入。界面取消旧索引的待处理选择，重新查询模式；已打开菜单与等待关闭跟随的异步操作均核对原版本。自动恢复多屏选择也携带当前快照版本。独立窗口仍按稳定 stream ID 打开，并增加版本核对，不改窗口关闭路径。
- H01/账号安全保留既有分工；不安装服务、不写 ProgramData、不改防火墙/系统安全配置，不向远端 OS 注入输入。

## 协议

线协议 **v81 → v82**，Hello 继续严格版本匹配。原生主控、被控和探针须配套重建，不能混用 v79/v80/v81。

`ServerInfo` 末尾追加 u64 拓扑版本；切屏和模式查询请求变为 18 字节，分辨率设置为 24 字节；多流请求为 `18 + 2 × (add_count + sub_count + set_count)`。相关 parser 要求完整字段并拒绝尾字节。v80/v81 的请求回执编号和跟随通知格式保持原含义。

## 失败基线与过程

- 新增 Flutter 五场景修复前 **0 PASS / 5 FAIL**：四种旧菜单仍能发出操作，以及旧模式缓存仍可用。日志 `build/display-topology-dart-before-20261128.log`；修复后 **5/5 PASS**，`display-topology-dart-after-20261128.log`。
- 首次原生构建因新测试误用不存在的 `QuicSession::server_info` 失败；改用夹具已有握手输出参数。此为测试编译错误，不作为产品基线。
- 直接运行主机专项首次因系统 TEMP 创建目录失败而未进入场景；仅对该进程指定工作区隔离 TEMP/TMP 后，生产主机拓扑/恢复三组通过。保留 `display-topology-host-tests-20261128.log` 和 `display-topology-host-tests-isolated-20261128.log`，未更改系统临时目录权限。
- 首次原生相关 **9/10 PASS**，唯一失败是旧 HelloAck 测试把最后一个字节当作 session mode，实际已是 v82 拓扑版本。修正故障注入字节位置，另修正 source size / permission mask 的旧偏移，保持原断言。随后 protocol 与完整 host_parity **2/2 PASS，178.69 秒**（host_parity 177.72 秒）。日志 `display-topology-native-tests-20261128.log`、`display-topology-protocol-host-final-20261128.log`。这些结果发生在最后初始化后重新检查补充之前，不与后续复跑累计。
- 首次 Flutter 七文件 **159/159 PASS，68 秒**；随后增加三个等待跟随返回期间拓扑变化场景及新版本模式缓存恢复/字段解析，定向 **8/8 PASS**。日志 `display-topology-flutter-tests-20261128.log`、`display-topology-dart-final-focused-20261128.log`。
- 静态分析曾提示五处 null-aware map 元素写法，已修正；相关五文件 **No issues found，1.6 秒**，`display-topology-analyze-clean-20261128.log`。
- 首次 Windows Release **334.1 秒通过**，`display-topology-flutter-release-20261128.log`；包含 host/service 构建但未安装/启动服务。最终补充后的构建与集成另记。

新增 `viewer_display_topology_replies` CTest：假解码器阻塞工作线程，QUIC 有序探针证明新拓扑先到传输层，再释放旧队列；四类请求仍携带旧版本，原生拒绝过期 UI、清空模式缓存、拒绝旧代次结果并允许新代次查询。现有生产 HostServer 拓扑组增加重排、同名换显卡、旧控制拒绝、新控制成功，以及采集初始化中发生重排的覆盖。实测 **122 个 CTest 注册项 / 79 个非破坏性 allowlist 项**，本轮运行相关子集，不代表全量发布门禁。

最终相关原生 **11/11 PASS，228.99 秒**，包含 protocol、protocol_fuzz、完整 host_parity、display_subscriptions、display_video，以及查看端 streams/switch/list/mode/follow/topology 六项。host_parity **176.06 秒**，新增拓扑请求时序专项 **1.90 秒**；采集初始化中发生重排的切屏与订阅场景已包含在本次完整主机回归中。日志 `build/display-topology-native-final-tests-20261128.log`；最终五目标构建日志 `build/display-topology-complete-build-20261128.log`。

最终 Windows Release **314.3 秒通过**，日志 `build/display-topology-flutter-release-final-20261128.log`。保留既有 LNK4098/LNK4199 与 UNICODE 重定义告警，不影响本次构建通过；没有安装或启动系统服务。配套主机、live probe、显示夹具重建后，脚本内 Flutter 增量 Release **9.0 秒通过**；`-Flutter -MultiWindowDisplay` 实际窗口 **21.19 秒 PASS**。B 解码 **16→337**，父子隔离、全屏、拓扑/DPI、工作区和窗口状态十八个布尔检查全部为 true。证据 `build/native-runtime-20261128-154026-35640e05/acceptance.log`、`flutter-build.log` 及 `flutter-display-window-733460334/flutter-display-window-lifecycle.json`。该项使用本机两个逻辑输出共用只读捕获，验证配套构建和窗口集成；请求失效/初始化中重排由上述原生与 Dart 故障注入分别验证，不能将此结果视作物理热插拔、实际分辨率或双机验收。

最终 Flutter 七文件 **162/162 PASS，69 秒**，日志 `build/display-topology-flutter-final-20261128.log`；与首次 159 项及定向 8 项重叠，不累计。覆盖新拓扑下模式查询/选择携带版本、新缓存正常恢复，等待跟随异步返回时切屏/多屏/窗口操作失效，以及状态字段解析和缺省值。

最终相关六个 Dart 文件 `flutter analyze --no-pub` **No issues found，2.7 秒**，日志 `build/display-topology-final-analyze-20261128.log`。

## 后续

下一项核对手动切屏与关闭跟随在主机的执行顺序，以及旧主动通知晚于新本地选择被界面观察到时的处理。当前 Dart 等待 `setDisplayFollow` 仅确认原生准入，原生循环仍先排出切屏再排出跟随；尚未建立“主机确认停止跟随后再切屏”的跨命令屏障，后续须以确定性时序回归验证，不应直接把调整两个 drain 的先后视作完整修复。跨连接持久设备身份、真实热插拔/混合 DPI、物理分辨率副作用与恢复、虚拟驱动/隐私布局、历史关闭问题、双机和正式服务/生产验收仍待，C02 尚未整体完成。
