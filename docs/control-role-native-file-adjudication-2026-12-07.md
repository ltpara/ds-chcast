# S04：原文件来源与实际文件裁决

日期：2026-12-07；承接 [完整事务裁决申领](control-role-adjudication-claim-2026-12-07.md)。本阶段完成原文件来源读取、新实际 owner 身份/namespace 核查及独立收尾；随后 service worker 又接入了机器 producer 基础能力。原事务终态、受限 broker、跨 SID 恢复和 S04/H02 整体仍未完成。

## 原文件来源

`ControlCleanupJournalHistory::resource_history()` 从已经校验的完整原帧派生不可构造的资源历史，保持原 writer seal/sequence/head，不进行第二次读盘或授予原生权限。`ControlCleanupFileHistory` 接受完整 lineage 内的 CFO1–5 和 CFO7/CFO8，校验原过程/资源、父借用、CBP1/CBI1 成员、原目录 Create/Query 和完整父身份链。CFO6 的完整 reader/source/access 绑定重建仍待，拒绝猜测采用。

CFI1/CFR1 配对保留原未知效果，数值 HANDLE 只作证据。恢复 wrapper 必须绑定同一 session 的原 claim preparation；同一实际文件身份的后续 Publish 名称也纳入检查，包括 public ACK 丢失及历史 CRQ2。Source/Resume 可以保留原 Query 观察到的多链接事实；这不提供新删除许可。紧凑 CFH1 保存完整来源、原资源/准备摘要、身份/未知效果/发布状态、全部父身份和完整名称清单摘要。

## 新实际 owner

CFX1 为同一原文件分配唯一 retained owner，和当前 CAG1/CJA1 及同一个密封 lineage 绑定；预留独立 cleanup 记录。先用新 HANDLE 钉住从卷根到原父目录的完整身份链，再通过 NtCreateFile 的 FILE_OPEN 在自己的新 parent HANDLE 下打开记录过的名称，独占打开后实际 Query/FileId/最终名称核对。不会创建、写入、截断或重放 Rename。

暂存文件只有在实际身份匹配、当前单链接和名称属于原父目录时，才可提交一次新 Delete；确认后的新 Close 加全部原名称的实际探测用于本次 namespace 处置。已发布 Temporary 和普通 Source 保留；原名称全不存在可记录本次观察；替换、多链接、缺身份、父目录重定向或外部 live reader 占用均不删除。核对过的原身份在后续 probe 时保留用于状态报告。

每次实际 Pin/Open/Query/Name/Delete/Close 用 AFI1 记录 Intent、AFR1 保存原返回值。返回值先留在实际 owner 中，再等待日志确认；丢失 API Result/Close 确认由同一 owner 协调，不重复成功的 Delete 或 Close。Intent 没有提交时关闭普通入口，独立退役后只由该 live owner 写 NotSubmitted。当前权限在普通 Intent 前和确认后再次检查；撤权不能继续 Delete，但仍可关闭自己已持有的句柄。关闭失败保留明确诊断及实际句柄。

新 owner 的 AFE1 Verified 仅证明自己的新句柄/准备已独立收尾。原上下文、全部原/恢复参加者资源字节、原 Intent/Result/NotSubmitted、未知效果和 End 不修改；即使 namespace 处置成功，也不能借此补造原调用结果或宣告原事务已退役。

## 验证与证据

独立目录 `test-temp/review-61760d8-20261207/native-file-adjudication/`；新增 reviewed non-destructive CTest `control_cleanup_file_adjudication`，显式 allowlist 为 132 项。`build-01.log` 保留辅助函数被新类 `identity()` 成员遮蔽的首次编译失败，没有运行测试。修正该名称冲突及 Temporary 夹具空 leaf 后，`build-02.log` 成功；`tested-inputs-02.json` 的四项定向测试 **4/4（86.66 秒）**通过，其中新原生文件项 **44.62 秒**。

随后把原来源不变断言扩大到全部原/恢复参加者资源、上下文和 End，并检查 Delete 后的原观察身份保持，补关闭入口诊断。`build-03.log` 成功，`tested-inputs-03.json` 冻结相同源码及七个二进制；十一项日志/writer/历史/接收恢复/接续/多代恢复/完整来源/裁决/原生文件联动 **11/11（334.25 秒）**通过，无失败/跳过。各输入、selection、日志和原生输出独立保存，批次不合并。

新 `tested-workspace.json` 验证非文档源码及七二进制仍对应最终 tested inputs，保存最终源码/文档、独立输入/日志/selection/脚本和五个保留产物的 SHA-256；此前 manifest 保持原样。本阶段未重跑全部 132 项 allowlist 或 Go/Flutter 全量。

用例覆盖无检查点、未知原 Write/Open、旧 claim/public ACK 丢失、实际后续发布、已发布 Temporary/普通 Source 保留、原多链接事实、实际替换文件/硬链接/父目录替换/外部读取占用、原名称不存在、新 preparation 和 Intent/Result/Close/Verify 确认故障、Delete 确认前后撤权及全来源不变。只使用隔离文件/日志、实际 process/token 查询、受控子进程和现有签票/角色夹具；没有真实 SetThreadToken、SCM/UAC、安装/部署/打包/正式签名、重启、驱动/显示、物理输入/BlockInput、真实剪贴板/OLE、壁纸或电源修改。

## 继续推进范围

继续 CFO6 原 reader/source/hash/access、实际目录父子次序、barrier/逐列表和其他原生对象义务，之后形成原事务最终裁决/退役。设备签名回执与服务端持久确认均成立后，才可归档/压缩；新 owner cleanup 或文件消失不能替代这些条件。

完整 ClipboardStaging、受限 broker、跨 SID/容量、其他资源、绑定/UI 与 H02 精确重建及全部源事务归档继续保留，C03 最后。Windows service worker 已提供固定机器根和 producer factory 接线，但尚未完成真实 SCM/SYSTEM 验收。默认生产持久入口仍受可信启动角色限制，S04/H02 整体未完成。H01 缺真实发布证书/签名构建，不以测试签名代替；前阶段一次清理后释放组合断言差异仍未复现/定位，历史证据保留。当前提交状态见[源码提交记录](code-submission-2026-12-07.md)。
