# 不依赖公共 CA 的发布与设备信任方案

日期：2026-12-03

## 前提

项目当前和可预见的长期阶段都不购买公共 CA 证书，也不依赖 Authenticode
代码签名证书作为产品可用的前置条件。Windows 会把未使用公共 CA 签名的
可执行文件显示为“未知发布者”；SmartScreen、AppLocker、WDAC 和部分 EDR
仍可能拦截。这是不购买 CA 的已知代价，不用自签名 Authenticode 冒充公共
信任来掩盖。

## H01 便携提权 helper

H01 的发布真实性改为项目自管的 Ed25519 发布清单：

```text
chast-release-manifest-v1
key_id=<16 位小写十六进制>
name=chast-host.exe
version=<版本>
size=<十进制字节数>
sha256=<64 位小写十六进制>
build_id=<构建标识>
```

- 清单按上述字段顺序和 LF 行尾严格解析，末尾必须有一个换行。
- 签名覆盖清单文件的原始字节，不做 JSON 重编码。
- 签名文件为 `chast-release.manifest.sig`，内容是无填充 base64url 的
  64 字节 Ed25519 签名；发布工具写一个末尾 LF，校验器忽略末尾换行。
- 公钥和 key id 通过 CMake 编译进 tray：
  `CHAST_PORTABLE_HELPER_RELEASE_PUBKEY`、
  `CHAST_PORTABLE_HELPER_RELEASE_KEY_ID`、
  `CHAST_PORTABLE_HELPER_RELEASE_NAME`。
- 轮换使用 `CHAST_PORTABLE_HELPER_RELEASE_KEYS`：逗号分隔的
  `<key_id>:<public_key>` 条目，最多 8 把，可与旧的一对单 key 参数同时
  使用；CMake 拒绝格式错误、重复 key id、重复公钥以及和单 key 参数冲突
  的集合。
- 没有配置任何发布公钥时，staging 在任何提权、文件系统写入或 SCM 操作
  前 fail-closed；只要配置了集合，集合中任何一条 key id 与其公钥不匹配
  也会整体 fail-closed，而不是忽略坏条目。
- 发布私钥只放在离线介质或 CI secret 中，不进入仓库、安装包或客户端。

### 发布密钥生命周期

- 发布密钥应只生成一次，并作为长期项目密钥保存；不要每次打包重新生成。
  初次生成可使用 `chast-publish manifest --create`，随后立即把 seed 离线
  备份到至少两个受控位置。
- 日常构建只读取 CI secret 中的 seed，不把 seed 复制进构建产物；发布
  记录保存公钥、key id、版本、构建标识、清单和签名。
- 密钥丢失或泄露时，不能只替换新包内公钥，否则已安装旧版本无法安全接受
  新版本。H01 与服务器/客户端的发布者校验现已支持并行信任集合，按以下
  顺序轮换：
  1. 过渡版本同时固定旧钥和新钥（`CHAST_PORTABLE_HELPER_RELEASE_KEYS`、
     `--publisher-pubkey` 重复参数或 `CHAST_PUBLISHER_KEYS`、
     `--software-publisher-key` 重复参数），清单仍由旧钥签名。
  2. 部署过渡版本，确认旧客户端和已安装 host 都能通过双钥校验。
  3. 后续版本改由新钥签名。
  4. 确认旧钥签名的版本全部退出后，再从固定集合中移除旧钥。
- 集合最多 8 把，重复 key id 或重复公钥会被 Go、CMake 和打包脚本
  分别拒绝。集合不是“宽松信任”：清单或通告的 key id 必须命中集合中的
  一把，并由该把公钥验证对应签名。

staging 依次验证：

1. 当前映像位于 `%ProgramFiles%` 下，目录和映像的所有者及可写 ACE 仅限
   SYSTEM、Administrators 或 TrustedInstaller。
2. Program Files 根目录通过 Windows Known Folder API 解析，不信任
   `ProgramFiles` 环境变量；映像到 Program Files 根的每一级目录都必须是
   普通目录，不能是重解析点，且写权限只属于受信主体。
3. 清单和签名是普通单链接文件，无重解析点，大小有上限。
4. 清单 key id 匹配编译内置白名单中的一把，且每一把内置 key id 都必须
   确由其公钥派生（SHA-256 前 8 字节）。
