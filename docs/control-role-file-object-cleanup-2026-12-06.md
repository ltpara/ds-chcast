# S04：原文件对象、发布与持久清理

日期：2026-12-06；基线 `61760d8` 加未提交工作区。承接 [目录阶段](control-role-directory-cleanup-2026-12-06.md) 和 [持久清理阶段](control-role-durable-journal-2026-12-06.md)。本阶段补原临时文件/只读源对象、逐 API 意图和原返回值、发布后处置核实及 admission 独立 runner。文件组件已实现，完整暂存树和 HostServer 持久接收路径继续待完成；S04、H02 和正式发行没有完成。

后续原父 HANDLE 借用及持久 lineage 已实现，见 [树与借用阶段](control-role-tree-lineage-2026-12-06.md)。借用文件使用 `CFO2`/`CFE2`，先核对原 native 清理再确认 `CLT1` 并实际归还父根；父 scope 使用 `CTT1`，仍等待原 aggregate 证据。当前 allowlist 为 109 项，下方 108 项及各验证批次属于文件阶段历史。暂存发布文件寿命和读取/发布退出屏障、HostServer 完整持久树继续待完成。

随后 [暂存寿命阶段](control-role-staging-lifetime-2026-12-06.md)已补 Staging 模式、原调用退出 barrier 和 `CFO3`/`CFE3`/`CTT2`；确认原退出证明后才删除原最终文件。当前 allowlist 为 110 项，实际 reader/receiver 和 HostServer 完整持久树仍待。

## 实际文件所有者

`create_observed_file_object()` 在初始化前保留原 backend。准备记录原 SID、PID/创建时间、Windows session、模式、父路径、叶名称及从根到父目录的原锚点句柄/身份；拒绝线程冒充身份、reparse ancestor 和不合规叶名称。

Temporary 相对于原父句柄执行 `NtCreateFile(FILE_CREATE)`，名称为 `chast-file-<nonce>`，不截断或接管同名文件。Source 只读打开已有文件；public API 和 typed journal 都拒绝其写入、刷盘、发布、删除权限。原身份包含卷号、128 位 file ID、创建时间、属性及链接数；临时文件要求单链接、普通文件属性。原 HANDLE 只属于原进程，不是跨进程恢复凭据。

每次读写限制为 1 MiB。Write 在意图前复制原字节并记录 SHA-256、offset 和 requested；短写保存原 BOOL 和确切 transferred，后续只写调用者明确提交的后缀。Read 先使用内部缓冲，保存原返回值、数量和原字节 digest 后才向调用者公开内容。日志不保存文件明文。Seek、Flush 与身份查询继续使用原文件句柄；最后一次 Write 后必须有原成功 Flush 才能发布。

## 原生发布与失败后处置

原 `SetFileInformationByHandle(FileRenameInfo)` 相对父目录调用在真实夹具返回错误 87，增大缓冲区后仍失败。现改为 `NtSetInformationFile(FileRenameInformation)`，传入原文件句柄、原固定父目录句柄及安全叶名称，保留 NTSTATUS、IO_STATUS_BLOCK.Status/Information 和映射错误。正常发布、目标碰撞和明确替换均已在实际文件上验证。碰撞保持失败 183，只有独立名称查询证明仍在临时位置后，才允许新的显式替换意图。

成功发布关闭普通 IO 入口，清理保留最终文件。**失败返回不能证明没有改名。**失败后进入 `publication_uncertain`，单独记录原文件句柄的 `GetFinalPathNameByHandleW` 查询，保留原 DWORD、错误及完整 UTF-16 输出，不重新打开路径：

- 原临时名称：核实未发布，允许原调用者明确重试，或者在退役时删除原临时对象。
- 请求的最终名称：标记发布处置已独立观察，保留文件；原发布失败结果不改成成功，返回给调用者的原错误不被查询覆盖。
- 查询失败、缓冲不足或其他名称：继续 pending，阻止普通 IO、Delete、Close 和父锚点关闭。独立清理额度允许原所有者重试名称查询。

已开始 API 却没有取得返回值时，原 owner 也不能以路径查询替代原结果。隔离子进程实际写入、刷盘、改名后丢失返回并退出：最终文件保留，重读保存原进程/未知发布，新的 coordinator 拒绝接管。跨进程可信恢复和授权裁决尚未实现。

## 日志与原结果协调

`ControlCleanupFileJournal` 在 FileReceive、ClipboardStaging 或 FileSource 的原 scope 应用意图存在时分配独立 ID（≥64）和 nonce，模式与 scope 必须一致。

- `CFO1`：原 scope、模式、对象 nonce、进程、父目录/叶名称及原锚点身份。
- `CFI1`：逐操作序号、API、原句柄、范围、清理用途、替换选择和 Write digest。名称查询保存固定 16000 字符容量；名称不携带改名权限。
- `CFR1`：原执行掩码、返回值/错误、句柄、NT 输出、transferred、位置、文件大小/身份、Read digest，以及名称查询原输出。逐字段编码，不保存结构填充或未执行的输出。
- `CFE1`：原对象、最终序号/模式、位置、刷盘、发布处置、失败发布后的独立观察标记、请求/最终叶名称和原身份。只有原结果及文件/探查/父锚点关闭、删除后命名空间处置全部核实才允许结案。

准备时预留 `64 + 4 × 父锚点数` 条清理记录。未确认意图不调用 API；确切未执行才记录 `NotSubmitted`。Written/Published 故障或确认丢失后，只协调缓存的同一原返回值；不重复成功 Write、Publish、Delete 或 Close。真实未知返回、结果冲突和损坏日志保留 pending。

