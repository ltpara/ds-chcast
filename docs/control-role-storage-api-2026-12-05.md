# S04 Control Role：持久化与角色定义 API

日期：2026-12-05；基线 `d47d584` 加当前工作区修复，账号 schema **v34**。本阶段将已有三态求值核心接入角色/绑定存储和角色定义 CRUD。绑定激活、签票与主机撤权、管理台角色编辑入口仍未形成完整业务链路；不把角色定义保存成功显示为会话权限已生效。

## 当前交付

SQLite 与 PostgreSQL 共享 v34 的增量迁移：`control_roles` 保存名称、说明、父角色、三态设置及不透明修订；`control_role_bindings` 保存角色、稳定账号 ID、目标 peer_id、绑定 ID/修订；`control_role_state` 保存全局事务序号。父角色关系在事务中验证，删除有子角色或绑定的定义返回冲突，不能隐式删除授权链。

角色创建、编辑、删除和绑定增删首先在同一事务中更新全局序号，取得数据库写锁，再检查图、配额与 CAS，避免两个 Store/服务实例并发形成继承环或覆盖同一修订。失败事务同时回滚序号和数据。定义及绑定删除后重建都生成新的 incarnation；旧编辑/解绑请求不能误操作替代对象。

读取账号/设备角色快照时，SQLite 使用一致读事务，PostgreSQL 在第一次读取前设置 repeatable-read/read-only。绑定、父链、账号状态和角色设置属于同一快照；结果绑定稳定账号 ID、peer_id、相关角色/绑定修订及求值输出。全局序号仅用于事务/快照核对，**不作为单个账号的撤权版本**；无关角色修改不会改变该账号的作用域摘要。摘要不是签名或主机应用回执。

配额为最多 128 个角色、每账号/设备最多 64 个绑定、全库最多 8192 个绑定；父链最多 8 层。正文请求最多 16 KiB，拒绝重复/未知根字段、重复/未知能力键、非法三态、环和缺失父角色。

## HTTP 接口与权限

| 接口 | 权限 | 行为 |
| --- | --- | --- |
| `GET /v1/control-roles` | 全局 `control_roles.read` | 返回定义列表和能力目录 |
| `POST /v1/control-roles` | 全局 `control_roles.write` | 创建命名角色定义 |
| `GET /v1/control-roles/{id}` | 全局 `control_roles.read` | 读取定义与当前 revision |
| `PUT /v1/control-roles/{id}` | 全局 `control_roles.write` | 使用 if_revision 原子替换定义 |
| `DELETE /v1/control-roles/{id}?if_revision=...` | 全局 `control_roles.write` | 检查修订及依赖后删除 |

创建示例：

```json
{
  "id": "view-only",
  "name": "仅查看",
  "description": "限制远程输入，保留其他继承项",
  "parent_id": "",
  "settings": {"input": "disable"}
}
```

编辑时携带读取到的 `if_revision`。不存在返回 404，缺修订/非法请求返回 400，陈旧修订、重复 ID 或仍有依赖返回 409。HTTP 写操作按保存结果产生独立 `control_role_create/update/delete` 审计；告警代码为 `control_role_definition_changed`，不混同 Admin Role 管理权限变更或主机权限已应用。

新权限属于账号管理令牌资源族，设备令牌不能越界使用。`roles.write` 不自动授予 Control Role 管理，`control_roles.write` 也不授予 Admin Role/账号管理权限；只读和仅写权限分别验证。管理台现有权限编辑器补充这两个键的中文名称，但尚未增加完整 S04 定义/绑定编辑界面。

固定 admin 和 materialized built-in admin 目录包含新键；迁移仅在内置定义实际变化时刷新其修订。已有自定义 Admin Role 显式权限列表不自动扩权。最后全局管理者检查保留 v33 的账号/管理台治理权限集合，避免新增可选远控治理模块突然使旧命名管理员失去管理能力；新增键仍需要显式授权。回归同时验证旧管理者可维护原角色，不能移除最后一份 accounts.write，也不会自动得到新 Control Role 权限。

绑定存储接口和作用域求值已实现并回归，但**本阶段未注册绑定激活 HTTP 接口**。下一阶段需先接入一致准入/签票、相关账号的主机状态与旧票据处理、输入释放及回执，再交付 API 和管理台绑定操作；不能仅给接口加“已应用”字段代替真实执行。