5. Ed25519 签名有效。
6. 清单名称匹配 `chast-host.exe`，源映像文件名也匹配。
7. 清单 size 和 SHA-256 与当前打开的源映像句柄一致。
8. 复制映像、清单和签名到 `%ProgramData%\Chast\PortableHelper\<instance>`。
9. 硬化 ACL 后再次验证暂存映像、清单和签名。
10. 生命周期、服务通道、worker 启动和服务入口在每次使用暂存映像前再次
   校验同一清单。

真正防止“替换 EXE 同时替换内置公钥”的信任锚不是公钥本身，而是：

- 首次安装由管理员明确执行；
- 安装器通过 Windows Known Folder API 解析 Program Files、ProgramData 和
  Start Menu，不信任 `ProgramFiles`、`ProgramData` 等环境变量；机器级
  `--root` 必须位于 Program Files 下，现有每一级目录和安装根都拒绝
  重解析点，所有者及可写 ACE 仅限 SYSTEM、Administrators 或
  TrustedInstaller；
- `%ProgramFiles%\chast` 的 ACL 只允许受信任主体修改；
- 旧可信版本负责校验新版本；
- H01 只接受已安装模式，便携模式继续禁用；
- 更新包同时校验版本、URL、大小和 SHA-256。

卸载器只接受从安装根内部运行的副本。这样即使传入任意 `--root`，也不能
把提升后的删除操作扩到无关目录，或把 SYSTEM 服务指向普通用户可写路径。

## 最终安装器清单

单文件安装器 `chast-<version>-setup.exe` 内含 payload zip，而 zip 里又包含
`chast-host.exe` 的 H01 清单与签名。为了让用户能对“下载的整个安装器，
包括内嵌 payload”做一次离线核对，打包时还会生成第二份清单：

```text
chast-<version>-setup.exe.release-manifest
chast-<version>-setup.exe.release-manifest.sig
```

清单格式仍是 `chast-release-manifest-v1`，`name` 是整个安装器的文件名，
`size`/`sha256` 覆盖安装器全部字节；因此验签通过即同时绑定了内嵌的
host 二进制、H01 清单和 payload。`tools/package-windows.ps1 -PublisherKey`
在构建安装器后自动生成这两份文件，并立即用 `chast-publish verify` 自检；
自检失败会中止打包。

这里刻意不使用 `<安装器>.manifest`：Windows 会把与可执行文件同名的
`<exe>.manifest` 当作外部应用程序清单加载。把发布清单放到这个名称会让
PE 加载器解析失败，实测表现为启动时参数丢失或 SxS 配置错误。因此安装器
使用 `.release-manifest` 后缀；H01 的 `chast-release.manifest` 不匹配
`<exe>.manifest` 规则，也不受影响。

如需同时核对机器级安装与安全基线，使用
[H01 管理员机正向验收手册](h01-admin-acceptance-runbook-2026-12-04.md)。
它先独立验签和只读预检，再以显式安全开关进入机器变更阶段；只读预检的
`PREFLIGHT_PASS` 不是 H01 完成证据。

用户侧离线核对：

```text
chast-<version>-setup.exe --verify-release \
  --publisher-key <从独立渠道获得的发布公钥>
```

该模式只读取安装器自身、同名清单和签名，验签成功或不成功后退回，不会开始
安装。也可在发布机/审计机上使用仓库内的
`go run ./cmd/chast-publish verify --file <安装器> --publisher-key <公钥>`。
`--manifest`、`--sig` 省略时分别默认 `<file>.release-manifest` 与
`<manifest>.sig`；`--publisher-key` 可重复，以支持双钥过渡期。验签器同时
检查清单 key id 命中固定集合、Ed25519 签名、文件名、size 和 SHA-256。
安装器被浏览器或用户重命名后，清单 `name` 不再匹配，验签会拒绝；这是
有意行为，核对前应恢复发布时的文件名。
发布公钥必须通过独立渠道（官网、发布公告、签名邮件等）分发；如果用户从
同一台可能被攻陷的下载服务器同时取得安装器、清单、签名和公钥，签名只能
证明“文件未被后续改动”，不能建立发布者身份。这是不购买公共 CA 的固有
边界。

### 普通安装强制校验

发布构建还会把同一组固定发布公钥编译进 `chast-setup.exe`。用户双击安装
或从命令行发起普通安装时，安装器会在打开内嵌 payload、创建安装目录或写入
任何注册表之前，先按自身文件名找到 `.release-manifest` 与 `.sig`，验证：

