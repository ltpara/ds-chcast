# C03 多连接标签页实施拆分

2026-12-04 C03 关闭失败注入复验：Windows Release Flutter loopback **61.0 秒 PASS**。真实 `PostMessageW` 对无效 HWND 返回 `ERROR_INVALID_WINDOW_HANDLE (1400)` 后，关闭状态回滚，两个标签、选中项、唯一可见子窗口不变，查看端进程仍存活；随后 3/3 轮关闭/重连通过，兄弟连接持续 active，最终管理台精确断开通过。生命周期 trace 无 `window-post-quit`、`main-loop-quit/error`、宿主销毁或窗口集归零。证据：`build/native-runtime-20261204-160356-080c757a/acceptance.log`、`run-3793942286/flutter-session-tabs-close-failure.json` 与 `session-tabs.tsv`。这验证当前失败回滚和关闭路径，未复现或解释 2026-11-22 的历史进程退出；当时没有保存退出码或 dump，历史原因仍未定位。没有修改关闭逻辑。

2026-11-28 UIA 前台偶发失败：诊断复现按钮 SetFocus 后短暂成为前台、随后自行恢复，修正验收的立即断言。仅精确目标子控件允许最多 500ms 过渡，最终需两次稳定；其他窗口、普通导航和快捷键期间仍严格检查。模拟 **11/11 PASS**，实际 8 轮/32 次切换及输入法/输入/录制隔离 **47.73 秒 PASS**，证据见[UIA 焦点记录](header-uia-focus-settling-2026-11-28.md)。本轮未修改产品焦点或关闭逻辑，11-22 历史退出根因及屏幕阅读器/双机仍待，未提交/推送。

2026-11-28 C04 输入模式补充：在前轮 physical/local Ctrl+Tab 验收基础上加入 Legacy，实际复现并修复原生 hook 没有发送 `LegacyKey` 的产品缺陷。最终输入综合 **30.68 秒 PASS**，三模式正反 Ctrl+Tab 六项保持本地标签不变；物理/Legacy 持键 B 移到原生标签栏时，在本机松键之前完成远端 dry-run 释放，之后松键没有主机按键；本地栏焦点/导航、held-A 切标签释放、隐藏鼠标拒绝及录制隔离保持通过。证据 `build/native-runtime-20261128-081915-c115cd1b/run-1536460433/`，根因与前后结果见[Legacy 专题](keyboard-legacy-mode-2026-11-10.md)。该补充扩展前轮两模式结果，不代表实际输入法组合文本或双机应用验收。

2026-11-28 本轮修复后普通多窗口复验：Windows Release `-Flutter -MultiWindow` **55.76 秒 PASS**，包含单标签正反向透传、双标签失活后的旧 repeat/key-up 处理、新手势恢复、UIA 名称/选择/焦点事件、原生栏与 Flutter 控件双向遍历、三轮关闭/重连及管理台精确断开，兄弟连接全程保持 active。证据：`build/native-runtime-20261128-081037-449a7ba7/acceptance.log` 与 `run-4144465877/` 下快捷键、UIA 和生命周期记录。历史关闭退出本轮未复现，根因仍未定位，不能据此关闭该缺口。

2026-11-28 C03 远端 Ctrl+Tab 与本地标签栏焦点隔离：开启控制并使用本地输入法模式时，原生 hook 会让 key-down 进入 Windows，runner 原先把远端 Ctrl+Tab 抢作本地标签切换。修复前真实 loopback 在 `build/native-runtime-20261128-080128-0c5d0402/run-2900792691/flutter-header-input-isolation.json` 记录 physical 两方向通过、local 正向错误切换。现由 `ViewerBridge::RemoteKeyboardOwnsFocus()` 同时核对当前标签、请求的键盘捕获和实际内容焦点，runner 对远端拥有的组合键保留正常派发；请求状态也覆盖 hook 不可用时的 Dart 回退，但本轮模式专项未强制注入 hook 不可用。测试通过隔离 profile 切换 physical/local，并核对目标会话的原生 `viewer-keyboard-mode` trace，不依赖当前系统输入法的文本提交行为。

扩展验收还复现了原生标签栏 Ctrl+Tab 后焦点被强制移入内容的问题：`build/native-runtime-20261128-080813-d0531c52/run-1357228960/flutter-header-input-isolation.json` 中标签由 0 切为 1，但持键时焦点从标签 HWND 591438 移至会话 HWND 7471506。`SelectRelative()` 现在在操作起点为标签或新建按钮时保留该本地焦点，其余入口沿用内容焦点行为。未修改标签关闭处理函数。

最终 Windows Release 构建和 `-Flutter -MultiWindow -MultiWindowInput` **26.58 秒 PASS**，证据：`build/native-runtime-20261128-080936-53e9d954/run-1631685279/flutter-header-input-isolation.json`、`flutter-input-results.json` 与上级 `acceptance.log`。physical/local × Ctrl+Tab/Ctrl+Shift+Tab 共 4 项均保持本地选中标签不变，主机收到精确 Tab down/up 和正确 Ctrl/Shift bitmap；标签/新建按钮 × 正反向共 4 项均切换唯一可见会话、持键及释放后保留原生栏焦点，主机新增按键为 0。普通 Tab 导航主机按键数仍为 2→2，返回内容后的 B 探针正常；held-A 自动释放、隐藏鼠标拒绝及兄弟录制隔离同时通过。这是 host dry-run，不执行真实远端 OS 输入注入，也不证明完整输入法组合文本体验。

测试边界修正：`080301-20840deb/run-3360823007` 曾综合 FAIL，虽本地/远端组合键专项通过，Go 却把隐藏探针之后重新激活 A 的合法鼠标移动判作后台泄漏。该轮隐藏探针区间为 trace `[72,72)`，无新增鼠标；鼠标发生在探针完成后的索引 73。现使用脚本已记录的 `trace_events_before_background_input`/`trace_events_after_background_input` 检查确切区间，并验证结束边界不超过完整 trace；原先按键释放顺序、释放早于探针及零鼠标断言保留。修正后基础输入综合 **24.34 秒 PASS**（`build/native-runtime-20261128-080655-2817b3a1`），再补上述栏内焦点修复得到最终结果。

