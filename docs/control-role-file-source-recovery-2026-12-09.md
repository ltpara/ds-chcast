# CFO6 文件来源 successor 恢复

日期：2026-12-09。范围限定 Windows；这是 S04 来源恢复的阶段性 participant 交付，不代表原事务完成。

## 恢复行为

新增 `ControlCleanupFileSourceRecovery`，从当前 whole-transaction adjudication claim 的 sealed lineage 重建 CFO6 文件来源组。每个原 FileSource 按稳定的原 session、resource 和 participant role 派生 native 文件 owner 与来源组 participant；重建使用新 worker 自己打开并核验的句柄，不使用来源日志中的旧数值 HANDLE，也不重放历史 `Read`。

恢复先通过 `ControlCleanupFileAdjudication` 核验并收尾当前 native 文件 owner。随后，来源组 terminal proof 绑定 sealed CFO6 历史、关联的来源资源历史、精确原 producer `CPE1` 退出观察和 native cleanup proof。所有原来源效果均已确认时，新的来源组 participant 进入 `Verified`。若原 `Read` 等效果仍未知，则以 `Abandoned` 保存明确的未决状态；状态保持 incomplete，不伪造成功或 `NotSubmitted`，也不修改原 session 的记录。

后继 worker 从相同 sealed source 重建时，会比对前代 preparation 与 terminal proof，只允许有效原 producer 退出观察差异；可复用的 native cleanup 不再次检查文件或重复执行处置。继任 claim 仍须重新满足当前授权与 producer 退出条件。

## 验证

Windows Release 构建 `chast-control-cleanup-receive-recovery-test` 和 `chast-service` 成功。专项 `--source-successor-tests` 的两个场景通过：已确认的来源效果由第二个 successor 复用；含未知 native `Read` 结果的来源保持 `Abandoned`/pending。回归还比较两代 worker 间 `AFI1` native 文件调用数量，确认第二个 worker 没有重复检查或文件操作，并检查来源组 participant 的最终 disposition。

CTest `control_cleanup_file_adjudication` 与 `control_cleanup_source_host` **2/2 通过（112.79 秒）**，分别用时 98.38 秒和 14.39 秒。构建保留已有 MSVC `LNK4098` 默认库冲突警告；没有新增编译错误。

## 尚未覆盖

这项恢复只终结 successor 自己的来源 participant，不裁决原 root 及全部 session，不解决未知来源效果，也不代替签名回执、服务端持久确认、归档压缩或账号组绑定/UI。source namespace 的全局冲突裁决、其他资源 participant、真实 SYSTEM/SCM 与跨 SID 服务接管仍待完成；默认生产持久恢复入口继续受限。剪贴板真实第三方应用和完整 path-based staging 同链路也未由本测试覆盖。
