# S04：按连接观察显示恢复结果

承接 [功能完成台账](functional-completion-2026-12-06.md) 和 [helper/壁纸阶段](control-role-helper-wallpaper-cleanup-2026-12-06.md)。本阶段将已有显示模式与拓扑恢复器的结果接入按连接清理账本；总体功能目标继续推进，C03 历史异常退出仍最后处理。

## 结果与所有权

`DisplayCleanupStatus` 分别记录恢复类型、恢复 ID、是否已观察、连接所有权是否释放、是否有恢复义务、API 是否仍在执行、恢复尝试次数、结果和错误。结果区分未知、确认未改变、已恢复、保留外部修改和失败。未知或仍由活跃连接持有的资源不能作为结束清理证明。

`DisplayCleanupObservation` 只保留独立的结果对象，查询不等待显示 API，不持有显示 backend、采集源或 viewer。模式恢复器继续负责原有输出身份/模式检查和串行恢复；连接离开后保留失败项，listener 后续重试将确认的结果发布到原观察对象。新模式所有者有新的结果和恢复 ID，不能继承或改变上一连接的完成证明。成功或从未应用的 Session 释放后，保留证据不会留住 backend。

拓扑恢复器在 tracked backend 释放时标记连接所有权已释放。恢复仍失败时保留恢复 backend；已离开的恢复 backend 在确认完成后先销毁，再发布最终证据。已停止 listener 也可通过原有 guardian 的非阻塞轮询获得确认结果；此轮询不执行显示写入。明确保留操作者外部布局的结果记为 `PreservedExternal`，不计为实际恢复。

主机收集每个模式所有者、虚拟隐私与临时显示管理 backend 的观察对象。结束统计新增显示结果和已观察标记；未完成项保留在原连接的账本中。输入、剪贴板、媒体、helper 或壁纸的成功不能删除显示失败项；另一连接接入或结束也不能替代原恢复结果。顺序连接清空上一连接的结果列表和已观察标记。

## 验证

- 主机和相关测试目标的 Release 构建通过：`build/functional-display-cleanup-20261206-build.log`。
- `host_display_mode_recovery`、`host_display_topology_recovery`、`host_control` **3/3 通过，79.08 秒**，0 失败/跳过：`build/functional-display-cleanup-20261206-tests.log`。
- 完整断言另存于 `build/functional-display-cleanup-20261206-assertions.log`。

新增回归覆盖失败 release 后的观察对象存活、恢复 API 在途时 200 毫秒内返回查询、真实确认后的旧结果更新、无写入时不宣称恢复、完成结果不保留 backend、新所有者与旧证明隔离、会话结束后独立显示失败记录，以及已停止 listener 收到 guardian 确认后才消除旧义务。拓扑测试同时覆盖管理与隐私、实际恢复与保留外部布局、显式恢复与离开/停止后的恢复。

所有模式、拓扑、媒体与输入边界均为合成实现；QUIC 会话和主机执行路径为真实本机连接。没有执行真实显示模式写入、显示驱动操作或物理输入。`host_control` 同时复核了原有输入、剪贴板、音频、helper/壁纸独立清理；未重复执行 Go/Flutter 全量或硬件验收。

## 尚未完成的整体要求

本阶段不提供跨重启的完整清理账本、设备签名回执、服务端回执验证/持久化或绑定/UI。恢复 ID 仍是当前 listener 内的身份，不能自行作为跨进程签名身份。显示恢复器原有的持久 journal 与 guardian 不等于全部资源的持久清理证明。

H02 的精确输出重建、adapter 映射、所有源事务的最终处置/归档和实机重启验收继续沿用总体规划；helper 失败后的可信恢复、文件/上传资源的完整清理、壁纸跨进程所有权及其余功能也仍待。当前没有重新打包或发布。