2026-11-28 C03 真实屏幕阅读器环境检查：经指定 SOCKS5 代理取得官方 NVDA 2026.3.1（文件版本 2026.3.1.58288），数字签名验证为 `NV Access Limited`，SHA-256 为 `6F80A5B0CA720A7D0D314B5BE212F37388BBE81A1107AC3298C1821A1CD3F052`。尝试在 `build/screen-reader-tools` 创建便携副本；第一次报告临时文件不可写，为 child 指定工作区独立 TEMP/TMP 后，NVDA 进入自身初始化但在 `ChangeWindowMessageFilter(WM_QUIT, MSGFLT_ALLOW)` 处以 WinError 5 退出。工程与可执行文件继承 Low Integrity 标签，该 API 不允许低完整性进程修改过滤器。启动器退出码虽然为 0，便携 `nvda.exe` 未生成，因此本次不计为启动或屏幕阅读器播报通过。已结束失败启动，无 NVDA 残留进程；没有调整完整性标签、安装服务或放宽权限。证据：`build/screen-reader-tools/environment-evidence.json`、`extract-temp/nvda.log`。真实播报仍待具备合适完整性级别的验收环境；既有 UIA 名称/状态/事件证据不替代真实屏幕阅读器体验。

2026-11-28 C03 Ctrl+Tab 边界修复与验收：快捷键处理和待消费 key-up 状态从主消息循环移入标签宿主。只有成功切换标签的按键才持有后续 repeat/释放；单标签、失活后的旧 repeat 沿正常消息路径派发。宿主在同步 `WM_ACTIVATE/WA_INACTIVE` 中清空本次状态，避免依赖 `GetMessage` 读取通常不会入队的 `WM_ACTIVATEAPP`；其他 Flutter engine 的普通消息不清除当前手势。普通 Tab 焦点桥接及关闭处理保持原有语义。

新增 `tools/native-flutter-tab-shortcut-boundaries.ps1`，接入第一次单标签和第二次双标签的真实 Flutter 验收。主循环仅在测试 trace 开启时记录 Tab/Ctrl/Shift 的正常派发（不记录字符），从而证明单标签正反向 Ctrl+Tab 的初次 down、合成 repeat 和对应 up 都抵达正常派发路径。双标签正反方向各验证“按住快捷键切换→首页前台→返回宿主→旧 repeat/释放透传且不再切换”，并断言同步失活清理的 mask 为 3/7；随后全新手势正常切回且消费自身 repeat/释放。脚本在 finally 中释放所有已按下的导航键。Windows Release 构建通过；`-Flutter -MultiWindow` 综合 **55.81 秒 PASS**，含上述两种边界、原有 UIA/焦点桥接、三轮关闭重连与精确断开。证据：`build/native-runtime-20261128-073953-63f81470/run-3572920605/flutter-tab-shortcut-single.json`、`flutter-tab-shortcut-deactivation.json`、`flutter-session-tab-accessibility.json` 及上级 `acceptance.log`。

调整消息处理顺序后的 `-MultiWindowInput` 复验 **21.30 秒 PASS**：普通 Tab 的本地栏/内容边界导航仍不增加主机按键，B/远端 Tab down/up 正常；原 held-A 释放、隐藏指针拒绝和录制隔离通过。证据：`build/native-runtime-20261128-074154-92af82ee/run-1590509002/flutter-header-input-isolation.json`、`flutter-input-results.json` 与上级 `acceptance.log`。该输入用例为 host dry-run，不进行真实远端 OS 注入；Ctrl+Tab 专项则在禁用远端输入的本地焦点场景下运行，不以普通 Tab 的输入证据替代远端键盘捕获模式下 Ctrl+Tab 的验收。下一步继续屏幕阅读器播报与交互体验。11-22 历史关闭退出根因、关闭辅助技术入口、物理设备和双机仍待。下述“快捷键边界待补强”是修复前阶段记录，以本段为准。

2026-11-28 C03 Flutter 与原生标签栏焦点桥接：独立会话页面增加 `NativeSessionFocusTraversal`。Flutter 本地控件正向遍历至末尾进入原生标签，反向越过首项进入“新建连接”；原生栏正向进入内容选择第一个控件，反向进入选择最后一个。嵌套 FocusScope 保留自己的边界，远端画面已处理的 Tab 不触发本地遍历。原生端只接受当前选中、可见、前台且持有焦点的会话请求；接口不可用或拒绝时本地首尾循环，迟到拒绝不会覆盖新焦点或组件销毁。新增 11 项 widget 回归覆盖方向、回退、嵌套 scope、远端 Tab 优先级、重复请求和异步回执；连同 bridge/session 启动及显示相关定向测试 **26/26 PASS**，`flutter analyze --no-pub` 无问题，Windows Release 构建通过。

真实 Flutter `-MultiWindow` 综合验收 **55.97 秒 PASS**：从原生栏进入 Flutter 首/尾控件后，以真实 Shift+Tab/Tab 返回新建按钮/标签，不借助 UIA 强制离开内容；runner trace 记录两次 `session-content-header-focused`，可见会话 HWND 和选中项保持。既有原生焦点/事件、按键释放后进入内容、失活取消、快捷键及三轮关闭/重连、精确断开也通过。证据：`build/native-runtime-20261128-073008-65010e03/acceptance.log`、`build/native-runtime-20261128-073008-65010e03/run-2582670129/flutter-session-tab-accessibility.json`。该专项验证本地控件边界；远端画面开启输入时 Tab 按远端语义处理。

控制开启的输入隔离已完成 dry-run 验收。新增 `tools/native-flutter-header-input.ps1`，前后 B down/up 证明输入通路正常；导航期间 host `kind=key` 数量 **2→2**，覆盖原生标签/新建按钮/内容以及 Flutter 最后一个本地控件返回标签。随后远端画面接收 Tab down/up（HID usage 43），焦点仍在内容，证明远端 Tab 没有被本地遍历吞掉。最终 `-MultiWindow -MultiWindowInput` **22.03 秒 PASS**，原 held-A 切换释放、隐藏视图指针拒绝和逐标签录制隔离同时通过。证据：`build/native-runtime-20261128-073342-1f48a4b8/run-1421081914/flutter-header-input-isolation.json`、`flutter-input-results.json`、`flutter-tab-recording-isolation.json` 及上级 `acceptance.log`。主机使用 `CHAST_NATIVE_INPUT_DRY_RUN=1`，没有调用真实远端 OS 输入注入。