1. 清单逐字节符合 `chast-release-manifest-v1`；
2. 清单 key id 命中编译内置的发布公钥集合；
3. Ed25519 签名有效；
4. 清单文件名等于当前运行中的安装器文件名；
5. 清单 size 和 SHA-256 等于当前安装器全部字节。

任一项失败都会直接退出，不会解包或安装。发布目录因此必须同时分发
`setup.exe`、`setup.exe.release-manifest` 和
`setup.exe.release-manifest.sig`；只分发 EXE 会被拒绝。`--list` 只列出
payload 内容，不执行安装；`--uninstall` 继续可用于已安装副本。
主机自动更新也不只下载 EXE：更新器按发布 URL 追加
`.release-manifest`/`.sig` 下载到同一暂存目录；配置了固定发布公钥时先由
更新器复验，未配置时由安装器用自身内置公钥复验。缺少任一边车即中止更新，
不会启动安装器。

查看端 `apply-update` 不替换安装器，而是替换 `chast_viewer.exe`；它先按
固定服务器公钥校验更新通告，再按 `chast-tunnel.exe` 内置的发布公钥集合
校验通告中的 `publisher_sig`。打包时未编入公钥的开发构建才退回
`CHAST_PUBLISHER_KEYS`/`CHAST_PUBLISHER_KEY`；生产构建不能借运行时环境
变量放宽内置集合。`CHAST_REQUIRE_PUBLISHER=1` 在存在内置集合时也会要求
通告携带发布者签名。

普通安装不需要用户手工输入公钥，内置集合同时支持旧钥+新钥轮换。只有打包时
显式指定 `-AllowUnsignedInstaller` 的开发构建，才可再显式传入
`--allow-unsigned-install` 跳过校验；发布构建不接受该开关。未指定
`-PublisherKey` 的打包仍可生成文件，但该安装器没有内置公钥，普通安装会
拒绝运行，H01 也保持 fail-closed。

### 离线覆盖安装预检与诊断日志

当前交付范围只有离线安装包，不包含在线自动更新服务、状态上报或自动回滚
基础设施。覆盖安装前，安装器会在创建文件或更改服务之前检查：

- 目标安装路径是否存在重解析点、可写 ACL 是否仅限 SYSTEM /
  Administrators / TrustedInstaller（机器级安装）；
- 目标卷至少保留 256 MiB 可用空间；
- 安装根内是否有 `chast-host.exe`、`chast-service.exe`、`chast-setup.exe`、
  `chast_viewer.exe` 或 `chast-tunnel.exe` 仍在运行；安装根之外的便携副本
  不阻断安装；
- Windows 是否记录了待重启的挂起重命名、CBS 或 Windows Update 状态；
- 已安装的 `DisplayVersion` 是否高于待安装版本。

机器级升级允许已注册并即将停止的 `chast-host` 服务进程先存在；安装器停止
服务后会再次检查安装根，若仍有残留进程则重启服务并中止，不会在程序仍占用
文件时覆盖二进制。用户级安装不会自动停掉查看器，需用户先退出正在运行的
程序。

每次安装和卸载都会在安装根之外写诊断日志；`--quiet` 只抑制控制台进度，
不会关闭日志。默认位置：

```text
机器级：%ProgramData%\chast\logs\install-<时间>.log
        %ProgramData%\chast\logs\uninstall-<时间>.log
用户级：%LocalAppData%\chast\logs\install-<时间>.log
        %LocalAppData%\chast\logs\uninstall-<时间>.log
```

日志记录时间、操作、版本、安装根、machine/service 选项、逐项进度和最终
错误；失败时命令返回 `... (log: <实际路径>)`，成功时打印
`install log: <实际路径>`。若默认日志目录无法创建，安装器会在任何文件或
服务修改前失败，避免出现“安装失败但没有任何诊断证据”的状态。

降级默认拒绝。仅在确认回滚风险并保留旧配置/数据后，才可对数字发行版本显式
使用：

```text
chast-<version>-setup.exe --allow-downgrade
```

版本比较仅适用于 1–4 段纯数字版本（可带 `v` 前缀）。任一侧为 `dev` 等
非数字版本时跳过降级保护并写入日志；因此开发构建不能作为生产降级保护
验收对象。

