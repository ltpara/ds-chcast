# 虚拟显示安装卸载的监督与失败顺序

日期：2026-11-28；分支：`codex/complete-workspace-2026-11-20`；基线 HEAD：`971f841`；未提交/推送。

承接[拓扑守护接班](display-topology-guardian-replacement-2026-11-28.md)。原安装/卸载使用只等待主进程的 `run_process`，超时仅终止主进程；卸载忽略 `stop` 的返回值和退出码，继续调用 `remove`。

## 本次修改

- install/stop/remove 使用已有 `run_display_installer`：启动时放入 Job，独立监督进程继承包文件锁及显示拓扑占用，直到进程树结束。调用方超时或退出不会立即释放仍在执行的安装器使用的包文件。
- stop 必须完成进程树退出和监督释放确认，且退出码为 0，才能执行 remove。启动失败、超时、监督失败、非零退出均停止后续命令并报告失败步骤。remove 失败同样返回失败，保留已有安装记录和错误路径。
- 命令成功后仍通过完整设备扫描等待原有安装/移除后置条件；退出码 0 不替代设备效果确认。
- provider 的 install/uninstall 接受显式拓扑凭证；直接调用自行申请占用，CLI 共享已有占用，模式凭证不能授权机器级驱动命令。所有命令间继续持有同一个包锁与本登录会话拓扑凭证。
- 网络、共享内存版本不变：**v84 / CVD5 / CDG1 / CPM1**。主机/服务/helper 配套构建。

## 验证

生产命令顺序逻辑配合内存 runner 检查各步骤退出、未确认完成和设备效果失败；既有安装器测试扩展 install/uninstall 进程场景，以测试自身为模拟安装器，使用临时包文件和真实 Job/父/监督进程，不运行任何驱动工具。

- 首轮专项 **3/3 PASS，5.28 秒**：`virtual_display`、`virtual_display_probe`、`display_installer`。日志 `build/display-driver-lifecycle-first-tests-20261128.log`、`build/display-driver-lifecycle-first-detail-20261128.log`。
- 安装器进程场景由 19 增至 **28/28 PASS**：新增卸载成功、stop 非零退出、stop 超时、stop 子进程延迟退出、调用方退出、监督进程失效、helper 缺失，以及安装成功/超时。确认失败后无 remove、无成功后置查询；调用方退出/超时后包锁和显示占用继续保持，模拟进程树结束后释放。
- 命令顺序 **13 个逻辑场景**通过，包含 remove 失败和最后设备确认失败；设备扫描 **172 条断言**通过（新增显式共享拓扑凭证的无操作卸载、拒绝借用其他所有者的占用）。真实 provider 的模式占用/错误凭证拒绝也已覆盖。
- 主机/服务/helper 与相关测试构建通过：`build/display-driver-lifecycle-build-20261128.log`、`build/display-driver-lifecycle-integration-build-20261128.log`。Windows Release **112.3 秒通过**：`build/display-driver-lifecycle-flutter-release-20261128.log`，保留原有 LNK4098/LNK4199、UNICODE 重定义和 getenv 警告。这次没有 Dart 修改，未重复 Flutter 单测/analyze。
- 最终关联 **5/5 PASS，114.22 秒**：主机模式恢复、主机拓扑恢复、持久模式、隐私、拓扑进程恢复；拓扑仍 **62/62**，持久模式 **33/33**。日志 `build/display-driver-lifecycle-integration-tests-20261128.log`、`build/display-driver-lifecycle-integration-detail-20261128.log`。与首轮三项合为八个不同 CTest 项全部通过，无 skip；没有重复完整 host_parity，也未运行全量发布门禁或真实窗口验收。

测试使用生产顺序函数与生产启动器，但将实际安装器替换为测试进程；真实驱动包校验后完整 install/stop/remove 仍待可回滚环境验证。未新增 CTest 注册，清单/非破坏性 allowlist 保持 **131/88**，不表示已执行全部清单。

收尾检查：相关测试/守护进程无残留，差异空白检查通过；暂存区为空，HEAD 仍为 `971f841`。本轮未执行提交或推送，工作区保留累计修改。

## 仍未完成

后续已把 install/stop/remove 的迟到设备观察交给独立 helper，并补充 CDE1 共享日志及效果 pending 标记；见[设备效果交接](display-driver-effects-2026-11-28.md)。下面所述持久化、归属、回滚和跨会话范围仍未完成，不能把进程内存日志当作落盘事务。

1. 进程树结束之后迟到的 install/stop/remove 驱动效果尚未交接给持久事务；跨登录会话机器级协调也尚未实现。当前占用仍是 Local 范围，不能描述为全机器互斥。
2. stop 已生效但 remove 失败时不会自动启动驱动或恢复原显示；不能据此宣称卸载回滚完成。停止失败即中断是保守顺序，真实工具对已停止设备的退出码仍待可回滚环境验收。
3. 现有 install 归属记录仍根据前后观察判定，未覆盖父端崩溃后的安装归属交接或外部同时安装的精确判定；`enableidd 0` 的迟到移除、精确设备和布局重建也仍待。
4. 真实驱动、服务桌面、无头、热插拔和双机测试后置。本轮只做非破坏性测试，不安装/卸载服务或驱动，不修改真实显示、ProgramData、防火墙或安全设置。

C02/H02 尚未整体完成。H01/账号安全与原生标签/关闭路径按既定分工保持不动；当前修改未提交/推送。
