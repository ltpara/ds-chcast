# S04：原父目录借用与持久树关系

日期：2026-12-06；基线 `61760d8` 加未提交工作区。承接 [目录阶段](control-role-directory-cleanup-2026-12-06.md)、[文件阶段](control-role-file-object-cleanup-2026-12-06.md) 和 [持久清理阶段](control-role-durable-journal-2026-12-06.md)。本阶段完成父子目录/文件的原句柄借用、独立归还记录及清理顺序；HostServer 完整持久暂存树、跨进程恢复、签名回执/UI 和 H02 仍待。

后续暂存文件寿命和原调用退出 barrier 已补，见 [暂存寿命阶段](control-role-staging-lifetime-2026-12-06.md)。Staging 在原独立退出证明持久确认后删除最终文件，含 barrier scope 使用 `CTT2`；当前 allowlist 为 110 项。本页 109 项和各验证批次为树阶段历史，后续 [命名目录阶段](control-role-named-tree-2026-12-06.md)已补指定名称组件；实际树构建器、receiver/HostServer 持久树接线仍待。

## 原句柄与所有权

原目录根持有 DELETE 且拒绝共享删除。子对象不再通过路径重开该根，而是借用同一原 HANDLE，相对它创建子目录或临时文件、打开只读源；子对象没有父根及祖先句柄的关闭权限。独立目录/文件的原路径模式保留，并继续拒绝重开已被独立原目录固定的根。

借用绑定包含不同的 lease、parent、child 资源 ID/nonce，子对象种类、原 PID/创建时间、SID/Windows session，以及父根原 HANDLE、卷号/file ID/创建时间/属性和原路径。跨 admission/scope 的父对象、别的原句柄、reparse 身份、重复 ID/nonce 或错误种类均拒绝。

父目录分别保留子计划和实际借用。注册计划但尚未调用工厂，也必须先确认原计划确实未使用；准备确认丢失则保留原借用，子对象不能执行 namespace API。父目录 Delete/CloseRoot 同时等待所有子计划已验证、实际借用已归还。正在执行子文件 API 时，父目录状态查询和关闭普通门不等待它。

子 typed journal 先核对并保存其自己持有的 native 句柄/文件系统终态，再在自身锁外归还借用。`native_verified()` 仅表示上述 native 证明，完整 `verified()` 还要求原 lease 记录已确认、借用已实际释放。子目录不能把父根原句柄或该根的重复句柄身份当作新创建对象；文件也拒绝接收父根句柄。无法确认的返回继续 pending，不以人工拼出的成功结果结案。

## 独立日志及终态

- `CLN1`：逐字段编码的原父子借用绑定。
- `CLP1`：独立逻辑借用准备，预留八条清理记录。借用不是 Windows API，不伪造 BOOL/NTSTATUS。
- `CLT1`：绑定 SHA-256、是否确实未使用、原子对象 preparation/retirement evidence 的 SHA-256。
- `CDA2`/`CFO2`：借用子目录/文件准备，加入完整原绑定；没有借用时保留 `CDA1`/`CFO1`。
- `CDE2`/`CFE2`：原 native 终态加入借用摘要；父目录另列其原子计划 ID/nonce。
- `CTT1`：含借用的原 scope 同时绑定各目录、文件、lease 和原 aggregate 退出证据；不含借用时继续使用 `CDT1`/`CFT1`。

每个文件/目录仍有原 admission 保留的独立 runner。一个原 child API 卡住时，其他树可以完成；某个 child 已完成，也不能替代同树的另一 child 或 receiver/worker/发布屏障。成功归还后清除借用 observer 闭包，释放原 parent 保留，避免已完成记录继续持有树。

## 本阶段复现并修复

1. lease 的 Retire 已 Published 但确认丢失，重读为 Retiring 后仍重复 Retire，导致归还无法继续。现在只在 Open 时提交 Retire，再核对 Verify；已 Verified 必须逐字节匹配原 `CLT1`。原子对象 Delete/Close 不重放。
2. 父目录正在执行 API 时，非阻塞 `status()` 返回 `calling=true`，但沿用了默认 `children_closed=true`。这使实际未知子写入的进程退出检查发生竞争失败。现在忙碌查询保持 `children_closed=false`；新增受控阻塞的确定性回归。
3. 借用模式的 anchors 为空，原 Create/Open 返回值的去重检查没有覆盖借来的根。现在 backend 和 typed journal 都拒绝原父句柄；目录身份查询另拒绝同一父根对象的重复句柄身份。

