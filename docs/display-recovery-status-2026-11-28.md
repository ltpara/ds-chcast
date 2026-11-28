# 显示恢复状态传递与界面提示

日期：2026-11-28；分支：`codex/complete-workspace-2026-11-20`；未提交/推送。

承接[恢复协调](display-recovery-coordination-2026-11-28.md)。此前主机只计入已经离开的连接所留下的恢复失败，活动连接切屏或修改订阅时的恢复失败没有进入状态；查看端也没有相应消息。此轮补齐状态来源、传输及本机/查看端展示。

## 行为

- 活动连接恢复失败和离开连接后的恢复失败都计入 pending，保留恢复错误。恢复成功清除 pending/错误并累计 restored；输出身份、模式或布局发生外部修改而放弃旧恢复时累计 skipped。外部变化后重新保存基准或申请模式，也会清理失效的旧 pending，不重复计数。计数范围为当前监听主机生命周期，不是当前查看器的一条命令。
- 新增只读占用观察，同时检查模式组和全拓扑标记。取得协调锁时才报告已知状态；锁争用、权限或其他观察错误返回 unknown，不等待两秒阻塞视频/UI 轮询。父进程已消失但独立守护仍持有组标记时仍显示占用。
- 内存队列为零不代表所有显示恢复完成。活动模式和独立守护共用存续标记，界面明确显示“正在使用或恢复”，不凭标记推断两者身份。标记消失也不等于成功，只有生产恢复结果的 restored 计数支持完成文案；skipped 单独显示保留外部更改。
- **协议升至 v83**，新增 `DisplayRecoveryState`（控制类型 90），含 pending、累计 restored/skipped、模式/拓扑占用、占用已知标记及最多 256 字节 UTF-8 错误。严格校验布尔值、保留字节、长度、UTF-8、截断和尾随数据；解析失败不修改上一状态。
- 桌面主机每 500ms 检查，仅变化时发送；发送失败保留待重发。该状态无需输入权限，新的只读桌面连接也能观察旧连接的待恢复与后续完成。文件/终端会话不由此新增显示控制能力。
- 原生查看端把状态保存在对应连接实例，重连清零，经既有方法通道传给 Flutter。主会话和独立屏幕窗口使用同一提示组件，断开或未收到状态时不显示旧恢复结果。提示不发控制命令，不替代按 request id 关联的命令回执；原冲突拒绝继续通过各自命令回执呈现。
- 主机原生界面状态行显示恢复摘要，日志只在摘要/错误变化时追加。停止监听后仍观察会话内独立守护占用。英文翻译同步补齐；Flutter 中英文窄窗口已检查，错误和累计结果分别保留显示行，详情可通过提示查看。
- 主会话的恢复提示与上传/下载进度共用纵向布局，避免覆盖彼此；没有修改原生标签、会话或独立窗口关闭路径。

## 非破坏性证据

活动连接恢复失败的生产 HostServer 故障测试先补断言，旧实现切屏/订阅两种场景均失败；CTest **27.68 秒 FAIL**。日志内外层重复打印不增加场景数。首次直接执行测试因默认系统临时目录权限失败，不算功能基线；改用仓库配置临时目录的 CTest 后才得到有效基线。

- `build/display-recovery-status-baseline-build-20261128.log`
- `build/display-recovery-status-before-20261128.log`（环境失败）
- `build/display-recovery-status-before-ctest-20261128.log`（两种有效功能失败）

新增/扩展覆盖：

| 范围 | 证据内容 |
| --- | --- |
| 生产主机 + loopback QUIC + 内存显示后端 | 活动恢复失败通知；恢复后 pending/错误清除；另一只读连接观察离开 owner 的失败和重试完成；外部修改与换显卡计为 skipped |
| 模式层与恢复登记 | 外部修改后显式保存/陈旧申请均释放旧义务、清除 pending，并只计一次 skipped |
| 占用/真实守护进程 | 不改系统显示；观察全拓扑/模式/最后释放、争用 unknown，以及原 owner 被结束后的守护占用 |
| 原生查看端 | 新 `viewer_display_recovery_replies` 使用真实 QUIC 和假解码器，覆盖主动状态、队列清空但仍占用、unknown、完成与跳过、同引擎重连清零 |
| 协议 | 严格解析测试；新消息加入已有协议变异测试 |
| Flutter | 方法通道字段、主会话/独立窗口接线、状态优先级、断开/新连接/文件会话、上传/下载与提示布局、窄窗口中文/英文 |
| 主机文案 | 英文恢复计数、unknown、外部跳过、占用优先于历史成功 |