桥接接入前的原生栏输入隔离验收也通过（**21.18 秒**，`build/native-runtime-20261128-072151-6f8bed02/run-3140671940/flutter-header-input-isolation.json`）；接入后基础复验 **23.21 秒 PASS**，再增加内容返回/远端 Tab 断言后得到上述最终结果。期间两次工具栏识别失败定位为 `PrintWindow` 对 Flutter GPU 内容返回空白；同一时刻 expanded 截图的内容采样，PrintWindow 仅 1 种颜色，屏幕捕获 446 种。验收保留 `*.print-window.png`，仅对目标当前前台窗口用 `DwmFlush` 后的屏幕捕获作 UI 像素断言，并复用有界工具栏状态等待。失败证据保留在 `build/native-runtime-20261128-071809-28db39d8`、`build/native-runtime-20261128-071951-0ab22320`，截图对照位于上述 `072151` 运行目录。

下一步：补强独立的 Ctrl+Tab 快捷键边界——源码复核发现单标签时 repeat 在会话数检查前被消费，旧 key-up mask 仍在主消息循环检查通常同步派发的 `WM_ACTIVATEAPP`，失活后旧释放的清理需要专门修复/回归。此次普通 Tab 导航的 `WM_ACTIVATE` 清理不等同于已修复旧快捷键路径。随后继续屏幕阅读器播报与体验；关闭辅助技术入口、11-22 历史退出根因、物理显示/音频/电源及双机仍未完成，关闭处理函数未改。以下同日较早的 C03 记录保留各阶段当时的范围，最新焦点桥接/输入隔离状态以上述结果为准。

2026-11-28 C03 原生标签栏 Tab 遍历：接通标签→新建按钮→选中会话内容，以及 Shift+Tab 的反向路径。只处理前台宿主中原生标签/新建按钮发出的普通 Tab，Ctrl/Alt 组合及 Flutter 内容的 Tab 沿用原路径；按住 Tab 的重复消息不继续移动焦点。移入内容的动作延后到 Tab 和本次 Shift 均释放之后，并消费对应本地 key-up；同步 `WM_ACTIVATE` 失活会清除待转移状态，避免离开并重新进入宿主后才收到旧 key-up 时抢焦点。

Flutter Release 重建、最终多窗口综合回归 **55.90 秒 PASS**。真实按键/UIA 验证标签↔新建按钮、两方向移入同一选中会话、按键仍按住时焦点留在原生控件、普通内容 Tab 不被原生导航处理器拦截，以及持键期间 Invoke 首页→返回宿主→按钮获焦后释放时不发生陈旧转移。runner trace 精确断言 **5 个 Tab/2 个 Shift WM_KEYUP 被消费、2 次内容焦点转移**；另一次待执行转移在失活后取消。原有 UIA 名称/选中/焦点事件、方向键、Ctrl+Tab、三轮关闭/重连及精确断开通过。证据：`build/native-runtime-20261128-071335-0b69a18b/acceptance.log`、`build/native-runtime-20261128-071335-0b69a18b/run-1926373732/flutter-session-tab-accessibility.json` 与 `session-tabs.tsv`。本专项主机关闭了远端输入，只证明本地焦点/消息边界；控制开启时的 host dry-run 输入帧验收仍待。Flutter 本地控件遍历到边界后返回原生标签栏的入口尚未接通，不能称为完整键盘循环。屏幕阅读器播报、关闭辅助技术入口、11-22 历史退出根因及双机仍待，关闭路径未改。

2026-11-28 C03 标签键盘焦点修复与 UIA 事件验收：补充真实 `ElementSelected` / `AutomationFocusChanged` 订阅及方向键操作后，复现标签已获得焦点、按左箭头选中另一会话，但焦点被 `SyncVisibility`/`SetTabVisible` 强制移到 Flutter 内容的问题（修复前证据 `build/native-runtime-20261128-070258-3087c319/run-2244023319/flutter-session-tab-accessibility.json`，失败为 `Keyboard focus did not stay on session tab 0`）。现仅在原生标签持有焦点的选择路径保留焦点，显示内容仍按模型更新；其他调用沿用默认内容焦点行为。标签自绘增加焦点框，并在获焦/失焦时重绘。关闭处理函数没有修改。

Flutter Release 重建及多窗口综合验收 **50.85 秒 PASS**：UIA `Select()` 和真实左右箭头分别往返，实际会话 HWND 正确切换，方向键后的唯一焦点留在对应标签；“新建连接”按钮可通过 UIA 获焦，返回标签有焦点事件，选中变化有 `ElementSelected` 事件。监听器仅记录测试进程的标签/按钮，结束时注销；本次记录 4 个选中事件和 13 个焦点事件（允许系统重复通知，不以固定总数作为门禁）。原有快捷键、三轮关闭/重连、兄弟连接保持和精准断开同时通过。证据：`build/native-runtime-20261128-070527-40124510/acceptance.log`、`build/native-runtime-20261128-070527-40124510/run-445471249/flutter-session-tab-accessibility.json`；`flutter-session-tabs-keyboard-focus.png` 已目视确认焦点框。尚未完成普通 Tab/Shift+Tab 在原生标签、新建按钮与 Flutter 内容之间的完整遍历，也未进行真实屏幕阅读器播报、独立关闭辅助技术入口或双机验收；11-22 历史退出根因仍未定位。

