# 手动选屏与关闭跟随的执行顺序

日期：2026-11-28；分支：`codex/complete-workspace-2026-11-20`；工作区未提交/推送。

后续：[临时分辨率恢复的目标与模式归属](display-mode-ownership-2026-11-28.md) 已补模式层身份/外部改动保护与竖屏修复，本文“下一项”保留为该轮结束时的计划。

承接[拓扑版本保护](display-topology-request-boundaries-2026-11-28.md)。本轮继续 C02：界面此前只等待 `setDisplayFollow` 的方法通道准入，随后便发送切屏/订阅。原生与主机循环均按命令类型取队列，不能用方法调用顺序推断主机已经停止跟随。

## 实现

- 手动切屏、多屏选择和独立窗口订阅在存在跟随意图或未确认状态时，发送关闭跟随并等待相同 caller id 的主机结果。只有命令成功、命令 flags 为零且主机有效 flags 为零，才允许继续原选择。没有修改两端 drain 顺序，也不依赖它保证先后。
- ViewerEngine 及方法通道新增独立的 `displayFollowRequestFlags/Code/Error`，与 `displayFollowRequestId` 一起描述命令完成；现有 `displayFollowFlags/Code/Error` 继续描述最新有效状态。后到主动通知不能把被拒绝的命令变成成功，也不能抹去先前成功命令的事实。**线协议保持 v82**，本轮没有更改主机协议或系统显示 API。
- 旧主动通知仍更新主机有效状态，但尚有新命令时不取消其界面意图、不把通知作为完成。匹配回执或权限撤回/连接结束才结束等待；没有待处理命令时仍展示真实主机通知。
- 快速连续选择以最新请求为准，替换旧等待；拒绝、方法通道失败、十秒未收到回执、连接替换、拓扑变化及新跟随意图均不能继续旧显示操作。停止轮询/销毁取消定时器及等待器，不修改原生窗口关闭路径。
- 超时/本地失败不是“主机没有执行”的证据，保留需要确认的标志，下一次有控制权限的手动选屏仍须确认关闭。只读选择不要求跟随命令授权：撤权后由主机关闭自动跟随，用户仍能选屏/订阅/开窗。
- 方法通道返回晚于主机回执时，已经观察到的拒绝或取消不能被迟到的“已排队”返回重新改为自动选屏。对应该分支补明确 mounted 检查。

## 失败基线与验证

- 五个新增场景修复前 **0 PASS / 5 FAIL**：切屏、多屏、窗口未等主机确认；旧通知清除新意图；连续选择跳过尚未完成的关闭。修复后 **5/5 PASS**。日志 `build/display-follow-barrier-before-20261128.log`、`display-follow-barrier-after-20261128.log`。
- 追加“主机拒绝先到、方法返回后到”回归时 **0 PASS / 1 FAIL**，证明确会错误重置手动选择；见 `build/display-follow-barrier-early-refusal-before-20261128.log`。已补确认，最终回归另记。
- 扩展测试首次有一处 Dart cascade 自增语法错误，相关文件未加载，其余 **75 PASS**；`build/display-follow-barrier-flutter-tests-20261128.log` 不作产品失败基线。修正测试语法后七文件 **187/187 PASS，75 秒**。追加只读恢复三项及本地化后八文件 **197/197 PASS，80 秒**；这些是最终迟到拒绝修复前的阶段结果，不与后续累计。
- 原生目标构建通过，相关七项 **7/7 PASS，51.42 秒**：display_video、viewer_display_streams、switch/list/mode/follow/topology replies。已有 follow 专项增加命令与通知交叠的 flags/code/error 独立断言、失败后成功通知不得开启屏障，以及重连字段归零。真实 pinned loopback QUIC 配合内存解码器；不执行系统输入或分辨率变更。日志 `build/display-follow-barrier-native-build-20261128.log`、`display-follow-barrier-native-tests-20261128.log`。
- 静态分析曾提示测试括号及追加 async 分支的 mounted 检查，均已修正；最终五文件 **No issues found，3.7 秒**，`build/display-follow-barrier-analyze-clean-20261128.log`。

最终 Flutter 八文件 **198/198 PASS，88 秒**，`build/display-follow-barrier-flutter-verified-20261128.log`。随后只补显式 mounted 与代码块后，两个方法返回先后场景 **2/2 PASS，2 秒**，`build/display-follow-barrier-early-replies-final-20261128.log`；该两项与 198 项重叠，不累计。十八个取消场景覆盖切屏/多屏/窗口分别遇到拒绝、超时、连接替换、撤权、拓扑变化及新跟随；另有三个只读恢复、超时后关闭确认、快速选择及回执早于方法返回的检查。

首次 Windows Release **125.5 秒通过**，实际双标签/独立窗口 **22.01 秒 PASS**，B 解码 **20→374**；证据 `build/native-runtime-20261128-155339-2efbc602/`。构建期间 Dart 继续补迟到拒绝处理，因此以最终源码再跑正式入口：增量 Flutter Windows Release **41.0 秒通过**，实际窗口 **21.29 秒 PASS**，B 解码 **20→332**；十八个父子隔离、全屏、拓扑/DPI、工作区和窗口状态布尔检查均为 true。最终证据 `build/native-runtime-20261128-155758-da767eb5/acceptance.log`、`flutter-build.log` 和 `flutter-display-window-3204205104/flutter-display-window-lifecycle.json`。窗口项使用真实 Flutter/QUIC/编码解码及逻辑双屏只读捕获，覆盖编译与窗口集成；关闭跟随的迟到/拒绝时序由上面的 Dart 与原生专项分别验证，不能把该窗口通过视作物理分辨率或双机证据。最终 diff 检查通过。

## 边界与下一步

本轮的等待屏障位于实际界面工作流，直接底层诊断调用仍按其既有异步语义工作；尚未发出的旧选择会失效，已提交主机的系统操作不能撤回。测试通过不代表所有显示竞态或 C02 已完成。CTest 注册仍为 122，非破坏性 allowlist 仍为 79；本轮仅运行相关子集。

下一项审核分辨率临时修改在目标消失/身份变化及恢复失败时的归属与资源释放，优先用内存设备和故障注入验证。当前 `src/capture/display_mode.cc` 保存设备名与旋转，恢复仅比对像素尺寸/刷新率；需要验证同名换显卡、旋转变化和人工改动不会错误恢复到其他目标。跨连接设备身份、实际分辨率副作用与恢复、真实热插拔/混合 DPI、虚拟驱动/隐私布局、历史窗口关闭及双机验收仍待。H01/账号安全保持原分工；不安装服务、不改 ProgramData/防火墙/系统安全设置、不向远端 OS 注入输入。
