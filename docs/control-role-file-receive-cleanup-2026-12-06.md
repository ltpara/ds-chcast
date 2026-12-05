# S04：文件接收器与取消后的临时文件清理

承接 [功能完成台账](functional-completion-2026-12-06.md)。本阶段补接收器的实际调用、文件/哈希句柄关闭、断点保留与临时文件删除证据，并修复真实 QUIC 文件取消路径；整个功能目标仍在推进，C03 历史异常退出继续最后处理。

## 接收器的清理结果

`FileCleanupStatus` 区分调用是否返回、文件及删除句柄是否关闭、SHA-256 provider 是否关闭、临时文件是否已处理、处置方式、错误和重试能力。接收器按操作串行执行，结果查询只读取独立状态；清理开始后，后续 write/finish 被拒绝，不能重新打开已完成的证明。

保留断点时先 flush 数据、关闭文件和哈希句柄，再核对 partial 的文件身份/长度与 sidecar 的大小、摘要及生成号。明确删除时核对原文件身份，使用文件句柄执行删除；失败不会伪装成成功。成功发布后的最终文件保留，sidecar 删除失败单独进入待清理状态，不能把已提交的数据上传说成失败，也不能在重试中删除最终文件。

Windows 接受删除并关闭本方句柄后，外部共享读取仍可能让文件处于等待删除状态；隔离 Win32 探针实际观察到此时路径查询返回访问拒绝。现在另外保存已提交的删除状态，重试时只观察文件系统完成，不向后来替换的对象重复发起删除。确认原临时路径不存在或已经换成不同文件对象后才完成该义务，不能把删除请求被接受当作物理清理已完成。

创建失败同样可以返回观察对象。取消在初始阶段与断点哈希/写入的有限块边界检查；主机的取消条件包括停止、断开、票据单调截止时间、权限收紧与当前 offer 是否仍有效。已经阻塞的同步 OS 调用不由本阶段强制中断，不能据此承诺固定时间内停止全部磁盘或网络文件系统调用。

SHA-256 新增显式关闭，检查 BCrypt hash 和 algorithm 两个句柄的关闭结果；失败保留句柄以便重试，不能只用对象销毁或摘要成功推导关闭完成。

## 生成号与恢复兼容

仅检查路径和文件 ID 不足以隔离传输：`CREATE_ALWAYS` 可保留文件 ID。sidecar 现在写入 v2 格式和 16 字节随机生成号，每次新接收或恢复都更新生成号，并 flush 元数据。删除过程中持有 sidecar 的读/删除句柄，阻止另一代覆盖元数据，直到本次 partial 和 sidecar 处理结束。

v1 sidecar 仍可读入并升级成 v2，已保留的数据继续从原长度恢复。旧二进制不识别 v2，不能把回退旧程序视为断点恢复兼容。网络 FileOffer/CFIL 格式未改变；本阶段没有重新打包或发布。

文件 ID 或生成号不再匹配时保留未知失败，不自动删除另一传输的文件。此类终态的可信移交/处置仍需后续持久恢复与管理入口，不能用“原对象消失”自动清除全部旧义务。

## 取消时序与主机账本

真实会话回归发现：QUIC 处理 FileCancel 时先把流标记为对端取消，host 随后先消费流错误，曾把它作为普通 I/O 错误保留断点，并丢掉明确删除请求。现在传输状态包含独立的 `peer_cancelled` 标记，取消先于数据/冲突处理；取消的未消费 offer 从队列移除，held offer 也会释放。创建和接收过程重查当前 offer，避免取消后继续创建或写入。

流错误可能先于明确的取消控制消息到达。主机保留本连接已关闭的普通接收器，晚到的 FileCancel 仍能处理原断点；如果原清理已经完成为 ResumePreserved，则为删除创建独立证据，不重开旧证明。未完成的保留义务可以在明确取消后收紧为删除。会话离开前最后消费已收到的取消，再丢弃只属于该连接的缓存。

