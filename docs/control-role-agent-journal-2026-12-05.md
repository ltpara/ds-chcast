# S04：agent 验签、持久恢复与原生通知

本页保留 agent/journal 阶段的范围和产物。后续角色事件、跨实例补发和完整实际服务端→agent→原生会话联测已完成，当前状态及新候选见 [事件与原生链路阶段](control-role-events-native-2026-12-05.md)；下文“仍待”按本阶段当时理解。

日期：2026-12-05；基线 `d47d584` 加当前工作区，账号 schema 保持 **v35**。承接 [服务端持久策略与注册投递](control-role-policy-delivery-2026-12-05.md)。本阶段接入 agent 接收/验签、受保护的 journal、主机独立验签与通知接口；绑定激活、完整原生会话链路及签名应用/清理回执仍待，不表示完整 S04 已交付。

## 信任与完整快照

agent 的 `HostConfig.AccessIssuer/AccessKeys` 和 CLI `--access-issuer` / 可重复 `--access-pin kid:public-key` 使用管理员配置的访问票据公钥，与原生主机一致最多九个（主 pin 加八个轮换 pin）。原生主机将现有主 pin 和轮换 pin 传给子进程，不从注册回复学习角色信任密钥，也不把发布签名或 rendezvous 公钥当作同一个角色配置。

（审查修正）两侧对 pin 的接受规则一致：kid/公钥去除首尾空白；同一 kid 重复且公钥相同视为一个 pin，公钥不同为配置错误。原生 `tunnel.cc` 只传递完整、已去空白、已去重的 pin（重复 kid 按原生规则保留最后一个），跳过只配置一半的主 pin，没有可用 pin 时不传 `--access-issuer`。agent 侧任何信任配置错误（issuer 缺失、无 pin、超过九个、kid 冲突、公钥无效）只记录警告并关闭控制策略投递，不再使 chast-tunnel 退出；原生主机仍独立验签，在收到有效策略前拒绝 v2 票据。

Go `ControlPolicyGuard` 接收已验签的完整 CRP1，拒绝回退、同序列内容冲突、部署/主机错配和省略已知主体的撤销记录。base64url 必须规范编码；拒绝签名错误、未知 key、错误主机或不规范编码均不推进持久高水位。时间戳变化但 key/serial/主体内容相同的重新签名保留原已验证字节；轮换到不同受信 key 时更新字节。

普通设备策略推送保留既有 `control_policy`，不能删除角色字段。完整注册回复省略已知角色快照时拒绝该更新。取消基础受管策略时，已知角色门槛继续保留；只有签名完整快照对所有主体明确 deny-all，才接受没有基础设备策略的角色状态，并保留受管标记。正式退役这个门槛仍需独立协议，目前没有通过删除文件返回本地认证的产品入口。

## journal 与恢复

文件为 `<policy-state>.control-policy` 和主机读取的 `<policy-state>`。先对签名、host ID 和序列验证，再原子保存并同步 journal，随后原子替换主机标记。高水位只来自签名 CRP1，`recorded_at_ms` 和额外 JSON `serial` 不构成授权或序列证据。状态 JSON 拒绝重复字段和缺少 managed 标记。

同一 agent 的注册/事件写入由互斥锁串行；`<policy-state>.lock` 使用 Windows 文件字节锁或 Unix flock，写入者在锁内重读 journal，另一个 agent 的旧缓存不能覆盖更高的已验证状态。锁随句柄/进程结束释放，没有仅依据旧 PID 文件判断锁是否失效。

新文件在 Windows 上设置受保护 DACL：SYSTEM、管理员和所属操作员可写，Authenticated Users 只读，供交互主机 worker 读取；没有修改调用者父目录的 ACL。Unix 文件保持 0600。

重启优先读取并验核 journal，可修复缺失、损坏、伪造或更旧的主机标记，包括 journal 已提交而主标记替换失败的中断窗口。经过验签的更高主标记可推进 journal；同序列可信冲突拒绝。journal 缺失而标记已有角色，或 journal 本身不可读/验签失败时，不将不可信序列作为恢复依据。未知/损坏 journal 的修复仍是明确的完整性恢复工作，不会自动清除它来放宽权限。

（审查修正）上述恢复失败不再拒绝启动：agent 记录错误后照常注册并应用中继/打洞/rendezvous 配置，两个文件保持原样，每次策略更新重试恢复。注册回复中的控制策略不可用（未配置/配置错误的 pin、缺少 `--policy-state`、验签失败、回退、省略已知快照）时，agent 保留已知角色状态，仍持久化基础设备策略，并单独记录警告；只有写入者锁或文件写入失败才不更新基础策略，并在下次注册时重试。未配置可信 pin 时 agent 不读写 journal，主标记中已有的 `control_policy` 字节原样保留给原生主机自行验签。journal 内容（不含 `recorded_at_ms`）与磁盘上一致时不再重写和 fsync；Windows 上替换文件遇到 chast-host 读取造成的共享冲突时，以 10–200 ms 间隔重试最多五次。事件长轮询失败或策略事件未应用时，按 1 s 起、上限 30 s 的带抖动指数退避重试，成功后复位。

