# Windows RustDesk 功能差异审计（2026-12-02）

## 范围与基线

- 本项目：`D:\ds-chcast`，审计基线 `6203a61269cf5ce5ecc587e747e3ce38d7fd2262`。
- RustDesk Windows 客户端源码：`D:\rustdesk`，审计基线 `55786aaa5709ac0a450aabcf06f9d1fee3119908`。
- 仅比较 Windows 客户端及其主机功能，不把 macOS、Linux、Android、iOS 支持列为本项目缺口，也不将 RustDesk Server Pro 能力纳入比较。
- 这是源码、项目状态文档和既有自动化记录的静态对照。它不等于安装包、真实驱动/显示设备、双机网络或同硬件性能验收。

## 结论

本项目已具备较完整的 Windows 远程桌面主链路，查看端交互、文件传输和多观看者会话也已覆盖不少常用场景。相较 RustDesk，当前最值得优先处理的差异是便携高权限辅助链路尚不能正向启用，以及虚拟显示缺少可证明的设备身份精确恢复能力。其余较明确差异包括软件编码器选择面较窄、没有远程打印，以及产品明确不实现 Switch Sides。真实 Windows 环境验收和 RustDesk 同条件性能 A/B 仍是证据缺口，不能用源码存在或单机测试代替。

> **2026-12-03 证书前提修正。** 项目当前和长期都不购买公共 CA 证书。H01 不再要求 Authenticode publisher pin，改用项目自管 Ed25519 发布清单；RustDesk 自身的设备身份和更新元数据也使用 Ed25519 签名，而不是靠公共 CA 证明应用发布者。下文历史对照中出现的“真实发布证书”均不再作为 H01 前置。

## 仍存在的差异

