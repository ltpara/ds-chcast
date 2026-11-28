# 分辨率、模式列表与跟随请求关联

日期：2026-11-28；分支：`codex/complete-workspace-2026-11-20`；工作区未提交/推送。

后续：[显示拓扑版本与请求目标保护](display-topology-request-boundaries-2026-11-28.md) 将当前协议推进至 v82。本文 v81 及验收结果保留为分辨率/跟随关联完成时的历史阶段。

承接[切屏回执关联](display-switch-request-correlation-2026-11-28.md)。本轮继续 C02，处理 `ListDisplayModes`、`SetDisplayMode`、`SetDisplayFollow` 的端到端请求归属。H01/账号安全和原生标签、会话、独立窗口关闭路径保持原分工。

## 修复范围

- 三类命令各自追踪请求编号，编号贯穿序列化、QUIC、生产 HostServer 成功/拒绝回传及 ViewerEngine。查看器为每次选择分配 wire sequence，再把独立 caller tag 返回 Flutter；重复同输出/同模式也能区分。
- 模式列表只接受最新已发送查询的编号与输出；分辨率结果还核对宽、高、刷新率。旧结果、错误目标、未知编号和重复结果不能替换当前槽位。ViewerEngine 再检查最新已排队请求，覆盖新请求尚未发送时收到旧回执的窗口。本地发送失败也归属到对应请求。
- 跟随回执不能按切屏方式全部过滤 id 0：主机撤回输入权限或主动关闭跟随仍需发布状态。QUIC 分别保存最新命令结果和最新主机通知，最多两项，并保持接收顺序；通知不会吞掉尚未读取的命令完成，重复/未知开启回执也不能覆盖撤回状态。
- 原生状态提供模式查询 caller tag、模式变更 caller tag/目标/结果码、跟随 caller tag和主动通知计数。Flutter 按这些字段消费结果，计数仅作观察；旧快照不会误报当前分辨率失败或完成刷新。当前模式列表拒绝会清空此前可选项。
- 跟随菜单在命令待处理时展示最新本地意图，快速点两次会发送开启→关闭；同时切换鼠标/前台窗口选项时保留另一选项的待处理值。当前回执、主机主动通知、权限撤回或会话结束清除临时意图。旧命令结果不打断更新选择。
- 跟随命令本地发送失败只完成对应请求并报告错误，保留最后已知的主机有效 flags；实际开关状态由主机回执/主动通知更新，避免把尚未成功发出的关闭命令显示为已经生效。
- 保留中间未发送/未处理选择可合并的队列策略，不保证每个已被替代请求都有单独回执，也没有撤销已发出的系统操作。停止后的新请求拒绝；重连重置三类待处理、已完成编号与通知状态。只读会话仍可原生查询模式列表，分辨率与跟随仍要求输入授权。

## 协议与兼容性

原生线协议 **v80 → v81**，在上述三类请求和结果 payload 尾部追加小端 u64 编号。列表请求为 10 字节，模式设置请求为 16 字节，跟随设置请求为 9 字节；模式列表结果为 `15 + reason.size() + 8 * mode_count`，分辨率结果为 `19 + reason.size()`，跟随状态为 `12 + reason.size()`。

id 0 保留给不追踪调用及主机主动跟随通知；交互式原生操作使用非零 wire id。Dart 旧整数查询参数和不带 caller tag 的 map 仍可调用，新界面传正数 `requestId`。这不提供旧网络协议兼容：**原生主控、被控和相关探针须成套更新至 v81，不能混用 v79/v80**。历史切屏专题中的 v80 描述属于当时阶段；当前版本以本记录和协议头为准。

## 失败基线与夹具修正

使用真实 pinned loopback QUIC、假解码器/帧接收端及仅模拟消息的主机端，不调用物理模式切换。最初 mode/follow 夹具未开放输入，失败在首次请求准入，不能作为产品基线；曾错误添加不存在的 `ServerInfo.permissions` 导致测试编译失败，也不计为产品运行失败。补齐 `QuicServerConfig.allow_input`、`dry_run_input` 和公告输入标志后，三场景均完成两次发送及控制流屏障，分别失败于：

- 旧列表替换最新输出查询；
- 旧模式拒绝完成最新模式请求；
- 旧跟随开启覆盖最新关闭。

有效日志 `build/display-control-replies-granted-list-20261128.log`、`display-control-replies-granted-mode-20261128.log`、`display-control-replies-granted-follow-20261128.log`。早期夹具/编译记录使用 `before-*`、`baseline-*`、`baseline-fixed-*` 前缀，保留以区分失败原因。

Flutter 最初两项为 **1 PASS / 1 FAIL**：快速点两次跟随仍发送两次开启；迟到本地模式拒绝用例原行为已通过，作为保护回归保留，不能宣传为第二项已复现缺陷。修复后两项通过；日志 `build/display-control-replies-dart-before-20261128.log`、`display-control-replies-dart-after-20261128.log`。

新增状态回归第一轮 **3 PASS / 1 FAIL**。失败是测试用虚拟 `pump` 推进时间，却没有推进产品节流所用 `DateTime.now`；改为 `runAsync` 等待实际重试间隔后 **4/4 PASS，9 秒**。没有改变产品节流或放宽断言。日志 `build/display-control-replies-dart-status-20261128.log`、`display-control-replies-dart-status-fixed-20261128.log`。