### 托管自动更新的两套签名

服务端 `--software-dir` 托管更新时有两个互不替代的签名：

1. `<name>.pubsig` 覆盖通告字段（版本、下载 URL、SHA-256、大小），
   由 `--software-publisher-key` 在服务端启动时校验。缺少或错误时服务端
   拒绝启动，等于阻止它在签名缺失时仍向客户端宣告“已签名”的更新。
2. `<name>.release-manifest` + `.sig` 覆盖安装器全部字节，由主机更新器或
   安装器自身校验，绑定内嵌 payload 和 H01 清单。

发布机可一次性完成两者：

```text
powershell -File tools/package-windows.ps1 `
  -Version <version> `
  -PublisherKey <publisher-seed> `
  -SoftwareURL https://<host>/software/chast-<version>-setup.exe
```

脚本会生成安装器、`.release-manifest`、`.sig`、`.pubsig` 和
`chast-<version>-release.json`（含 `.sig`），并逐项自检。只放安装器或只放
其中一套签名都会失败关闭。未提供 `-SoftwareURL` 时脚本会打印事后生成
`.pubsig` 的命令。

`.pubsig` 生成后，打包脚本会立即用同一把发布公钥执行
`chast-publish verify-sidecar -file <安装器> -version <版本> -url <SoftwareURL>
-publisher-key <发布公钥>`；缺少边车、key id 不在固定集合、签名不匹配或
通告字段被改写都会中止打包。事后生成时也应先运行该命令，再启动
`chast-server --software-publisher-key`。

内置公钥解决的是“发布包必须与签名清单一起分发，且普通安装不能静默绕过
清单”的产品默认值，不是 Windows 级的发布者身份。能任意替换安装器二进制的
攻击者也能同时替换其中的内置公钥、清单和签名；没有公共 CA 时，抵御这种
替换仍依赖独立发布的公钥/摘要、受保护下载目录和旧可信版本的更新校验链。

### 机器可读发布记录

每次打包还会生成：

```text
chast-<version>-release.json
chast-<version>-release.json.sig
```

记录使用 `chast-release-record-v1` 模式，包含发布版本、构建标识、发布公钥
与 key id，以及每个发布文件的文件名、大小、SHA-256、清单和签名文件名。
JSON 采用固定字段顺序和固定缩进，验签器要求记录逐字节等于规范编码，避免
同一份记录出现多个签名表示。记录自身用发布私钥签名，因此下载服务器不能
悄悄把验签公钥或产物哈希替换成另一套。

发布机生成并自检：

```text
chast-publish record \
  --key <publisher-seed> \
  --version <version> \
  --artifact chast-<version>-setup.exe \
  --out chast-<version>-release.json

chast-publish verify-record \
  --record chast-<version>-release.json \
  --publisher-key <从独立渠道获得的发布公钥>