2026-11-28 C03 UIA 基础操作验收：新增 `tools/native-flutter-tab-accessibility.ps1`，接入主 `-Flutter -MultiWindow` 的首次双标签阶段。通过真实 `AutomationElement` 验证两个长标题及稳定序号的完整名称、`Tab`/`TabItem` 控件类型、容器 `SelectionPattern` 与标签 `SelectionItemPattern` 的唯一选中状态；调用 `Select()` 往返，除选中索引外还比对实际可见会话 HWND，证明内容随选择切换。`新建连接` 暴露具名 `Button`/`InvokePattern`，调用后首页进入前台、两会话保留，返回容器后选中状态与原可见 HWND 一致。Flutter Release 重建成功；综合 loopback **50.74 秒 PASS**，同时通过快捷键、三轮关闭/重连、兄弟连接保持和管理台精确断开。证据：`build/native-runtime-20261128-065809-97b327b2/acceptance.log`、`build/native-runtime-20261128-065809-97b327b2/run-1013489707/flutter-session-tab-accessibility.json`。

本轮首轮探测将原生标签识别为无子项的 `Pane`，已定位为 PowerShell UIA 客户端未注册标准控件代理；显式注册 `UIAutomationClientsideProviders` 后，原有程序清单及标签实现通过。曾试验的 Common Controls v6 清单声明已撤回，不把客户端初始化问题记作产品缺陷。本轮只增加验收与可见 HWND 诊断，没有改动标签关闭路径；直接读取 `TCITEM` 的旧检查现明确称为原生 caption 检查，不能单独作为 UIA 证据。该结果仍不证明屏幕阅读器播报、焦点/事件及完整键盘遍历；自绘关闭图标尚无独立辅助技术按钮，关闭入口另待处理。11-22 历史退出根因、物理设备及双机验收仍未关闭。

2026-11-28 C03 合成显示子窗口与音频/保活隔离复验：因本机只枚举到一台 2560×1440 显示器，本轮没有改动显示拓扑；以 loopback 合成两逻辑显示器夹具连续两次运行 `-Flutter -MultiWindowDisplay`（用例 **11.60 秒、11.22 秒 PASS**）。两标签各自打开的显示子窗口随父标签显隐；断开 A 后仅 A 子窗口结束，B 子窗口仍可见、B 会话保持 streaming 且解码计数 20→142。为使标签 tooltip 自动化有意义，display/audio 专项 fixture 设置了长测试标题（短标题未被裁切时产品按设计不弹 tooltip）；display helper 另保存菜单选点及选择后窗口截图以便诊断。另运行 `-Flutter -MultiWindowAudio` **11.11 秒 PASS**：两个真实 Flutter 标签接收合成静音 Opus、测试播放器丢弃输出，逐标签静音/反向切换保持隔离且持续解码（A 35→794、B 119→628）；首断释放自身临时电源请求且兄弟仍持有，末断释放最后租约。证据：display `build/native-runtime-20261128-052301-636dc077/flutter-display-window-415474338/flutter-display-window-lifecycle.json`、`flutter-display-menu-selection-point.json`；audio `build/native-runtime-20261128-052211-53f5e817/flutter-tab-audio-2764425202/flutter-tab-audio-isolation.json`、`flutter-tab-awake-lease-isolation.json`。这些均是同机 loopback/合成媒体和逻辑显示器，不证明物理多屏、真实音频输出/麦克风或 OS 电源设备行为；双机后置。

2026-11-28 C03 快捷键释放事件消息泵验收：增加测试态 runner trace，记录快捷键对应 WM_KEYUP 在主循环内被消费的位置；loopback 脚本读取同次运行 trace 并断言实际 Ctrl+Tab / Ctrl+Shift+Tab 释放共被拦截 **Tab 2、Ctrl 2、Shift 1**，且所有记录均为 `WM_KEYUP`。这直接证明消息没有继续到 `TranslateMessage`/`DispatchMessage`，但不额外声称测量远端输入帧。自动重复合成消息仍确认不触发第二次切换。Release `session_tab_model` CTest **1/1 PASS**；Flutter Release `-MultiWindow` **50.81 秒 PASS**，含三轮关闭/重连、兄弟连接保持和精准断开。最终证据 `build/native-runtime-20261128-050943-1987f6a4/acceptance.log`、`build/native-runtime-20261128-050943-1987f6a4/run-440958544/flutter-session-tab-keyboard-navigation.json` 与 `session-tabs.tsv`。双机、屏幕阅读器/完整 UIA、物理显示矩阵仍未验证；11-22 历史退出根因仍未定位，关闭流程未改。

2026-11-28 C03 键盘导航边界补强与 Release 复验：快捷键处理拦截 Ctrl+Tab 自动重复，不会按住时连续循环；成功切换后抑制 Tab/Ctrl/Shift 的对应 key-up，避免释放事件落入新选中的会话；应用失焦或释放目标不再属于标签宿主时清除待抑制状态，防止陈旧标记影响后续输入。`tools/native-flutter-home-connect.ps1` 在真实 Ctrl+Tab 操作后向宿主投递带 previous-state 位的合成 `WM_KEYDOWN` repeat，确认没有第二次切换，再以真实 Ctrl+Shift+Tab 返回原标签。重建 Flutter Windows Release 成功（有既存 LNK4098/LNK4199 警告）；Release `session_tab_model` CTest **1/1 PASS**；`tools/test-native-runtime.ps1 -BuildDirectory build\root -Flutter -MultiWindow` **50.90 秒 PASS**，随后三轮关闭/重连、兄弟连接保持及管理台精确断开通过。证据 `build/native-runtime-20261128-045853-e80a13db/acceptance.log` 与 `build/native-runtime-20261128-045853-e80a13db/run-3056614658/flutter-session-tab-keyboard-navigation.json`。这是本机 loopback 的 UI 导航和合成 repeat 消息验收；自动化直接断言 repeat 不产生第二次切换，但未单独观测远端是否收到 key-up。它不代表双机远端键盘、屏幕阅读器/完整 UIA、物理显示器矩阵；11-22 历史关闭后进程退出根因仍未定位，关闭流程未改。

