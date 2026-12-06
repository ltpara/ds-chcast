# S04：新接收检查点的持久重建

后续进展：第二次及后续恢复的新授权、唯一申领、实际较新前缀重核和多代接续现已实现，见 [后续接收恢复阶段](control-role-receive-restart-2026-12-07.md)。下文保留本阶段当时的范围、计划与证据；原树最终裁决/退役/归档及 S04/H02 总体仍未完成。

日期：2026-12-07；基线 `61760d8` 加累计未提交工作区。承接 [恢复发布与可配置主机入口](control-role-receive-publication-2026-12-07.md)。本阶段补齐恢复接收器再次退出后的只读日志重建。再次恢复的新授权、唯一申领、实际文件重核及原事务裁决继续待实现；S04/H02 总体未完成，默认生产入口继续关闭。

## 持久化缺口及版本处理

此前 `CRQ2` 只保存 `CRU1`、新票据、前驱 `CRF1` 和 `CRE1`。其中新授权及新 offer 只有摘要，无法在生产进程退出后恢复 transfer/generation 的完整绑定，也不能重新核对摘要对应的实际输入。

新申领采用 `CRQ3`：保留上述四项，另外保存完整 `CRV1` 授权证据和规范 `CRB2` 新绑定。写入仍由原 HostSecurity 密封许可经过实际新票据、持有证明、角色及本地认证产生，单帧 CAS 的上下文、原三资源及前驱限制不变。不是从序列化授权重建可写实例。

旧 `CRQ2` 仍可完整重放，其原事务 fence 保留，不修改旧记录。新重建器遇到旧格式明确报告缺失完整绑定，不能为它猜测 generation 或补造授权；这类历史事务的独立裁决仍未完成。

资源历史现在复制实际申领帧的 owner、原 session/receiver/body/sidecar、前驱终态及 CAS 链点。申领记录只属于其逻辑资源 64，不再出现在正文资源 65 或 sidecar 资源 66 的操作历史中。公开只读字段不能构造申领或授予原生句柄权限。

## 重建及状态边界

`ControlCleanupReceiveResumeHistory` 只能从实际 journal 返回的不可变资源历史建立，不能由调用者构造或复制。读取完整磁盘链并在同一链点核对：

- 原 `CRP2/CRK1`、正文与 sidecar、独立父目录/借用/barrier、原 offer、原进程上下文及仍存在的 fence。
- 新申领的六项输入、`CRU1` 与实际 CAS、`CRV1` 的 owner/account/revision/ticket/offer 摘要，前驱 `CRQ1/CRF1/CRE1` 及实际独立确认、End 与验证终态。
- 正文/sidecar 的规范 `CFO8` 包装、各自原父身份/leaf/进程及 65/66 资源；原 native Open/QueryIdentity、CRM1 Read、正文前缀 Read/哈希和 `CRP3`。
- 原 Truncate、连续 Write 与一一对应的哈希更新、Query/Flush、SHA 快照及 `CRW1`。`CRK2` 的 ordinal/offset/native Flush/digest 必须对应原记录，不能用另一文件或后来游标替代。
- 完整 `CRF2`、原 Rename 的 `CRN1`、独立 `CRF3` 和 `CRE3` 参加者终态。缺失结果及原 NotSubmitted 分别保留，不把未提交意图当作 API 返回。

ordinal 从原接收器继续递增；本代检查点数量单独报告。`ordinal=0` 选择本代最新持久确认，指定 ordinal 可读取较早确认，不能将原 `CRK1` 冒充本代 `CRK2`。当前尚没有本代检查点的申领不能由这个接口建立结果。

已确认前缀、该前缀后有实际原生返回的尾部、尚缺确认的效果、完整摘要、原生发布及日志中的发布确认分别报告。选择较早 ordinal 时，尾部观察也可能包括后来已确认的检查点；选择最新 ordinal 才用于判断最新检查点之后的数据。读取本身不打开文件，磁盘当前名称、长度和前缀必须由后续独立授权的实际句柄再次核对。

持久结果已经存在但原调用者丢失 ACK 时，重建可以观察其结果；这不证明调用者当时获得了成功返回或主机发送了上传完成消息。CRE3 的调用者确认标志不能抹掉已经存在的持久证据，也不能替代实际全树处置。

