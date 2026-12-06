# S04：原文件源读取器与主机发送接线

后续 [原进程日志写入线程阶段](control-role-store-writer-2026-12-07.md) 已将存储打开/写入/重放/关闭移出文件调用线程。本页关于模拟调用线程直接写受保护目录的描述属于当时实现；真实跨 SID 与 producer/broker 仍需后续验证和接线。

日期：2026-12-07；基线 `61760d8`，分支 `codex/complete-workspace-2026-11-20`，本阶段代码与文档尚未提交。承接 [原线程文件访问作用域](control-role-file-access-scope-2026-12-06.md)。本阶段完成原文件源、哈希、读取、访问作用域及主机发送的关联；S04/H02 整体仍未完成。

## 原文件与读取结果

新增 `FileSourceBinding` 和独立读取器日志，关联原 transfer ID、generation、最终名称、原读取器/文件 ID 与 nonce、原访问作用域准备和原调用寿命屏障。原文件仅在有效的不可变 `FileAccessScopeUse` 内打开，令牌身份与作用域路径沿用上一阶段的原观察。打开后的哈希、seek 和发送读取均使用同一实际文件句柄；直接绕过读取器日志调用 native Read/Seek 会被拒绝。

读取器在 Bind 前被原日志保留。逻辑操作分别记录 Bind、HashStart、HashChunk、HashFinish、Read、Seek、Release；native 读取证据包含原准备摘要、原 CFI1/CFR1、句柄、序号、请求范围、真实位置、实际字节数和字节摘要。结果确认丢失时不返回字节、摘要或成功偏移，关闭普通准入并协调已保存的原结果，不重新执行该次读取、seek 或哈希更新。网络背压下已经确认的读取，仍可通过另一次明确的 seek/读取继续正常发送。

持久读取器的 SHA-256 使用 OpenSSL EVP 内存上下文。每块先复制原哈希状态，在实际读取和前缀摘要成功后才提交复制状态；失败不修改原哈希，但保留可能发生的 native 游标变化。Release 释放原内存哈希与文件引用，不声称关闭了 native 文件。文件 Close 另需读取器终态和原调用屏障的持久证明；源文件从未获得删除权限。

超过 16 GiB 的原文件会被拒绝，但仍记录实际查询到的大小并完成清理。native 观察的大小上限与允许传输的大小上限分别验证，避免一个未读取的超限文件永久卡住。

## 主机与退出屏障

`HostServer` 的操作者预检查和查看端下载请求均接入保留原读取器的路径，覆盖传入令牌与默认 process 两种模式；哈希 worker 把同一读取器交给发送循环，resume 与队列背压不再重新打开路径。文件时间提示在原打开身份范围读取。正常及配置了可信 admission 的路径，都在文件句柄存续期间拒绝并行写入/改名，并在打开时检查大小上限。

`FileSendCleanup` 增加独立 `CSQ1` 原任务退出证据：原同步调用退出、实际 worker join、本地访问快照释放，以及原读取器的调用/哈希/引用释放。这个屏障不依赖 native 文件或 token 已经关闭，避免 Close 与屏障互相等待。各原资源可在连接仍活跃时退役；结束连接后，admission 继续保留它们的独立结果。构造未结束时，后台不能读取或清理正在建立的 owner；所有原资源确认完成后解除保留链中的循环引用。

格式对应：`CSB1` 为原源关联，`CSP2` 为准备，`CSI2`/`CSR2` 为逻辑意图/原结果，`CSE1` 为读取器终态，`CFO6`/`CFE6` 为 native 文件封装，`CST3` 聚合原读取器、原文件、访问作用域与恢复资源 ID/nonce。

## 本阶段修正

- 逻辑准入否决前保留规范的原尝试，使 NotSubmitted 与后续 Release 保持同一序号；外来身份或不规范操作仍拒绝。
- 读取器终态改为单调原子状态，避免持锁时误报未完成，导致 native 清理消耗了未被接纳的序号。
- 缓存结果先按原字节比较，再进行首次状态验证，避免状态已推进后拒绝相同结果的确认重试。
- 未被接纳的替代读取器不能在析构时退役原读取器日志；首次发布观察时持有原操作锁，避免与撤权清理竞态。
- 超限文件查询结果仍可编码，明确失败的 Bind 可以完成原引用和 native 清理。

## 构建与验证