2026-11-28 多标签键盘切换：添加仅在当前前台根窗口属于多会话容器时生效的 `Ctrl+Tab` / `Ctrl+Shift+Tab`，沿用现有 session selection/visibility/input-deactivation 路径；单标签、主窗口及其他窗口不拦截。Release `session_tab_model` CTest **1/1 PASS**，Flutter Windows Release 构建成功。真实 Flutter Release loopback 专项 `tools/test-native-runtime.ps1 -BuildDirectory build\root -Flutter -MultiWindow` **51.05 秒 PASS**：键盘快捷键实际切换到另一连接并反向恢复，始终恰有一个会话窗口可见；随后原有三轮标签关闭/重连、兄弟连接保持和管理台精确断开通过。记录 `build/native-runtime-20261128-044757-de7697a1/acceptance.log`，具体快捷键状态 `build/native-runtime-20261128-044757-de7697a1/run-2737493943/flutter-session-tab-keyboard-navigation.json`。这是同机 loopback 的本机 UI 导航证据，不验证双机远端键盘、屏幕阅读器/完整 UIA 导航或物理显示器矩阵；11-22 关闭后查看端退出的历史根因仍未定位，也未修改关闭处理逻辑。

2026-11-28 20 轮关闭/重连复验：在进程级 PATH 临时加入 `D:\flutter\bin` 后运行 `tools/test-native-runtime.ps1 -BuildDirectory build\root -Flutter -MultiWindow`，将 `CHAST_NATIVE_MULTIWINDOW_CLOSE_CYCLES` 设为 20。Windows Release Flutter 与原生目标重建成功；单个真实 Flutter 进程在 loopback 中完成 20/20 次关闭选中标签、确认兄弟连接持续 active、重连新会话，并以管理台精确断开收尾。`TestWindowsNativeRuntimeAcceptance` **220.94 秒 PASS**。生命周期 trace 精确记录 20 个 `close-tab-request`、20 个 `close-tab-post`、20 个 `prune-child`，40 个 `viewer-bridge-close`；没有 `window-post-quit`、`main-loop-quit/error`、宿主销毁或窗口集归零。证据 `build/native-runtime-20261128-040959-238be059/acceptance.log` 与 `build/native-runtime-20261128-040959-238be059/run-4148968436/session-tabs.tsv`。本轮未复现 2026-11-22 的进程退出，故历史根因仍未定位，不能据此关闭风险；关闭语义未改，也未做双机验收。

2026-11-28 C03 失败诊断准备复核：关闭验收失败时，Go wrapper 会把 Flutter 目标进程的 `ProcessState.ExitCode()` 与 wait 结果写入失败信息；`TestNativeProcessExitStatusIncludesCode` 使用 exit code 37 的隔离子进程验证该诊断，**PASS**。旧 11-22 运行未保存目标进程退出码，无法追溯补齐；若未来复现，可先区分正常退出码与异常退出码，再决定下一步诊断，不改变关闭路径。

2026-11-28 C03 历史 WER 归档复查：只读检查 Windows WER `ReportArchive`，仅找到两份 `chast_viewer.exe` 报告，时间为 2026-11-21 21:00:41/45（北京时间），异常码分别为 `0xc0000005`、`0xc000041d`，故障模块 `flutter_windows.dll` 偏移均为 `0x12e3a`；Report ID 与已归档的 `media-windows-38114b889de24567a7e386573008d37e/crash-events.json` 一致。该组是 11-21 已定位并修复的 `WM_GETOBJECT`/Flutter view 初始化崩溃，不是 11-22 两次标签关闭退出；11-22 时间窗没有匹配 Application/WER 事件，也没有留下 dump，因此旧故障仍缺退出码/堆栈证据。

2026-11-25 C03 WM_QUIT 来源诊断补强：`Win32Window` 现在仅在 `quit_on_close_` 为真、即即将调用 `PostQuitMessage` 时记录 `window-post-quit` 测试生命周期事件；不改变关闭行为，且 trace 仅在测试环境显式开启时写入。Windows Release Flutter loopback 3/3 轮关闭/重连通过，trace 记录 3 组 request/post/prune，未见 `window-post-quit`、消息循环退出/错误、宿主销毁或窗口集归零。验收 `build/native-runtime-20261125-221402-ddc2565a/acceptance.log`（50.99 秒），trace `build/native-runtime-20261125-221402-ddc2565a/run-740675708/session-tabs.tsv`。这只让未来经 `PostQuitMessage` 的退出来源更明确，不解释 11-22 历史进程退出，根因仍未定位。

2026-11-25 tooltip 回归根因修复与 20 轮复验：主循环在每条消息后调用 `PruneClosed()`，原实现不论是否有窗口被 prune 都会重建全部标签并隐藏 tooltip。诊断 trace 记录 6,699 次无对应子窗口移除的重建；修复后仅在 entries 实际减少时重建/同步。先 3/3 定向 loopback，再以固定 Release 构建完成 20/20 轮关闭/重连；初始及每轮重连后的真实 tooltip 标题/移出隐藏断言通过，兄弟连接保持 active，末尾精确断开通过。20 轮 trace 有 20 组 request/post/prune、142 条 runner 事件，无消息泵 quit/error、宿主销毁或窗口集归零；验收 `build/native-runtime-20261125-214349-19e1a47e/acceptance.log`（220.99 秒），定位 trace `build/native-runtime-20261125-213212-645ec9cd/run-1492538567/session-tabs.tsv`。这不解释 11-22 历史进程退出根因。

2026-11-25 失败回滚回归复验：Release loopback 注入真实无效 HWND，确认 `PostMessageW` 返回错误 1400 后两标签、原选中项、唯一可见子窗口及查看端进程均保留；随后 3/3 正常关闭/重连周期通过，每轮 tooltip 正常显示/隐藏且兄弟连接 active，最后精确断开通过。证据 `build/native-runtime-20261125-214844-e6397beb/acceptance.log`（50.87 秒）。未模拟消息队列满载；历史进程退出仍未复现。

2026-11-25 20:55 融合后 C03 Release loopback：完整运行未通过。初始两标签及首次关闭/重连后的长标题 tooltip 文本/隐藏断言通过；第二轮重连后，标签 `#4` 的 tooltip 断言得到空文本（鼠标仍在 tab-control 上），用例退出 1。日志/产物：`build/native-runtime-20261125-205510-fa1339bf/run-2331120209/`。本轮包含此前新增的同步重绘代码，说明 tooltip 在重连路径仍有未解决问题；需定位 popup 生命周期/显示时序，不能放宽断言。历史标签关闭进程退出根因仍独立未定位。