这些证据覆盖 journal 保留时的恢复。所有可信本地状态一并删除或回滚、服务端恢复旧备份但主机已接受更新状态、主机 ID/issuer 更换和可信退役仍需后续协调，不能用本阶段测试宣称全部恢复场景已完成。

## 原生门槛与通知

原生 HostSecurity 在准入、续票和角色重检时，使用本机 pin 独立验签 journal 并加载高水位，然后核对主标记。全新的 HostSecurity 对象也拒绝比 journal 更旧的标记；managed=false 标记不能绕过仍存在的已知 journal。角色标记没有 journal 时拒绝。

agent 只有在主标记持久化成功后才发 `control_policy` 通知；初始通知在 CLI ready 之前被抑制时，ready 的 `device_policy.control_policy` 仍携带精确字节。tray/service worker 解码后调用主机接口，主机拒绝不匹配已保存状态的通知，并按主体修订请求关闭旧会话。基础设备策略版本变更也结束低版本会话，同版本的无关账号不会因全局角色 serial 变化而关闭。

`HostServer::apply_control_policy` 返回成功仍是验证/缓存和必要关闭请求，尚未证明输入、媒体、文件等资源全部释放。原有设备策略 ack/签名断开回执也不能替代角色应用和清理回执。管理台不据此宣称完整角色已经应用，绑定激活 HTTP 接口继续关闭。

## 验证范围

- Go 全量与 vet 通过：`go-controlrole-agent-full.log` / `go-controlrole-agent-vet.log`。最后增加伪造标记/journal 用例后的同类定向复核通过：`controlrole-agent-journal-verified-tests.log`。
- 实际 Go 服务端注册 → agent 验签 → journal/主标记持久化回归通过，覆盖精确主体与角色限制；本轮没有更改账号 DDL，不把此前 PostgreSQL 39/10 项再次计为新增验收。
- agent 回归覆盖回退/冲突/省略主体、错误主机/签名、规范编码、字段保留、缺 journal、伪造 JSON 序列、真实 marker 替换失败、重启修复、实际子进程写锁和旧 agent 缓存拒绝覆盖。
- 原生 `host_security` / `host_ticket_lease` / `host_tunnel` **3/3 通过，30.43 秒**；完整断言 `controlrole-agent-native-assertions.log`。再补 journal 伪造/数字元数据用例后，同一 `host_security` 项 **1/1 通过，7.88 秒**，断言 `controlrole-agent-journal-native-assertions.log`，不是第四个不同项目。
- 原生双账号 QUIC、审批竞态和重启用例直接使用测试签名/文件夹具；Go 注册回归单独使用真实服务端。两类证据未形成一个完整服务端→agent→原生会话测试，通知接口的接线也不能替代这项验收。
- Flutter Windows Release 构建通过，125.2 秒；Dart 产品源码没有变化，不重复报告新 Flutter 全量次数。

无诊断器的默认 Flutter 联测先在单标签快捷键边界失败（23.19 秒）：runner 追踪仅出现定向 PostMessage 重复消息，没有对应物理按下/释放，失败时未记录焦点。脚本补充“前台及可见所属 HWND 焦点”前置观察后，原精确次数/吞键/取消断言保留，默认联测 **71.25 秒通过**，包含三轮关闭/重连、兄弟标签保持、真实关闭失败回滚、快捷键/辅助功能及精确连接断开。前后证据分别为 `controlrole-agent-legacy-default-acceptance.log` 与 `controlrole-agent-legacy-focus-acceptance.log`；成功产物 `build/native-runtime-controlrole-agent-focus-20261205/run-3114266343/`。不能据此确认失败时的焦点状态，也没有定位 C03 历史退出；产品 runner/标签关闭路径未修改。

## 当前产物与剩余工作

开发候选 `build/offline-candidate-controlrole-agent-20261205/chast-0.1.0-setup.exe`，49,244,158 字节，SHA-256 `1f550dfb906ce89f532d232902fa7124330072c9cab90a6d8c7cac5c48aefbaf`。18 个嵌入文件的 allowlist、CRC 与当前 Release 输入完整字节比较通过，证据为同目录 `candidate-evidence.json`。没有实际安装、正式签名、H01 manifest 或可选驱动。

服务端单独构建 `build/code-review-2026-12-05/chast-server-controlrole-agent-v35.exe`，31,244,288 字节，SHA-256 `91dfc67510696e0ce8fcc1f545325bceb0ece74d3131fdf8807ac301403c13c6`；客户端安装包不包含服务端，未部署。Go agent 的 Unix 分支交叉构建单独记录，不代表已交付跨平台原生客户端。

下一步是角色事件与跨实例补发、完整服务端→agent→原生会话联测、实际资源释放和签名应用回执，再开放受支持主机的绑定/UI 与允许覆盖的客户端偏好。原发布私钥、A01 密码取舍、C03 历史根因和物理/双机验收维持此前未完成状态。