## 验证进度

第一轮原生 list/mode/follow 三专项全部通过，覆盖重复选择、旧/未知/错误目标、正常成功/拒绝、重复冲突、命令回执紧随主机撤回通知、权限撤回和停止后的准入。日志 `build/display-control-replies-first-{list,mode,follow}-20261128.log`。随后加入同一 engine 重连后复用三类 caller tag 的回归，并纳入 CTest。

首次完整原生相关子集 **10/10 PASS，224.37 秒**：protocol、protocol_fuzz、host_parity、display_subscriptions、display_video、viewer_display_streams、切屏回执及本轮三个回执专项。生产 HostServer 的跟随开启/关闭和不存在输出的列表/分辨率拒绝均核对原编号回传；不存在输出在物理模式操作前拒绝。日志 `build/display-control-replies-native-tests-20261128.log`。该轮发生在最后本地发送失败修复和屏障加强之前，后续复验单独记录，不累计成独立用例总数。

最终 Flutter 显示相关七文件 **154/154 PASS，68 秒**，包括请求归属、成功/拒绝、通知、刷新重试、字段解析/缺省值及原显示边界。日志 `build/display-control-replies-final-flutter-tests-20261128.log`。此前 149 项和定向 4 项有重叠，不累计到最终总数。

本轮相关 Dart 文件的 `flutter analyze --no-pub` **No issues found，3.4 秒**，日志 `build/display-control-replies-analyze-20261128.log`。首次 Windows Release **367.0 秒通过**，日志 `build/display-control-replies-release-20261128.log`，包含查看器方法通道和配套 host/service 构建；保留已有 LNK4098/LNK4199、UNICODE 宏重复定义与 getenv 弃用告警，未安装/启动服务。最后原生修复后的配套重建结果见下方窗口集成。

新增三项 CTest：`viewer_display_list_replies`、`viewer_display_mode_replies`、`viewer_display_follow_replies`，各 30 秒超时并纳入非破坏性清单。构建树实测 **121 个注册项 / 78 个 allowlist 项**，本轮仅运行相关子集，不代表全量门禁。

审查发现初版控制流屏障仅等待 StreamInfo 的 origin 更新，而该字段会先于同轮部分结果处理发布；最终专项再在 marker 到达后发送测试帧，等待原生 received 计数发布，证明已经过后续接收/回执处理步骤。该加强用于排除负向断言过早读取快照的风险，不以固定等待掩盖结果。

本地发送失败回归先确认主机跟随已开启，再暂停假解码器、排队关闭请求并撤回输入权限；同一有序控制流的 latency probe 回应证明 QUIC 已处理撤权后才释放解码器。断言请求以失败完成但仍保留原开启 flags，随后主机主动关闭通知才改变有效状态。失败退出通过 RAII 释放解码器，防止清理阶段挂起。

最后一处修复与加强后的夹具重新构建成功，相关六项 **6/6 PASS，48.99 秒**：display_video、viewer_display_streams、viewer_display_switch_replies 和本轮三个回执专项；跟随专项 4.45 秒。日志 `build/display-control-replies-local-send-build-20261128.log`、`build/display-control-replies-local-send-tests-20261128.log`。六项与前述十项重叠，不累计为十六个独立用例；Dart 此后没有改动，154 项及静态分析结果仍适用。

2026-11-28 15:04 起通过 `tools/test-native-runtime.ps1 -BuildDirectory build/root -Flutter -MultiWindowDisplay` 重建 v81 配套 host、live viewer probe、display fixture 和 Flutter Release，最后 Flutter 增量构建 **24.3 秒通过**。实际双标签/独立屏幕窗口验收 **19.73 秒 PASS**，B 解码 **17→319**；A 断开后 B 保持串流，父子窗口隔离、全屏归属/还原、拓扑/DPI 消息、工作区恢复及最大化/最小化保持字段全部为 true。证据 `build/native-runtime-20261128-150440-ad95e5ae/acceptance.log`、`flutter-build.log` 和 `flutter-display-window-1384215687/flutter-display-window-lifecycle.json`。

该窗口验收使用真实 Flutter、原生方法通道、QUIC 和编码/解码，但两个逻辑输出共用一份只读本地捕获。它证明配套 v81 程序的编译和窗口集成；迟到回执、重连、撤权与本地发送失败由上面的专门回归覆盖，不把窗口通过当作物理分辨率改变或双机验收。最终工作区 `git -c core.whitespace=cr-at-eol diff --check` 通过，未提交/推送。

## 下一步

继续处理输出拓扑代次/稳定设备身份：请求编号区分操作，但仍以显示索引指定目标，热插拔或重排可能让同一索引指向其他输出。先核对待处理查询、切屏、分辨率及模式缓存对拓扑变化的失效规则，再验证手动切屏与跟随关闭跨命令的主机执行顺序。跟随主动通知目前会清除界面临时意图，还需区分“通知发生在新请求之前，但快照随后才到达”的情况。不能据此宣布所有显示控制竞态已经结束。

真实分辨率副作用/恢复、虚拟显示驱动、隐私布局、物理热插拔/混合 DPI、历史标签关闭退出、全屏关闭后位置持久化、双机和正式服务/生产验收继续待办，C02 尚未整体完成。本轮仅非破坏性测试，不安装服务、不改 ProgramData/防火墙/系统安全设置、不向远端 OS 注入输入。