2026-11-25 Release 20 轮复验：当前源码 Flutter Release loopback 完成 20/20 次“关闭选中标签→兄弟连接保持 active→重连关闭标签”，最后管理台精确断开通过。生命周期 trace 记录 20 组 `close-tab-request`、`close-tab-post`、`prune-child`，runner 共 142 条事件，未见窗口集归零、宿主销毁或消息泵退出/错误。证据 `build/native-runtime-20261125-094542-a80c0caa/run-1612339926/`。未复现 2026-11-22 进程退出故障，也未命中 Win32 投递失败分支；根因继续未定位，不据本轮压力通过关闭缺陷。

2026-11-24 23:28 长标签悬停提示自动化文本/显隐断言通过，并替换原生 tab-control tooltip 方案：owner-drawn 标签在裁切时显示深色、自动换行的完整标题与消歧尾缀；鼠标移出或宿主失焦时隐藏。loopback fixture 注入长设备名并检查提示窗口文本与 caption 相等。Windows Flutter Release 双连接验收 50.85 秒 PASS，含创建、唯一标签名、长提示、切换、三轮关闭/重连、兄弟连接保持及精确断开。**专项截图捕获不可靠：截图呈现底部工具栏而非提示文本；之后增加的 `RedrawWindow` 同步重绘改动尚未回归，故 tooltip 视觉证据仍待补。**运行记录 `build/native-runtime-20261124-232659-3bd5b908/run-2698131831/`。单机 loopback 不代表双机、屏幕阅读器或物理显示验收。

2026-11-24 21:14–21:18 压力复验：Windows Release Flutter loopback 连续 20 轮关闭选中标签/重连，兄弟连接每轮保持 active，末尾精确断开通过，耗时 221.01 秒。trace 记录 20 组关闭、子窗口销毁和 prune 事件，未见消息循环退出或窗口集归零。证据 `build/native-runtime-20261124-211412-d46dbbfa/run-983904780/`。未复现 11-22 历史进程退出，不能据此认定根因已解决。

2026-11-24 21:38 标签可辨识性改进：同名标签优先显示经校验的服务器 Host ID 末 6 位；直连、缺失 ID 或短尾冲突时退回进程内稳定标签序号。只使用公开设备标识，不展示凭据；关闭同名标签后重新计算消歧。标签名回归、Flutter 参数回归、Windows Release 构建及真实双连接/三轮关闭重连 loopback 通过（51.19 秒）。

2026-11-24 21:45 标签名端到端断言：原生 loopback helper 通过跨进程 `TCM_GETITEMW` 读取实际 tab captions，并断言创建及关闭/重连后标签数匹配且 caption 唯一。Release loopback 30.82 秒 PASS，兄弟连接持续 active，末尾精确断开通过；证据 `build/native-runtime-20261124-214529-ba6f4967/`。

2026-11-24 22:00–23:28 长标签提示迭代：早期版本保留净化后的完整标题并按宽度省略，但原生 tab-control tooltip 实际返回空文本；最终改为自绘 popup，并由真实 hover 文本、移出隐藏和截图验收替代。`TCM_GETTOOLTIPS` 仅确认控件存在，不作为提示功能验收证据。

2026-11-24 21:49 标签改动后 Flutter 全量回归：`flutter test --no-pub` 871/871 PASS，`flutter analyze --no-pub` 无问题；不替代全量 C++、硬件或双机门禁。

2026-11-24 真实 Win32 失败注入：首轮误用 `HWND(-1)`，观察到宿主 `WM_CLOSE`，未通过；改用 `0xDEADBEEF` 后，真实 `PostMessageW` 对无效 HWND 返回失败，host 回滚通过。前后标签数、窗口数、选中项不变且查看端进程存活，随后同进程 3 轮正常关闭/重连及精确断开通过。注入只覆盖无效 HWND，不模拟消息队列满载，也不解释 11-22 历史进程退出。证据 `build/native-runtime-20261124-193406-b320b956/run-243170596/`。

2026-11-23 05:42 正常关闭路径回归：失败回滚改动后再次运行 Flutter Windows Release `-MultiWindow` loopback，50.95 秒 PASS；同一进程完成 3 次关闭/重连，兄弟连接每轮保持 active，精确断开通过。trace `build/native-runtime-20261123-054108-fd4b2f28/run-1570086336/session-tabs.tsv` 记录 3 组 `close-tab-request`/`close-tab-post`/`prune-child`。累计 49 个历史问题后的关闭周期通过；未注入失败分支，旧故障根因仍未知。

2026-11-23 关闭失败回滚补充：若子窗口仍有效但 `PostMessage(WM_CLOSE)` 失败，host 现在恢复 closing 标记前的选中标签及可见状态；失效 HWND 保留给 prune 清理。模型 Release CTest 1/1、Flutter Windows runner Release 构建通过。2026-11-24 已补无效 HWND 的真实 Win32 失败注入并验证 host 集成回滚，但 12:05/12:08 历史进程退出原因仍未定位，不能据此判定 C03 整体关闭冲突解决。详情见[审核修复记录](review-fixes-2026-11-21.md)。

2026-11-23 05:24 十轮压力复验：`CHAST_NATIVE_MULTIWINDOW_CLOSE_CYCLES=10`，在一个真实 Flutter 进程中连续关闭/重连选中标签 10 次，兄弟连接保持活动，末尾精确断开通过。Release loopback 120.87 秒 PASS。轨迹 `build/native-runtime-20261123-052137-c14aa6cd/run-779652209/session-tabs.tsv` 有 10 次 `close-tab-request`/`close-tab-post`/`prune-child` 和 20 次 `viewer-bridge-close`，无窗口集归零或消息泵 quit/error；累计 46 个历史失败后的周期通过，旧故障未复现，不据此认定修复。验收轮数默认 3、测试环境变量范围 1–20。详情见[审核修复记录](review-fixes-2026-11-21.md)。

