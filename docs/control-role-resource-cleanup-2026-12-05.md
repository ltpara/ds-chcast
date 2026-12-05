# S04：原生资源清理记账第一阶段

本页保留剪贴板/输入阻塞阶段的范围和产物。后续已接入输入线程 join、残留 HID/鼠标/触摸/笔状态、有限重试及新准入拒绝；当前产物与验证见 [输入清理阶段](control-role-input-cleanup-2026-12-05.md)。全部资源清理、持久恢复及签名回执仍待。

日期：2026-12-05；基线 `d47d584` 加当前未提交工作区，账号 schema 保持 v35。承接 [角色事件与完整原生链路](control-role-events-native-2026-12-05.md)。本阶段补充两类真实资源证据：取消后的剪贴板后台调用是否已返回，以及本地输入阻塞是否确实释放。签名应用/清理回执、绑定激活与客户端 UI 仍未开放。

## R05：释放失败不能报告为已经解除阻塞

原 `release_block_input` 和退出 guard 在调用平台释放之前使用 `exchange(false)`，即使平台返回失败也清除了内存标记，并通知查看端“已释放”。退出 guard 再调用释放时看到 false，便跳过重试。这既不能证明本地操作员已恢复输入，也不能用作清理成功回执。

现仅在平台返回成功后清除标记。撤权释放失败时，保留实际阻塞状态和失败计数，使用既有 `HostActionCode::Failed` 及失败原因回复查看端，并结束该会话；随后退出 guard 在同一拥有线程上重试。重试成功清除待清理项，仍保留之前的失败计数；持续失败保留待处理记录。没有跨线程猜测释放结果，也没有把线程退出或操作系统可能自动解除阻塞当成已经核实的成功。

原有成功释放、幂等请求、权限撤销和正常退出语义均有回归。新增失败夹具完全使用合成平台 backend，不调用真实 BlockInput、重启或锁屏。

## 剪贴板取消与后台完成

`ClipboardWorker::CancelAndObserve()` 返回按取消 generation 绑定的观察对象。Cancel 清除队列/结果并失效旧 generation；正在执行的 backend 调用可能仍被 Windows 延迟渲染或应用回调阻塞。`complete()` 只有在该旧调用已经返回，或执行器状态已经销毁时才为真。后来新 generation 的工作不能将旧取消重新变成待完成。

观察对象使用弱引用；原执行器在调用期间持有状态，不会因 endpoint 析构误报完成。调用结束后保留观察对象不会延长 callback 所持资源的生命周期。没有 join 不可中断的后台读写，也没有强制终止线程。

这项观察仅证明被取消的 backend 调用已返回。它不保证撤权前已经进入系统的写入效果被撤回，不证明 OLE 发布对象、虚拟文件读取和所有剪贴板文件资源全部恢复。

## 按连接保留的待清理项

`HostServer::resource_cleanup()` 返回当前未完成项，带不可复用的本进程 connection ID、票据 subject/角色修订，以及 `clipboard_pending`、`block_input_pending`。listener 和并发 viewer workers 共用账本。会话内取消/撤权和退出取消都记录旧调用；退出 worker 回收或新的 viewer 接入不会抹去旧记录。成功释放或 backend 返回后移除对应待清理项，正常写入清理记录时也回收已经完成的记录。

该列表是两类资源的局部证据。列表为空不能推导所有资源清理成功，调用策略接口成功、连接断开及事件 serial 都不能替代签名回执。记录目前在进程内；进程重启后不能据此证明旧进程的资源效果已经恢复。

## 回归范围

新增原生回归覆盖：

- 真实 host/viewer loopback 的撤权释放首次失败、查看端收到失败和仍阻塞状态、会话关闭及原线程退出重试成功。
- 持续失败时，真实并发 listener 在旧 worker 退出和 listener stop 后仍保存该连接的输入清理记录。
- 会话内剪贴板撤权和退出时，实际阻塞 callback 保持待清理；新查看端正常连接，旧 callback 返回后旧记录完成。
- endpoint 析构不等待阻塞 callback，取消观察仍可跟踪返回；新 generation 不影响旧结果；观察对象不保留已完成的 backend 资源。

