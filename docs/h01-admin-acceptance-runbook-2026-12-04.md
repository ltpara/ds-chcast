# H01 管理员机正向验收手册

日期：2026-12-04

本手册用于在隔离的 Windows 管理员机上验收 H01 的机器级安装、SCM/SYSTEM
服务身份、ProgramData 权限、停服重启和卸载清理。它是操作清单，不是“已
完成”的声明；只有证据 JSON 的 `Result` 为 `PASS`，且本手册列出的未覆盖
边界另有独立证据，才能讨论 H01 完成。

## 1. 前提与安全边界

- 只使用专用、可快照/可回滚的 Windows 10/11 x64 管理员机，不要在生产
  或有人正在使用的主机上执行。
- 使用独立的交互式管理员会话；不要从 Session 0、服务、CI 无桌面环境或
  远程无人值守会话执行机器变更阶段。
- 安装器、同名 `.release-manifest`/`.sig`、发行记录与 `.sig` 必须放在同一
  目录。公钥只能从独立渠道取得，不能从安装器下载目录“顺手复制”。
- 本阶段不购买公共 CA，接受 Windows 的“未知发布者”提示。不要为了消除该
  提示而添加自签 Authenticode、关闭 SmartScreen 或放宽 AppLocker/WDAC。
- 不打印、复制或提交发布私钥 seed。仓库、`dist`、`build`、日志和证据文件
  都不得包含 seed。
- 执行前创建虚拟机快照或系统还原点。H01 会创建/删除服务、写 Program Files
  与 ProgramData、创建防火墙规则，且失败时自动尝试卸载。

## 2. 发布身份核对

从独立公告渠道取得发布公钥。当前项目公钥和 key id 为：

```text
public key: 6R6irdomMXUFSCSC6xgN3l6H9PbCd0uG1ywlDvJdEY4
key id:     90ac8e6837028857
```

在仓库的 `server` 目录先独立复核安装器清单、签名和发行记录：

```powershell
cd D:\ds-chcast\server

go run ./cmd/chast-publish verify `
  --file ..\dist\chast-0.1.0-setup.exe `
  --publisher-key 6R6irdomMXUFSCSC6xgN3l6H9PbCd0uG1ywlDvJdEY4

go run ./cmd/chast-publish verify-record `
  --record ..\dist\chast-0.1.0-release.json `
  --publisher-key 6R6irdomMXUFSCSC6xgN3l6H9PbCd0uG1ywlDvJdEY4
```

再让安装器自身只读验签；该模式不会开始安装：

```powershell
& .\dist\chast-0.1.0-setup.exe `
  --verify-release `
  --publisher-key 6R6irdomMXUFSCSC6xgN3l6H9PbCd0uG1ywlDvJdEY4
```

预期安装器与发行记录均通过，错误公钥必须被拒绝。验签通过只证明“文件由
该公钥对应的发布钥签署且字节未变”，不建立 Windows 公共发布者身份。

## 3. 只读预检

在同一隔离机上先运行不需要机器变更的预检：

```powershell
cd D:\ds-chcast

powershell -NoProfile -ExecutionPolicy Bypass `
  -File tools\h01-admin-acceptance.ps1 `
  -Installer dist\chast-0.1.0-setup.exe `
  -PublisherKey 6R6irdomMXUFSCSC6xgN3l6H9PbCd0uG1ywlDvJdEY4 `
  -EvidenceDirectory build\h01-admin-preflight
```

预检会核对安装器清单与发行记录元数据、安装器自身验签、清洁基线、安装根
位于 Known Folder 解析的 Program Files 下，以及现有目录链没有重解析点或
非受信写权限。它不会安装、创建服务、写 ProgramData、修改防火墙或创建
安装目录。

预期末尾出现：

```text
Preflight PASS; no files, service, firewall rule, or ProgramData state was changed.
Evidence: ...\h01-admin-preflight-<UTC>.json
```

证据 JSON 的 `Result` 必须为 `PREFLIGHT_PASS`。若机器上已有 `chast-host`
服务、产品进程、同名防火墙规则、安装目录或非空 PortableHelper staging，
预检应拒绝；不要为“跑通”而手工删除未知状态，先确认其来源。

注意：预检脚本在 PowerShell 侧核对发行记录的元数据和文件哈希，但不会验证
发行记录的 Ed25519 签名；第 2 节的 `verify-record` 不通过，则不得继续。

## 4. 机器变更阶段

只在确认快照、清洁基线和第 2/3 节全部通过后执行：

```powershell
cd D:\ds-chcast

powershell -NoProfile -ExecutionPolicy Bypass `
  -File tools\h01-admin-acceptance.ps1 `
  -Installer dist\chast-0.1.0-setup.exe `
  -PublisherKey 6R6irdomMXUFSCSC6xgN3l6H9PbCd0uG1ywlDvJdEY4 `
  -EvidenceDirectory build\h01-admin-acceptance `
  -Execute -AllowMachineChanges `
  -Confirmation "RUN CHAST H01 ACCEPTANCE"
```

