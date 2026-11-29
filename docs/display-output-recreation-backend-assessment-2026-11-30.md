# 虚拟显示输出精确重建后端评估

日期：2026-11-30
工作分支：`codex/complete-workspace-2026-11-20`
基线 HEAD：`7398695`
范围：只读检查 USBMMIDD 与 RustDesk 虚拟显示实现；没有执行驱动命令或操作显示设备。

## 结论

目前没有找到足以证明“移除后可重新创建同一个原 PnP 输出，并跨进程/重启稳定查询”的后端契约。USBMMIDD 的现有创建接口是数量增减，不指定输出实例。RustDesk IDD 提供按 ConnectorIndex 插入/拔出和设模式的更细粒度接口，是值得单独评估的替代技术路线；但公开契约和当前实现证据仍未证明输出的 PnP instance ID、monitor device-interface path 与 ContainerId 在重建后保持稳定。因此本结论不是断言驱动绝对做不到，而是：**尚无可用于自动补偿的精确身份恢复证据**。

故当前应继续让缺少原输出的补偿事务保持 pending；不能按数量、枚举顺序或“新建输出可用”替代原实例身份，也不能因此推进 CCO1 活动恢复或完整回滚结论。

## 源码证据

### 本地 RustDesk 对照树

本机 `D:\rustdesk-ref` 位于 `master`，当前 HEAD 为 `7423dced37845c48093b6f71bd82e4a16cc8c79d`，提交日期 **2026-08-22**。其 `src/virtual_display_manager.rs` 的 `amyuni_idd` 实现：

- 通过固定设备接口 GUID 和数值 IOCTL `2307084` 控制 USBMMIDD。
- 发送 4 字节命令：增加使用 `0x10`，减少使用 `0x00`。
- 成功后的可选等待只比较 monitor 数量是否变化；本地计数器也是进程内计数。
- 删除路径按循环次数调用 plug-out，不传入目标 PnP instance 或 monitor interface。

可复核位置：`D:\rustdesk-ref\src\virtual_display_manager.rs:399-406`、`:534-563`、`:677-729`。这证实该对照实现能请求数量变化，但不能作为“重建特定原输出”的证据。

### 上游 RustDesk 当前可见源码

截至本记录日期，RustDesk 上游源码同时保留 Amyuni provider，并有独立的 `rustdesk_idd` provider；当前源码的编译期 `IDD_IMPL` 仍选择 Amyuni，RustDesk IDD 是另一个实现分支。其公开 `Public.h` 定义以 `ConnectorIndex` 指定 plug-in/plug-out 与 mode update；`CtlPlugIn` 还接收 `MonitorEDID` 和 `ContainerId`。这比 USBMMIDD 的单纯数量接口更适合建立稳定逻辑槽位，但接口字段本身不等于 Windows PnP 身份持久性保证。

进一步核对了上游当前可见 `IddController.c`：`MonitorPlugIn` 对每次 plug-in 调用 `CoCreateGuid` 填充 `CtlPlugIn.ContainerId`，而 `Public.h` 的 plug-in 请求确实携带这个 GUID。故上游当前控制器不是按调用方持久化身份重建同一个 ContainerId；应用层公开函数也只接收 connector index/EDID/retry 参数。RustDesk 应用层的 connector-index→Windows device-name 关联保存在进程内 manager map；不能把它视为进程/服务重启后的持久映射。ConnectorIndex 可精确定位逻辑槽位，但这仍不证明跨移除/重建的 PnP instance 与 monitor interface 稳定。若考虑 fork，至少需把持久化 ContainerId 从 coordinator 传到 driver 请求，并持久化/重建应用层 connector 映射，再对 Windows 实际生成的实例身份做实测；只改应用端 connector index 不够。

上游 `RustDeskIddDriver` README 将该驱动标注为基于微软 Idd sample，列出 plug-in、plug-out、mode update 能力，并列有从 `DeviceIoControl` 获取 driver status code 的 TODO；没有声明跨移除/重启稳定 PnP 身份。故它应被视为候选实现/源码参考，不能直接视为已经满足本项目恢复契约的受支持后端。

上游参考：

- [RustDesk 虚拟显示 provider 实现](https://github.com/rustdesk/rustdesk/blob/master/src/virtual_display_manager.rs)
- [RustDesk IDD 控制接口定义](https://github.com/rustdesk/rustdesk/blob/master/libs/virtual_display/dylib/src/win10/Public.h)
- [RustDesk IDD Windows 控制器](https://github.com/rustdesk/rustdesk/blob/master/libs/virtual_display/dylib/src/win10/IddController.c)
- [RustDesk IDD 应用层绑定](https://github.com/rustdesk/rustdesk/blob/master/libs/virtual_display/dylib/src/win10/idd.rs)
- [RustDeskIddDriver README](https://github.com/rustdesk-org/RustDeskIddDriver/blob/main/README.md)

上述链接会随上游分支更新；实现评估应针对固定 commit 与实际发布包，而非仅针对 `master` 页面。

## 下一步建议

1. **不接入 USBMMIDD 数量 IOCTL 作为精确恢复 backend。** 它可用于普通创建/删除，但不能仅凭计数变化确认原实例回来。
2. 对 RustDesk IDD 做独立技术 spike：固定某个具体 commit/驱动包和许可证版本，先确定把持久化 ContainerId 传入 plug-in 请求所需的接口改动，再追踪 `ConnectorIndex`、ContainerId、EDID serial、monitor interface 与 PnP instance 的生成/映射。目标是确认能否由持久化逻辑身份确定性重建，而不是只做到“同一 connector 或相同数量的新屏”。
3. 在完成静态契约审查后，若实现看起来可行，再于**可回滚专用 Windows 环境**验证拔除/重建、进程退出后重开、系统重启后重开，以及 SetupAPI/CCD 映射唯一性。当前只有一台机器，且没有获准执行真实显示驱动改动；本轮不做该实验。
4. 若无法证明稳定身份，向产品确认将“已删除原输出不可自动重建”明确列为人工处置范围，还是投资自有/修改过的 IddCx backend。只有后端能力、saved registry mode 的独立处置、所有源事务 disposition 与最终目标策略均明确后，才继续固化 CCO1 schema/DAG。

## 未做事项

- 未 clone、构建、签名、安装、启动或卸载 RustDesk IDD/USBMMIDD；未运行 `deviceinstaller64.exe`。
- 未写入注册表、SCM、ProgramData、CCD 或显示模式。
- 未证明 RustDesk IDD 的 PnP instance/monitor interface 跨移除重建稳定；未执行真实单机或双机验证。
- 未更改产品 provider、补偿执行器或 CCO1；未提交/推送。