2026-11-23 05:04 复验补充：修正 runner trace 的空标签/宿主销毁事件记录时机后，在 `CHAST_NATIVE_TEST_LIFECYCLE_TRACE=1` 下再次运行 `tools/test-native-runtime.ps1 -BuildDirectory build\root -Flutter -MultiWindow`，Windows Release 构建及 loopback 通过，三轮关闭/重连、兄弟连接保持及末尾精确断开均通过。轨迹 `build/native-runtime-20261123-050322-6bd81ab4/run-1018272889/session-tabs.tsv` 每轮记录 `close-tab-request`、`close-tab-post`、`viewer-bridge-close` 和 `prune-child`；未出现窗口集归零、标签归零/宿主销毁或 `GetMessage` quit/error 事件。旧进程退出未复现；新增事件不能证明根因修复，关闭失败回滚仍未验收，关闭行为未改。详情见[审核修复记录](review-fixes-2026-11-21.md)。

2026-11-22 23:48 复验补充：启用详细生命周期 trace 连续三批运行 `-MultiWindow` Release loopback，每批三轮关闭/重连、兄弟连接保持和末尾管理台精确断开均通过。三份轨迹分别位于 `build/native-runtime-20261122-234512-64332027/run-4193874309/`、`build/native-runtime-20261122-234624-b6c7a031/run-406761616/`、`build/native-runtime-20261122-234730-8cc8cf40/run-4281782606/`，各记录 3 次 `close-tab-request`/`prune-child`、6 次 `viewer-bridge-close`。累计 27 个后续关闭周期通过。12:05/12:08 两次关闭后进程退出仍未定位，未复现不等于修复，关闭失败回滚仍未验收，关闭行为未改。

2026-11-22 23:41 复验补充：随后移除详细生命周期 trace，再运行 `-MultiWindow` Release loopback，连续三轮关闭/重连、兄弟连接保持及末尾管理台精确断开全部通过。最新 trace-disabled 证据 `build/native-runtime-20261122-234008-86a4c7b9/run-674030585/session-tabs.tsv` 每轮记录 `close-tab-request`、`close-tab-post`、`prune-child`；累计 18 个后续关闭周期通过。12:05/12:08 两次关闭后进程退出仍未定位，未复现不等于修复，关闭失败回滚仍未验收，关闭行为未改。

2026-11-22 23:28 复验补充：`-MultiWindow` Release loopback 在详细生命周期 trace 开启时再连续三轮关闭/重连全部通过，最新轨迹 `build/native-runtime-20261122-232717-55f31d69/run-8867425/session-tabs.tsv` 每轮均记录 child `WM_CLOSE`、Dart 确认、`WM_DESTROY`/`WM_NCDESTROY` 和 `prune-child`。累计 15 个后续关闭周期通过；前置认证失败没有进入关闭流程。12:05/12:08 两次关闭后进程退出仍未定位，未复现不等于修复，关闭失败回滚仍未验收，关闭行为未改。`CHAST_NATIVE_TEST_LIFECYCLE_TRACE=1` 可启用 runner/bridge 详细事件；关闭失败时 Go 验收附带查看端退出码。证据与边界见[审核修复记录](review-fixes-2026-11-21.md)。

2026-11-22 12:08 追加：标签关闭冲突已在当前 Release 构建复现。两次运行都到达 `close-tab-request`/`close-tab-post`，随后在 15 秒断言前进程退出；12:08 失败快照无该进程顶层窗口。回查归档 TSV 发现仅有标签层请求/投递记录，没有 runner 生命周期事件，故不能判断 child 后续销毁或消息泵状态，退出信号来源仍未知。仅增加 UI 失败诊断，标签关闭实现保持未改。

2026-11-22 11:53 追加：专用 Flutter Windows Release loopback 已通过合成双逻辑显示器下的子窗口父会话生命周期验收。A/B 子窗口随父标签切换；断开 A 后 A 子窗口关闭，B 子窗口和标签保持可用，native 状态确认 A ended、B streaming 且解码持续。两个逻辑显示器映射到同一只读本机桌面捕获，不更改 Windows 显示拓扑，不代表物理多屏/DPI/热插拔验收。C01 双标签 lease 首断/末断 loopback 也已通过，真实 OS 电源行为仍待。

状态：基础实现已进入 `codex/complete-workspace-2026-11-20` 工作区。2026-11-22 Release loopback 已验证同进程双会话切换、输入释放/后台拒绝、兄弟隐藏时持续收流与录制、逐标签录制按钮状态。09:51 原生 CTest 通过合成音频下双 ViewerEngine 静音/播放隔离。10:20 专用 Release Flutter fixture 实际点击标签音量按钮，并用独立原生状态快照证明静音只作用于目标会话、切回后状态保持且两路持续解码；合成源和丢弃型播放器未打开物理输出，连续 3/3 PASS。另新增 `SessionTabVisibility` 原生回归，覆盖标签切换时子窗口所有权/可见性及 HWND 重新分配；11:53 专用 Release loopback 验证合成双逻辑显示器下显示子窗口随父标签切换，断开 A 只关闭 A 子窗口且 B 继续 streaming/解码。C01 双标签首断/末断 lease loopback 已通过。07:59 和 08:04 两次关闭测试观察到标签/会话窗口计数归零，与 07:07 通过结果冲突；关闭行为当前不判定通过，也未按约束修改关闭逻辑。物理显示/电源及真实音频验收仍待。

标签展示规则：可显示设备名相同时，仅给冲突组追加公开 Host ID 短尾号；不能安全地区分时追加稳定会话序号。新增或关闭标签会重新计算冲突组，保留标签本身的进程内 ID；唯一设备名不显示冗余标识。任何凭据、token、连接密钥都不得用于标签文案。

当前覆盖范围：

