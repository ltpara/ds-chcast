# S04：第二次及后续接收恢复

日期：2026-12-07；基线 `61760d8` 加累计未提交工作区。承接 [新接收检查点持久重建](control-role-receive-resume-history-2026-12-07.md)。本阶段实现恢复接收器再次退出后的新授权、唯一申领、实际文件重核和接续。S04/H02 整体未完成；原事务最终裁决、退役和归档继续保留，默认生产持久入口仍关闭。

## 当前实现

恢复请求携带 journal 返回的密封 `ControlCleanupReceiveResumeHistory`，以及最近参加者和原 producer 各自的实际退出观察。新许可仍需当前 v2 签票、持有证明、角色、本地认证和实际当前进程身份；磁盘中的旧票据、退出记录和数字 HANDLE 不能创建当前授权。只能选择最近代次的最新持久确认检查点；generation、runtime 和 session 必须独立，有发布尝试或已发布状态时拒绝截断恢复。

`CRQ4` 单帧 CAS 同时转移原 receiver/body/sidecar 的 fence，并锁定最近退出参加者的 64/65/66 资源。原 pending Intent、实际返回和 NotSubmitted 原样保留。已申领的旧历史仍可读取，但不能再次申领；普通 End 也拒绝修改含 fenced resource 的旧 session。一次发布确认丢失不能发出第二个所有者许可。

新只读句柄独立核对原父目录、正文身份、CRM1、实际长度和最近检查点的前缀 SHA-256，未知尾部保留。只读验证的 native 调用、哈希和最终确认均在 Intent 持久确认之后再次检查当前权限。新 verifier 的独立清理完成后，另一份 fresh ticket 和当前角色才可建立新可写 owner；该 owner 在自己的实际 writable handle 上再次核对身份和前缀，之后才能截断、接收新字节及保存检查点。

cursor 的 ordinal、offset 和 prefix digest 从密封许可取得，已经覆盖 16/18/19/20 字节的较新检查点。新的 FileReceiver 可接续完整摘要、实际 Rename 与 CRF3 确认，并独立清理自己的文件、父锚点和哈希。旧树和 sidecar 的义务继续 outstanding，不因新参加者清理完成而退休。

多代只读重建采用迭代遍历 predecessor 图、从最早到最新核对，支持 `CRQ3 → CRQ4/CRQ5 → 后续 CRQ4/CRQ5`。每代的初始 cursor 来自前代已确认检查点；源 CRL1 必须匹配前驱 CAS 的实际链点。读取侧同时要求本代 CRV1/CRV2 的退出摘要与前驱保存的实际退出输入一致。历史证据解析用于关联，不重新验签、消费旧票据或产生当前权限。

## 持久格式

- `CRV2` 在 CRV1 后增加源参加者 context、源 CRL1 摘要、原 producer 退出摘要，以及所选 ordinal/offset/prefix digest。
- `CRQ4` 保存七个 u32 长度前缀输入：CRV2、原 CCP1、ticket、最近 producer CPE1、原 producer CPE1、源 CRL1 和新 CRB2。
- `CRQ5` 保存 CRU1、ticket、CRF4、CRE4、CRV2、新 CRB2 和源 CRL1。
- `CRF4` 在原 claim/检查点/CRM1 摘要之后增加源 CRL1 摘要，再保存实际身份、长度、offset 和 prefix digest。`CRE4` 保持独立 verifier 清理终态结构。
- CFO7/CFO8、CRP3/CRK2/CRF2/CRF3/CRE3 继续绑定本代 claim。旧 CRQ2 不猜测缺失的新绑定，也不改写旧记录。

## 验证与证据

证据目录：`test-temp/review-61760d8-20261207/receive-restart/`。各批次保留独立输入、日志和结果，不累加为一次全量验证。

- `build-01.log` 成功；`tests-01.log`/`native-output-01.log` **1/1（75.79 秒）**通过，早于迭代多代重建和再次恢复的 producer 测试；输入为 `tested-inputs-01.json`。
- `build-02.log` 成功；九项 `final-tests.log`/`final-native-output.log` **8/9（349.19 秒）**，恢复项的清理后句柄数/弱引用释放组合断言一次失败；新后续恢复项本身 **89.90 秒**通过。首次失败没有输出具体计数，不能据此确定泄漏或竞态；完整记录及输入 `tested-inputs-02.json` 保留。
- 补上本代授权和前驱实际退出证据的摘要关联，并增加失败时计数/弱引用诊断，`build-03.log` 成功。`diagnostic-tests-03.log`/`diagnostic-native-output-03.log` 的恢复项 **1/1 连续三次通过，总计 111.29 秒**；原释放断言保持，首次差异尚未复现或定位。输入为 `tested-inputs-03.json`。
- 同一 build-03 的 `linkage-tests-03.log`/`linkage-native-output-03.log` **2/2（135.57 秒）**通过：新检查点重建 38.39、后续恢复 97.17 秒，无失败/跳过。包括重复实际 producer 退出，以及修正 CRU1 授权摘要后的两种退出摘要篡改拒绝。
- 同一 build-03 的 `integration-tests-03.log`/`integration-native-output-03.log` 接续、发布及可配置主机入口 **3/3（165.81 秒）**通过，无失败/跳过。产品源码在 build-03 输入冻结后没有再次修改。

精确选择分别保存在 `final-reviewed-selection.json`、`diagnostic-reviewed-selection.json`、`linkage-reviewed-selection.json`、`integration-reviewed-selection.json`；完整 allowlist 选择为 `full-reviewed-selection.json`。最终源码/文档、七个已构建二进制、五个保留产物和各独立批次输入/日志摘要已写入本阶段新的 `tested-workspace.json`，历史 manifest 不覆盖。

新增独立 CTest `control_cleanup_receive_restart`，reviewed non-destructive allowlist 为 **128 项**。测试覆盖真实多代子进程退出、最新检查点与未知尾部、缺失或错配退出证据、历史/账户/进程/代次替换、权限和实际签名角色撤销、四个 claim 发布故障点、并发唯一申领、硬链接/短文件/CRM1/较新前缀修改、验证后再次修改，以及 Intent 确认回调中的撤权。

重复恢复场景让实际再次恢复的 producer 保存 20 字节、ordinal 4 后写入未确认尾部并退出；新父进程独立核对 20 字节，再接续到 22 字节、ordinal 5，清理并重建完整多代历史。有效外层 CCJ1 链下，后代源 CRL1 篡改被拒绝；修正 CRU1 授权摘要后的最近/原 producer 退出摘要篡改仍须在前驱关联处被拒绝。

测试仅使用隔离日志/文件、实际进程与 token 查询、受控子进程、既有 TLS loopback 和 synthetic provider。没有真实 SetThreadToken、SCM/UAC、安装/部署/打包/正式签名、重启、驱动/显示、物理输入/BlockInput、真实剪贴板/OLE、壁纸或电源修改。五个先前保留产物继续保留。

## 后续工作

下一步仍是原事务和原树的可信最终裁决、退役与归档，包括发布不确定状态、旧 CRQ2、没有新检查点、claim ACK 丢失后的独立恢复路径。不得补造原 API 返回、将原 pending 改成 NotSubmitted、重复 Rename 或用新参加者 End 代替原全树处置。

完整 ClipboardStaging 树、机器 producer/受限 broker 恢复准入、其余资源身份/跨 SID/容量、签名回执/服务端确认、绑定/UI 和 H02 的全部精确重建及源事务归档继续待办；C03 最后。H01 缺真实发布证书及签名构建，不用测试签名代替。累计代码和文档未提交、未推送。