| 优先级 | 差异 | 本项目现状 | RustDesk Windows 对照与判断 |
| --- | --- | --- | --- |
| P1 | 便携高权限辅助服务 | H01 的 helper、审批、manager 和 capture 路径已有大量接线，但项目自管 Ed25519 发布公钥/key id 尚未配置，产品 staged launch 因此 fail-closed；键鼠授权仍关闭。真实 UAC、SCM/SYSTEM、ProgramData ACL、安全桌面和崩溃恢复未验收。 | RustDesk 有可复用的 `portable_service` 路径。当前差异不只是界面或安装选项：本项目的正向产品链路尚未可用。优先配置项目发布密钥与签名清单，再进行隔离管理员环境验收；不购买公共 CA。键鼠授权需先解决输入来源隔离。见[当前状态与计划](current-status-and-next-plan-2026-11-17.md) H01。 |
| P1 | 虚拟显示驱动及精确恢复 | 当前使用 usbmmidd。其受支持接口按数量增减，现有证据不能证明能重建卸载前同一个 PnP 实例；证据不足时恢复流程保留 pending。驱动、显示器热插拔和跨重启恢复尚未实机验收。 | RustDesk Windows 源码包含 RustDesk IDD 与 Amyuni 路径，后端选择面更广。但这不证明 RustDesk 已解决跨重启稳定设备身份这一具体问题。应先决定本项目的目标后端及供应商可支持的身份/回执契约，再扩大真实设备验收。见[usbmmidd 精确输出重建复核](current-status-and-next-plan-2026-11-17.md#2026-11-30-usbmmidd-精确输出重建能力复核)及[显示后端评估](display-output-recreation-backend-assessment-2026-11-30.md)。 |
| P2 | 软件编码器覆盖 | 本项目 CPU 软件编码目前只有 VP9；H.264、HEVC、AV1 依赖可用的硬件编码后端。 | RustDesk 的 Windows 编码选择包含 VP8 等路径，能提供不同的兼容性/性能取舍。本项目主要差异是软件回退与协商选项更少；是否需要补齐应按目标机器硬件覆盖和兼容需求排序。见[`encoder.h`](../include/chast/encoder.h)、[`encoder_factory.cc`](../src/codec/encoder_factory.cc)及 RustDesk `libs/scrap/src/common/codec.rs`。 |
| P2（产品暂缓） | 远程打印 | 没有等价的端到端远程打印链路。项目已明确暂缓，等待可签名、可部署并具备回滚方案的 Windows 虚拟打印机驱动。 | RustDesk 有 `src/server/printer_service.rs` 打印服务路径。下载文件后在本机打印不等价于主机应用透明地打印到查看端。若目标客户需要该能力，应先解决驱动签名、部署和回滚，再立项实现协议及两端服务。见[远程打印决策](g19-decision-2026-11-14.md)。 |
| P2（有意排除） | Switch Sides | 当前产品决策为不实现。 | RustDesk 支持会话方向交换。本项属于产品范围选择，不是尚未接线的遗漏；只有产品目标改变时才重开决策。见[g19 决策记录](g19-decision-2026-11-14.md)。 |
| P3 | 共享地址簿密码 | 共享地址簿不携带目标主机密码；连接仍由目标主机自己的认证和审批保护。 | 这是协作便利性与产品语义差异，不应通过共享密码削弱目标端认证。本次未以 RustDesk OSS 源码确认可直接等价的共享密码语义，不能把 Pro 服务端能力混入客户端对照。项目本地地址簿已有结构导入/导出；现存限制是共享条目不保存密码，不能笼统写成地址簿完全没有导入/导出。见[`server/README.md`](../server/README.md) 地址簿限制记录。 |

### 容量和性能边界

本项目多观看者配置范围为 1–8，默认 2；控制权限由单一控制租约约束。该上限是本项目的明确容量边界，但 RustDesk 不同连接类型、版本与部署配置的可比上限并未在本次审核中建立，故不把它表述为已证实的 RustDesk 容量劣势。若产品目标要求超过 8 名同时观看者，应单独做需求和压力测试。

本次没有运行两套产品的同机 A/B。帧龄、玻璃到玻璃延迟、输入延迟、CPU/GPU 占用、弱网恢复时间和多屏表现，仍需固定机器、画面、分辨率、编码器、网络与测量方式后比较。既有本机回归只能说明本项目自身满足相应门槛。

## 已实现，不应继续列为当前功能缺口

较早的[2026-11-15 总体审计](rustdesk-overall-audit-2026-11-15.md)曾把多连接标签、视图缩放/光标倍率、触控板选项、SVG 剪贴板和剪贴板按键发送列为差异。之后的状态记录已确认查看端多连接标签及相关交互陆续实现；截至当前状态，剪贴板按键发送、触控板、SVG 和可配置快捷键均已实现。文件管理也已覆盖多共享根、目录操作、传输和续传。应以本报告、[当前状态与计划](current-status-and-next-plan-2026-11-17.md)及[多共享根记录](multi-share-roots-2026-11-10.md)为准，不直接沿用旧矩阵。

这些项目仍有真实设备、物理键盘/IME、应用间剪贴板、显示、音频、电源或长时间运行等验收项；那属于环境验收未收口，不等于功能源码缺失。查看端标签关闭后进程退出的历史问题仍未定位；最新 20 轮关闭/重连未复现，也不能据此判定根因已修复。详见当前状态文档中的 C03/C04 与 W1 记录。

## 建议的推进顺序

1. **先收口 H01。** 生成并配置项目自管 Ed25519 发布公钥/key id 与签名清单，完成隔离管理员环境下 staged launch、UAC、SCM/SYSTEM、ACL、桌面/安全桌面和失败清理验收；键鼠授权继续等待来源隔离后再开放。
2. **明确 H02 的恢复目标。** 获取后端供应商支持的稳定设备身份与操作回执契约，或决定更换/增加后端；随后验证安装、缩放、精确移除、失败恢复、重启和热插拔。没有精确身份依据时继续保留 pending。
3. **按客户需求决定功能取舍。** 先评估软件 VP8 等编码兼容需求；远程打印需先具备驱动签名和部署/回滚条件；Switch Sides 保持有意排除，除非产品范围变更。
4. **补齐协作与系统验收。** 明确共享密码的产品安全边界；按目标并发规模验证观看者容量。最后完成真实 Windows 设备验收和 RustDesk 同条件 A/B，再更新总体对齐结论。

## 可复核源码位置

- RustDesk 便携服务：`D:\rustdesk\src\portable_service`，启动入口见 `D:\rustdesk\src\core_main.rs`。
- RustDesk 虚拟显示：`D:\rustdesk\src\virtual_display_manager\rustdesk_idd`、`amyuni_idd`，入口见 `D:\rustdesk\src\core_main.rs`。
- RustDesk 编码：`D:\rustdesk\libs\scrap\src\common\codec.rs`。
- RustDesk 远程打印：`D:\rustdesk\src\server\printer_service.rs`。
- RustDesk Switch Sides：`D:\rustdesk\src\client.rs` 及 Flutter session 控制路径。
- 本项目 Windows-only 构建边界：`CMakeLists.txt`；软件编码器：`include/chast/encoder.h`、`src/codec/encoder_factory.cc`；虚拟显示生命周期：`src/host/virtual_display.cc`。