## 同步发现并修复的 PostgreSQL 告警问题

较广实库验收发现原 `TestPostgresAlarmEventsFromAudit` 失败：按大写主机 ID 查询返回空结果。原 SQL 使用 `COLLATE NOCASE`，PostgreSQL 重写层会移除它，而告警表的普通 TEXT 没有大小写无关 collation，导致 SQLite/PostgreSQL 行为不一致。

主机 ID 是 ASCII，过滤现改为可移植的 `LOWER(host_id) = LOWER(?)`。回归检查大小写混合、两端空白、不匹配主机、下划线的精确匹配及原记录拼写保留；不把参数作为 LIKE 模式。没有改写已有告警内容或放宽权限。

## 验证与证据

本阶段 SQLite 回归覆盖角色/绑定生命周期、旧 revision、删除重建、跨账号/设备隔离、失败回滚、并发父链/编辑、v33→v34 升级、旧二进制拒绝较新 schema 和原 Admin Role 数据保留。

PostgreSQL 使用 EDB 官方 14.25 Windows 二进制，新建只监听 loopback 的独立测试集群；未安装系统服务，也未复用现有数据库。源码/provenance 位于 `build/postgres-control-role-runtime-20261205/runtime-source.json`。每轮结束停止集群并保留证据。

完整 PostgreSQL/HTTP 权限验收 **33 项顶层通过，0 失败、0 跳过、0 残留测试 schema**，目录 `build/postgres-console-20261205-141630-7e6d9f2f/`，汇总 `build/code-review-2026-12-05/controlrole-postgres-final-acceptance.log`。包含新角色/并发、v33→v34、HTTP 权限与 CAS、告警，以及真实 `pg_dump/pg_restore` 后角色、绑定、修订和快照完整恢复；恢复后编辑父角色和解绑仍可执行。

第一次较广 PostgreSQL 失败记录保留在 `build/postgres-console-20261205-140345-027fd6c4/`，用于说明告警过滤缺陷；该失败不能当作当前通过证据。最终作用域摘要调整后的定向回归另行记录，避免把全局事务序号错误当作撤权标识。

最终摘要调整后的 PostgreSQL 定向验收 **8 项顶层通过，0 失败、0 跳过、0 残留 schema**，目录 `build/postgres-console-20261205-142109-7af51d18/`，覆盖角色存储/并发、v34 迁移、备份恢复、两项 HTTP 回归和两项告警回归；汇总 `controlrole-postgres-current-scope.log`。最终 SQLite/HTTP/求值定向回归 `controlrole-current-regressions.log` 和 `controlrole-current-vet.log` 通过。上述 33 项是较广阶段检查，8 项是最终摘要调整后的复核，不能相加成 41 个不同验收项。

全量 SQLite/Go 测试、Go vet、管理台 Node 53/53 与 JavaScript 语法检查有日志。旧 v28 告警迁移夹具补齐其应已有的 v24 角色表/v26 修订，而没有放宽产品迁移或失败断言。详见 [本轮修复记录](functional-fixes-2026-12-05.md) 和 [Control Role 总契约](control-role-design-2026-12-05.md)。

生成本地服务端验证二进制 `build/code-review-2026-12-05/chast-server-controlrole-v34.exe`，SHA-256 `59ba9acdd500dbf6ca098f0bc5a0550b91edb071698fca381c935233075496f2`。它包含本阶段 schema/API/告警修复，未部署或正式签名；此前 `chast-server-fixed.exe` 与客户端离线开发候选属于上一阶段，不能代替这个版本的服务端验收。

S04 仍为实现中。C03 历史退出、正式签名安装包、密码恢复产品取舍、真实双机/生产验收和其余 H/O 路线保持原状态。

审查修复补充：`BindControlRole` 现要求目标设备已有中央设备策略，否则返回 `ErrControlRoleDeviceUnmanaged`。绑定和解绑在同一事务内写入 `control_role_bind` / `control_role_unbind` 成功审计；角色创建/更新审计记录父角色、三态设置和修订变化。host serial 改为跨备份恢复单调的时间派生值。详见 [总契约审查修复](control-role-design-2026-12-05.md#审查修复绑定前提投递稳健性与审计)。
