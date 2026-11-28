# 临时分辨率恢复的目标与模式归属

日期：2026-11-28；分支：`codex/complete-workspace-2026-11-20`；工作区未提交/推送。

承接[手动选屏与关闭跟随](display-follow-selection-order-2026-11-28.md)，本轮继续 C02 的模式层。原实现以设备名保存原模式，恢复只比较宽、高、刷新率；完成恢复后仍保留旧 saved 标志，下一次修改可能恢复到旧基准。竖屏模式枚举/应用还重复交换了一次宽高。

## 实现

- 保存、列表、应用和恢复均核对设备名、adapter LUID 与旋转，读取当前模式后再核对一次；同名换显卡不能接收旧请求，也不能被恢复成旧设备模式。主机切屏和模式请求用同一 `targets()` 身份条件识别保存对象。
- 归属指纹覆盖有效 DEVMODE 字段中的位置、旋转、色深、扫描标志、固定输出方式，以及宽、高、刷新率。字段有效性变化也失效。外部更改让恢复返回 Skipped，不写系统；新显式选择可把当前外部设置作为新的恢复基准。
- 成功恢复、外部修改或无需恢复都会释放 active/saved 状态；连续修改仍保留同一次操作最初的模式。另一个目标不能直接覆盖尚未恢复的原始快照。设备暂时不可见、读取失败、驱动拒绝保留待恢复状态，可再次尝试。
- Windows `EnumDisplaySettingsExW` flags 0 返回当前方向的模式，本层直接使用像素宽高，90/270 度不再重复交换。系统写入的 dmFields 仅包含宽、高、刷新率，保留当前位置/旋转/色深；ChangeDisplaySettingsExW flags 保持 0，不写注册表。
- 应用后读取驱动实际模式，允许驱动选择附近尺寸/刷新率；如果写入后读回失败，显式向主机报告已发生 OS 写入，主机走已有回滚/采集重建/编码器失效路径再返回失败。恢复也核对实际读回，驱动返回成功但未恢复目标模式时保留恢复义务，不虚报成功。
- 已变更的目标/布局不被当作本操作的新归属；系统 API 与热插拔/人工改动仍非原子事务，检查之间的最后竞态不能靠本机模拟证明完全消除。设备名+LUID 不是跨重连永久物理面板 ID，同名同显卡、系统未暴露的面板替换仍无法可靠识别。

## 依据

微软官方文档：

- [EnumDisplaySettingsExW](https://learn.microsoft.com/en-us/windows/win32/api/winuser/nf-winuser-enumdisplaysettingsexw)：未指定 EDS_ROTATEDMODE 时只返回当前方向的模式；不请求 EDS_RAWMODE。
- [DEVMODEW](https://learn.microsoft.com/en-us/windows/win32/api/wingdi/ns-wingdi-devmodew)：dmFields 指定有效成员，显示设置中包含方向、位置与像素尺寸等字段。

## 失败基线与验证

新增 `tests/display_mode_test.cc` 直接编译生产模式层，以内存 EnumDisplaySettingsExW / ChangeDisplaySettingsExW 及显示枚举边界替身运行。测试程序不链接实际显示捕获实现，不调用实际显示写入或修改物理输出。

初次 CMake 生成因新增测试后未同步 allowlist 数量断言失败，修正 **79→80** 后构建通过；此为配置错误，不作为产品基线。首次实际测试出现 **21 条失败断言**，涉及旧基准释放、连续恢复、竖屏、外部模式/布局/显卡变化、陈旧目标、保存至应用间变化及读取时身份替换。日志 `build/display-mode-ownership-before-20261128.log`。宽高/刷新率外部修改原本就会跳过，相关失败还包含 saved 未释放，不能把全部八种外部变更都称为原先会覆盖。

首轮修复后零失败，随后补驱动近似模式、恢复未实际生效、写入后读回失败、写入期间身份/布局变化、新基准、跨目标拒绝、列表快照变化和非法尺寸/刷新率。完整详情 `build/display-mode-ownership-complete-details-20261128.log`，**零失败**；四原生目标构建通过，`build/display-mode-ownership-native-build-20261128.log`。

当前实测 **123 个 CTest 注册项 / 80 个非破坏性 allowlist 项**，新增 `display_mode` 十秒超时；本轮运行相关子集，未运行全量发布门禁。

Windows Release **37.5 秒通过**，日志 `build/display-mode-ownership-flutter-release-20261128.log`；保留既有 LNK4098/LNK4199 告警，未安装或启动服务。最终原生相关 **10/10 PASS，225.98 秒**，包括完整 host_parity（174.08 秒）、新增 display_mode（0.01 秒）、display_subscriptions、display_video 及查看端 streams/switch/list/mode/follow/topology 六项；日志 `build/display-mode-ownership-native-tests-20261128.log`。最后仅调整头文件注释，未改变通过回归的实现；最终 diff 检查通过。本轮没有新增实际窗口验收，前轮窗口结果不计作此次模式恢复的实机证明。

## 后续与边界

后续进展：本页提出的可注入系统后端及主机整链故障覆盖已在[主机模式恢复记录](host-display-mode-recovery-2026-11-28.md)推进，修复恢复失败仍切屏/订阅提交的问题，并补回滚失败重试与恢复期间目标变化。以下保留模式层切片完成时的边界，最新证据及下一项以该专题为准。

本轮不改线协议，仍为 **v82**。Dart 未改，不重复宣称本轮重新通过上轮 Flutter 198 项。模式层故障由内存替身验证；主机新增写入后回滚分支还需要后续可注入模式后端的完整生产主机时序覆盖，不能由常规窗口集成证明真实驱动故障已验收。

下一项为主机多输出切换时的模式恢复失败处理及可注入模式后端，补成功写入后的回滚/采集重建整链覆盖。物理竖屏、真实分辨率副作用与恢复、热插拔/混合 DPI、跨连接身份、虚拟驱动/隐私布局、历史关闭问题和双机仍待；C02 未整体完成。H01/账号安全保持另一台电脑的分工，不安装服务、不改 ProgramData/防火墙/系统安全设置、不向远端 OS 注入输入。
