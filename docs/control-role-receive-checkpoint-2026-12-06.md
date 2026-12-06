# S04：原接收前缀检查点

后续原链资源历史和检查点证据重建已实现，见 [2026-12-07 历史重建阶段](control-role-receive-history-2026-12-07.md)。本页为原检查点写入阶段；新 owner 申领、实际前缀重核和可信接续仍待。

日期：2026-12-06；基线 `61760d8` 加未提交工作区。承接 [原 sidecar 阶段](control-role-receive-sidecar-2026-12-06.md)。本阶段增加同一原接收器的持久前缀检查点；新连接/新代次的可信接续、跨进程重建和生产 ClipboardStaging/HostServer 接线仍待。

## 原前缀与实际 Flush

`FileReceiver::checkpoint()` 仅用于具有必需 sidecar 的 observed 接收器。在原接收操作锁内复制现有哈希状态，完成副本的前缀 SHA-256，不结束正在接收的原哈希。原 binding、检查点序号、已确认接收偏移和原前缀摘要先保存在原调用观察中；随后通过原 `IObservedFileObject` 执行 Flush，只有 native 原意图/实际结果确认后才填入原 Flush 序号。

typed 文件日志独立核对原正文的文件身份、完整准备摘要、当前位置、成功 Flush 以及精确原意图/结果摘要。receiver 日志还核对它保留的原调用观察，任何被替换的摘要、偏移、序号或 binding 均不能产生检查点确认。原检查点 intent/result 被持久保存后，第二个独立证据读取器确认该条原记录，接口才返回检查点。

同一偏移的成功调用复用已确认的原检查点，不再执行 Flush、哈希复制或写日志。后续检查点必须增加偏移及 native Flush 序号，每个原 receiver 最多 1024 条。空前缀有自己的实际 Flush 和摘要；检查点之后的普通写入继续更新原哈希，最终完整摘要仍使用下一个 receiver 日志序号。

正文原 native 准入拒绝 Read/Seek，保留原 NotSubmitted 意图并由原 owner 收尾；侧文件仍支持已有观察读取。这防止以改写正文游标的方式使原哈希与偏移脱离。原文件独立发生的写入会造成 native/receiver 偏移不一致，不能被确认为接收器的原前缀。

## 确认失败与退出

实际 Flush 前的观察、native 返回、逻辑确认和逻辑退出分别保留。任何 native 或逻辑确认丢失时，接口不返回检查点并关闭接收准入，不重试执行该 Flush。native Write/Flush/Publish 独立检查原 checkpoint 状态，包装 callback 虚报成功不能继续授权正文。

协调器仅重记已经缓存的原 native/逻辑观察；未执行逻辑确认的路径不会生成前缀确认。检查点 Flush 在途时，撤权及清理查询不等待它返回，也不能声称原调用已退出。原返回晚于撤权时继续完成原调用收尾，不能重新开放接收。

receiver 逻辑退出仍独立于原正文及 sidecar 的 HANDLE 关闭。原寿命屏障没有完成时，两份 native 文件继续保留；其后的 Delete/Close 与原父借用归还分别核对。检查点证据可供读取，但它本身不授权重连、文件接管或清理完成。

## 持久格式

- `CRK1`：带长度的完整原 receive binding、检查点 ordinal、已确认偏移、原 native Flush 序号和原前缀 SHA-256。
- `CPF1`：原正文资源/nonce、完整准备摘要、实际文件身份、当前位置、原 Flush 序号及该原 intent/result 的摘要；由实际 typed 文件日志生成。
- `CCI1` / `CCR1`：完整 `CRK1`、完整 `CPF1` 与前一条检查点 result 摘要，以及对该 intent 的确认。receiver 序号依次容纳 sidecar、各检查点和完整摘要，不再固定为 1/2。
- `CCP1`：只读原检查点确认，保存原 intent/result，不提供新对象或新连接的授权。
- `CRT3`：原 receiver 的检查点链及最后实际调用观察；仅 sidecar、没有检查点的路径仍使用 `CRT2`，原普通 observed 路径保留 `CRT1`。

## 验证

证据目录为 `test-temp/review-61760d8-20261206/`。本阶段只操作自有隔离日志、文件和合成平台 callback，没有真实剪贴板、设备、提权、打包、安装或部署。

- `receive-checkpoint-first-build.log` 的 Release 主机及 receiver/sidecar/文件树构建成功；`receive-checkpoint-boundary-build.log` 的专门检查点测试可执行文件构建成功。
- `receive-checkpoint-first-tests.log` / `receive-checkpoint-first-full-output.log`：receiver/检查点 **2/2（89.13 秒，检查点单项 89.00 秒）**通过，无失败或跳过。这批早于明确失败 Flush 和 CRT3 Retire/Verify 五条补充故障用例。
- `receive-checkpoint-final-build.log`：Release 主机及十四项相关可执行文件构建成功。最后补上述五条故障用例，`receive-checkpoint-terminal-build.log` 再次构建专门测试成功，产品实现未再改。
- `receive-checkpoint-final-tests.log` / `receive-checkpoint-final-full-output.log`：receiver、检查点、sidecar、目录、文件、原树、文件树、暂存寿命、admission、clipboard_staging、display_subscriptions、host_ticket_lease、file_transfer **13/13（310.44 秒，检查点单项 117.78 秒）**通过。仅普通 file_transfer 的 partial reparse / reparse-point / recursive reparse 三条符号链接子检查因本机不能创建链接而跳过，其余无失败/跳过。当前明确 allowlist 为 **114 项**；未执行全集合，重叠批次不累加。

`receive-checkpoint-host-tests.log` / `receive-checkpoint-host-full-output.log`：安全 allowlist 的 `control_cleanup_host`（同一个 `chast-host-control-test.exe --durable-admission`）**1/1（59.51 秒）**补验通过，无失败或跳过。普通 `host_control` 不在本次安全测试集合，没有运行；十三项批次与这项补验分别保留实际结果和耗时。

专门回归核对空前缀、多次前缀与完整摘要、同偏移不可变复用、真实 Windows 复制、不同 receiver 的独立链、五类观察替换、native/receiver 偏移分离、Read/Seek 未授权且无 API、callback 虚报确认、在途 Flush 撤权、实际失败 Flush、Written/Published 下 Flush 和逻辑确认 intent/result 的八个确认丢失组合、完整摘要确认丢失，以及 CRT3 Retire/Verify 的四个确认丢失组合。各路径检查 native 次数、输出检查点是否存在、独立正文/元数据清理及不重放原 API。

最终静态核对：`receive-checkpoint-static-checks.log` 记录 **62 个新文本文件、17 份变更文档、158 个本地链接**检查通过；五个保留构建产物 SHA-256 未改变，`git diff --check` 通过，零错误。

## 剩余范围

本阶段提供原接收器的已刷盘前缀证据，尚未实现可信接续。仍需原 reader/source/hash/access token 的持久关联、新传输/连接/代次的明确授权和原对象移交、逐暂存列表独立退出/退役及实际 ClipboardStaging/HostServer 完整持久树。

S04 其余资源的持久身份/效果、机器 producer/受限 broker、跨进程可信恢复与授权裁决、签名回执/服务端确认及压缩、绑定/UI，随后 H02 精确重建与所有源事务最终归档，均继续待完成。C03 保持最后处理；H01 仍缺真实发布证书及签名构建，不以测试签名替代。修改未提交或推送。