复验还捕获了另一条实际竞态：文件数据送入发送队列不等于对端已经收到 CFIL 头，过早中止时，未识别的附属流曾被当作会话级传输故障，关闭整个连接。现在未识别的单向附属流可以独立中止，并在其 shutdown 回调中释放待分类缓冲和句柄；双向控制流的中断仍保留原有失败处理。新增私有 QUIC 探针只发送三字节头片段，确定进入未分类状态后中止，并在同一控制连接继续收发消息。晚到文件取消用例另外等待前缀实际落盘，分别覆盖已识别与未识别路径；没有删去失败日志或放宽完成断言。

主机账本增加 `file_receive_pending` 和具体接收器结果；观察对象保留必要的失败清理所有者，直到真实完成。输入、传输、显示、helper 等成功不能删除它，新连接也不能继承或移除旧连接的失败项。已有 listener tick 调度后台重试，成功才回收记录。结束统计明确标记只观察了接收器，不能把该标记解释成全部文件资源已完成。

## 验证

当前最终主机与相关 Release 目标构建通过；`security`、`file_transfer`、`host_control`、`host_ticket_lease`、`display_subscriptions` **5/5 通过，57.81 秒**，0 失败/跳过。证据为 `build/functional-file-receive-20261206-verified-build.log`、`build/functional-file-receive-20261206-verified-tests.log`、`build/functional-file-receive-20261206-verified-assertions.log`。下列中间记录按当时状态保留，不累计为额外完成项目。

- 接收器和加密基础初验 2/2 通过，3.04 秒；原日志保留在 `build/functional-file-receive-20261206-core-tests.log`。
- 主机初验发现上述取消顺序问题：`host_control` 四条新断言失败，`host_ticket_lease` 通过，证据保留在 `build/functional-file-receive-20261206-host-tests.log` 和对应 assertions 文件。没有放宽失败断言。
- 修复后的 Release 构建和 `security`、`file_transfer`、`host_control`、`host_ticket_lease` **4/4 通过，53.35 秒**：`build/functional-file-receive-20261206-final-build.log`、`build/functional-file-receive-20261206-final-tests.log`、`build/functional-file-receive-20261206-final-assertions.log`。
- 接收边界追加单调票据截止检查后，最终主机 Release 构建通过；`host_control`、`host_ticket_lease` **2/2 复核通过，50.75 秒**：`build/functional-file-receive-20261206-lease-build.log`、`build/functional-file-receive-20261206-lease-tests.log`、`build/functional-file-receive-20261206-lease-assertions.log`。这是前述四项中两项的追加验证，不累计为六个不同检查；没有重复运行 Go/Flutter 全量。
- 加入文件系统等待删除验证后，接收器用例通过，主机晚到取消用例捕获未识别流的连接关闭竞态；该轮 3/4，日志保留在 `build/functional-file-receive-20261206-filesystem-tests.log`。收紧流归属及关闭路径后，重连用例通过；新增探针中间版本因异步缓冲描述符的生命周期错误失败，修正后同一传输项通过（5.47 秒），证据在 `build/functional-file-receive-20261206-stream-current-tests.log`。这些受控回归失败不作为 C03 历史异常退出的复现。

新增回归使用真实隔离文件及 Windows 共享锁，覆盖删除受阻、允许 delete-sharing 但仍等待外部读者的文件系统完成、对象销毁后重试、成功发布后的 sidecar 失败、相同文件 ID 的新生成号、相同 nonce 的替换文件、v1 升级、取消断点哈希、关闭 provider 后重建，以及迟到删除保持旧完成证明。真实 QUIC 主机用例覆盖即时取消和流错误后的晚到取消，等待实际输入与 transport 屏障完成后才核对失败账本，并验证新连接不能清除旧义务。未识别流探针证明同一控制连接继续通信；全部三个顺序重连回合也通过。没有执行真实 SCM、UAC、驱动、物理输入或安装操作。

## 继续完成的范围

文件发送哈希线程、源文件读取/发送与访问 token 的全部清理观察、clipboard staging 目录与后台发布的协同删除仍需接入；当前接收器结果不能替代这些证据。清理账本跨重启恢复、可信解除隔离/退役、设备签名回执、服务端验证持久化、绑定/UI 和其余总体功能继续推进。
