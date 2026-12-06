# S04：恢复裁决准入与完整事务申领

日期：2026-12-07；基线 `61760d8` 加累计未提交工作区。承接 [完整原事务来源](control-role-recovery-source-2026-12-07.md)。本阶段接入最终处置的当前授权和唯一持久申领；逐原生对象实际重核/清理、原事务终态/退役/归档仍待，S04/H02 整体未完成，默认生产持久入口关闭。

## 当前准入

`HostSecurity::authorize_cleanup_adjudication()` 接受原 writer 密封的完整 `CSL1` 来源和逐 session 的实际 `CSX1`/CPE1 producer 退出对象。原事务与全部恢复参加者都须已退出；当前恢复 owner 必须使用实际原进程令牌、正确 SID/进程创建时间/OS session，以及独立 runtime/session。不能采用仍活着的参加者或跨账户/host/store 的来源。

调用实际签票、持有证明、当前角色及本地认证流程，要求 v2 签票和原账户匹配，并绑定当前 revision/serial、ticket/key、时限、当前 policy 和本地能力上限。当前协调入口要求 Clipboard 与 FileTransfer；其他原生资源仍须独立、对应能力的 backend 准入，不能从协调许可得到任意系统 API 权限。`CAG1` 关联实际新 owner、完整来源、全体退出和签票，并保留实际验证过的持有证明消息及客户端签名；原 grant 的私有 security seal 不可构造/复制/从日志采用，配置替换、到期、能力缩减或角色变化会拒绝使用。

## 原子事务申领

新增 CCJ1 `AdjudicationClaim` opcode。`CJA1` 保存完整来源/全退出/当前授权与签票，外层保存原 root、前驱 adjudicator、完整 source chain point 和排序的全部参加者 session id。原 writer 在同一队列操作内再次检查当前授权和 chain CAS，然后只发布一个原子帧：创建本代协调资源并给所有来源 session 加上持久裁决 fence。回放根据先前真实 claim 重建 `recovery_root`，核对完整参加者范围；漏项、重复、替换或错误前驱不得产生部分 fence。

原来的资源 id/kind、prepared、Intent/Result、NotSubmitted、retirement、剩余容量、接收 fence 和 End 均保留；未知调用不补写成功或 NotSubmitted。session fence 阻止原 owner 的后续 Prepare、End 和资源变更；申领本身不算实际清理。协调资源使用 Transport 分类记录跨资源协调义务，不执行网络资源 API。

Published 确认丢失不返回 process-local claim，原 writer 需显式 reconcile；确认后仍不能采用未返回的旧许可。此前 adjudicator 再次崩溃后，新的完整来源包含它，只有全体实际退出、新当前授权和新唯一申领才可转移整事务 fence。未清理/旧格式/无检查点的原来源继续保留，不会把这类情况锁定为永远不可恢复。

## 验证与证据

证据目录 `test-temp/review-61760d8-20261207/adjudication-claim/`，新增 reviewed non-destructive CTest `control_cleanup_adjudication`，明确 allowlist 为 131 项。首次 `build-01.log` 因新增测试后显式 count 仍为 130 被 CMake gate 拒绝，没有编译/测试。同步 count 后，`build-02.log` 的 Release 主机和相关测试构建成功；`tests-02.log`/`native-output-02.log` 两项 **2/2（27.48 秒）**通过。

静态检查后补保留原持有证明消息/客户端签名、明确错误文本和容量/语义清单拒绝用例，`build-03.log` 成功。`tested-inputs-03.json` 冻结当前源码及七个二进制；`tests-03.log`/`native-output-03.log` 两项 **2/2（30.38 秒）**通过，随后同一输入的日志/历史/接收恢复/可写接续/后续恢复/裁决十项联动 `final-tests.log`/`final-native-output.log` **10/10（284.60 秒）**通过，无失败/跳过。各批次独立保留，不合并计数/耗时。

新 `tested-workspace.json` 校验非文档源码与上述 tested inputs 一致，并保存当前源码/文档、七二进制、各独立输入/日志/selection 与五个保留产物的 SHA-256。此前 manifest 保持原样；131 项 allowlist 和 Go/Flutter 全量本阶段未重跑。

用例使用隔离日志/文件、实际 process/token 查询、受控子进程和现有签票/角色测试夹具；覆盖当前授权、权限撤销、并发唯一申领、完整来源不变、旧参加者不能继续 mutation、发布确认丢失、过时来源和实际前驱退出后的接替。没有执行真实 SetThreadToken、SCM/UAC、安装/部署/打包/正式签名、重启、驱动/显示、物理输入/BlockInput、真实剪贴板/OLE、壁纸或电源修改。

## 后续范围

继续逐原生对象实际重核/处置：父子目录次序与寿命屏障、独立逐列表、token/source/hash、未知发布的最终 namespace/identity 等义务均须实际收尾；不能重复 Rename。之后完成原事务终态/退役以及设备签名回执、服务端持久确认，满足两者后才可归档/压缩。

完整 ClipboardStaging、机器 producer/受限 broker、其他资源/跨 SID/容量、回执/绑定/UI 与 H02 精确重建和全部源事务归档范围保持；C03 最后。H01 缺真实发布证书/签名构建，不用测试签名替代。上一阶段一次清理后释放组合断言失败仍未复现/定位，历史日志/manifest 保持原样；累计修改未提交、未推送。
