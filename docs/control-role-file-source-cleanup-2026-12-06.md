# 文件发送源清理阶段

后续 [2026-12-07 原源读取器与主机接线阶段](control-role-source-reader-2026-12-07.md) 已关联原文件/hash/read/access，并接入传入令牌与默认 process 两条主机发送路径。最后读取器/持久主机 **2/2（62.07 秒）**通过；本页下方实现范围和测试证据保留为当时阶段记录。真实跨 SID 的受保护账本写入、默认生产持久启用及 S04/H02 整体仍待，代码/文档未提交。

本阶段继续 S04 资源清理闭环，覆盖发送端哈希线程、源文件读取及访问 token。昨日审核的 R01–R06 和今日三项复审缺陷沿用 [修复核对表](review-status-2026-12-06.md) 的独立证据；本阶段不代表全部功能或 C03 历史异常退出已经完成。

## 实现与复核

`FileReader` 使用实际 Win32 文件句柄，支持读取、重试 seek、完整文件哈希和检查关闭结果。哈希重用前先检查关闭旧 provider 并回到文件开头；取消检查覆盖读取边界，不发布部分摘要。`sha256_file` 在文件和 provider 确认关闭后才发布摘要。关闭失败有独立观察对象与重试责任，源文件不获得删除权限。

发送任务独立记录当前调用、真实 worker join、源文件/provider 关闭和访问 token 释放。结果对象持有义务和观察对象，访问 token 只由排队请求、实际 worker 和发送快照持有。取消请求或 worker 返回都不能替代实际 join；最后一份访问快照释放前仍是未完成。构造线程失败以及 worker 内部异常进入失败路径并保留关闭结果。

操作者 preflight、查看端下载请求、哈希、resume/队列压力后的读取、失败、拒绝、取消、FIN 和断开接入相同任务状态。哈希线程使用不可变路径、权限类型和访问引用，防止主任务清空 token 后后台才取快照。文件时间元数据在相同访问身份范围内读取。任务使用单调票据截止，验证通过的续票更新截止；过期时用于防止重复处理的主机截止重置不延长任务授权。

真实 QUIC 回归前复核发现，统一 `drain_file_cancel()` 先取走消息却只处理接收器，导致发送端取消被吞掉。现按接收器、保留断点、排队发送任务和当前发送任务路由，发送端失败一律结束本地上传流；无关接收取消不会再被发送循环丢弃。已失败但尚未统计的任务先完成记账，再启动下一请求。

双方共用 uint32 transfer ID 控制消息。主机分配避开现有上传/下载，并在哈希前通过 QUIC mutex 原子预留 ID；拒绝重复预留和与预留 ID 冲突的入站 offer，退役释放预留。offer 检查与登记在同一锁内，容量/ID 冲突明确回复拒绝。没有变更协议版本或 ID 编码。

按连接账本增加独立 `file_source_pending`；输入、媒体、传输和接收器完成不能覆盖源文件未完成项。最终会话统计保留全部本代任务状态，新连接不使用旧任务的完成证明。

## 验证记录

文件组件回归已通过：实际读/seek、重复哈希、读后取消、真实句柄关闭后独占打开、取消前打开失败的关闭结果、实际线程阻塞在读取边界时仍未完成、worker 返回与 join 的区分、持有访问快照和最后释放、preflight 返回及单调截止。访问 token 使用合成对象的实际引用/析构观察，不执行真实 impersonation。证据为 `build/functional-file-source-20261206-reader-tests.log`。

主机真实本机 QUIC 回归已通过：ID 1 的入站上传保持活跃，后续出站任务使用不同 ID；早期取消及 offer 后取消分别结束任务并计数；下一下载发送真实字节/FIN并确认结果；仍未完成的上传义务没有被源清理覆盖，随后原上传仍可发布；断开后保留全部源清理结果。证据为 `build/functional-file-source-20261206-host-tests.log`。早期取消的实际阶段由正常调度决定，不宣称该用例逐一确定覆盖每个阶段；受控哈希与排队 preflight 的清理边界另由文件组件验证。

新增头文件在文件组件编译时遇到 Windows `max` 宏冲突，已修正标准库调用写法并复验通过；失败日志 `build/functional-file-source-20261206-regression-build.log` 保留。预留 ID 调整的构建另遇到缺失 `<set>`，补齐后主机及全部相关 Release 目标构建通过；失败日志 `build/functional-file-source-20261206-final-build.log` 保留，最终构建为 `build/functional-file-source-20261206-verified-build.log`。这些编译问题不属于 C03 历史退出。初始、第二次构建和组件/主机回归属于阶段证据。

最终预留 ID 及失败记账调整后的 `security`、`display_subscriptions`、`host_control`、`host_ticket_lease`、`file_transfer` **5/5 通过，64.73 秒**。汇总日志为 `build/functional-file-source-20261206-verified-tests.log`，全部断言保留在 `build/functional-file-source-20261206-verified-assertions.log`。原 CTest 日志另存为 `build/functional-file-source-20261206-previous-ctest.log`。最终回归包含预留 ID 的实际 API 生命周期断言，不把中间的组件/主机通过次数累加为更多不同验收项。`git diff --check` 通过。Go/Dart 产品源码在本阶段没有修改，没有把昨天 Go/Flutter 全量测试算作本轮重跑。

## 剩余范围

clipboard staging 目录与实际后台发布/读取的协同清理、跨重启清理账本、可信解除隔离/退役、按 subject/修订/serial 签名的回执、服务端验证存储及绑定/UI 仍需完成。本阶段没有操作真实驱动、SCM、UAC、物理输入或壁纸，没有重新打包、签名、安装或部署。

已进入 OS 同步读取的调用只能在返回后响应协作式取消，本阶段不证明能够打断阻塞的 OS ReadFile。其他 A01–A03、H01/H02/H03、S05/S06、O01–O04 和全部实机/生产验收继续按 [总体功能范围](remaining-features-and-plan-2026-12-05.md) 推进。C03 历史异常退出仍排在功能工作之后。
