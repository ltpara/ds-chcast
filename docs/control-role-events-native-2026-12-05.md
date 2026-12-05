# S04：角色事件、跨实例补发与完整原生会话链路

本页保留事件阶段的范围和产物。后续原生清理记账已覆盖剪贴板后台调用及本地输入阻塞失败/重试，最新候选和边界见 [资源清理第一阶段](control-role-resource-cleanup-2026-12-05.md)。完整资源回执、绑定/UI 仍待。

日期：2026-12-05；基线 `d47d584` 加当前未提交工作区，账号 schema 保持 **v35**。承接 [agent journal 与原生通知](control-role-agent-journal-2026-12-05.md)。本阶段已完成角色事件投递、共享数据库下的跨服务实例补发，以及实际服务端→编译后的 agent→原生 QUIC 会话联测。实际资源释放和签名应用回执、绑定激活、客户端偏好及 UI 仍待，S04 尚未形成完整产品闭环。

## 事件协议与补发

注册回复声明 `control_events_version: 2`。agent 仅在服务端声明版本 2 且管理员配置访问票据 issuer/pins 时启用新订阅；普通 v1 订阅保持原路径。新签名域 `chast-host-events-v2` 绑定 host ID、普通事件游标、`control_serial` 和时间戳。角色游标被篡改、重复参数或 v1 签名重放到 v2 都拒绝。游标仅表示交付进度，不是主机应用或资源释放回执。

影响主机快照的写事务提交后，只唤醒 serial 实际变化的主机在本实例上的长轮询（审查修复前为全局唤醒），不增加普通事件序号。v2 长轮询在本地唤醒和每 **2 秒**的定时探测中查询数据库持久 serial；因此其他实例、直接 Store 写入或遗漏本地唤醒也能被观察。普通游标重置或领先于当前实例不会覆盖角色进度。回复发送完整独立签名 CRP1 和同一持久状态的基础设备策略，避免依赖进程内增量记录补齐撤销历史。

签名器或角色状态不可用时，回复明确标记 `control_policy_unavailable`。agent 保留已知角色状态，并继续处理独立密钥撤销事件；不把失败回复当作取消受管。角色应用失败后一秒退避再试。标记保存失败、或 journal 修复后仍需原生通知时，角色游标回到零以重取快照；只有保存成功才通知原生主机。

每主机两秒探测的数据库成本尚未经过生产容量验收；审查修复后探测不再持有 Store 互斥锁，无法投递的 serial 不会立即返回，签名快照按主机/serial/kid 短期缓存，见 [总契约审查修复](control-role-design-2026-12-05.md#审查修复绑定前提投递稳健性与审计)。普通事件 hub 和全局密钥撤销事件仍有既有进程内边界；本阶段的角色补发不能代表 O01 的共享限流、录制租约或全部活动指令协调已完成。

## 完整原生会话验收

`TestWindowsNativeControlRoleEventAcceptance` 启动真实 `chast-host.exe` tray、其编译后的 `chast-tunnel.exe` 子进程及现有 `chast-live-viewer-probe.exe` 文件会话探针。使用真实 HTTP 访问票据接口和角色编辑接口，凭据经 stdin 传给探针；未安装服务/驱动，未执行物理输入或桌面采集。

完整测试 **15.02 秒通过**，验证：

1. Alice、Bob 使用独立实际 v2 票据建立 QUIC 文件会话。
2. HTTP 角色编辑禁用 Bob 的文件能力后，Bob 在票据到期前关闭，Alice 保持连接。
3. 预先签发但从未使用的旧 Bob 票据明确因 `control role revision` 被拒绝，排除重放、容量和过期造成的假阳性。
4. 恢复 Bob 角色，等 agent 保存对应修订后，新票据成功连接，Alice 仍存活。
5. 停止本测试拥有的 host 进程树，只回退主标记、保留签名 journal；重启实际 host/agent，标记被修复，另一张未使用的旧票据仍因角色修订被拒绝。

日志：`build/code-review-2026-12-05/controlrole-events-native-acceptance.log`；进程退出 JSON 与产物：`build/native-controlrole-events-20261205/role-event-3555056106/`。停止/重启由测试主动请求，不是 C03 历史退出复现。该测试证明会话隔离、撤权和保留 journal 时的恢复；没有证明按键释放、媒体/录制终止、全部本地可信状态回退恢复或签名清理回执。

## 验证与交付

| 验证 | 结果与证据 |
| --- | --- |
| Go 全量 / vet | 通过，`go-controlrole-events-full.log` / `go-controlrole-events-vet.log` |
| API / agent / identity 定向回归 | 通过，`controlrole-events-targeted-tests.log`；无唤醒探测 2.00 秒，实际 agent 在注册刷新前收到变化 |
| 跨实例 SQLite / PostgreSQL | 独立 HTTP 实例共享数据库，解绑墓碑与新 serial 完整补发；隔离 PostgreSQL 11 顶层通过，0 失败/跳过/残留 schema |
| PostgreSQL 产物 | `build/postgres-console-20261205-184103-685c05d2/`，集群已结束，不是生产部署验收 |
| 编译后的完整原生链路 | 15.02 秒通过，见上述日志和进程产物 |
| Flutter Windows Release | 17.6 秒通过，`controlrole-events-client-build.log`；Dart 产品源码本阶段未变化 |
| 新候选 payload | 18 文件清单、CRC、逐字节 Release 比对通过，包内 agent 与原生链路输入相同 |

日志除另列目录外均在 `build/code-review-2026-12-05/`。本阶段未重复前阶段 71.25 秒的默认 v1 Flutter 联测；该历史证据不能表示事件变更后的重新验收，也不能证明 C03 根因。

新候选：`build/offline-candidate-controlrole-events-20261205/chast-0.1.0-setup.exe`，**49,250,308 字节**，SHA-256 `e0f6c33f201fd43b8f798916f0957c9e8791c9b093904f15eb57c95cd7473b7f`。独立服务端：`build/code-review-2026-12-05/chast-server-controlrole-events-v35.exe`，SHA-256 `435448db7eef28eb65a23f4aeeb058f2b7c7e0a84dee2d38ef8bab1747b6167c`；安装包不包含服务端。逐文件哈希及验证边界见候选目录 `candidate-evidence.json`。

打包首次调用因相对日志路径随脚本切换到 server 目录而中断，修正调用中的日志绝对路径后构建及 `--list` 通过；失败日志保留为 `controlrole-events-package-build.log`，成功日志为 `controlrole-events-package-build-verified.log`。未更改产品安装逻辑。

该包是显式 unsigned 开发候选，仅执行过 `--list`，未实际安装、部署或正式签名；未包含 H01 release manifest 或可选虚拟显示驱动。原发布公钥/key id 保持，未创建替代发布身份。此前 agent 阶段候选及服务端哈希按历史产物理解。

## 下一交付

先实现原生按主体的实际资源清理记账和签名回执，再实现主机支持能力与激活前置校验、绑定管理 API/UI 及允许覆盖的客户端偏好。`HostServer::apply_control_policy` 成功与 agent 投递游标都不能用作“清理完成”的证明。旧备份/全部可信状态回退、正式退役和真实双机验收仍需单独完成。总体缺口见 [功能推进台账](remaining-features-and-plan-2026-12-05.md)。