- **已有实现**：稳定 ID 标签模型及关闭邻居选择；原生容器托管每标签独立 Flutter engine/宿主窗口；提供新建和关闭按钮；选择时切换子窗口可见性；切出时调用会话输入停用路径，切入时通知 Dart 恢复当前标签状态；同名设备标签使用经校验的 Host ID 短尾号或稳定会话序号消歧。
- **已验证**：标签模型原生单测；同一真实 Flutter 进程内两条 loopback 会话的创建和切换；本机 `Ctrl+Tab` / `Ctrl+Shift+Tab` 循环导航、合成 repeat 不多切；runner trace 直接确认两次导航产生的 WM_KEYUP 在消息循环中被消费（Tab=2、Ctrl=2、Shift=1），未继续派发。08:31 回环验收证明切换输入释放、隐藏标签鼠标输入拒绝及兄弟会话隐藏时持续收流/解码/发布/录制；08:59 原生状态快照证明 A 不录制、B 正在录制且隐藏期间样本增长；09:29 录制按钮 A/B 视觉状态自动断言通过；09:51 原生双 ViewerEngine 合成音频测试通过静音状态与内存播放器输出块隔离；10:20 Release Flutter UI fixture 通过实际音量按钮操作证明静音只作用于目标会话，隐藏/切回后状态保持且两路持续解码；新增 `session_tab_visibility` 原生测试证明窗口归属、可见性切换、owner 重分配及无效 HWND 清理；11:53 Release loopback 证明合成双逻辑显示器下父子窗口切换/断开生命周期；C01 双标签首断/末断 lease loopback 通过，策略测试拒绝 ended/failed/idle 会话的迟到获取。
- **仍未验证/未完成**：标签关闭冲突曾在 12:05、12:08 两次运行中复现为 close request/post 后查看端进程退出；累计正常关闭/重连通过且 2026-11-24 的无效 HWND 失败注入证明该明确失败路径可回滚，但旧失败根因仍未定位，不能据此判定历史问题已修复；本次也未模拟消息队列满载。物理多显示器子窗口父连接关闭/重连、混合 DPI/旋转/全屏/热插拔及兄弟标签在真实硬件下不受影响仍待验证；辅助技术/完整 UIA 导航、物理电源行为仍待。合成静音音频及丢弃型播放器不证明真实音质、物理设备或语音/AEC。

## 用户行为与会话归属

查看端提供一个包含多个远端连接的窗口。新建连接增加标签，切换只改变可见连接，关闭和重连只作用于选中的连接。现有多显示器子窗口仍属于其父连接；关闭父连接必须结束其子窗口，不能影响其它连接。新建入口能回到设备列表，也保留独立窗口方式。

每条连接保留独立的 Flutter engine、`SharedViewerSession`、`ViewerEngine`、连接身份、策略快照、音频和录制状态。现有 Dart `ViewerBridge` 是静态 MethodChannel，在同一个 engine 内简单堆叠多个 `SessionPage` 会把控制发给同一个原生桥，不能作为实现方案。

优先使用原生标签容器托管独立的会话视图，复用现有每个连接独立 engine 的结构。标签是同一容器中的真实内容切换，不是已打开窗口列表或窗口置前按钮。标签名从连接的可显示设备名取得，不解析/展示 token、密码或账号密钥。

## 实现约束与未关闭验收点

1. 当前 `FlutterWindow` 的 `SetNextFrameCallback` 会显示窗口；被隐藏的标签首次出帧不能自行抢焦点或再次显示。
2. `ViewerBridge` 按窗口安装 subclass，并按当前窗口处理关闭、全屏、输入消息和文件对话框 owner。每个会话保持独立宿主 HWND，避免多个桥在同一 HWND 上用相同 subclass ID 互相覆盖。
3. `SharedViewerSession::SendInput/SendText` 当前要求 `GetForegroundWindow() == window`。托管子窗口后应验证所属顶层窗口为前台、当前会话视图可见且拥有输入焦点；仅改成同一个根窗口比较会使后台标签也能注入输入。
4. 标签切出先释放远端按键/鼠标、取消本地 IME 组合与相对鼠标锁定，并暂停该桥的键盘捕获。后台页面的轮询或迟到 `setKeyCapture` 不能重新抢走输入。切回由当前权限与页面焦点恢复捕获。
5. 当前窗口关闭先通知 Dart `windowCloseRequested`，完成停止录制、停止会话等清理后再销毁 engine。标签关闭沿用这条异步流程；容器关闭应等待全部标签结束，保持首个 VM 所属 engine 最后销毁。
6. 全屏针对容器生效，关闭/切换全屏标签有确定恢复行为；显示器子窗口仍保持各自全屏状态。标签布局与 `WM_DPICHANGED`、窗口最小尺寸一起验证；本机 Ctrl+Tab、UIA 名称/选择/调用及基础事件、左右箭头保持焦点、原生标签栏与 Flutter 本地控件间 Tab/Shift+Tab 双向遍历及释放后移入内容已通过 loopback。控制开启时普通 Tab、本地栏 Ctrl+Tab 与远端 physical/local Ctrl+Tab 输入帧隔离已通过 dry-run；真实屏幕阅读器、关闭入口和物理显示矩阵仍待。

## 实施与验收顺序

1. 提取标签集合和选中/关闭状态模型，使用稳定 ID；覆盖关闭后台标签、关闭当前标签、关闭最后标签、重复关闭及新建失败回滚。
2. 增加原生容器和会话视图托管，接入现有 `openSessionWindow`，保留独立窗口入口；标签提供设备名、关闭和新建操作及可访问名称。
3. 接入输入激活/释放和前台校验、全屏及异步关闭，补会话代次保护，不改变每个 ViewerEngine 的身份/媒体归属。
4. 原生回归证明切换先释放旧连接输入、后台标签拒绝输入、旧代次不能控制重连后的会话；Flutter 回归证明新建参数、失败回退、重连与关闭只作用于对应连接。
5. 真实 Release 运行两条隔离 loopback 连接：切换先释放旧连接输入且后台输入被拒；切换/关闭/重连 A 时 B 持续收流和录制；分别设置静音和录制，互不串用；关闭最后连接释放电源请求。多显示器子窗口绑定及父连接关闭另验。

物理混合 DPI、外部音频设备、双机/跨网验收另行记录。标签内部状态测试或两个独立窗口通过，均不能替代实际容器内切换验收。
