# S04 开发与验证记录

本轮由用户于 2026-12-07 明确要求完成 S04 开发及验证，恢复该项开发。基线为 `73161e3`，保留本会话已完成的文件哈希取消修复及其六项原生回归。旧文档中的暂停、未提交和早期组件待办均按历史记录理解。

本轮交付已整理为分支 `codex/s04-recovery-receipts-2026-12-07` 上的三个提交：`fix(transfer): make source close cancel in-flight reads`、`feat(control): reconstruct CFO6 source and directory cleanup`、`feat(server): persist signed native control-role receipts`。

## 交付范围

沿用 `unfinished-work-2026-12-07.md` 的九项 S04 工作，不将单个恢复 owner 的成功解释为原事务成功，不用旧数值 HANDLE 执行恢复，不重写原未知 API 返回值，不在缺少当前授权及实际资源证据时开放生产恢复入口。

- [ ] 原 source/reader/hash/access/线程恢复及寿命关联的完整可信重建。
- [ ] 目录完整来源、子到父清理、原借用/barrier 和逐列表终态。
- [ ] 其他原生资源的独立恢复证据及整事务最终处置。
- [ ] ClipboardStaging/HostServer 的完整生产持久树。
- [ ] 机器 producer/broker 接线，跨进程/SID、容量和再次崩溃覆盖。
- [ ] 无检查点、旧版本、未知效果及确认丢失的明确处置。
- [ ] 全部来源事务及恢复参加者终态、退役和归档约束。
- [ ] 设备签名回执、服务端验签/持久确认/幂等与离线重试。
- [ ] 账号组绑定、激活、求值来源及管理台/客户端 UI。

## 当前工作

实现 CFO6 历史读取：从同一已验证日志快照重建原文件准备、逻辑 reader、token 获取/借用、原线程作用域、独立恢复资源和寿命成员，并核对逻辑结果与原 native Intent/Result 摘要。源进程句柄仅保留为证据，不生成 token 或线程使用权限。同时重建原目录父子顺序与寿命身份：目录裁决以 `FILE_DIRECTORY_FILE` 打开句柄，并在每个原目录子项完成各自独立处置前拒绝父目录处置。

服务端新增加密签名的原生控制回执（`POST /v1/hosts/{peer}/control-role/receipt`，迁移 37）：回执绑定 subject、revision、policy serial、runtime 与来源头，按 sequence 幂等去重，旧回执保持可审计但不能激活新 revision。

提交前在本机复核：Go `go build ./...`、相关包 `go vet` 与 `go test ./internal/account ./internal/api ./internal/identity ./internal/controlrole` 全部通过；Windows Release 重建 `chast-control-cleanup-receive-recovery-test`、`chast-control-cleanup-source-test`、`chast-file-transfer-test` 后，`ctest -R "control_cleanup_file_adjudication|control_cleanup_source"` 四项与 `file_transfer` 一项全部通过（无失败/跳过）。

构建与测试记录保存在 `build-review-clean/s04-*`。各阶段独立记录，不合并重叠测试数字为全量验收。实际物理设备、管理员机器变更、双机与生产验收需有各自证据。