两个开关和确认短语缺一不可。脚本要求当前 PowerShell 已提升、位于交互式
非零 Windows session，并以 `-Root` 默认安装到
`<Known Program Files>\chast`。不要在命令中把安装根指向用户目录、临时目录
或其他可写目录。

脚本按以下顺序检查并写证据：

1. 安装器、清单、签名和发行记录的身份、版本、大小及 SHA-256；
2. 普通机器级安装实际执行，安装根落在 Program Files；
3. `chast-host` 服务注册为自动启动且处于 Running；
4. 恰有一个同映像的 `chast-service.exe --worker`，位于交互 session，所有者为
   `SYSTEM`；
5. `%ProgramData%\chast` 与 `host.ini` 存在，ProgramData 目录链的所有者及
   可写 ACE 仅限 SYSTEM、Administrators、TrustedInstaller；
6. 四条产品防火墙规则存在、启用、入站允许，并精确指向安装根内程序；
7. 停止 `chast-host`、等待服务停止及 worker 退出，再启动并确认新 worker PID；
8. 使用安装根内的卸载器执行机器级卸载；
9. 卸载后服务、临时 helper 服务、产品进程、防火墙规则和 PortableHelper
   staging 条目均消失；
10. `%ProgramData%\chast\host.ini` 按卸载契约保留。

任何检查失败都会进入自动卸载。**如果 `Cleanup.Passed=false`，即使安装本身
曾成功，也必须把这次验收判为失败并保留证据。** 不要手工把失败改写成通过。
前置校验未通过、因而尚未尝试安装时，`Result` 为 `PRE_EXECUTION_FAIL`；
安装开始后的失败为 `EXECUTION_FAIL`。两者都不是通过状态，均应留存证据。

## 5. 通过判据

机器变更阶段的证据 JSON 至少应满足：

```text
Result                    = PASS（不是 PREFLIGHT_PASS、PRE_EXECUTION_FAIL 或 EXECUTION_FAIL）
Checks.InstallerVerified  = true
Checks.ProgramFilesInstalled = true
Checks.ServiceRegistered  = true
Checks.ServiceIdentity    = true
Checks.WorkerIdentity     = true
Checks.ProgramDataPortableRoot = true
Checks.FirewallRules      = true
Checks.StopAndRestart     = true
Checks.MachineSettingsRetained = true
Checks.UninstallCleanup   = true
Checks.PortableHelperResidueClean = true
Cleanup.Passed            = true
Failure                   = null
```

`Source.BuildID`（发行记录）、`Source.ManifestBuildID`（安装器清单）和 host
自身清单的 `build_id` 是不同文件的标识。默认打包时它们可能不同；跨产物
追踪必须使用显式统一的 `-BuildId` 或分别以各文件 SHA-256 核对，不能把
安装器标识当成 host 标识。

建议同时保留：安装/卸载诊断日志、`Get-Service chast-host`、服务
`Win32_Service` 快照、worker `Win32_Process`/owner 快照、ProgramData ACL
导出、防火墙规则导出，以及卸载后的同类快照。证据目录应位于仓库外或已
忽略的 `build/` 下，不提交到版本库。

## 6. 本脚本没有覆盖的 H01 边界

以下项目必须另有独立验收证据，不能凭本脚本的 `PASS` 推断完成：

- 真实 UAC 的接受、拒绝、取消和超时；脚本不显示 UAC，也不驱动安全桌面；
- 用户在安全桌面上的交互、快速用户切换、锁屏和多会话行为；
- host UI 中按连接批准后，staged helper 的真实启动、Ready 反馈和撤权；
- helper/worker/manager 被强杀、断电、重启后的 journal、cleanup ACK 和
  staging 恢复；
- 真实桌面捕获和输入注入；键鼠 grant 仍受来源隔离和物理输入冲突策略约束；
- 非管理员攻击者、ACL 竞争、符号链接/junction TOCTOU 的人工对抗演练；
- 企业 SmartScreen/AppLocker/WDAC/EDR 策略放行，以及 Windows“未知发布者”
  提示的消除。后者明确不是本项目目标。

如要补 UAC/安全桌面证据，需由现场操作员记录每一步的接受/拒绝结果、对应
staged 进程与服务状态、失败后的清理，并把截图/日志与本节证据 JSON 一起
归档。任何一步缺失，H01 仍保持“环境验收未完成”。

## 7. 失败处置

- 保留 `build/h01-admin-acceptance` 下最新的证据 JSON 和安装/卸载日志，
  不要覆盖旧失败证据。
- 若 `Cleanup.Passed=false`，先按证据中的 `Cleanup.Error` 检查服务、进程、
  防火墙和 staging 残留；不要直接修改生产代码或放宽 ACL 检查来“修复”环境。
- 若预检因安装根外路径、重解析点或非受信写 ACL 拒绝，先纠正机器目录权限
  或换用干净的隔离机，不要用 `-Root` 绕过 Program Files 约束。
- 若安装器验签失败，先确认文件名、同名边车、独立公钥和下载完整性；不要
  使用 `--allow-unsigned-install` 或 `-AllowUnsignedInstaller` 绕过发布链。
- 将失败时间、退出码、证据路径和环境快照反馈给维护者；修复后从新的清洁
  快照重跑完整预检和机器变更阶段。