票据指纹沿用现有规范化比较，允许同一 SHA-256 的大小写等表示差异；保留原签名 bytes 与摘要。解析旧票据字段只用于历史关联，不判断当前时间、重新验签或消费票据，不产生当前授权。

## 验证与证据

证据目录：`test-temp/review-61760d8-20261207/receive-resume-history/`。各批次独立，不累加成一次完整 allowlist 验证。

- `build-01.log`：首轮失败，缺 `encode_file_receive_binding` 声明和权限常量的直接头文件。`build-inputs-01.json` 保存失败输入，未执行新测试。
- 修复声明及 Read/Write 返回条件后 `build-02.log` 成功；`tests-02.log`/`native-output-02.log` **1/1（30.02 秒）**通过，尚未包含后续语义篡改用例；源码/二进制摘要见 `tested-inputs-02.json`。
- `build-03.log` 后 `tests-03.log`/`native-output-03.log` **1/1（38.19 秒）**通过，增加外层 CCJ1 校验链有效且关联返回摘要匹配时的内部拒绝用例。该批早于最后票据指纹规范化修复，输入保存在 `tested-inputs-03.json`。
- 最后 `build-04.log` 重建 Release 主机、接收恢复、原接收历史、通用历史及 journal 测试；增加实际签名大写指纹票据场景。`final-tests.log`/`final-native-output.log` 的八项定向回归 **8/8（259.78 秒）**通过：journal 1.12、通用历史 3.62、原接收历史 11.52、只读恢复 36.90、可写接续 107.00、发布 48.15、可配置主机入口 13.74、新检查点重建 37.69 秒，无失败/跳过。精确选择为 `final-reviewed-selection.json`，源码/二进制输入为 `tested-inputs-04.json`。之后产品源码没有再修改；当前源码/文档、七个已构建二进制、五个保留产物与各独立批次日志的摘要见 `tested-workspace.json`。

新独立 CTest `control_cleanup_receive_resume_history` 使用两代实际子进程：第一代保存原 13 字节检查点退出；第二代重新签票、申领、核对、截断、接续及保存新检查点后退出。父进程重新打开日志，不采用旧内存 owner。覆盖已确认 16/18/19 字节前缀、未确认尾部、CRK2 意图/结果确认丢失、原 Write 返回已持久但调用者未继续哈希、完整摘要/发布/独立清理、原 Rename 丢 ACK，以及真实活进程拒绝与退出后观察。

另外在独立受信任复制目录重建有效外层校验链，分别改变 offset、ordinal、前缀摘要、原哈希数据、CFO8 claim、native Flush 句柄、sidecar 标记及 Flush 序号，并同步对应结果摘要；读取仍拒绝。字节等价的新 writer 可独立读取，但不能采用另一 writer 的历史 seal。全程不修改原事务，不绕过普通协调器准入。

明确非破坏 allowlist 现为 **127 项**，本轮没有运行完整 allowlist 或 Go/Flutter 全量。测试只操作隔离文件/日志、实际进程身份查询和受控子进程；主机回归使用既有 TLS 身份、loopback 与 synthetic provider。没有真实 SetThreadToken、SCM/UAC、驱动/显示/重启、物理输入、真实剪贴板/OLE、壁纸或电源修改，没有打包、正式签名、安装或部署。五个此前保留产物继续保持不变。

## 后续顺序

下一步用新历史与实际第二代 producer 退出建立独立恢复许可，重新执行当前签票/持有证明/角色/本地认证和唯一持久申领，再用新原生句柄重核原父/正文/CRM1/最新已确认前缀。旧 hash/数字 HANDLE/过期 ticket 不能采用；未知尾部及可能发布的文件要分别裁决，不能填造原 NotSubmitted 或重复 Rename。

之后补原树最终裁决/退役/归档、没有新检查点或申领确认丢失的路径、完整 ClipboardStaging 树和机器 producer/受限 broker 的恢复专用准入。其余逐资源身份/跨 SID/容量、签名回执/服务端确认、绑定/UI 与 H02 全部精确重建和源事务归档继续保留；C03 最后，H01 缺真实发布证书和签名构建，不用测试签名代替。累计代码和文档未提交、未推送。