```

`verify-record` 依次校验：记录规范编码、发布公钥 key id 由公钥派生、
记录签名、每个产物清单签名、产物文件名、大小和 SHA-256。记录中的路径只用
文件名，并相对记录所在目录解析，不接受记录内嵌的绝对路径或目录穿越。
`package-windows.ps1 -PublisherKey` 在安装器清单生成后自动创建并自检该记录；
记录失败会中止打包。记录目前列出安装器一个产物；内嵌的 `chast-host.exe`
仍由安装器清单和 H01 清单覆盖。

### `build_id` 的实际语义

未显式传 `-BuildId` 时，`chast-publish manifest` 默认把每个文件分别算出的
`<version>-<该文件 SHA-256 前 12 位>` 作为清单的 `build_id`；`chast-publish
record` 默认取首个产物的清单 `build_id`。打包脚本先给 host 生成清单，再
给安装器生成清单，最后以安装器为唯一产物生成记录。因此默认情况会出现：

- host 清单的 `build_id` 由 host 字节决定；
- 安装器清单的 `build_id` 由安装器字节决定；
- release record 的 `build_id` 等于安装器清单的 `build_id`。

二者不同是正常现象，**不是同一个构建标识的两个写法**，也不能用安装器
`build_id` 反推或声明 host 的 `build_id`。跨产物统一追踪时必须在打包命令
中显式传入同一个 `-BuildId`；此时打包脚本把该字符串同时传给 host 清单、
安装器清单和 release record。单看安装器或记录时，默认生成的两个标识仍然
不具备关联性，审计应以各自文件的 size/SHA-256 和清单为准。

## 其他证书类别

- QUIC 设备身份继续使用自签 `CN=chast-device`，客户端按 SHA-256 指纹
  pin/TOFU，不依赖公共 CA。
- 服务端 TLS 使用自签证书并由客户端预置 CA，或企业自己的内部 CA；
  `--acme-domain` 只是可选部署方式，不是产品前提。
- 自动更新继续使用项目 Ed25519 发布者密钥。`package-windows.ps1
  -PublisherKey` 会把同一组固定公钥编入 `chast-setup.exe` 和
  `chast-tunnel.exe`，并核对 `chast-host.exe` 的 CMake 配置使用同一集合。
  因此主机自动更新和查看端 `apply-update` 都要求通告携带发布者签名；
  缺少 `publisher_sig` 或签名不匹配会在下载/启动前拒绝。运行时
  `--publisher-pubkey` 以及 `CHAST_PUBLISHER_KEYS`/`CHAST_PUBLISHER_KEY`
  只用于没有内置公钥的开发构建，不能覆盖已编入的发布集合。
- 虚拟显示驱动不能靠本项目自签解决。分发厂商包时必须保留其
  Microsoft WHQL/Windows Hardware Compatibility Publisher 签名；自研
  IDD 也必须走 Microsoft 驱动签名流程。这与应用/更新清单签名是两条
  独立的信任链。

## 明确不解决的问题

- 不消除 Windows 的“未知发布者”提示，也不保证 SmartScreen、AppLocker、
  WDAC、EDR 或企业终端策略放行。
- 不替代 Microsoft 驱动签名、WHQL 或内核模式代码完整性要求。
- 不能保护被攻陷的构建机或被盗的发布私钥；签名只能证明“由该密钥签过”，
  不能证明构建环境未被篡改。
- 安装器内置公钥不能被当作 Windows 已验证发布者。它可以阻止漏带清单、
  错误签名和传输损坏，但无法在攻击者能任意替换整个安装器时独立证明身份。
- 单独下载安装包的用户仍应通过已发布 SHA-256 或独立签名记录核对文件；
  没有公共 CA 时，Windows 不会替用户建立发布者身份。

## 发布工具

`chast-publish` 保留原有更新通知签名，并新增：

```text
chast-publish manifest \
  --key <publisher-seed> \
  --file <chast-host.exe> \
  --version <version> \
  --build-id <build>