未发布 Temporary 使用原句柄 Delete，随后 Close，并核查原路径实际缺失或不同身份的替代对象。存在外部共享删除句柄时，删除已接受仍不代表命名空间消失。替代文件保留；探查句柄关闭失败时必须先收尾该句柄，不能提前提交父锚点关闭。Source 只关闭原句柄和锚点。

## Admission 与完整树的下一步

`prepare_file_object()` / `accept_file_object()` 注册并核对原 backend，每个原文件有独立保留 runner。目录和文件共用 runner 调度规则；某个文件调用未返回时，其他对象和用户仍可协调自己的清理。退役先关闭所有普通门，再退役日志。错误 factory 返回对象保持协议失败。

含文件的父 scope 使用 `CFT1`，绑定本 scope 的所有目录 ID/nonce、文件 ID/nonce 及原 aggregate 证据。目录全部完成、文件全部完成和原 receiver/worker/发布屏障都必须满足；另一 scope 的成功不能代替这些条件。目录单独 scope 的 `CDT1` 编码保留。

下一步仍须实现：

1. 原父目录句柄的子对象借用/生命周期和持久 lineage 已在后续 [树阶段](control-role-tree-lineage-2026-12-06.md)实现；[暂存寿命](control-role-staging-lifetime-2026-12-06.md)也已加入原退出 barrier，继续补实际 reader/receiver 接线。原目录保护保持，文件不通过独立路径重开该根。
2. 子目录、接收临时文件、保留断点/sidecar、生成号、传输 ID、哈希/源句柄和访问 token 的实际资源关联。
3. receiver/worker/发布退出屏障和 HostServer 完整持久暂存树接线；当前空目录根及文件组件不能被称为完整暂存实现。
4. 其余媒体/helper/display 的持久效果、机器 producer/受限 broker、跨进程恢复/异常裁决、签名回执与服务端持久确认/压缩、绑定/UI，再继续 H02 精确重建与最终归档。C03 保持最后。

## 验证与当前交付状态

日志位于 `test-temp/review-61760d8-20261206/`，中间失败保留，重叠回归不相加计数。

- `file-owner-corrected-tests.log`：前序 **2/3（62.39 秒）**，文件项失败；目录/admission 通过。当时的发布故障用例不能证明成功发布后保留。
- `file-publish-diagnostic-tests.log`、`file-publish-size-tests.log`：捕获实际 Win32 发布错误 87；缓冲区调整没有解决。
- `file-publish-native-build.log`：公开 winternl.h 没有暴露原生枚举名称，编译失败；显式使用原生类值 10 后 `file-publish-native-corrected-build.log` 成功。
- `file-publish-native-tests.log`：正常发布、碰撞、明确替换及原发布结果补存通过。
- `file-postcondition-build.log`：隔离重读测试误把 unique_ptr 当 shared_ptr 传给 coordinator，编译失败；`file-postcondition-corrected-build.log` 修正后成功。
- `file-postcondition-tests.log`：文件项 **1/1（17.96 秒）**通过，覆盖失败但已改名、查询失败/第三名称、未知原返回的实际子进程退出。
- `file-boundary-tests.log`：文件项 **1/1（19.98 秒）**通过，补准备/保留、探查关闭、codec/只读源权限和混合 `CFT1`；完整原生输出另保留为 `file-boundary-native-output.log`。
- `file-final-build.log`：Windows Release 主机及十个测试可执行文件构建成功；`file-final-test-build.log` 补构建追加失败发布/终态证明用例。
- `file-final-tests.log`、`file-final-full-output.log`：十二项受影响联动回归 **11/12（267.97 秒）**。文件项新增四处断言失败，均是在原 DELETE 权限句柄仍打开时通过 CRT ifstream 读取最终路径；这种独立读句柄没有共享 DELETE，读不到仍由原 owner 持有的文件。其他十一项均通过，文件项原结果补存、关闭后字节保留和所有其他用例也通过。
- 修正夹具用 `FILE_SHARE_DELETE` 的独立只读句柄检查仍打开的文件，并保留该读句柄的真实 Read/Close 检查；没有修改产品实现或弱化字节断言。`file-reader-corrected-build.log` 成功，`file-reader-corrected-tests.log`、`file-reader-corrected-full-output.log`：文件项 **1/1（23.87 秒）**通过，完整输出无 FAIL/SKIP。已通过的十一项未重复执行；这是两批证据，不写成单批十二项通过。
- 文件用例覆盖十三类 API 的 Written/Published 意图/结果故障（48 个通用组合及 4 个 CloseProbe 组合）、失败但实际已改名的处置、第三名称/名称查询失败、实际子进程未知返回、准备/保留丢失、只读源权限、短写、门关闭、混合 scope、失败发布/名称结果补存及终态证明冲突/确认丢失。
- `file-static-checks.log`：39 个新增文本文件无行尾空白，10 份变更文档的 95 条本地链接全部存在；`git diff --check` 通过。明确 allowlist 108 项枚举通过；五个原探针/测试产物保留并核对 SHA-256。

当前明确 CTest allowlist 为 **108 项**，未执行全部集合。测试只操作自有隔离文件/目录、合成平台回调和本地 QUIC；不验证真实壁纸、物理输入、电源、驱动、UAC/SCM 或重启效果。原五个探针/测试产物保留。当前代码/文档未提交、未推送，也没有新打包、签名、安装或部署。