最终大小边界修改后，Release 主机、文件源组件和主机测试目标重建成功。新安全入口为 `control_cleanup_source`、`control_cleanup_source_host`、`control_cleanup_source_legacy_host`，明确 allowlist 为 **119 项**。

| 批次 | 结果 | 证据 |
| --- | --- | --- |
| 七项联动：native 文件、原线程作用域、读取器、持久主机、旧主机路径、admission、普通 file_transfer | **7/7，150.57 秒**；早于最后超限大小修改 | `test-temp/review-61760d8-20261207/source-reader-final-regression-tests.log`、`source-reader-final-regression-full-output.log` |
| 最后超限大小修改后的读取器与持久主机 | **2/2，62.07 秒**，无失败/跳过 | 同目录 `source-reader-size-bound-final-tests.log`、`source-reader-size-bound-final-full-output.log` |
| 最终构建 | Release 成功 | 同目录 `source-reader-size-bound-final-build.log` |

批次不合并计数或耗时。七项批次的普通 file_transfer 有三条符号链接子检查因本机不能创建链接而跳过；没有把它们作为覆盖通过。读取器覆盖空文件、Unicode、多块真实字节/摘要、同句柄 resume、源写入/改名拒绝、替代读取器拒绝、超限稀疏文件、直接 native 操作拒绝、原 Read 在途撤权及另一 subject 的独立进展，并覆盖 Written/Published × 18 个准备/意图/结果确认边界。主机覆盖单 viewer 与共享 listener，两种访问身份的真实 QUIC resume/字节/FIN，以及两种 listener 下原 native Read 结果确认丢失后的失败和有限清理。旧路径覆盖取消、后续独立发送和不受影响的入站上传。

最终静态检查覆盖整个累积工作区：82 个新文本文件、21 份变更文档、189 个本地链接均无错误，`git diff --check` 通过。先前保留的五个二进制产物 SHA-256 均未改变；证据为同目录 `source-reader-final-static-checks.log`。本阶段没有重跑 Go/Flutter 全量测试，此前结果不能算作本轮证据。

测试仅操作隔离文件/账本和自己的 token 查询/复制/关闭；大小边界用自己的稀疏文件，未分配 16 GiB 数据。所有 SetTarget/Restore 均为合成 provider，没有执行真实 SetThreadToken；未操作显示、SCM/UAC、物理输入、OLE/剪贴板、壁纸或电源，也未打包、签名、安装或部署。

## 首次失败与证据限制

首轮构建缺少 barrier 头文件，新增测试另有混合 `auto` 声明错误，分别保留在 `source-reader-first-build.log` 和 `source-reader-tests-build.log`。首轮源测试触及 240 秒超时，连续诊断暴露终态查询的并发误判，保留在 `source-reader-first-tests.log`/`source-reader-first-full-output.log`；后续 `source-reader-atomic-final-tests.log` 仅剩清理观察的瞬时查询断言，改为等待原 runner 的实际完成。

主机首次受控测试使用会正常移除的界面记录判断完成，改为直接核对持久原资源证明；随后故障用例误用了接收失败计数，已改用 `file_send_failures`。原失败保留在 `source-reader-host-first-ctest.log`/`source-reader-host-first-full-output.log`、`source-reader-verified-tests.log`/`source-reader-verified-first-full-output.log`。

一次脱离 CTest 专用 TEMP/TMP 环境的直接主机测试启动在输出前返回 `-1073740791`（`0xC0000409`），未确定原因。上述受控 CTest 通过不表示解决了这个启动差异，历史 C03 仍按原计划排在功能工作之后。

## 剩余工作

本阶段证明的是原进程保留 owner 的协调清理及配置路径的主机接线，尚未实现跨进程重建、可信续传、逐 clipboard 列表独立退出/退役、完整 ClipboardStaging/HostServer 持久树、其余 S04 资源、长期容量/压缩、producer/broker、可信恢复/裁决、签名回执与服务端确认、绑定/UI，以及 H02 精确重建与最终归档。

本阶段当时的日志每帧会在调用线程上创建受保护的临时文件，真实模拟身份可能没有写入权限；合成身份回归没有验证这个边界。后续 [原进程日志线程阶段](control-role-store-writer-2026-12-07.md) 已移出这条调用线程写盘路径，真实跨 SID 的文件访问仍需独立环境和可信 producer/broker。默认生产持久路径继续未启用。H01 真实发布证书和签名构建仍无外部输入，不用测试签名替代。后续总范围见 [剩余工作与计划](remaining-features-and-plan-2026-12-05.md)。