首轮六项定向 CTest **6/6 PASS，35.79 秒**，见 `build/display-recovery-status-focused-tests-20261128.log`。Flutter 初轮 **139/139**；补提示/传输布局后四文件含本地化 **146/146 PASS，87 秒**，最终日志 `build/display-recovery-status-final-flutter-20261128.log`。八文件 analyze **No issues，37.2 秒**，见 `build/display-recovery-status-analyze-20261128.log`。

截图导出最初在 widget fake async 内等待，未能完成；终止该测试进程后移到 `runAsync`，未改产品等待逻辑。默认 Ahem 字体截图不足以判断可读性，重新加载本机可用的中文字体与 Flutter MaterialIcons 后检查。最终截图 `build/display-recovery-status-zh.png`、`display-recovery-status-en.png`；字体查找不要求固定 Flutter 安装路径，无可用字体时仍运行布局/文案测试。

首次原生构建主机 UI 漏写 `chast::host::` 导致编译失败，已修复；新增 CTest 的 allowlist 数量也同步调整，实测 **126 项 / 非破坏性 allowlist 83 项**。十二个原生目标及依赖守护构建通过，日志 `build/display-recovery-status-final-build-20261128.log`；Windows Release **365.0 秒通过**，日志 `build/display-recovery-status-flutter-release-20261128.log`。仍有已有链接、UNICODE 重定义及 getenv 弃用警告。

最终相关 CTest **18/18 PASS，288.70 秒**，日志 `build/display-recovery-status-final-native-tests-20261128.log`：包含协议/变异、完整 host_parity（202.76 秒）、主机模式恢复专项（26.16 秒）、模式层/独立守护、订阅/视频、查看端多屏及六类显示消息、虚拟显示、隐私与主机文案。主机专项也包含在完整 host_parity 中，重叠场景不重复计数；未运行全量发布门禁。

配套 v83 的本机 `-Flutter -MultiWindowDisplay` 首轮 **9.36 秒 FAIL**：第二个标签的悬停提示读取为空，在进入显示窗口联动前失败。产物 `build/native-runtime-20261128-184335-b98bbe88/`，包装日志 `build/display-recovery-status-window-20261128.log`；两个查看连接已开始解码，不能据此前置失败归因于恢复状态功能。

原生回归结束后，未修改标签/关闭路径或放宽断言，单独复验 **21.20 秒 PASS**；脚本内原生配套构建及 Flutter 增量 Release（9.0 秒）通过。产物 `build/native-runtime-20261128-184732-82c8cce3/`，包装日志 `build/display-recovery-status-window-retry-20261128.log`，证据 `flutter-display-window-3276841989/flutter-display-window-lifecycle.json`。标签完整提示、窗口跟随/全屏/工作区恢复通过；断开 A 仅关闭 A 的独立窗口，B 保持直播且解码 **18→339 帧**。首轮悬停失败未复现，原因仍未确定。此次使用 loopback 合成双屏及只读本地捕获，仅证明正常窗口集成，恢复故障通知由原生/Flutter 故障注入另行覆盖，不替代真实恢复故障验收。

## 后续与限制

当前仅观察遵守共同占用规则、位于同一 Windows 会话内的本项目进程；不能识别独立守护的具体错误、进度或退出结果。守护的占用消失可能是恢复、外部变化、崩溃或被结束，因此不报告未经确认的全局成功。主机退出后的累计结果不持久化；跨系统重启、真实驱动阻塞、服务桌面权限及双机仍待。

后续已接续[全拓扑恢复归属与校验](display-topology-recovery-ownership-2026-11-28.md)，处理临时虚拟布局/隐私恢复的外部修改保护及原调用方结果。本轮 v83 pending/restored/skipped 精确计数仍针对分辨率模式，全拓扑汇总只展示占用，跨连接终结结果继续待做。物理显示与双机继续后置，**C02 未整体完成**。

未安装服务、修改真实 ProgramData/防火墙/系统安全配置或真实显示模式，未注入远端输入；H01/账号安全与查看端原生关闭路径保持原分工。主机、查看端及探针须成套更新，不能混用 v82/v83。