## 验证记录

日志位于 `test-temp/review-61760d8-20261206/`，失败及修正后的证据分别保留，批次不相加。

- `tree-borrow-first-build.log`：产品编译完成；旧 ForeignDirectory 夹具缺少新接口而编译失败。接口改为默认安全拒绝，真实借用仍需原 backend 的实现。
- `tree-borrow-boundary-build.log`：树、目录、文件和 admission 可执行文件构建成功。
- `tree-borrow-first-tests.log` / `tree-borrow-first-full-output.log`：树项失败，复现 Published lease 退役确认丢失后的重复 Retire。
- `tree-borrow-expanded-build.log` 构建成功；`tree-borrow-expanded-tests.log` / `tree-borrow-expanded-full-output.log`：树项 **1/1（27.89 秒）**通过。
- `tree-borrow-host-build.log`：Release 主机、host_control、host_ticket_lease 构建成功，随后因命令误写 display 测试目标名而失败；`tree-borrow-host-corrected-build.log` 补正确目标及 staging 测试构建成功。这是构建命令错误，产品没有因它调整。
- `tree-borrow-final-tests.log` / `tree-borrow-final-full-output.log`：目录、文件、admission 通过，树项失败，合计 **3/4（108.38 秒）**。`tree-borrow-producer-full-output.log` 明确记录原子进程返回 12，保留的未知日志及实际字节核对仍通过，定位到上述忙碌状态竞争；不是把实际退出当成已恢复。
- `tree-borrow-ownership-build.log`：忙碌观察和父对象归属修正后的 Release 主机及相关测试构建成功。`tree-borrow-ownership-tests.log` / `tree-borrow-ownership-full-output.log`：display_subscriptions、host_control、clipboard_staging、目录、文件、树、admission、host_ticket_lease **8/8（206.72 秒）**通过，完整输出没有失败或跳过。
- 最后追加原父根的真实 DuplicateHandle/身份别名用例后，`tree-borrow-final-identity-build.log` 构建成功；`tree-borrow-final-identity-tests.log` / `tree-borrow-final-identity-full-output.log`：树项 **1/1（33.17 秒）**通过，完整输出没有失败或跳过。产品代码未再修改，已通过的另外七项不重复运行；两批证据分开记录。
- `tree-static-checks.log`：43 个新增文本文件无行尾空白，11 份变更文档的 106 条本地链接全部存在，`git diff --check` 通过；五个原探针/测试产物 SHA-256 核对未变。当前明确 allowlist 枚举为 109 项，没有执行全部集合。

测试覆盖嵌套原目录/临时文件、只读源、原父 HANDLE、独立 runner、跨原绑定拒绝、未使用计划/父门关闭、子 Open 意图后关闭门、借用/子准备及 Retire/Verify 的 Written/Published 故障。隔离子进程真的通过原句柄写入后丢失返回并退出；原字节和 pending 日志保留，新 coordinator 拒绝接管。别名用例仅在隔离子进程使用合成返回，子进程退出后才删除测试目录。

## 后续范围与交付状态

暂存发布文件的独立寿命与原调用退出 barrier 已在后续阶段实现，仍须补命名子目录、实际 reader/receiver、断点/sidecar/生成号/传输关联及 HostServer 完整持久暂存树。Temporary 成功 Publish 后仍保留最终文件；父目录因此非空时继续 pending，不能通过已归还 child lease 推导可以删除最终文件。暂存删除使用新的 Staging 模式及原 barrier 证据。

默认机器 producer/受限 broker 尚未配置，生产持久路径没有启用。跨进程效果恢复和授权异常裁决、其余逐资源持久身份、签名回执/服务端确认与压缩、绑定/UI、H02 精确重建及最终归档仍未完成；H01 缺少真实发布证书和签名构建，不以测试签名代替。C03 继续最后。

当前明确 CTest allowlist 为 **109 项**，没有运行全部集合。仅操作自有隔离文件/目录、合成平台回调及本地 QUIC，没有实际驱动、物理输入、壁纸、电源、UAC/SCM 或重启操作。原五个探针/测试产物保留；源码和文档未提交、未推送，没有新打包、签名、安装或部署。