最终弱引用/自动回收版本的 `host_control` / `clipboard_async` / `host_ticket_lease` **3/3 通过，51.02 秒**，没有失败或跳过。原生断言 `resource-cleanup-verified-native-assertions.log` 包含持续释放失败、会话内撤权及 backend 生命周期验证。第一轮同三项为 50.81 秒，扩大到全部运行时取消路径后为 51.42 秒；这些是同三项的复验，不累加不同项目。

随后对“重连是否把旧后台调用归给新连接”的疑问追加连续 750 毫秒的归属观察，同一 `host_control` 项 **15.62 秒通过**，记录仍只属于旧连接，日志 `resource-cleanup-ownership-observation-tests.log` / `resource-cleanup-ownership-observation-assertions.log`。单次观察的前一轮也通过，15.70 秒；最初探测脚本因期待失败而抛异常，真实 CTest 结果为 PASS，日志保留为 `resource-cleanup-ownership-before-proof.log`。没有把未复现的疑问写成产品缺陷，也没有为该疑问修改产品逻辑。

完整 HTTP 签票/角色编辑→编译后的 agent→原生 tray/QUIC 文件会话链路在最终产品源码上 **5.30 秒通过**；产物 `build/native-resource-cleanup-verified-20261205/role-event-448408980/`，日志 `resource-cleanup-verified-full-role-pipeline.log`。此前一轮为 5.57 秒，产物 `build/native-resource-cleanup-20261205/role-event-4056163158/`。该文件会话测试覆盖角色隔离和保留 journal 时恢复，不是输入/剪贴板清理或全部资源回执验收。测试拥有的停止/重启不是 C03 历史退出复现。

日志和完整原生断言均在 `build/code-review-2026-12-05/`；原失败日志和前阶段发行产物保留。

## 当前开发产物

最终 Flutter Windows Release **107.9 秒通过**，日志 `resource-cleanup-verified-client-build.log`。本阶段修改 C++ 产品与原生回归，没有更改 Dart 或 Go 产品源码；Go 全量/vet 和 PostgreSQL 验收仍引用前阶段结果，未将它们记成本阶段重新执行。完整 Go→原生角色链路按上文独立复验。

开发候选 `build/offline-candidate-controlrole-cleanup-20261205/chast-0.1.0-setup.exe`，**49,254,659 字节**，SHA-256 `56fa74a235fed469a6f0522651ebe54d3ecbf4734a1308612567b23a219dc9bb`。`--list`、18 个嵌入文件 allowlist/CRC/逐字节当前 Release 比对全部通过，包内 agent 与完整角色链路输入相同；范围和逐文件哈希在同目录 `candidate-evidence.json`。

单独构建的服务端 `build/code-review-2026-12-05/chast-server-controlrole-cleanup-v35.exe`，SHA-256 `435448db7eef28eb65a23f4aeeb058f2b7c7e0a84dee2d38ef8bab1747b6167c`，与事件阶段相同，因为本阶段未改变 Go 产品源码；客户端包仍不包含服务端。候选是显式 unsigned 开发模式，未实际安装、部署或正式签名，未包含 H01 manifest/可选驱动，原发布公钥/key id 保持。前阶段候选按当时产物理解。

## 后续回执必须补齐的证据

继续接入输入注入线程的实际停止/释放结果、QUIC 队列及回调的退出、媒体订阅和采集线程停止、文件哈希/上传/剪贴板文件读取结束、录制封口、helper/elevation 取消以及显示/壁纸恢复结果。共享资源只需撤销该连接的订阅，不能为了 Bob 撤权而结束 Alice 仍使用的资源。

之后建立完整的按 subject/修订/主机策略 serial 关联记录，由 agent 用设备密钥签署并由服务端校验、持久化、处理迟到及重复回执。主机离线、未知或仍有待清理项时，管理端不能显示“已应用且清理完成”。重启恢复需单独的持久证据，不能用本阶段进程内账本替代。S04 及总体修复目标继续处于推进中。
