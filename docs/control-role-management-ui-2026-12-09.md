# Control Role 管理台、账号组绑定与回执历史

日期：2026-12-09。该交付补充 S04 的账号/设备绑定及管理台观察面，不代表整项 S04 完成。

## 行为

- 远控角色仍只限制连接能力，不授予连接权。新绑定只能指向已有远控角色和已受管设备；角色 revision 用于拒绝过期写入。
- 支持指定账号×设备与账号组×设备两种范围。账号组成员加入时，服务端在同一数据库事务登记新 subject 并刷新完整主机策略；成员加入/移除、组删除以及两类绑定的增删都会与主机策略刷新同事务提交。角色能力可含 enable 或 disable，因此不能假定移除绑定总是收窄；策略刷新失败时整项变更回滚。
- 管理 API 分别使用 `control_roles.read` 与 `control_roles.write`。新增 API 支持查询/创建/解除账号绑定及账号组绑定，以及按受管设备查询最多 500 条回执。用户名绑定由服务端解析成稳定账号 ID；回执查询不会返回签名设备密钥。
- 管理台新增“远控角色”页，可创建、编辑、删除角色，维护两类绑定，并按设备和可选 subject 查看回执版本、当前匹配状态、来源摘要与逐资源状态。
- “当前策略版本”仅表示回执 serial/revision 与服务端当前快照匹配，不证明原事务已归档，也不代替 producer 的所有恢复义务。

账号组绑定使用新增 schema v38。为兼容从 v34 直接升级、在 v35 首次物化策略的数据库，策略迁移会幂等准备组绑定表；v38 也会为现有 v37 数据库执行同一幂等 DDL。

## 验证

- `go test ./internal/account ./internal/api -run 'Test(ControlRoleAccountGroupBindingsFollowMembership|PostgresControlRoleAccountGroupBindingsFollowMembership|ControlRoleBindingHTTPManagementAndPermissions|ControlRoleHTTPPermissionsAreIndependentAndUnscoped|ControlRoleReceiptDeviceSignatureAndOriginalState)' -count=1` 通过；包含 SQLite/PostgreSQL 账号组动态求值、成员变更、绑定权限和回执历史。
- 最终 `go test ./...` 全部通过；其中 account 47.734 秒、API 78.080 秒、agent 141.518 秒，所有其他服务命令和内部包也通过。
- `node --check server/internal/webadmin/assets/app.js` 通过；`git diff --check` 通过。

尚未执行真实浏览器 UI 自动化、Flutter 客户端回执展示或真实 SCM/SYSTEM/跨 SID 验收。服务端确认与原 journal 的原子关联、确认后的受控归档/压缩、其他 native resource 的恢复和 CFO6 全局 source/effect 裁决仍未完成。