```

它生成 `chast-release.manifest` 和 `chast-release.manifest.sig`，并打印
构建 tray 所需的 CMake 参数。`tools/package-windows.ps1 -PublisherKey`
会在打包阶段为 `chast-host.exe` 生成这两个文件，并从 `CMakeCache.txt`
核对发布私钥对应的 key id 和公钥是否属于主机构建固定的集合，逐条复核
key id 确由公钥派生，并复核清单中的名称必须为 `chast-host.exe`；不一致
时拒绝打包，避免安装后才暴露 H01 永久 fail-closed。同一组固定公钥会通过
`-ldflags` 编入安装器和 `chast-tunnel.exe`，供普通安装与自动更新验签。
未提供密钥时安装包仍可构建，
但普通安装会拒绝运行、H01 保持 fail-closed；本地开发必须显式使用
`-AllowUnsignedInstaller` 并在运行时传 `--allow-unsigned-install`。

`chast-publish verify` 是同一套清单格式的离线验签入口，既可用于安装器，
也可用于人工核对任意发布文件；它不依赖 Windows API，适合在发布机或
隔离审计机上运行。

`chast-publish record` / `verify-record` 则发布机器可读的整套发行索引：
版本、构建标识、公钥、各文件哈希和对应清单。打包脚本会同时生成
`chast-<version>-release.json` 与其签名，并在退出前完成一次完整自检。

## 验收记录

2026-12-03 在隔离环境使用临时发布密钥和真实 `chast-server.exe` / 安装器
完成了本地托管更新端到端验收；临时密钥不用于生产：

- 缺失或错误的 `.pubsig` 会在服务进入运行态前被拒绝；有效 `.pubsig` 才能
  启动服务并由 `/v1/server` 发布匹配版本、URL、大小、SHA-256 和发布者签名的
  更新通告。
- 主机更新测试实际读取该通告、下载安装器及两个发布清单边车、验证服务器
  通告与发布者清单、复核下载摘要，再把唯一暂存路径交给模拟启动器；测试不
  执行安装器。验收安装器大小为 65,264,708 字节，下载摘要与源文件一致。
- 定向链路测试、`go vet ./internal/agent`、服务端及发布工具目标测试和
  `go vet ./cmd/chast-server ./cmd/chast-publish` 均通过；随后服务端
  `go test ./...` 与 `go vet ./...` 全量通过。
- 生产启用前仍须配置并离线备份正式 Ed25519 发布密钥，并在隔离管理员机
  完成 H01 正向验收。上述临时密钥、测试结果和不依赖公共 CA 的设计均不构成
  生产密钥配置或 Windows 公共发布者身份。

## 2026-12-04 正式发布密钥与双模式回归

本轮配置了项目专用长期 Ed25519 发布密钥，工作区构建不再处于“未配置
公钥”的开发模式。私钥 seed 保持在仓库外，只记录公开身份：

```text
public key: 6R6irdomMXUFSCSC6xgN3l6H9PbCd0uG1ywlDvJdEY4
key id:     90ac8e6837028857
```

- 私钥目录的继承 ACL 已撤销，seed 只允许当前管理员、Administrators 和
  SYSTEM 读取；仓库、`dist` 和文档均不包含 seed。仍需按交付要求把 seed
  离线备份到至少两个受控介质，并限制能访问构建机的账号。
- `build` 以 `CHAST_PORTABLE_HELPER_RELEASE_PUBKEY/KEY_ID` 重新配置并
  构建成功；`build-nopin` 作为单独的“无公钥”构建目录，验证未配置公钥时
  staging 仍在提权、文件系统和 SCM 操作前 fail-closed。
- `chast-portable-helper-lifecycle-test` 现显式区分两种构建模式：
  已配置公钥时验证“无签名清单的映像被拒绝、未获批准的 staging 在任何写
  操作前被拒绝”；未配置公钥时继续验证 `staging is disabled`。两种构建
  的 lifecycle 均 **1/1 PASS**。
- 已配置公钥构建的 `portable_helper_lifecycle`、`portable_helper_authorization`、
  `portable_helper_elevation`、`portable_helper_manager_lifecycle` 四项均
  PASS（本轮实际耗时约 81 秒）。

发布包 `dist\chast-0.1.0-setup.exe`（65,358,605 字节）已生成并通过：

```text
installer sha256  b5e2a498226054e39c949226b56e184828fd996e3fcae8ec0237b173bed355ae
installer build   0.1.0-b5e2a4982260
host size         29,051,392 bytes
host sha256       118181c91ada02f71e1fb85c0c3726c6ae9c666a5067a4ea872ac3daa6900173
host build        0.1.0-118181c91ada
```

这里的 `installer build` 与 `host build` 是两个不同文件的默认构建标识，
不能互相替换；发行记录的 `build_id` 与安装器清单相同。统一标识需在打包时
显式传入 `-BuildId`，详见上文“`build_id` 的实际语义”。

安装器、host 清单、安装器清单和发布记录均用公开钥验签通过；使用错误公钥
被拒绝，退出码为 1。临时副本上的负向测试也已通过：缺失清单、缺失签名、
篡改安装器、篡改清单、篡改签名、错误公钥均被拒绝。重命名安装器时会按
新文件名寻找同名边车，因此以“缺少边车”拒绝，而不是误装或静默放行。
普通用户级安装也实际执行并通过内置公钥验签，随后用安装器 `--uninstall`
移除；程序目录、开始菜单快捷方式和 `chast://` 注册均已清理，测试日志保留
在 `%LocalAppData%\chast\logs` 供审计。

仍未完成的是 H01 的**真实机器级正向链路**：`Program Files` 安装、
SCM/SYSTEM 服务身份、`ProgramData` ACL、UAC 接受/拒绝、安全桌面、
staged launch 的崩溃恢复和撤权清理。当前会话虽以管理员身份运行，但没有
第二台隔离管理员机，也没有可靠地进行真实 UAC/SCM 桌面演练；本轮不把
用户级安装或单元/进程回放当成 H01 完成。上述发布公钥仍是项目自管信任，
不会改变 Windows“未知发布者”和 SmartScreen/AppLocker/WDAC/EDR 的系统
策略边界。
