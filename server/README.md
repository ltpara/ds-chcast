# chast-server — 会合、打洞与中继

Go 实现的 chast 连接服务：持久主机身份、查看者寻址、UDP 打洞协调和不可达时
的中继/载体回退。服务端只转发加密的 QUIC 数据报，不解析、不终止 chast 协议，
因此协议 v75 的令牌、审批、证书指纹和输入通道都保持端到端语义。

参考实现是 RustDesk 的 `hbbs`（会合/信令）与 `hbbr`（中继）：

| RustDesk | 本服务 | 说明 |
| --- | --- | --- |
| `RegisterPk` 首次登记 ID 公钥 | `POST /v1/hosts` + Ed25519 注册签名 | 公钥与 ID 永久绑定，续约必须用同一私钥签名 |
| `Peer` 记录持久化 | SQLite `chast-server-state.db`（`peers` 表）或 `--postgres-dsn` 指定的 PostgreSQL + 服务器签名 `binding` | 离线仍可查询身份、主机名/平台/版本与最近在线时间；旧 JSON 状态自动一次性导入；状态库带前向版本化迁移（P2-21）；PostgreSQL 后端与账号/审计共用同一 DSN |
| 地址簿批量在线查询 | `GET /v1/hosts?ids=<id,...>` | 一次最多 200 个 ID、自动去重；未知 ID 列入 `missing`，整批查询不因个别失效条目失败 |
| 对等记录别名、标签、禁用与所有者 | `PATCH /v1/identities/{id}` + 管理台 `alias`/`tags`/`disabled`/`owner` | 运营者维护的展示名称、标签、集中禁用标记与所有者账号持久化到 SQLite（注册表 schema v3，Postgres 同步），主机续约不会覆盖；禁用立即释放租约与中继槽位，随后该 ID 的注册返回 403，单机/批量 lookup、接入票据、传输凭证与远程唤醒一律拒绝，重新启用后主机需重新注册；所有者账号即使不在设备策略允许列表中也可 lookup、取票并完成传输准入（封禁账号仍被拒），留空即清除；单机与批量查询随记录返回，查看器地址簿在配置 server-key 后可从设备菜单直接编辑名称与标签；管理台设备页支持勾选多台后一次禁用/启用（`POST /v1/identities/bulk`，二次点击确认，未知 ID 回显为 `missing`） |
| 用户账号与账号地址簿 | `POST /v1/account/login` 等 + 管理台 `user`/`ab`/`audit` | PBKDF2-SHA256 密码换取 30 min 访问令牌与 720 h 刷新令牌（库中只存令牌哈希），刷新即轮换、重放即撤销整个会话；可选 TOTP 两步验证与一次性恢复码、设备会话改名/撤销与持久化账号安全审计；每个用户拥有独立的名称/标签地址簿，账号令牌与运营者 server-key 互不通用；查看器侧栏可登录并自动续期同步该地址簿，设备菜单可编辑账号标签；可选找回邮箱与一次性密码重置令牌（库中只存 SHA-256、默认 30 min、单账号仅一个有效令牌、成功即吊销全部会话）与可选找回手机与 8 位短信验证码（只存 SHA-256、默认 10 min、单账号单活、5 次错误即作废、成功后同样吊销全部会话），找回请求固定返回 202 以防账号枚举 |
| WebAuthn 安全密钥 | `--webauthn-rp-id`/`--webauthn-origin` + `/v1/account/webauthn/*` 与 `/v1/account/login/webauthn/*` | Windows Hello / FIDO2 平台认证器可作为登录第二因素（密码 + 断言）或免密码登录（用户名选中已注册凭据后直接断言）；服务端只存 COSE 公钥，挑战 32 字节、5 分钟单活并在登录成功时与令牌同一事务消费，重放必然失败；两种登录使用独立 purpose，互不替换也互不重放；支持 ES256/RS256/EdDSA，attestation 接受 `none`/`packed` 但不校验证书链；查看器账号对话框可注册/命名/删除，登录页提供“使用安全密钥”与“使用安全密钥登录”；未配置时相关接口返回 503 |
| LDAP/AD 目录登录 | `--ldap-url`/`--ldap-base-dn` + `POST /v1/account/login` | 服务账号 bind + search 找到条目后用用户密码重新 bind；首次登录建号（随机本地密码，找回邮箱取 `mail`），DN 作为身份持久化在 `ldap_identities`（账号 schema v17，SQLite/Postgres 同步）；已链接目录的账号只接受目录密码，目录侧禁用/锁定在下次登录生效，本地封禁优先；目录不可达返回 503 且不计入失败锁定；支持 StartTLS/LDAPS、可配置过滤模板（登录名转义）与匿名检索 |
| 登录地点（GeoIP） | `--geoip-file` + 审计 `location` / 会话 `location` | 可选离线表，每行 `CIDR 地点`，按最长前缀把登录 IP 映射为地点（IPv4、IPv6 与 IPv4-mapped 归一）；写入账号安全审计与设备会话列表，管理台与查看器会话对话框显示；缺省不解析，只记录 IP |
| 日志轮转与归档 | `--log-file` + `--log-max-size`/`--log-max-backups`/`--log-max-age`/`--log-compress` | slog 文本日志同时写 stderr 与文件；按大小轮转为时间戳文件，可选 gzip，按数量与年龄清理旧归档；`chast-relay` 同名旗标 |
| 请求链路 tracing | `--trace-endpoint` + `--trace-sample`/`--trace-service` | HTTP 请求 span（`service.name`、路由、方法、状态码、≥500 标记错误）以及 punch、relay 会话 span；服务端以 `host_id` 派生 trace ID，把同一主机的会合与中继会话归入一条 trace；接受上游 W3C `traceparent` 并在响应回写；默认关闭，collector 不可达或队列满时丢弃 span，不阻塞业务；`chast-server` 覆盖 API（含 429）、会合与中继数据面，`chast-relay` 覆盖节点控制面与中继会话 |
| HTTPS 与 mTLS | `--tls-cert`/`--tls-key` 或 `--acme-domain` + `--tls-client-ca`；代理与隧道 `--tls-ca`/`--tls-client-cert`/`--tls-client-key` | 服务端与节点控制面可直接 HTTPS；给出客户端 CA 时要求并校验客户端证书。证书既可来自文件，也可由内建 ACME（HTTP-01）自动申请与续期；证书文件与客户端 CA 都在替换后自动热加载（最迟 5 秒，坏文件保留旧内容），ACME 模式下的客户端 CA 同样热加载。代理、`chast-tunnel` 与节点池可信任私有 CA 并出示客户端证书，未配置时行为不变 |
| 连接审计 | `POST /v1/account/connections` + `GET /v1/audit/connections` + 管理台 `connections` | 查看器在会话结束（首帧后计时）时上报对端、起止时间、结果与说明，服务端推导账号与客户端 IP 并保留最新 10000 条；账号可读自己的记录，运营者按 server-key 查看全部并可按用户名与起止时间过滤 |
| 文件传输审计 | `POST /v1/account/file-transfers` + `GET /v1/audit/file-transfers` + 管理台 `transfers` | 查看器按轮询窗口上报完成/失败的上传与下载，含方向、最后文件名与大小、文件数、结果和说明；账号可读自己的记录，运营者按 server-key 查看全部并可按用户名与起止时间过滤，同样保留最新 10000 条 |
| 录制归档（可选上传） | `--recordings-dir` + `/v1/account/recordings` + `/v1/account/recordings/uploads` + `/v1/hosts/{id}/recordings/uploads` + 管理台 `recordings` | 查看器结束本地录制后可按设置把 MP4 上传到账号；主机端默认关闭，显式启用后由 C++ 封口回调原子发布任务，`chast-tunnel host` worker 以设备签名分片上传并按服务端 offset 恢复。主机 API 拒绝远程明文 HTTP，并以账号库的 `(host_id, idempotency_key)` 不可变绑定固定首次 owner。大文件使用持久化上传会话：开始、查询偏移、分批 PATCH、完成、取消；每片最多 32 MiB，每账号最多 8 个活动会话，查看器默认 8 MiB/片并在断线后从服务端偏移续传。服务端按账号隔离存储、完成时校验长度与 SHA-256、限制单文件和账号配额，并在审计中记录发布/删除；旧单次上传保留兼容。账号可列出、下载和删除自己的录制，超过保留天数的文件随每 6 小时清理；运营者经 `readonly` 即可跨账号列出/下载，`operator` 可删除，删除审计记在属主名下并注明操作者。编译态 tunnel 的 TLS CA/代理和强杀 offset 恢复，以及真实便携 `chast-host` 经 `TunnelProcess` 拉起 tunnel 完成合成视频录制归档的隔离 loopback E2E 均已通过；正式服务/生产部署/双机仍待验收，主机本地 MP4 不自动删除 |
| Web 管理台（RustDesk 仅在 Pro 侧提供） | `GET /admin/`（与 HTTP API 同端口的内嵌页面） | 无需额外进程或前端构建：可用部署 server-key，或用账号密码（可带 TOTP/恢复码）登录；账号角色决定可见页签，仅有分组授权的账号只能查看所属分组；已注册安全密钥的账号可改用“使用安全密钥登录”（填写密码时为密码+断言，密码留空为免密码通行密钥，需要 HTTPS 或 localhost 且服务端配置 `--webauthn-rp-id`/`--webauthn-origin`）；服务端配置 `--oidc-*` 时登录页另有“使用 <提供方> 登录”走 OIDC 授权码流程（新标签页打开身份提供方，回调后页面轮询取会话）；凭据存于浏览器 `sessionStorage`，不设 cookie 或服务端会话。覆盖总览、设备（全量含离线、搜索/在线过滤、每页 200 台的上一页/下一页与范围提示、别名标签、所有者、单台与多选批量禁用/启用、重置身份、按当前过滤导出 CSV）、账号（创建/角色/封禁/密码/2FA/删除）、我的账号（账号登录者自助改密码、找回邮箱/手机、启停 TOTP、生成恢复码、登记/删除安全密钥、查看/重命名/撤销登录会话）、录制（跨账号列出/按用户过滤/下载/删除）、三类审计分页、起止时间过滤与 CSV 下载、服务器与软件更新信息；401 自动锁屏，调用仍是同源 Bearer `/v1/*` |
| 主机入站审计 | `POST /v1/hosts/{id}/audit` + `GET /v1/audit/connections?host=` + `GET /v1/audit/file-transfers?host=` | 查看器每会话生成 `audit_ref` 随 Hello 传给主机（协议 v25）；主机把会话与入站上传写 JSONL spool，`chast-tunnel host --audit-spool` 用主机 Ed25519 密钥逐条签名上报。服务端按引用合并两侧，会话一条主记录（`source`=viewer/host/both），文件保留主机逐文件行；运营者可按主机过滤 |
| 地址簿分组 | `/v1/addressbook/groups/{id}`、`/v1/addressbook/groups/export|import` + peer `group_id` | 每个账号可创建、改名、删除分组；分组可嵌套（`parent_id`，成环/深度超 8 拒绝）并手工排序（`position`）；条目通过 `group_id` 归组，删除分组只解除归组且每个被移动条目各自推进修订号；查看器“我的设备”按分组树缩进展示，支持组内排序、多设备原子批量移动和仅包含分组结构的严格 JSON 导入/导出 |
| 地址簿搜索与筛选 | 查看器本地 | 名称/ID/标签的大小写不敏感子串搜索；标签芯片多选按并集匹配，筛选同时收窄分组标题与成员计数，可一键清除 |
| 按分组共享与分组 ACL | `/v1/addressbook/grants`、`/v1/addressbook/shared/{owner}/...` | 授权可选 `group_id`（空为整本）；读取按授权范围过滤条目与分组，读写权限只作用于被授权分组，整本 `control` 才能管理授权；删除分组时同一事务撤销其授权；授权目标还可为账号组或 Everyone，按成员关系实时生效 |
| 离线清空标签/分组 | 查看器本地意图 + 同步 `PATCH` | 清空全部标签或移出分组会持久化显式意图；离线期间不被服务端旧值回填，恢复后上传空值，成功或服务端已匹配才撤销意图 |
| Wake-on-LAN | 查看器本地广播 + 跨子网中继 | 设备菜单可为已保存或最近设备填写 MAC：默认向 `255.255.255.255:9` 发送 102 字节魔法包；勾选“通过连接服务转发”时改为 `POST /v1/hosts/{id}/wake`，作业只投递给允许名单（`--wake-relay-policy`）内、与目标最后上报链路有交集且带 `--wake-relay` 的主机代理；目标未上报链路或运营者未授权代理时返回 409。MAC 规范化后只写入本地 `devices.json`，不随账号同步；被运营者禁用的设备同样返回 409（device is disabled） |
| `PeerDiscovery` 局域网发现 | `chast-tunnel host --lan-discovery` + `chast-tunnel discover` | 主机在 UDP 21129 应答 `CHASTL1` ping，返回 ID/主机名/用户名/平台/版本/MAC；`discover` 向受限广播、各网卡定向广播与回环探测，并按 ID 合并同一主机的多个来源地址。无认证、只暴露展示元数据、不授权连接；主机侧默认开启，可 `--lan-discovery=false` 关闭 |
| `SoftwareUpdate` | `--software-version`/`--software-url`（+ 可选 `--software-dir`）+ `chast-tunnel host --auto-update` + `software` 响应块 | 向主机与查看者通告最新版本与下载地址；设置 `--software-dir` 时由服务端在 `/software/{name}` 只读托管发布文件，并在通告中附 SHA-256、大小与服务器 Ed25519 签名；主机代理可固定服务器公钥后自动校验、暂存并启动安装器，未开启时只记提示；查看器固定服务器身份后可“下载并安装”，由随包 `chast-tunnel apply-update` 在查看器退出后换入并重启 |
| `PunchHoleRequest` / `PunchHole` | UDP `punch_request` / `punch_peer` | 请求按 RustDesk 的节奏发三次，等待窗口 3 s/6 s/9 s；交换观察地址后双方用带事务号的 `punch_probe`/`punch_ack` 确认回程（20→200 ms 退避，3 s 窗口），只收到单向来包不算成功 |
| NAT 类型测试 | `nat_probe`（会合与中继两个观察点） | 查看者用同一套接字向两个服务器端口取公网端口：一致为 `asymmetric`，不同为 `symmetric`；对称 NAT 把 v4 直连窗口缩到 1 s，但 IPv6 与同网段候选仍照常并行探测 |
| IPv6 打洞 | `self_v6` + `candidate_v6`/`local_addrs_v6` | 双栈代理分别保活与探测 v4/v6，跨族候选随 `punch_peer` 一起交换；只上报本机确有全局 IPv6 源地址的候选 |
| `FetchLocalAddr` | `want_local_addrs` + `local_addr` | 主机上报局域网候选与 NAT 分类；同网段打洞还要主机按本次 nonce 回取当前候选 |
| TCP 打洞（RustDesk `PunchHole` 的 TCP 通道） | `--tcp-punch-listen` + `tcp_punch` + `--mode tcp` | 双方在同一 TCP 端口报到，服务器只把对方观察地址回给各自；主机从同一本地端口预打洞后监听，链路用载体帧承载数据报。原始协调口不可达时同一协议改走 HTTP(S) 的 `/chast-signal` WebSocket。UDP 被封或对称 NAT 下仍可直连，`auto` 里与 UDP 并行竞争 |
| UPnP 端口映射 | `--upnp` + `upnp_port`（keepalive、punch、查询） | 代理向本地 IGD 申请 UDP 端口映射并每 15 min 续租，服务端把映射外部端口随双方候选转发；缺省关闭，只有 IPv4 |
| `RequestRelay`（uuid 配对） | 按主机分配 UDP 中继端口 | 查看者直接连该端口，主机侧代理回连中继 |
| 共享中继端口按 UUID 复用 | `--carrier-listen` TCP/WebSocket 共享载体 | 一个端口承载所有主机链路，查看者凭随机令牌选择主机 |
| 中继按 uuid 配对 TCP 流 | 透明转发 UDP 数据报或载体帧 | 不需要拆 QUIC 流，握手与加密都在端点上 |
| `IP_CHANGES` 短期地址审计 | `ic` 管理命令 + `chast_ip_change_*` | 首次观察只建基线；窗口内出现多个地址的主机列入审计 |
| `relay-servers` 与 `get_relay_server` 轮换 | `--relay-servers` + `rs`/`tg` + 注册 `relays` | 每个中继端口按租约地址重新绑定监听，回包源地址与查看者拨号地址一致 |
| `check_relay_servers` + 独立 hbbr 进程 | `--relay-nodes` + `chast-relay` | hbbs 探测节点健康并向其申请租约；节点独立承担 UDP/TCP 中继与共享载体，故障时切换或回退本机；`--relay-node-regions` 可让主机按来源 IP 的 `--geoip-file` 位置优先租用同区域节点 |
| `blacklist.txt`/`blocklist.txt`、带宽限制与降级 | 中继策略 + `ba/br/b`、`Ba/Br/B`、`sb/tb/ls/dt/t/u` | 单会话与总带宽、黑名单慢速档、阻断名单、自动降级；本机中继与独立节点共用同一实现，名单可落盘 |

## 设计约束

1. **chast 的传输是 QUIC（MsQuic），视频与控制都在 QUIC 流里**。中继如果按
   TCP 字节流配对，就必须终止 QUIC 或在客户端改造传输层。这里选择 UDP 数据报
   转发：每个主机获得一个专属中继 UDP 端口，查看者把该端口当作普通 QUIC 服务
   端地址；中继把数据报原样送到主机侧代理，由主机侧代理再送到
   `chast-host` 的监听端口。QUIC 连接仍是查看者 ↔ `chast-host`，中继看不到流
   边界，也无需理解 chast。UDP 被封时，同一数据报可以装进 TCP 帧或 WebSocket
   binary message 经“载体”通过，QUIC 端点无感知。
2. **MsQuic 不暴露内部 UDP 套接字**，无法在 QUIC 自己的套接字上做 STUN/打洞。
   因此 NAT 穿透由两侧的 `chast-tunnel` 代理完成：代理各自持有一个对外 UDP
   套接字，用该套接字同时做保活、探测和真实数据转发。直连时数据不经过服务器；
   中继时服务器只做无状态转发。
3. **同一时刻一个主机只服务一个查看者**（现有 `HostServer` 的语义）。中继端口
   与共享载体因此只维护一个活跃查看者，另一个来源在活跃期内会被拒绝（`busy`），
   空闲后才可接管，避免两路 QUIC 数据报混在一起。
4. **服务端不信任客户端自报的地址**。公网映射只取 UDP 观察值；主机上报的
   局域网候选仅作为同网段提示。
5. 服务器**从不接触 chast 令牌和证书指纹的明文语义之外的内容**。HTTP 注册可
   携带展示用指纹；连接令牌始终只存在于 QUIC 握手内部。共享载体的
   `carrier_token` 只授权“在该主机的中继槽位上收发数据报”，不参与 QUIC 认证。
6. **每个数据面都做一次性挑战**。keepalive、UDP 中继和 TCP/WebSocket 载体分别
   使用 30 s 有效的随机 nonce，签名覆盖 ID、端口与观察地址，服务端只保存公钥。
7. **本机中继地址列表属于单个 chast-server 实例**。chast 把 UDP 中继端口绑在主机
   租约上，所以 `--relay-servers` 的每一项都必须是本实例的可达地址（多网卡、
   多个域名或 NAT 映射），端口在注册时拼上。地址轮换只影响新租约；每个中继
   端口在注册时按租约地址重新绑定监听，使回包源地址等于查看者拨号地址。
8. **跨机中继走独立节点，不在 hbbs 之间共享端口**。`--relay-nodes` 里的每个
   `chast-relay` 自己持有端口集合与共享载体，hbbs 只下发租约地址；节点用
   hbbs 下发的公钥和载体令牌在本地完成挑战校验，不需要回连 hbbs。全部节点
   不可用时 hbbs 回退本机中继（RustDesk 的 hbbs 此时直接失败），因此控制面
   不可用不会让新注册彻底失败。

## 拓扑

```
                HTTP 8443/tcp 注册、查询
  chast-tunnel host  ───────────────────────────┐
        │  UDP 保活（签名挑战）                  │
        │  UDP 8444 会合                         │   chast-server
        │  TCP 8444 打洞协调（可选）             │
        │  UDP HELLO + 数据 ↔ 41000..41099 中继  │
        │  TCP/WS 8445 共享载体（可选）          │
        ▼                                        │
  chast-host :4433 (QUIC)                        │
        ▲                                        │
        │ 直连（UDP/TCP 打洞成功后，同一数据套接字/链路）
        │ 或经中继/载体（主机的出站映射）        │
  chast-tunnel viewer ───────────────────────────┘
        ▲ 127.0.0.1:24434 (UDP)
        │
  chast-quic / Flutter 查看者
```

跨机部署时，把 hbbs 的 `--relay-nodes` 指向一个或多个 `chast-relay`；主机与
查看者仍然只认注册/查询响应里的 `relay` 与 `carrier`，中继端口和共享载体由节点
提供，本机 `--relay-servers` 与 `--carrier-listen` 保留为节点全部不可用时的
回退路径。

主机代理：

- 用 `POST /v1/hosts` 提交 `id`、Ed25519 公钥、可选指纹、时间戳与注册签名；
  代理同时上报 `hostname`、`platform`、`version`（展示元数据，不参与签名）；
  私钥由 `--key` 派生，从不上传。首次登记后公钥永久绑定；
- 用数据套接字向 UDP 会合端口发送 keepalive；服务器回
  `keepalive_challenge`，代理签名后发 `keepalive_auth`，服务器记录其
  **观察到的公网地址**、`local_addrs`、`nat_type` 与可选 `upnp_port`；
- 加 `--upnp` 时，代理在绑定数据套接字后通过 SSDP 找到本地 IGD，向
  WANIPConnection/WANPPPConnection 申请同一个内部 UDP 端口的映射（租期
  1800 s，每 15 min 续租），并把映射外部端口随 keepalive/punch 上报；映射
  失败只记警告，不影响直连/中继回退；
- 用同一套接字向分配到的中继端口发送 `relay_hello`，经 `relay_challenge` /
  `relay_auth` 认证后，服务器记录主机侧中继地址；注册响应的 `relays` 在本机
  模式下列出全部本地地址、节点模式下只含该节点租约端点，代理接受其中任意
  地址（含同一主机的其他解析结果）发来的挑战，避免 DNS 轮换或多地址部署
  把主机钉在单一入口；
- 注册响应包含 `carrier` 时，优先向共享载体建立 `CHASTT-HOST2` 链路；同时
  下发 `carrier_v6` 时按本机可达的地址族排序，首选端点建链失败自动回退到
  另一个；没有共享载体则回退到中继端口的 TCP 载体；
- 收到 `punch_peer` 后向查看者候选地址发 `punch_probe`（含查看者上报的
  `upnp_port` 拼出的外部端点），查看者回 `punch_ack` 才算回程可用；与主机
  处于同一公网地址的查看者还会带来其局域网候选，这些地址与公网候选并行
  探测，且不受对称 NAT 短路影响——局域网路径不经过 NAT；
- 主机主动建立独立 TCP 会合控制链路接收服务端签名 `tcp_punch`，UDP 为备用；
  原始 TCP 控制口拨号失败时改走 HTTP(S) 的 `/chast-signal` WebSocket，签名挑战与保活不变。
  主机先复用协调端口预拨最多 30 ms，再签名报到，服务端此后才释放查看者。
  关闭协调连接后复用端口监听，不反复反拨；同网段使用签名内网端点。
  控制链路不依赖查看者 carrier 会话、令牌或配额；
- 收到的查看者数据报（直连来源、中继来源或载体帧）转发给 `--local` 指定的
  `chast-host`；每个远端路由使用独立本地套接字，回包返回对应来源。切换中继时
  主机侧地址可能变化，由 QUIC 验证迁移；若连接已终止，则需重建会话。

查看者代理：

- 用 `GET /v1/hosts/{id}` 查询在线状态、主机候选/局域网地址、NAT 类型、
  中继地址、会合地址、TCP 打洞协调地址（`tcp_punch`）、身份绑定、
  主机名/平台/版本、`upnp_port` 与 `transport`
  （`direct`/`relay`/`carrier`）；离线主机仍返回持久记录与
  `last_seen_ms`，但不返回候选或令牌；
  查询返回的 `relay` 是该租约的主中继地址，续约不变，查看者无需在多个
  地址间自行选择；主机在线时还会得到共享载体地址（`carrier`，双栈时另有
  `carrier_v6`）与 `carrier_token`；
- `relay_only` 为真时服务器不返回任何直连候选，`nat_type` 固定为
  `symmetric`；此时 `direct` 模式直接报错，`auto` 只会选择载体或中继；
- `auto` 后台检测 NAT，协调按 3/6/9 s 重试；实际连接按 NAT、同网段、协调耗时、
  历史失败与中继地址计算预算。`--direct-timeout=0`（默认）启用 RustDesk 自适应算法，
  正数覆盖为从发起尝试起的总上限；`--direct-history-dir` 默认保存每个主机的上次结果。
  可用 UDP/TCP/IPv6 竞速，确认一条后取消其他尝试，全部失败才回退；
- 无 UDP 候选但有 TCP 打洞端点时仍尝试 TCP；代理或公网对称 NAT 跳过 IPv4 TCP，
  同网段和可用 IPv6 保留。TCP 超时或断链后，`auto` 按可用性锁定中继/共享载体；
- 已建立的 UDP/TCP 直连每 2 s 保活、8 s 未收到有效响应判失效（UDP 周期检查通常 8–10 s）；
  UDP 只接受选定地址的真实数据或本轮保活 ACK，过期路径不能由迟到包复活。
  `auto` 尝试回退，`direct`/`tcp` 等待新会话。会合控制连接仍按 20/60 s 保活/超时；
- Flutter 每次重连停止旧隧道并重新查询地址与令牌；临时离线或网络错误继续已有的
  1/2/4/8/15 s 重试序列，最多五次，身份/鉴权失败停止。启动错误通过 JSON
  `error` 事件的 `retryable` 字段传递，不解析日志文本；
- `punch_request` 同时上报本机局域网候选（`local_addrs`/`local_addrs_v6`）。
  服务器只在查看者与主机的观察公网地址一致，或配置 `--lan-mask` 后双方观察
  地址都在该网段内时把它们转给主机，因此同网段的双方即使路由器不支持
  hairpin 也能建立直连；跨网段时这些地址不会离开服务器，主机也不会去探测
  陌生内网；一端在网段内、另一端在公网时按 hbbs 判为必须中继。同网段时
  服务器还在给主机的 `punch_peer` 上置 `want_local_addrs`，主机立即回签名
  `local_addr`，服务器校验后把当前候选补发给查看者；缓存回复先照常下发，
  所以刷新失败只损失新鲜度，不延长打洞窗口；
- `relay` 优先 UDP 中继，主机只报告 `transport=carrier` 时改用载体；
  `carrier` 模式强制 `CHASTT-V2` 共享载体，链路断开按 0.5 s→5 s 退避重连，
  空闲每 30 s 发空帧保活；有 `carrier_v6` 时两个端点按本地地址族排序、
  拨号失败自动回退，路径事件报告实际使用的端点；
- `direct` / `relay` / `carrier` / `tcp` 模式用于强制验证各条路径；`tcp`
  只走打洞后的 TCP 链路（18 s 窗口内反复重拨），没有协调地址或主机公钥时
  启动即报错。

局域网内查看者也可以不经过代理，直接用查询到的候选地址连接 `chast-host`；
代理主要解决跨网直连和中继回退。

## 控制协议

所有控制报文都是 **8 字节魔数 `CHASTC1\n` + UTF-8 JSON**，走 UDP；不以魔数开头
的数据报一律视为不透明数据。控制报文只由代理和服务器处理，绝不转发给
`chast-host`。

| type | 方向 | 字段 | 用途 |
| --- | --- | --- | --- |
| `keepalive` | 主机 → 会合 | `host_id` | 请求保活挑战 |
| `keepalive_challenge` | 会合 → 主机 | `nonce`, `candidate` | 一次性 nonce 与服务器观察地址 |
| `keepalive_auth` | 主机 → 会合 | `host_id`, `nonce`, `candidate`, `local_addrs`, `nat_type`, `upnp_port`, `signature` | 签名应答并上报候选 |
| `keepalive_ack` | 会合 → 主机 | `ok`, `candidate`, `relay`, `local_addrs`, `nat_type`, `error` | 认证结果与中继地址 |
| `punch_request` | 查看者 → 会合 | `host_id`, `nonce`, `nat_type`, `self_v6`, `local_addrs`, `local_addrs_v6`, `upnp_port`（可选） | 请求与主机交换候选地址；局域网地址只在与主机同一观察公网时转发 |
| `punch_peer` | 会合 → 双方 | `nonce`, `candidate`, `candidate_v6`, `local_addrs`, `local_addrs_v6`, `relay`, `public_key`, `binding`, `nat_type`, `is_local`, `want_local_addrs`, `upnp_port`（可选） | 对方地址（含同网段局域网候选）、身份绑定与 UPnP 映射端口；`want_local_addrs` 要求主机回取当前内网候选 |
| `punch` | 代理 ↔ 代理 | `nonce` | 旧式打洞探针；收到即说明路径可用 |
| `punch_probe` | 代理 ↔ 代理 | `nonce`, `tid` | 带事务号的打洞探针；主机只对已通知的查看者来源应答 |
| `punch_ack` | 代理 → 代理 | `tid` | 回显事务号，证明回程可达；只有本轮 `tid` 才确认直连 |
| `local_addr` | 主机 → 会合 | `host_id`, `nonce`, `local_addrs`, `local_addrs_v6`, `timestamp`, `signature` | 应答 `want_local_addrs`：签名上报当前内网候选；服务器校验来源、签名与 60 s 时间窗后把刷新候选重发给同一查看者 |
| `nat_probe` | 查看者 → 会合/中继 | `nonce` | 用同一套接字向两个服务器端口取公网映射 |
| `nat_probe_ack` | 会合/中继 → 查看者 | `nonce`, `candidate` | 该端口观察到的源地址 |
| `relay_hello` | 主机 → 中继 | `host_id` | 请求中继挑战 |
| `relay_challenge` | 中继 → 主机 | `nonce` | 一次性 nonce |
| `relay_auth` | 主机 → 中继 | `host_id`, `nonce`, `signature` | 绑定中继端口与主机侧地址 |
| `relay_hello_ack` | 中继 → 主机 | `ok`, `error` | 认证结果 |
| `busy` | 中继 → 查看者 | `error` | 活跃查看者占用中继端口 |

签名消息都用长度前缀字段编码，域分别是 `chast-keepalive-v1`、
`chast-relay-v1`、`chast-carrier-host-v1` 和 `chast-register-v1`：

```text
keepalive : domain | host_id | candidate | nonce
relay     : domain | host_id | relay_port | candidate | nonce
carrier   : domain | host_id | candidate | nonce
register  : domain | host_id | fingerprint | unix_timestamp
```

TCP 打洞协调走独立 TCP 监听（默认取 `--punch-listen` 的端口号；`off` 关闭，
其他值可显式指定）。协调连接上的每条报文是一个**载体帧**（`u32le length |
payload`，payload 是完整控制报文），不是 UDP 数据报：

1. 主机注册后建立独立 TCP 会合控制连接，双方以签名挑战证明身份。
   查看者请求先验证 server-key HMAC，再查询主机。
2. 服务端向主机签名发送查看者观察地址、nonce、NAT 和同网段标志，绑定当前控制连接。
   主机预拨最多 30 ms 后签名报到，服务端收到报告才释放查看者。
3. 双方关闭协调连接；主机复用端口监听，查看者复用端口拨号；同网段使用签名内网端点。
   查看者校验 `tcp_direct` 的主机公钥与 nonce 后承载 QUIC 数据报。
4. 同一 TCP 连接按 3/6/9 s 重发同一请求，服务端只保留一个等待会话，断开立即清理。
   实际连接预算单独计算。完整算法、测试及实现差异见
   [打洞对照](../docs/nat-traversal-2026-11-07.md)。服务器与代理应同时升级。

原始 TCP 协调口不可达时，控制链路和双方报到改走 HTTP(S) 监听器上的
`GET /chast-signal` WebSocket（子协议 `chast-signal.v1`），每条 binary message
承载同样的载体帧；三向签名挑战、20/60 s 保活和触发校验完全复用。WS 报到只附带
本机打洞端口（`candidate`），服务器把观察 IP 与该端口组成对端端点；同网段仍
下发完整内网端点。代理只放行 HTTP(S) 时，这条回退让 TCP 打洞协调仍可达；
反代需要转发 `/chast-signal` 的 `Upgrade`。原始 TCP 口能连通时不会启用回退。

### 共享载体（TCP 8445 / WebSocket）

`--carrier-listen 0.0.0.0:8445`（空值禁用）让所有主机共用一个 TCP 端口；
`GET /chast` 完成 RFC 6455 握手（子协议 `chast-carrier.v1`）后走 binary
message，其余连接按首字节区分原始 TCP。`--carrier-listen-v6 ::` 会在同一
端口号上再开一组 IPv6 监听，`--advertise-v6` 配置后注册与查询额外返回
`carrier_v6`；两个端点共享同一套主机链路与令牌。

| 角色 | 握手 |
| --- | --- |
| 主机 | `CHASTT-HOST2\n` + `{"host_id":…}` → `CHASTT-CHALLENGE1 {nonce}` → `CHASTT-AUTH1 {host_id,nonce,signature}` → `CHASTT-OK2\n` |
| 原始查看者 | `CHASTT-V2\n` + `{"host_id":…,"token":…}` |
| WS 查看者 | `GET /chast`，首条 binary message 为同样的 JSON hello |

握手成功后每个方向都是 `u32le length | payload` 帧（WebSocket 的 binary
message 本身即 payload），单帧上限 64 KiB。令牌来自认证查询的
`carrier_token`，只在该主机在线时返回；同一主机的旧链路被新链路替换时，
其查看者随之关闭。忙、令牌错误和 malformed hello 都会直接关闭连接并计数。
查看者的空帧是保活，服务器回一个空帧，双方都能借此识别静默断链；
主机侧的空帧同样由服务器应答。

WebSocket 查看者可以放在 TLS 终止的 HTTP 反向代理之后：代理保留
`GET /chast` 路径，或把 `/carrier/chast` 之类的前缀改写到 `/chast`。2026-10-31
回环用例 `TestSharedCarrierWebSocketThroughTLSProxy` 在 Go 反向代理后完成了
wss 握手、双向帧与统计核对（根路径与前缀改写两种挂载）；真实 nginx/CDN 仍需
部署复核。代理后的连接若要让中继策略（黑白名单、限速、审计和统计里的查看者
地址）看到真实客户端 IP，设置 `--relay-proxy-header X-Real-IP` 或
`X-Forwarded-For`；该开关默认关闭，只作用于中继端口与共享载体的 WS 握手，
仅替换 IP 并保留代理连接的端口。直接暴露的监听不要开启，否则客户端可以伪造
来源地址。原始 TCP 的主机与查看者链路不是 HTTP，HTTP 反代无法承载，需要 L4
转发（如 nginx stream）或直接暴露；共享载体监听本身不终止 TLS。

已认证的主机链路也计入在线判定：即使 UDP keepalive 全部丢失，查询仍返回
`online:true`、有效的 `carrier_token` 与 `transport:"carrier"`，并且不再下发
过期的 UDP 候选；主机链路断开后（读超时 90 s），只有 UDP keepalive 也不新鲜时
查询才恢复为离线。此状态不再阻止 TCP 打洞：`--mode tcp`/`direct`/`auto` 的查看者
可用查询令牌经共享载体发送打洞触发。默认 `auto` 在有可验证 TCP 打洞端点时
先尝试直连；即使本地 QUIC 客户端尚未发送数据，超时也会转共享载体。已建立的
TCP 直连断开后同样转载体，回退后迟到的 TCP/UDP 不再接管会话。

### HTTP

| 方法 | 路径 | 认证 | 说明 |
| --- | --- | --- | --- |
| `POST` | `/v1/hosts` | `Authorization: Bearer <server-key>`（配置了才需要）+ 主机注册签名 | 注册或续约，可带 `hostname`/`platform`/`version` 元数据；改 ID 时带 `old_id` 与 `migrate_signature`；返回 `relay`、`relays`、`punch`、`tcp_punch`、`binding`、`carrier`、可选的 `carrier_v6` 与 `carrier_token`、迁移成功时的 `migrated_from` 与可选的 `software`；被运营者禁用的 ID（含从禁用 ID 迁移）返回 403 |
| `GET` | `/v1/hosts/{id}` | 配置了 server-key 时需要 Bearer server-key | 身份、绑定、在线状态、主机名/平台/版本、别名/标签/所有者、候选、NAT、租约中继/会合地址、TCP 打洞协调地址 `tcp_punch`、`transport`、`relay_only` 与可选的 `software`；共享载体（`carrier`/`carrier_v6`）与令牌只在该主机在线时返回；被禁用的设备返回 403 |
| `GET` | `/v1/hosts?ids=<id,...>` | 配置了 server-key 时需要 Bearer server-key | 批量查询，逗号分隔、最多 200 个 ID；返回 `hosts` 数组（字段同单机查询）、`missing` 未知 ID 列表、`denied` 被策略或禁用拒绝的 ID 列表与顶层 `software` |
| `PATCH` | `/v1/identities/{id}` | Bearer server-key | 设置或清除运营者别名/标签、集中禁用标记（`disabled`）与所有者账号（`owner`）；省略字段保持不变，`""`/`[]` 表示清除，`owner` 必须是已存在账号；禁用会立即释放租约与中继槽位并拒绝该 ID 的后续注册/lookup/票据/唤醒，失败详情见下表 |
| `POST` | `/v1/identities/bulk` | Bearer server-key | 一次禁用或启用多台设备：`ids`（1–200 个，去重）与必填 `disabled`；返回 `updated`、`missing`（记录不存在，不使整批失败）与回显的 `disabled`；每台设备走与单机 PATCH 相同的租约释放与 `device_disable`/`device_enable` 审计；分组范围令牌只能操作组内设备，越界整批 403 |
| `GET` | `/v1/identities?q=&online=&limit=&offset=` | Bearer server-key | 全量持久身份（含离线）：`identities`（注册表字段 + `online`、在线时的 `relay`/`candidate`、`last_seen_ms`）、过滤后的 `total` 与 `online`；`q` 对 ID/指纹/主机名/平台/版本/别名/标签做大小写不敏感子串匹配，`online=1`（或 `true`）只返回在线；`limit` 1–1000 默认 200、`offset` 0–1000000；`format=csv` 时按同一 `q`/`online` 过滤导出全部身份（忽略分页），列为 ID/别名/所有者/标签/主机名/平台/版本/指纹/在线/禁用/中继/候选/最近在线，表头与审计导出一样做公式注入转义 |
| `POST` | `/v1/account/login` | 用户名 + 密码（+ 可选 `totp_code`、`recovery_code`、`sms_code` 或 `email_code`；配置 `--ldap-*` 时密码也可以是目录密码） | 返回 `token`、`expires_in_ms`（30 min）、`refresh_token`、`refresh_expires_in_ms`（720 h）与 `user`；配置目录后，本地密码不匹配时改走 LDAP bind+search，已链接目录的账号只接受目录密码（目录侧禁用立即生效）；目录不可达返回 503 `the directory is unavailable` 且不计失败，目录拒绝按错误密码计数并同样在达到阈值后 429；可带 `device_id`/`device_name` 记录来源；未知用户也做一次哈希校验以拉平时间；启用两步验证后缺少验证码返回 401 与 `X-Chast-2FA: required`，错误/重放的验证码、恢复码、短信码或邮件码返回 401 与 `X-Chast-2FA: invalid`；多种验证码同时提供时优先 TOTP，其次恢复码，再次短信码，最后邮件码；密码正确但账号被封禁返回 403 `account is banned`；同一用户名+客户端 IP 连续失败达到阈值后返回 `429` 与 `Retry-After`，锁定期内正确密码也拒绝 |
| `POST` | `/v1/account/login/sms` | 用户名 + 密码 | 为启用两步验证且绑定了找回手机的账号发送 8 位短信登录码，成功返回 202 `{"status":"accepted"}`；未启用两步验证、未绑手机与网关失败同样 202，不泄露账号状态；密码错误 401、封禁 403；同一客户端 IP+用户名每分钟最多请求一次（429），被限流的请求不会替换已发出的验证码；验证码默认 10 分钟（`--sms-ttl`）有效、5 次错误后作废，登录成功时在签发令牌的同一事务中消费 |
| `POST` | `/v1/account/login/email` | 用户名 + 密码 | 为启用两步验证且绑定了找回邮箱的账号发送 8 位邮件登录码，成功返回 202 `{"status":"accepted"}`；未启用两步验证、未绑邮箱与 SMTP 发信失败同样 202，不泄露账号状态；密码错误 401、封禁 403；同一客户端 IP+用户名每分钟最多请求一次（429），被限流的请求不会替换已发出的验证码；验证码默认 30 分钟（`--recovery-ttl`）有效、5 次错误后作废，登录成功时在签发令牌的同一事务中消费 |
| `POST` | `/v1/account/refresh` | `refresh_token` | 轮换同一会话的访问/刷新令牌，返回与登录相同的字段；旧访问令牌立即失效；已轮换的刷新令牌再次提交视为泄漏/重放，返回 401 并撤销整个会话；过期或未知令牌返回 401；结果写入 `session_refresh` 审计 |
| `POST` | `/v1/account/logout` | Bearer account token | 撤销当前会话（访问令牌与刷新令牌），返回 204 |
| `GET` | `/v1/account` | Bearer account token | 当前用户、角色、可选找回邮箱/手机、两步验证状态与剩余恢复码数 `{"user":{"id","username","role","email","phone"},"two_factor":false,"recovery_codes":0}`；未设置邮箱或手机时省略对应字段 |
| `POST` | `/v1/account/password` | Bearer account token | 提交 `current_password` 与 `new_password`；原密码错误为 403、新密码不合规为 400，成功返回 204 并撤销该账号其他设备令牌，当前令牌保留 |
| `POST` | `/v1/account/email` | Bearer account token | 提交 `email` 与 `password` 设置或清除（空 `email`）找回邮箱；密码错误 403，非法邮箱 400，被其他账号占用 409；成功返回 `{"email":...}` 并写入 `account_email` 审计 |
| `POST` | `/v1/account/phone` | Bearer account token | 提交 `phone` 与 `password` 设置或清除（空 `phone`）找回手机，号码去空白/`-`/`(`/`)`/`.` 与开头 `+` 后须为 6–15 位数字；密码错误 403，非法号码 400，被其他账号占用 409；成功返回 `{"phone":...}`、写入 `account_phone` 审计并作废该账号未使用的短信验证码 |
| `POST` | `/v1/account/recover` | 无（仅用户名与 HTTP 限流） | 提交 `username`；无论账号是否存在、是否有邮箱、发信是否成功都返回 202 `{"status":"accepted"}`，未知用户不发信也不泄露；同一客户端 IP+用户名每分钟最多触发一次；未配置 SMTP 或账号存储返回 503；成功发信写入 `account_recover` 审计 |
| `POST` | `/v1/account/recover/complete` | 无 | 提交 `token` 与 `password`；令牌一次性、默认 30 分钟（`--recovery-ttl`）有效，成功返回 `{"username":...}` 并吊销该账号全部访问/刷新令牌；弱密码 400 且不消耗令牌，未知、过期、已用或被替换的令牌均为 400 |
| `POST` | `/v1/account-invitations` | Bearer server-key 或具有全局 `accounts.write` 的管理员 | 提交 `email`；SMTP 发出一次性邀请代码并返回 202。邀请有效期由 `--invitation-ttl` 控制，接受后创建普通 `user` 角色并将邀请邮箱标记为已验证；同一邮箱的新邀请会撤销旧的待处理邀请 |
| `GET` | `/v1/account-invitations` | Bearer server-key 或具有全局 `accounts.read` 的账号 | 列出最近 200 条邀请及 pending/accepted/cancelled/expired 状态；不返回邀请令牌 |
| `DELETE` | `/v1/account-invitations/{id}` | Bearer server-key 或具有全局 `accounts.write` 的管理员 | 撤销一个尚未接受且未过期的邀请，返回 204；已接受、过期或已撤销的邀请不可再次撤销 |
| `POST` | `/v1/account-invitations/accept` | 无 | 提交 `token`、`username`、`password` 创建普通查看器账号，返回用户名及已验证邮箱；邀请验证、账号创建和一次性消费在同一事务中完成 |
| `POST` | `/v1/account/recover/sms` | 无（仅用户名与 HTTP 限流） | 提交 `username`；与邮件找回一样只有 202 `{"status":"accepted"}`，未知账号、未设手机与网关失败都不泄露；同一客户端 IP+用户名每分钟最多一条；未配置短信网关或账号存储返回 503；成功发送写入 `account_recover` 审计 |
| `POST` | `/v1/account/recover/sms/complete` | 无 | 提交 `username`、8 位 `code`（可含空格/短横线）与 `password`；验证码一次性、默认 10 分钟（`--sms-ttl`，最长 1h）有效，5 次错误后作废，成功返回 `{"username":...}` 并吊销全部访问/刷新令牌；弱密码 400 且不消耗验证码，未知、过期、已用或错误验证码均为 400 |
| `POST` | `/v1/account/2fa/start` | Bearer account token | 提交当前 `password` 生成待确认的 TOTP 密钥，返回 `secret`（base32、无填充）与 `otpauth_uri`；密码错误 403、已启用时返回 409 |
| `POST` | `/v1/account/2fa/enable` | Bearer account token | 提交当前 `password` 与身份验证器的 6 位 `code` 激活待确认密钥，返回 204；成功后在同一事务中撤销该账号其他会话（当前会话保留）；未生成密钥为 400、密码或验证码不匹配为 403 |
| `POST` | `/v1/account/2fa/disable` | Bearer account token | 提交 `password` 与 `code` 关闭两步验证，返回 204；凭据或验证码错误均为 403，未启用为 400；关闭会同时清除全部恢复码 |
| `POST` | `/v1/account/2fa/recovery` | Bearer account token | 提交 `password` 与当前 `code`，重新生成 10 个一次性恢复码并返回 `{"codes":[...]}`（仅此一次）；凭据或验证码错误为 403，未启用为 400；旧恢复码全部失效 |
| `POST` | `/v1/account/webauthn/register/begin` | Bearer account token + `password` | 校验密码后签发 5 分钟注册挑战，返回 `challenge`、`rp_id`、`user_id`、`username`、`display_name`、`timeout_ms` 与现有凭据排除列表 `exclude_credentials`；密码错误 403，未配置 WebAuthn 503 |
| `POST` | `/v1/account/webauthn/register/finish` | Bearer account token | 提交 `name`、`client_data_json` 与 `attestation_object`（base64url）；校验 origin/challenge/rpIdHash/UP 与证明后保存 COSE 公钥，返回凭据视图；origin 或证明无效 403、载荷格式错误 400、重复凭据 409 |
| `GET` | `/v1/account/webauthn/credentials` | Bearer account token | 列出自己的安全密钥：`id`、`alg`、`name`、`created_at_ms`、`last_used_at_ms` |
| `POST` | `/v1/account/webauthn/credentials/remove` | Bearer account token + `password` | 提交 `password` 与 `credential_id` 删除一枚安全密钥，成功 204；密码错误 403、凭据不存在 404 |
| `POST` | `/v1/account/login/webauthn/begin` | 用户名 + 密码 | 密码正确且存在凭据时返回断言选项（`challenge`、`rp_id`、`credentials` 等）；无凭据返回 202 `{"status":"accepted"}` 以免枚举；密码错误 401、封禁 403，按用户名+IP 计入登录限流 |
| `POST` | `/v1/account/login/webauthn/finish` | 无 | 提交 `username`、`credential_id`、`client_data_json`、`authenticator_data`、`signature`（base64url）与可选 `device_id`/`device_name`；校验断言并原子消费密码登录挑战，返回与 `/v1/account/login` 相同的令牌字段；签名/挑战无效、凭据不属于该账号或重放 401，封禁 403 |
| `POST` | `/v1/account/login/webauthn/passwordless/begin` | 用户名 | 免密码登录：账号存在且有凭据时返回断言选项；未知账号与无凭据都返回 202 `{"status":"accepted"}`，既不签发挑战也不计限流失败，避免枚举与误锁；已限流 429 |
| `POST` | `/v1/account/login/webauthn/passwordless/finish` | 无 | 与密码版 finish 相同的断言字段，但只消费免密码 purpose 的挑战；返回相同令牌字段；用密码版挑战重放 401，封禁账号仅在本人生成有效断言后返回 403 |
| `GET` | `/v1/account/sessions?limit=N&offset=N` | Bearer account token | 当前账号未过期的登录会话，响应为 `{"sessions":[...],"total":N}`：公开 `id`、`device_id`、`device_name`、`created_at_ms`（登录时间）、`expires_at_ms`、`last_seen_at_ms`、`online`、`current`，以及登录来源 `login_ip`/`location`（未配置 GeoIP 时地点为空）。`limit` 为 0–1000，`offset` 非负，按 `created_at_ms` 倒序并以会话 ID 决胜；省略分页参数仍返回全部会话。`online` 仅表示最近 5 分钟有已认证请求，不代表长连接，会话是否存活仍由 refresh token 有效期决定 |
| `POST` | `/v1/account/sessions/revoke-others` | Bearer account token | 保留当前会话令牌并撤销该账号全部其他会话，返回 `{"revoked":N}`；无其他会话时为 0 |
| `PATCH` | `/v1/account/sessions/{id}` | Bearer account token | 提交 `device_name` 改名本账号的一个会话（去空白/控制字符、最长 128 字符），返回 204；空名为 400，不存在、已过期或属于他人为 404 |
| `DELETE` | `/v1/account/sessions/{id}` | Bearer account token | 撤销本账号的一个会话，返回 204；不存在或属于他人返回 404；撤销当前会话会使本设备令牌失效 |
| `GET` | `/v1/accounts` | Bearer server-key 或 admin 账号令牌 | 列出账号（`id`、`username`、`role`、`permission_ceiling`（0 表示不限制）、可选 `email`/`phone`、`created_at_ms`，被封禁时带 `banned:true`）并返回匹配总数 `total`；可选 `q`（用户名子串，大小写不敏感，`%`/`_` 按字面量）、`role`（精确角色，非法角色 400）、`limit`（0–1000）与 `offset`，省略或为 0 的 `limit` 返回全部；`format=csv` 导出全部匹配行（忽略 `limit`/`offset`，列 `id,username,role,email,phone,permission_ceiling,banned,created_at`）；普通账号令牌返回 403，未启用账号存储返回 503 |
| `POST` | `/v1/accounts` | Bearer server-key 或 admin 账号令牌 | 提交 `username`、`password`（省略时生成一次性随机密码并在响应中返回）、可选 `role`（`admin`/`user`，默认 `user`）与可选 `email`/`phone`；重复用户名/邮箱/手机 409，非法用户名/密码/角色/邮箱/手机 400 |
| `PATCH` | `/v1/accounts/{username}` | Bearer server-key 或 admin 账号令牌 | 修改 `role`；不允许自我降级，目标为最后一个 admin 时返回 409，未知账号 404 |
| `DELETE` | `/v1/accounts/{username}` | Bearer server-key 或 admin 账号令牌 | 删除账号及其令牌与地址簿，返回 204；目标为最后一个 admin 且库中还有其他账号时 409，未知账号 404 |
| `POST` | `/v1/accounts/{username}/ban` | Bearer server-key 或 admin 账号令牌 | 封禁账号：删除其全部访问与刷新令牌，密码登录返回 403；最后一个可用 admin 不能封禁（409），未知账号 404；写入 `account_ban` 审计 |
| `DELETE` | `/v1/accounts/{username}/ban` | Bearer server-key 或 admin 账号令牌 | 解除封禁，下次登录恢复；写入 `account_unban` 审计；未知账号 404 |
| `POST` | `/v1/accounts/{username}/password` | Bearer server-key 或 admin 账号令牌 | 重置密码（空 body 生成一次性随机密码并在响应中返回）并吊销该账号全部会话；未知账号 404 |
| `POST` | `/v1/accounts/{username}/email` | Bearer server-key 或 admin 账号令牌 | 提交 `email` 设置或清除（空串）账号的找回邮箱；重复邮箱 409、非法邮箱 400、未知账号 404，写入 `account_email` 审计 |
| `POST` | `/v1/accounts/{username}/phone` | Bearer server-key 或 admin 账号令牌 | 提交 `phone` 设置或清除（空串）账号的找回手机并作废未用验证码；重复手机 409、非法号码 400、未知账号 404，写入 `account_phone` 审计 |
| `POST` | `/v1/accounts/{username}/recover` | Bearer server-key 或 admin 账号令牌 | 为账号签发密码重置令牌并发邮件，返回 202 `{"status":"sent"}`；令牌只出现在邮件与链接中，审计记 `account_recover`；同一账号 10 分钟节流 429，未知账号 404，无找回邮箱 400，邮件失败 502，未配置邮件 503 |
| `POST` | `/v1/accounts/{username}/sms` | Bearer server-key 或 admin 账号令牌 | 为账号签发一个短信验证码并交给网关，返回 202 `{"status":"sent"}`，响应与审计都不含验证码；未知账号或未设手机 400，网关失败 502，未配置短信 503 |
| `POST` | `/v1/accounts/{username}/2fa/reset` | Bearer server-key 或 admin 账号令牌 | 清除账号的两步验证密钥，返回 204；未知账号 404 |
| `POST` | `/v1/accounts/{username}/permissions` | Bearer server-key 或 admin 账号令牌 | 提交 `permission_ceiling` 设置该账号的会话权限上限（0 表示不限制），返回更新后的账号；与设备策略上限取交集，下次签发接入票据时生效（已签发票据最长 60 秒后失效）；未知账号 404，负数或超出 32 位 400，写入 `account_session_cap` 审计 |
| `GET` | `/v1/accounts/{username}/sessions?limit=N&offset=N` | Bearer server-key 或 admin 账号令牌 | 分页列出该账号当前有效的登录会话，响应含 `sessions` 与 `total`（字段同账号自助接口，包括登录时间、最近活动、`online` 与 `current`）；`limit` 为 0–1000、`offset` 非负，非法值 400。调用者查看自己的账号时当前会话带 `current:true`，未知账号 404，普通账号令牌 403 |
| `DELETE` | `/v1/accounts/{username}/sessions/{id}` | Bearer server-key 或 admin 账号令牌 | 撤销该账号的一个登录会话（访问与刷新令牌一并删除），返回 204；会话不属于该账号或已过期 404，撤销调用者自身当前会话 409；写入 `session_revoke` 审计 |
| `POST` | `/v1/accounts/{username}/sessions/revoke-all` | Bearer server-key 或 admin 账号令牌 | 撤销该账号的全部登录会话并返回 `{"revoked":N}`；调用者以该账号登录时保留调用会话（相当于“其他设备全部退出”）；写入 `session_revoke` 审计 |
| `GET` | `/v1/addressbook?since=N` | Bearer account token | 返回当前 `revision`、存活条目 `peers`、存活分组 `groups`，以及 `since` 之后的条目变更/墓碑 `changes` 与分组变更 `group_changes`；省略 `since` 时从 0 开始，越界值回落到全量历史 |
| `PATCH` | `/v1/addressbook/peers/{id}` | Bearer account token | 添加或部分更新名称/标签/`group_id`/`position`；省略字段保持不变，`""`/`[]` 清除，标签去重，`position` 必须非负；只带 `group_id` 时要求条目与目标分组都存在；可选正整数 `if_revision` 作为条目级并发令牌，过期/缺失/已删除返回 409，省略时仍为最后写入者优先 |
| `POST` | `/v1/addressbook/peers/bulk-move` | Bearer account token | 原子移动 1–200 个条目到 `group_id`（空串为未分组）；请求中的重复 peer ID 自动去重，每项可带正整数 `if_revision`；任一未知条目、未知分组或过期修订都整批回滚。实际移动项共享一个新修订号，已在目标分组的项回列 `unchanged`，全部未变化时不推进修订 |
| `DELETE` | `/v1/addressbook/peers/{id}` | Bearer account token | 删除条目；不存在返回 404 |
| `PATCH` | `/v1/addressbook/groups/{id}` | Bearer account token | 创建、改名、改上级或排序分组；名称去除首尾空白且最长 64 字符，重复使用同一 ID 会复活已删除分组；`parent_id` 空串表示根，上级须为同一账号的存活分组，挂到自己/后代之下或深度超 8 返回 400；`position` 必须非负；可选正整数 `if_revision` 作为分组级并发令牌，过期/缺失返回 409 |
| `DELETE` | `/v1/addressbook/groups/{id}` | Bearer account token | 删除分组并写分组墓碑，子分组上移到被删组的上级，组内存活条目逐个解除归组并推进修订，同一事务撤销该分组的共享授权；可选 `?if_revision` 校验，不存在返回 404 |
| `GET` | `/v1/addressbook/groups/export` | Bearer account token | 导出当前账号全部存活分组，固定返回 `format=chast-addressbook-groups`、`version=1` 与稳定的 `groups` 数组；每项只含 `id`/`name`/`parent_id`/`position`，不导出设备、成员关系、修订号、时间戳或墓碑 |
| `POST` | `/v1/addressbook/groups/import` | Bearer account token | 原子导入严格 JSON 分组结构；请求体限 1 MiB、单包最多 256 个分组，拒绝未知字段和尾随 JSON。`conflict=reject`（默认）遇任一存活 ID 整包 409，`skip` 保留已有分组，`update` 创建新分组并更新变化分组；所有校验完成后才写库，实际写入共享一个新修订号和时间戳，响应按 `created`/`updated`/`skipped`/`unchanged` 分类 |
| `GET` | `/v1/addressbook/grants` | Bearer account token | 返回授出 `outgoing` 与收到 `incoming` 两组授权；每项含 `username`、`permission` 与可选的 `group_id`（空表示整本）；`target_kind` 为 `group`/`everyone` 时 `username` 为空，`target_id`/`target_name` 标明账号组 |
| `POST` | `/v1/addressbook/grants` | Bearer account token | 提交 `username`、`permission` 与可选 `group_id` 授权整本或某个分组；同一范围重复提交幂等并可改权限；未知用户/分组 404、非法分组 ID 400、自共享 400。可用 `target` 改为 `group`（配 `target_id`，要求调用者是该组成员）或 `everyone`，此时不能再带 `username` |
| `DELETE` | `/v1/addressbook/grants/{username}` | Bearer account token | 不带查询参数撤销该用户全部授权；带 `?group_id=<id>`（可为空串）只撤销该范围；不存在 404 |
| `DELETE` | `/v1/addressbook/grants/targets` | Bearer account token | 撤销账号组/Everyone 授权：`?kind=group&target_id=<id>` 或 `?kind=everyone`；带 `group_id` 只撤销该范围；不存在 404。每条实际删除的授权分别写入 `address_book_group_revoke` 或 `address_book_everyone_revoke` 审计，`detail` 含属主、目标名称、权限、地址簿范围及 `explicit_scope`/`explicit_all` 原因 |
| `GET` | `/v1/addressbook/shared` | Bearer account token | 授权给我的地址簿：`books[].peers`/`groups` 只含授权范围，`scopes` 列出整本与分组权限，`permission` 为最高权限 |
| `POST` | `/v1/addressbook/shared/{owner}/peers` | Bearer account token | 在属主地址簿新增条目，可选 `group_id`；需要整本或目标分组的读写权限；可选 `if_revision`（属主地址簿修订号），409 时需重新读取 |
| `PATCH` | `/v1/addressbook/shared/{owner}/peers/{id}` | Bearer account token | 修改属主条目；需要整本或该条目所属分组的读写权限，可选 `if_revision`，409 时需重新读取 |
| `DELETE` | `/v1/addressbook/shared/{owner}/peers/{id}` | Bearer account token | 删除属主条目；需要整本或该条目所属分组的读写权限，可带 `?if_revision` |
| `GET` | `/v1/addressbook/shared/{owner}/grants` | Bearer account token | 查看属主地址簿的授出授权（含 `group_id`）；要求整本 `control` |
| `POST` | `/v1/addressbook/shared/{owner}/grants` | Bearer account token | 提交 `username`、`permission` 与可选 `group_id`；要求整本 `control`，分组级 `control` 不能管理授权 |
| `DELETE` | `/v1/addressbook/shared/{owner}/grants/{username}` | Bearer account token | 撤销属主地址簿的授权；不带参数撤销全部范围，带 `?group_id=<id>` 只撤销该范围；要求整本 `control` |
| `DELETE` | `/v1/hosts/{id}` | Bearer server-key | 主机主动下线并释放中继端口，保留永久身份 |
| `DELETE` | `/v1/identities/{id}` | Bearer server-key | 管理员重置丢失密钥的主机身份 |
| `POST` | `/v1/hosts/{id}/audit` | 主机 Ed25519 签名（按 `audit_ref`） | 主机上报一条入站审计：`kind`（`session`/`file`）、`audit_ref`、时间/方向/文件名/大小/结果/说明，以及 `signature`。签名覆盖域分隔的规范消息 `chast-host-audit-v1`；未知主机 404、签名无效 401、时间偏差超过 2 分钟或字段非法 400。会话与查看器记录按引用合并，文件保存为主机逐文件行；返回 201 与规范化后的记录 |
| `POST`/`GET`/`PATCH`/`DELETE` | `/v1/hosts/{id}/recordings/uploads[/{upload}]`；完成为 `POST .../{upload}/complete` | 主机 API Bearer + 注册设备 Ed25519 签名 | 远程请求必须使用 HTTPS；仅 loopback HTTP 可用于隔离测试。主机分段归档使用与账号上传相同的持久化会话、配额、保留和最终 SHA-256 校验。`POST` 元数据含 `name`、`size`、`started_at_ms`、`duration_ms`、稳定 `idempotency_key`；`PATCH` 带 `X-Upload-Offset` 与小写十六进制 `X-Chunk-SHA256`。签名头 `X-Host-Timestamp`/`X-Host-Signature` 绑定主机 ID、HTTP 方法、upload ID、时间、offset、长度、分片摘要及开始元数据；签名域为 `chast-host-recording-upload-v1`。归档账号仅从注册表设备 `owner` 解析，不接受客户端指定；无 owner、封禁账号或禁用设备拒绝。账号库以 `(host_id, idempotency_key)` 持久绑定首次 owner，owner 变化后旧任务不能转移到新账号。agent 已接入默认关闭的持久任务 worker和服务端 offset 恢复；C++ producer、tunnel TLS CA/代理与强杀续传以及真实 `chast-host` 父子进程归档 loopback E2E 已通过。生产部署、双机验收及主机源文件自动清理策略仍待 |
| `GET` | `/v1/server` | 无 | 服务器公钥、会合地址、TCP 打洞协调地址（`tcp_punch`）、共享载体（`carrier`/`carrier_v6`）、中继地址列表、独立节点健康、TTL、是否启用 TLS、可选的 `software`，以及会合/中继 UDP 套接字的生效接收缓冲 |
| `GET` | `/v1/stats` | 配置了 server-key 时需要 | 注册数、身份数、中继与共享载体计数、审计计数、中继地址数、`relay_nodes` 与节点健康 |
| `GET` | `/v1/audit?limit=N&group=<id>&action=<action>&user=<name>&host=<id>&before_id=<id>&since=<ms\|RFC3339>&until=<ms\|RFC3339>&format=json\|csv` | Bearer server-key 或具备审计资源的账号令牌 | 账号安全审计（登录、登出、改密、两步验证与恢复码、会话撤销与改名、角色与管理操作），按时间倒序；`limit` 为 1–200（默认 50），`group` 将范围收窄到当前成员，`action` 精确过滤，`user` 按用户名精确过滤（含未知账号的失败登录），`host` 按 `host_id` 大小写不敏感精确过滤；所有非空条件取交集，`before_id` 取上一页返回的 `next_before_id` 续页；`since`/`until` 按 `created_at` 收窄为闭区间，接受 unix 毫秒或 RFC3339，任一端可省略，负数、无法解析或 `since` 晚于 `until` 返回 400；返回 `events`（含 `id`、`created_at_ms`、`username`、`action`、`detail`、`client_ip`、`location`、`host_id` 与 `success`）与仅在该页已满时给出的 `next_before_id`；`format=csv` 改为下载整表（忽略分页参数，保留全部分组/账号/主机/动作与时间条件），未启用账号存储返回 503 |
| `POST` | `/v1/account/connections` | Bearer account token | 查看器上报一次已结束的会话：`peer_id`、起始/结束毫秒时间、`success`、可选 `detail` 与 `direction`；返回 201 与规范化后的记录；`peer_id` 为空、结束早于开始、跨度过大或方向非法返回 400 |
| `GET` | `/v1/account/connections?limit=N&before_id=<id>` | Bearer account token | 当前账号自己的连接记录，按上报顺序倒序（最新在前）；`limit` 为 1–200（默认 50），可用 `next_before_id` 续页 |
| `GET` | `/v1/audit/connections?limit=N&group=<id>&username=<name>&host=<id>&before_id=<id>&since=<ms\|RFC3339>&until=<ms\|RFC3339>&format=json\|csv` | Bearer server-key 或具备审计资源的账号令牌 | 运营者连接审计，可按分组、用户名与主机 ID 同时过滤（大小写不敏感，空值表示全部；主机匹配 `host_id` 或 `peer_id`，所有非空条件取交集），按上报顺序倒序（最新在前）；`limit` 为 1–200（默认 50），可用 `next_before_id` 续页；`since`/`until` 按 `started_at` 收窄为闭区间（unix 毫秒或 RFC3339，任一端可省略，非法窗口返回 400）；每项含 `audit_ref`、`host_id` 与 `source`（`viewer`/`host`/`both`）；`format=csv` 下载整表并沿用分组/用户名/主机与时间窗，忽略分页参数；未启用账号存储返回 503 |
| `POST` | `/v1/account/file-transfers` | Bearer account token | 查看器上报一个轮询窗口内结束的文件传输：`peer_id`、`direction`（`upload`/`download`）、可选 `name`/`size`、`files`（默认 1）、`success`、可选 `detail` 与 `occurred_at_ms`；返回 201；空对端、未知方向、负大小或文件数越界返回 400 |
| `GET` | `/v1/account/file-transfers?limit=N&before_id=<id>` | Bearer account token | 当前账号自己的文件传输记录，按上报顺序倒序（最新在前）；`limit` 为 1–200（默认 50），可用 `next_before_id` 续页 |
| `GET` | `/v1/audit/file-transfers?limit=N&group=<id>&username=<name>&host=<id>&before_id=<id>&since=<ms\|RFC3339>&until=<ms\|RFC3339>&format=json\|csv` | Bearer server-key 或具备审计资源的账号令牌 | 运营者文件传输审计，可按分组、用户名与主机 ID 同时过滤（大小写不敏感，空值表示全部；主机匹配 `host_id` 或 `peer_id`，所有非空条件取交集），按上报顺序倒序（最新在前）；`limit` 为 1–200（默认 50），可用 `next_before_id` 续页；`since`/`until` 按 `occurred_at` 收窄为闭区间（unix 毫秒或 RFC3339，任一端可省略，非法窗口返回 400）；主机逐文件行与查看器汇总行并存；`format=csv` 下载整表并沿用分组/用户名/主机与时间窗，忽略分页参数；未启用账号存储返回 503 |
| `POST` | `/v1/account/recordings?name=<文件名>&peer_id=<id>&started_ms=<毫秒>&duration_ms=<毫秒>` | Bearer account token | 上传一段查看器录制：请求体为 MP4 原始字节，元数据在查询串（文件名可为 UTF-8，响应与下载用 RFC 5987 名称）；服务端边写边算 SHA-256，超出 `--recordings-max-mb` 或账号配额返回 413，空请求体返回 400，成功返回 201 与录制记录、`usage_bytes`、`quota_bytes`；未启用归档返回 503 |
| `GET` | `/v1/account/recordings` | Bearer account token | 当前账号的上传录制，最新在前，附带 `usage_bytes`、`quota_bytes` 与 `max_upload_bytes`（0 表示不限） |
| `GET` | `/v1/account/recordings/{id}` | Bearer account token | 下载自己的录制，`video/mp4` 附件；只按账号隔离，未知 ID 或文件已缺失返回 404 |
| `DELETE` | `/v1/account/recordings/{id}` | Bearer account token | 删除自己的录制（元数据与文件），返回 204；未知 ID 返回 404 并记一条失败审计（含跨账号尝试） |
| `GET` | `/v1/recordings?username=<name>&limit=N&before_id=<id>` | Bearer server-key 或 `readonly` 及以上账号令牌 | 运营者跨账号列出录制，`username` 按属主过滤（大小写不敏感，空值表示全部），按上传顺序倒序（最新在前）；`limit` 为 1–200（默认 50），可用 `next_before_id` 续页；返回 `recordings`（含属主 `username`）、过滤范围内的 `usage_bytes` 与 `total`、`max_upload_bytes`；未启用归档返回 503 |
| `GET` | `/v1/recordings/{id}` | Bearer server-key 或 `readonly` 及以上账号令牌 | 运营者下载任意账号的录制，`video/mp4` 附件（RFC 5987 名称）；未知 ID 或文件已缺失返回 404；未启用归档返回 503 |
| `DELETE` | `/v1/recordings/{id}` | Bearer server-key 或 `operator` 及以上账号令牌 | 运营者删除任意账号的录制（元数据与文件），返回 204；未知 ID 返回 404 并记一条失败审计；成功写 `recording_delete` 审计，记在录制属主名下并在 `detail` 注明 `by=<操作者>`；未启用归档返回 503 |
| `GET` | `/metrics` | 配置了 server-key 时需要 | Prometheus 文本格式指标 |
| `GET` | `/healthz` | 无 | 存活检查 |
| `GET`/`HEAD` | `/admin/` | 无（页面先用 server-key 或账号令牌调用 `/v1/*`；账号可用安全密钥或 OIDC 单点登录） | 内嵌 Web 管理台：只提供 `index.html`、`app.js`、`style.css`，其他路径一律 404；响应带 CSP（仅同源、无内联脚本/样式）、`nosniff`、`no-store`、`no-referrer` 与 `X-Frame-Options: DENY`；`GET /admin` 以 301 跳到 `/admin/` |
| `GET`/`HEAD` | `/software/{name}` | 无 | 仅设置 `--software-dir` 时注册：公布该目录下单层发布文件（名称限 `[A-Za-z0-9._-]`，无目录列表，其他路径一律 404），带 `application/octet-stream` 与附件名，支持 Range/ETag/Last-Modified |

主机私钥由 `--key` 派生（`SHA-256("chast-host-identity-v1\n" + key)` 作为
Ed25519 种子），服务端只保存公钥与可选指纹。首次注册把 ID 永久绑定到该公钥；
续约必须由同一私钥签名，指纹也只在首次登记时可采用，防止他人用同一 ID
换绑或劫持中继端口。`DELETE /v1/identities/{id}` 是丢失密钥时的人工出口。

主机改 ID 时在注册体里同时提交 `old_id` 与 `migrate_signature`：签名用旧 ID
上已绑定的私钥对 `old_id`、新 `id` 与同一 `timestamp` 做域分离签名
（`identity.MigrateMessage`，域 `chast-id-migrate-v1`）。服务端验签后把持久
记录原地移到新 ID，保留 `created_at`、别名、标签与指纹，删除旧记录并释放旧
租约与中继槽位；成功响应带 `migrated_from`。旧 ID 属于其他公钥返回 403，
新 ID 已被其他公钥占用按密钥不匹配拒绝，旧 ID 不存在视为幂等成功（迁移重试
或已迁移后重启）。没有 `old_id` 的普通注册行为不变。

示例：

```json
POST /v1/hosts
{"id":"devbox","public_key":"<base64url>","fingerprint":"AB12...",
 "hostname":"Studio PC","platform":"windows/amd64","version":"1.2.3",
 "timestamp":1761300000,"signature":"<base64url>"}
→ 200 {"id":"devbox","relay":"203.0.113.5:41007",
       "relays":["203.0.113.5:41007","203.0.113.6:41007"],
       "punch":"203.0.113.5:8444",
       "expires_in_sec":60,"public_key":"<base64url>",
       "server_public_key":"<base64url>","binding":"CHASTB1...",
       "carrier":"203.0.113.5:8445","carrier_v6":"[2001:db8::5]:8445",
       "carrier_token":"<32 hex>",
       "software":{"version":"2.1.0","url":"https://downloads.example.com/chast-2.1.0.exe"}}

GET /v1/hosts/devbox
→ 200 {"id":"devbox","online":true,"candidate":"198.51.100.7:51234",
       "candidates":["198.51.100.7:51234","192.168.1.7:51234"],
       "local_addrs":["192.168.1.7:51234"],"nat_type":"asymmetric",
       "upnp_port":50000,
       "hostname":"Studio PC","platform":"windows/amd64","version":"1.2.3",
       "alias":"Studio PC","tags":["office","prod"],
       "relay":"203.0.113.5:41007","punch":"203.0.113.5:8444",
       "fingerprint":"AB12...","public_key":"<base64url>",
       "server_public_key":"<base64url>","binding":"CHASTB1...",
       "carrier":"203.0.113.5:8445","carrier_token":"<32 hex>",
       "software":{"version":"2.1.0","url":"https://downloads.example.com/chast-2.1.0.exe"},
       "last_seen_ms":1200,"expires_in_ms":48000}

GET /v1/hosts?ids=devbox,office-pc,retired
→ 200 {"hosts":[{"id":"devbox","online":true,…},
                {"id":"office-pc","online":false,…}],
       "missing":["retired"]}

PATCH /v1/identities/devbox
{"alias":"Studio PC","tags":["office","prod"]}
→ 200 {"id":"devbox","alias":"Studio PC","tags":["office","prod"]}

POST /v1/account/login
{"username":"alice","password":"<password>","device_id":"office-pc",
 "device_name":"Office PC"}
→ 200 {"token":"<32 random bytes base64url>","expires_in_ms":1800000,
       "refresh_token":"<32 random bytes base64url>",
       "refresh_expires_in_ms":2592000000,
       "user":{"id":"<user id>","username":"alice"}}

POST /v1/account/refresh
{"refresh_token":"<refresh token>"}
→ 200 {"token":"<new access token>","expires_in_ms":1800000,
       "refresh_token":"<new refresh token>",
       "refresh_expires_in_ms":2592000000,
       "user":{"id":"<user id>","username":"alice"}}

GET /v1/account
Authorization: Bearer <account token>
→ 200 {"user":{"id":"<user id>","username":"alice"},"two_factor":true,
       "recovery_codes":9}

POST /v1/account/2fa/start
Authorization: Bearer <account token>
{"password":"<password>"}
→ 200 {"secret":"JBSWY3DPEHPK3PXP...","otpauth_uri":"otpauth://totp/chast:alice?..."}

POST /v1/account/2fa/enable
Authorization: Bearer <account token>
{"password":"<password>","code":"123456"}
→ 204

POST /v1/account/2fa/recovery
Authorization: Bearer <account token>
{"password":"<password>","code":"123456"}
→ 200 {"codes":["ABCD-EFGH-IJKL-MNOP", "QRST-UVWX-YZ23-4567", "..."]}

GET /v1/account/sessions?limit=20&offset=0
Authorization: Bearer <account token>
→ 200 {"sessions":[
         {"id":"<12 random bytes hex>","device_id":"office-pc",
          "device_name":"Office PC","created_at_ms":1761300000000,
          "expires_at_ms":1763892000000,"last_seen_at_ms":1761300120000,
          "online":true,"current":true},
         {"id":"<12 random bytes hex>","created_at_ms":1761200000000,
          "expires_at_ms":1763792000000,"last_seen_at_ms":1761200000000,
          "online":false,"current":false}],
        "total":2}

GET /v1/addressbook?since=12
Authorization: Bearer <account token>
→ 200 {"revision":18,
       "peers":[{"id":"devbox","name":"Office PC","tags":["office"],
                 "group_id":"work","position":1,
                 "updated_at_ms":1761300000000,"revision":14},
                {"id":"lab","updated_at_ms":1761299000000,"revision":15}],
       "groups":[{"id":"work","name":"Work","parent_id":"","position":1,
                  "updated_at_ms":1761300200000,"revision":17}],
       "changes":[{"id":"oldbox","updated_at_ms":1761300100000,
                   "revision":13,"deleted":true},
                  {"id":"lab","updated_at_ms":1761299000000,"revision":15}],
       "group_changes":[{"id":"oldgroup","updated_at_ms":1761300300000,
                         "revision":18,"deleted":true}]}

PATCH /v1/addressbook/peers/devbox
Authorization: Bearer <account token>
{"name":"Office PC","tags":["office","prod"],"group_id":"work"}
→ 200 {"id":"devbox","name":"Office PC","tags":["office","prod"],
       "group_id":"work","updated_at_ms":1761300000000,"revision":16}

PATCH /v1/addressbook/groups/work
Authorization: Bearer <account token>
{"name":"Work","parent_id":"","position":1}
→ 200 {"id":"work","name":"Work","parent_id":"","position":1,
       "updated_at_ms":1761300200000,"revision":17}
```

`if_revision` 是条目级乐观并发令牌：客户端回传上次读到的条目 `revision`，若该
条目在此之后被改名、改标签、移动分组或删除（也包括从未以该修订号存在），服务端
返回 409 `{"error":"address book peer changed elsewhere"}` 且不写入任何字段；
`if_revision` 必须为正整数，`0` 或负数返回 400。省略该字段（旧客户端、查看器
同步上传）保持最后写入者优先。分组改名同样接受 `if_revision`（冲突 409），
删除分组用 `?if_revision=N` 查询参数；共享地址簿的
`PATCH`/`DELETE /v1/addressbook/shared/{owner}/peers/{id}` 接受同一令牌
（删除用 `?if_revision=N` 查询参数），冲突同样返回 409；共享新增
`POST /v1/addressbook/shared/{owner}/peers` 也接受 `if_revision`，含义是
属主地址簿修订号（新条目没有自己的条目修订号），不匹配同样 409 且不写入，
省略时保持最后写入者优先。

分组与条目共享同一账号的地址簿修订号：创建和改名都走 `PATCH`，删除先把
分组写成墓碑，再给组内每个存活条目单独推进修订号并清空 `group_id`，因此一次
`GET ?since=N` 能同时返回分组墓碑与被解绑条目的新修订。分组 ID 与 peer ID
使用同一套 ID 校验，组名去空白后最长 64 字符；只改 `group_id` 的 `PATCH`
要求条目与目标分组都存在，已删除的分组不能再被归入。
批量移动使用 `POST /v1/addressbook/peers/bulk-move`，请求形如
`{"group_id":"lab","peers":[{"id":"peer-a","if_revision":3},{"id":"peer-b"}]}`
；服务端在读取任一存活条目前先校验数量、ID、目标分组和重复项，随后在同一
事务内核对全部条目与可选修订，任一失败都不改行。所有实际移动项共享一个新
条目修订号；全部已在目标分组时返回当前书修订和 `unchanged`，不再推进书修订。
分组树与排序：`parent_id` 只能指向同一账号的存活分组（空串为根），自指、
挂到后代或超过 8 层返回 400；`position` 必须非负，分组按
`position, name, group_id` 排序、条目按 `position, peer_id` 排序，默认 0
保持旧库原有顺序。删除分组时子分组在同一事务内上移到被删组的上级并各自
推进修订号，随后组内条目解绑、分组墓碑与授权撤销一起提交。共享读取中，
分组授权覆盖整棵子树，祖先分组只作为容器返回。查看器首次启动后的
第一次同步固定发送 `since=0`，因为分组名称只保存在内存中；之后沿用缓存修订
号增量同步。本地非空分组优先并回传到服务端，本地分组 ID 已不在服务端存活
列表时归一为未分组。设备菜单“移动到分组”先写本地 `devices.json`，再尽力
`PATCH`，失败时保留本地修改并在下次同步重试。首页标题栏“批量移动”支持多选
已保存设备、选择目标分组并发送一次原子请求；成功响应的实际移动项共享修订号
并一次写回 `devices.json`，冲突时重新拉取整批所选设备。首页“我的设备”支持大小写不
敏感的名称/ID/标签搜索与标签芯片筛选：芯片取卡片上实际展示的标签（账号标签
优先，否则主机自报标签），多选按并集匹配；筛选会同步收窄分组标题与成员计数，
无匹配时可一键清除，已选标签从所有卡片消失后自动失效。

设备菜单“唤醒”向同网段广播 Wake-on-LAN 魔法包（6 个 `0xFF` 后跟 16 份
MAC），目标端口 9。MAC 接受 `AA:BB:CC:DD:EE:FF`、`AA-BB-...` 与无分隔的
12 位十六进制，保存前统一成大写冒号格式；无效输入清空已存地址。MAC 只保存在
本地 `devices.json`，不上传账号地址簿。同网段直发要求查看器与目标处于同一
广播域、目标网卡与固件已开启 WOL。

跨子网时勾选“通过连接服务转发”，查看器改为
`POST /v1/hosts/{id}/wake`（`{"mac":"AA:BB:CC:DD:EE:FF"}`）。服务端把请求
放入内存队列（作业 60 s 有效、每目标 30 s 冷却、最多 64 个作业），并记录
目标主机最后一次注册上报的链路（每个 IPv4 网卡的定向广播 `host:9`，不含
`255.255.255.255`）。带 `--wake-relay` 的主机代理在注册时同样上报自己的
链路。运营者必须通过 `--wake-relay-policy wake-relays.json` 配置目标设备允许的
代理 ID，例如：

```json
{"office-pc":["office-relay"],"home-pc":["home-relay-a","home-relay-b"]}
```

应先确认这些代理已经注册、ID 绑定到预期设备的公钥，再将其加入允许名单。
该文件仅由服务端运营者维护，启动时读取；修改后需要重启服务。
也可设置 `CHAST_WAKE_RELAY_POLICY` 或 INI 中的 `wake-relay-policy`。
缺省不配置时，或目标没有允许的代理时，转发唤醒返回 409；旧部署升级后需要
补充此配置。本地同网段直发不受影响。配置文件无法读取或格式错误会阻止服务启动。

注册续期取作业时，服务端只把作业投递给允许名单内、与目标链路至少有一个共同
端点的 relay 代理，作业里携带目标链路；代理发送前再与当前网卡求交集，只向该
定向广播发送 102 字节包。未启用 relay 的代理不会收到作业；目标从未上报
链路（例如旧客户端）时唤醒返回 409，而不是向所有代理的局域网盲目广播。
`--wake-targets` 可覆盖上报与发送目标（逗号分隔的 `host:port`，用于本机
诊断）。鉴权接受 server-key 或账号令牌：管理员可唤醒任意目标，其他账号只能
唤醒地址簿或共享地址簿内的目标；成功与冷却/队列/无链路/无授权代理拒绝都写入
`device_wake` 审计。广播端点仅用于选路，授权由目标到代理的允许名单决定，
不同站点使用相同的私网网段也不会自动收到对方作业。查看器不会绕过主机权限或代替
远程开机流程。

`alias`/`tags` 只能由运营者经带 server-key 的 `PATCH` 或回环管理台维护；
主机注册和续约不会改写它们，离线记录同样保留。账号令牌只解锁
`/v1/account*` 与 `/v1/addressbook*`，访问运营者路由仍需要 server-key；
反之 server-key 也不能当账号令牌使用。密码用 PBKDF2-SHA256（210000 轮、
16 字节随机盐、32 字节派生密钥）保存，格式为自描述的
`pbkdf2-sha256$210000$<salt>$<hash>`；登录令牌是 32 字节随机值，数据库只存
其 SHA-256，修改密码会删除该用户全部令牌。用户名大小写不敏感，地址簿按
用户隔离，删除用户时令牌与地址簿随外键级联删除。账号分 `admin`、`operator`、
`readonly` 与 `user` 四种角色：首个创建的账号（以及旧库升级时最早创建的账号）
为 `admin`，其余默认 `user`。`/v1/accounts*` 管理接口同时接受 server-key 与
admin 账号令牌，普通账号令牌返回 403；支持列出、创建（可生成一次性密码）、
改角色、删除、封禁/解封、重置密码、清除两步验证，以及查看并撤销任一账号的
登录会话（单个设备或全部退出，调用者自己的当前会话除外）。系统始终保留至少一个可用 admin：最后一个
admin 不能降级或封禁；只有当库中还有别的账号时也不能删除最后一个 admin
（删除全部账号后，下一个新建账号会重新成为 admin）。封禁会立即吊销该账号
全部访问与刷新令牌，密码正确时登录返回 403，但错误密码仍按普通失败处理，
不向未通过密码校验的人暴露封禁状态。角色变更与管理操作写入账号安全审计。

登录失败在 10 分钟窗口内累计 5 次后，把“用户名小写 + 客户端 IP”锁定 1 分钟，
期间返回 `429` 与 `Retry-After`，正确密码也不会放行；成功登录清零。可用
`--login-max-failures`、`--login-window`、`--login-lockout` 调整，
`--login-max-failures 0` 关闭。计数写入 `state.db` 的 `login_locks` 表，重启后
锁定仍生效，同一数据库上的多个实例读取同一份状态；每次失败在
`BEGIN IMMEDIATE` 事务内读取、累加并写回，因此共享数据库的实例并发失败不会
互相覆盖计数；两个实例同时冷启动时，WAL 切换遇 `SQLITE_BUSY` 会重试，迁移
加列也按已存在处理。空闲 30 分钟且未锁定的键
会被定期清理。`--state` 为空时退回进程内存。操作者可用管理台
`user unlock <name>` 清除该用户名在所有客户端 IP 上的失败与锁定记录，
命令写入 `login_unlock` 审计。
每次登录生成独立的公开 `session_id`，并保存登录请求可选的
`device_id`/`device_name`（去控制字符，限 64/128 字符）；会话记录不返回令牌
本身，`DELETE /v1/account/sessions/{id}` 只允许撤销同一用户的会话。旧库启动
时自动补齐会话列并为存量令牌回填公开会话 ID，公开 ID 有部分唯一索引。账号
schema v18 的令牌记录同时保存 `login_at` 与 `last_seen_at`：认证最多每分钟
刷新一次最近活动，刷新令牌不会改变登录顺序；会话列表按登录时间倒序、会话 ID
决胜，并以最近 5 分钟有已认证请求计算 `online`。两个会话列表都接受
`limit=0..1000` 与非负 `offset` 并返回 `total`，省略时保持全部列表兼容。查看器
登录默认携带本机主机名，账号对话框的“设备会话”列出设备、标记当前设备并允许
逐个退出或一键退出全部其他设备：`POST /v1/account/sessions/revoke-others`
保留调用者令牌并删除该账号其余会话，返回 `{"revoked":N}` 并写
`session_revoke` 审计。对话框也可用 `PATCH /v1/account/sessions/{id}` 改名设备
（含当前设备），名称去空白与控制字符、最长 128 字符，空名返回 400，成功后
写 `session_rename` 审计；改名只更新显示名，不影响令牌。账号对话框还可以
修改密码：`POST /v1/account/password` 校验
当前密码（错误返回 403，不当作令牌失效），新密码沿用 8–128 字节规则；
成功后当前会话保留、该账号其他令牌全部撤销，其他设备必须用新密码重新登录。
管理台重置密码（`user passwd`）与邮件令牌找回是忘记密码时的两个出口。

账号可选设置唯一的找回邮箱（大小写不敏感比较，一个邮箱只能属于一个账号）：
已登录用户用 `POST /v1/account/email` 设置或清空，管理员用 `POST
/v1/accounts/{username}/email` 或管理台 `user email` 代设，两种自助修改都要求
当前密码，避免被借用的令牌把后续找回邮件改到攻击者邮箱。忘记密码时
`POST /v1/account/recover` 只接收用户名：账号存在且有邮箱时生成 32 字节随机
令牌，库中只存 SHA-256，同一账号再次请求会让旧令牌失效，默认有效期 30 分钟
（`--recovery-ttl`）；邮件正文含令牌，配置 `--recovery-url` 时另带
`?token=` 链接供页面直接打开。无论账号不存在、未设邮箱还是 SMTP 发信失败，
响应都是 202 且内容一致；同一客户端 IP+用户名每分钟最多触发一封，
未配置 SMTP 时接口整体返回 503。`POST /v1/account/recover/complete` 用令牌与
新密码一次性消费，新密码沿用 8–128 字节规则，成功后该账号全部访问与刷新令牌
立即失效；过期、已用或被替换的令牌返回 400。管理台 `user recover <name>`
在配置 SMTP 时直接发信，否则打印一次令牌与可选链接，由运营者线下交付。
查看器账号对话框提供“找回邮箱”（读取/设置/清除，需当前密码）与登录页
“忘记密码？”入口：先按用户名申请，随后粘贴邮件中的令牌并设置新密码，
成功后回到登录表单并提示重新登录。

账号还可绑定唯一的找回手机：号码去掉空白、`-`、`(`、`)`、`.` 与开头 `+`
后须为 6–15 位数字，一个号码只能属于一个账号；已登录用户用
`POST /v1/account/phone` 设置或清空（同样要求当前密码），管理员用
`POST /v1/accounts/{username}/phone` 或管理台 `user phone` 代设。忘记密码时
`POST /v1/account/recover/sms` 生成 8 位数字验证码，库中只存其 SHA-256，
同一账号只保留最新一个（默认 10 分钟，`--sms-ttl` 可调 1m–1h，5 次错误即
作废），并通过 `--sms-url` 配置的 HTTP 网关以 JSON `{to,text,from}` POST
投递，可选 `--sms-token` 以 Bearer 认证；账号不存在、未设手机或网关失败一律
返回 202，同一客户端 IP+用户名每分钟最多触发一条。
`POST /v1/account/recover/sms/complete` 用用户名、验证码与新密码一次消费，
成功后同样吊销该账号全部访问与刷新令牌；改绑或清除手机会立即作废未使用的
验证码。管理台 `user sms <name>` 直接签发并投递，但不会打印验证码。
查看器账号对话框提供“找回手机”，登录页“忘记密码？”可在邮箱与短信两个
通道间切换；短信验证码允许带空格或短横线输入。

令牌分为短期访问令牌（30 min）与会话刷新令牌（720 h）。刷新令牌保存在独立
的 `refresh_tokens` 表，携带公开 `session_id`；每次
`POST /v1/account/refresh` 轮换两者，旧访问令牌立刻失效，旧刷新令牌标记
`rotated_at` 与 `replaced_by`。已轮换的刷新令牌再次出现时按泄漏处理：撤销整个
会话（访问与刷新行），返回 401 并写 `session_refresh` 审计，
`detail=replay; session revoked`。唯一例外是丢失响应的重试：轮换后
`RefreshReuseGrace`（2 min）内、且服务器刚发出的替换令牌从未被使用时，旧令牌
可以让会话继续——服务器作废从未送达的替换令牌并再发一对新令牌（旧的从此不能
再用）；替换令牌已被使用或超出窗口仍按泄漏撤销。登出、撤销单个会话、撤销其他
会话、自助改密
与管理台重置密码都会同时删除刷新行；只有会话级动作（如改密保留当前会话）
保留当前会话的刷新令牌。旧库升级时 `access_expires_at=0`，这些存量长令牌按
原 `expires_at` 继续有效直到自然过期，新登录立即改用短访问令牌。查看器在访问
令牌到期前自动刷新并持久化新令牌，刷新被拒时回到未登录状态。

每次登录尝试（成功、凭据错误、两步验证缺失或错误、锁定拒绝、内部错误）都会
写入 SQLite 的 `audit_events`，记录时间、尝试的用户名、客户端 IP（遵循
`--proxy-header`）、结果与说明；成功登录额外记录设备名和是否使用了两步验证。
登出（含失效令牌）、自助改密、两步验证启用/关闭与恢复码签发、管理台重置两步
验证与会话撤销/改名也写入同一张表，失败原因保留在 `detail` 中。审计写入失败只写
服务器错误日志，不改变原操作响应，避免状态文件繁忙时把用户锁在门外。表内最多
保留 10000 条，超出后按 ID 删除最旧记录；配置 `--audit-retention-days` 后还会
按时间清理。运营者可用 `GET /v1/audit`（Bearer server-key）或管理台
`audit [count]` 按时间倒序读取；HTTP 版本支持 `action` 精确过滤、`user`
按账号精确过滤（失败登录同样命中，可与分组过滤叠加）、`limit`
（默认 50、最大 200）、`before_id` 游标续页（该页已满时返回
`next_before_id`）与 `since`/`until` 时间窗（闭区间，unix 毫秒或 RFC3339），
管理台默认 20 条、最多 200 条，审计页签还提供账号输入框，并可在审计/连接/文件
三个页签用起止时间输入框收窄范围。`audit prune <days>` 立即按时间清理账号
安全审计、连接和文件传输三类历史。地址簿向账号组或 Everyone 授出的权限被撤销时，按实际删除行逐条记录
`address_book_group_revoke`/`address_book_everyone_revoke`；删除地址簿分组或
账号组也会在同一事务确认删除后补记 `address_book_group_deleted`/
`account_group_deleted` 原因，并保留属主、目标、权限和分组范围，避免批量级联
撤权只留下父操作记录。

连接审计与账号安全审计分开存放：查看器在会话结束时（首帧到达后才开始计时，
纯握手失败不计入）向 `POST /v1/account/connections` 上报对端 ID、起止时间、
是否成功与可选说明，服务端从令牌与请求推导用户名和客户端 IP，记录到 SQLite
的 `connection_events`。上报是尽力而为的，网络或服务端错误不会影响会话本身；
同一账号可读取自己的记录，运营者用 `GET /v1/audit/connections`（Bearer
server-key）或管理台 `connections [count]` 查看全部账号并可按用户名过滤。
表内同样保留最新 10000 条，超出后按 ID 删除最旧记录。除查看器上报外，主机
也会上报自己看到的入站会话：`chast-host` 把事件写进本地 spool，隧道代理用
主机密钥签名后 `POST /v1/hosts/{id}/audit`（`kind=session`，`internal/api/host_audit.go`），
服务端校验签名与时间窗后用查看器在 Hello 里带来的 `audit_ref` 合并到同一行。
同一机制也承载主机侧的文件完成事件（`kind=file`），因此一次传输在两侧都有
记录。

被主机拒绝的 Hello 使用 `kind=denial` 上报，字段为 `address`、`denial`、
`occurred_at_ms`、`detail`、`timestamp` 和 `signature`。主机在单查看器及
多查看器模式下共享 30 秒的“来源 IP + 拒绝码”去重状态。服务端把已验证的
主机 ID 写入 `host_id`，同时在 `detail` 中显示，JSON、CSV 与 JSONL 归档均保留
主机归属。账号库 schema v9 自动增加 `host_id`、`event_key` 及唯一索引，旧行
保留并使用空值；SQLite 和 PostgreSQL 均提供迁移。

拒绝事件签名包含请求 `timestamp`，修改请求时间无法复用原签名；离线积压仍可
重新签名上报原始发生时间。`event_key` 根据主机 ID 与完整事件内容生成，排除
每次请求变化的 `timestamp`，因此审计保留期内的重试、并发提交和代理/服务重启
不会重复入库。2026-11-07 的签名格式修复要求连接服务与 `chast-tunnel` 同步升级；
旧代理的拒绝事件签名会返回 401，并留在 spool 中等待重试。

文件传输审计使用独立的 `file_events` 表：查看器在两个轮询之间发现上传或下载
完成/失败计数推进时，向 `POST /v1/account/file-transfers` 上报方向、最后文件名
与大小、文件数、结果和可选说明；服务端同样从令牌与请求推导账号和客户端 IP。
一次上报可覆盖同一窗口内的多个文件，此时 `name`/`size` 只描述最后一个，`files`
给出数量。账号可用 `GET /v1/account/file-transfers` 读取自己的记录，运营者用
`GET /v1/audit/file-transfers` 或管理台 `transfers [count]` 查看全部并可按用户名
过滤；保留最新 10000 条。查看器一侧按轮询窗口聚合，主机一侧由签名审计上报逐
文件记录，两侧按 `audit_ref` 合并；不含传输中的实时进度。

三类运营者历史都支持 CSV 导出：在 `/v1/audit`、`/v1/audit/connections` 与
`/v1/audit/file-transfers` 上加 `format=csv` 即返回
`text/csv; charset=utf-8` 附件，`Content-Disposition` 的文件名带 UTC 时间戳。
导出按主键分批读取并逐批写出（chunked，不预先计算长度），沿用
`action`/`username`/`host` 过滤与 `since`/`until` 时间窗，忽略 `limit` 与
`before_id`；账号审计每批
500 行，连接与文件传输每批 200 行（与存储层单页上限一致）。表头在首页查询
成功后才发送，没有匹配行时返回仅含表头的 CSV；写出中途失败只记服务器日志
并关闭连接，客户端看到的是被截断的下载。时间列是 UTC RFC3339Nano，
`detail` 等含逗号、引号或换行的字段按 RFC 4180 转义；以 `=`、`+`、`-`、
`@`、制表符或回车开头的单元格额外加前导 `'`（单独一格 `-` 占位除外），
防止表格软件把远端可控的用户名、文件名或详情当成公式执行。`format` 只接受空值、
`json` 或 `csv`，其他值返回 400；不带 `format` 仍是原来的分页 JSON。

需要长期留存时，可用 `--audit-archive-dir` 把三类历史外置为 JSONL：每隔
`--audit-archive-interval`（默认 1h，启动时先同步执行一次）把各表 `id` 大于
检查点的行追加到 `<stream>-<UTC 日>.jsonl`（`audit-`、`connections-`、
`file-transfers-`），每行是一条完整记录加 `stream` 字段，时间为 UTC
RFC3339Nano。检查点保存在 `state.db` 的 `archive_checkpoints` 表，重启从上次
位置继续；每批先写文件并 `fsync` 再推进检查点，因此崩溃最多造成重启后的
重复行（按 `stream`+`id` 去重），不会丢行。归档按行写入时的内容保存，事后
才合并进连接/传输行的主机审计不会重写旧文件；归档不改变库内保留策略，
`--audit-retention-days` 仍按自己的窗口清理，需要长期证据时应先保证归档文件
已被外部系统收取再缩短保留天数。关闭的 UTC 日文件默认在后续扫描时压缩为
`<stream>-<UTC 日>.jsonl.gz`（`--audit-archive-compress=false` 关闭），压缩
成功后删除原文件；压缩先写临时文件、`fsync` 再重命名，崩溃不会留下半截
归档。`--audit-archive-retention-days`（默认 0，永久保留）按 UTC 日期删除
早于该天数的 `.jsonl` 与 `.jsonl.gz`，只匹配归档自己的命名，目录里的其他
文件不动；压缩与清理失败只记日志，不影响新行归档。管理台 `audit archive`
查看目录与各流最后已归档 ID，`audit archive run` 立即执行一次并输出行数、
压缩数与清理数。

配置 `--audit-archive-remote` 后，已关闭的日文件还会逐字节 HTTP PUT 到
`<url>/<文件名>`（`--audit-archive-remote-token` 作为 `Authorization: Bearer`），
请求带 `X-Chast-Audit-Sha256` 与 `Idempotency-Key: <文件名>`；接收方答 2xx
后在归档目录写 `<文件名>.delivered` 标记，后续扫描跳过。投递是至少一次：
单个文件每轮最多尝试 3 次（间隔 1 s、2 s），仍失败只记日志并留到下一轮，
本地归档文件不动；接收方应按文件名或摘要去重。启用远端投递后，
`--audit-archive-retention-days` 只删除已投递的文件，未出站的证据不会被
本地清理先删掉。端点必须直接答 2xx：客户端不跟随重定向，3xx 直接算一次
失败（请求体不会重放）；需要直连对象存储时改用下面的 S3 模式，不必自建
转发端。

配置 `--audit-archive-s3-endpoint` 等参数后，服务器自己用 AWS Signature
Version 4 签名并 PUT 到 S3 兼容端点。默认走 path-style
`<endpoint>/<bucket>/<文件名>`；`--audit-archive-s3-addressing virtual` 把桶
放进主机名（`<bucket>.<endpoint-host>/<文件名>`），这是 AWS 对 2020 年 9 月
之后新建桶的要求，端点因此必须是 DNS 名而不是 IP 地址。两种模式都带
`Authorization`、`X-Amz-Date`、`X-Amz-Content-Sha256`（复用本地文件的
SHA-256）以及设置会话令牌时的 `X-Amz-Security-Token`，签名覆盖实际请求的
主机名与路径，`Content-Type` 为 `application/x-ndjson` 或
`application/gzip`。它与 `--audit-archive-remote` 互斥，投递语义相同：至少
一次、单文件每轮最多 3 次、2xx 后写 `.delivered` 标记、保留清理只删已投递
文件；客户端不跟随重定向（3xx 直接失败），端点必须直接答 2xx。access/
secret key 与会话令牌都走命令行参数，会出现在进程列表里，应借助服务管理器
或受限账户隔离。

账号可启用 TOTP 两步验证：`POST /v1/account/2fa/start` 校验当前密码后生成
20 字节随机密钥（base32、无填充），返回一次性的 `secret` 与
`otpauth://totp/chast:<username>?...` URI；确认前登录仍只需密码。
`POST /v1/account/2fa/enable` 校验当前密码并用身份验证器当前的 6 位验证码
激活，算法为 RFC 6238 HMAC-SHA1、30 秒步长、允许前后各 1 步偏差。两个接口
都要求密码，避免仅凭窃取的帐户令牌把攻击者的身份验证器绑定到受害账号；
enable 成功时在同一事务中撤销该账号其他会话，只保留发起请求的当前会话。启用与登录都会记录已
消费的时间步，因此启用用的验证码不能立刻用于登录，登录用过的验证码也不能
重放；关闭需要当前密码和一个当前有效的验证码，成功后清除密钥。缺少验证码
不计入登录失败锁定，错误或重放的验证码计入。忘记验证器时由管理台
`user 2fa <name> off` 清除密钥。查看器账号对话框的“两步验证”显示密钥与
URI 供手动录入身份验证器（不内置二维码扫描），并可在同一对话框中关闭。

启用两步验证后可生成一次性恢复码：`POST /v1/account/2fa/recovery` 要求当前
密码和一个有效验证码，每次重新生成 10 个、格式为 `XXXX-XXXX-XXXX-XXXX`，
明文只在响应中出现一次。服务端只保存大写去分隔符后的 SHA-256 哈希；登录时用
`recovery_code` 代替 `totp_code`（两者同时提供时优先 TOTP），匹配在签发令牌的
同一事务中原子消费，已用或重放的恢复码返回 401 与 `X-Chast-2FA: invalid`。
重新生成会删除旧码；关闭两步验证或管理台重置密钥也会清空全部恢复码，避免
重新绑定验证器后继承旧码。`GET /v1/account` 返回剩余可用数量，查看器在两步
验证对话框里显示剩余数量、生成入口和一次性明文列表（可复制）。登录表单在
服务端要求两步验证时可切换为恢复码输入。

两步验证还支持短信作为备用通道：启用两步验证且绑定了找回手机的账号可先调用
`POST /v1/account/login/sms`（用户名 + 密码）让服务端生成 8 位一次性登录码
（与短信找回共用 `--sms-ttl`、号码归一和错误 5 次作废规则），再用
`sms_code` 代替 `totp_code` 登录；两者同时提供时优先 TOTP，其次恢复码，再次
短信码。请求接口只对密码正确的账号发送，对外一律 202，未启用两步验证、未绑
手机与网关失败都不泄露；同一客户端 IP+用户名每分钟最多一条，被限流的请求在
生成新码之前就被拒绝，不会让已发出的验证码失效。密码、手机、两步验证状态
变更与封禁都会作废未用的登录码。查看器登录表单可切换到短信验证码模式并
重新发送，验证码只接受 8 位数字。

两步验证还支持邮件作为第二条备用通道：启用两步验证且绑定了找回邮箱的账号可
先调用 `POST /v1/account/login/email`（用户名 + 密码）让服务端生成 8 位一次性
登录码并通过 SMTP 发到找回邮箱（有效期复用 `--recovery-ttl`，默认 30 分钟，
错误 5 次作废），再用 `email_code` 登录；优先级为 TOTP > 恢复码 > 短信码 >
邮件码，未提供其他验证码时才使用邮件码。请求接口同样只对密码正确的账号
发信，对外一律 202，未启用两步验证、未绑邮箱与发信失败都不泄露；同一客户端
IP+用户名每分钟最多一条，限流检查在生成新码之前。密码、邮箱、两步验证状态
变更与封禁都会作废未用的邮件登录码。查看器登录表单可切换到邮件验证码模式并
重新发送，验证码只接受 8 位数字。

查看器 Flutter 端在侧栏“账号”卡片登录当前连接服务，会话保存在
`%APPDATA%\chast\account.json`；启动时仅恢复同一服务且未过期的令牌并静默
同步一次。启动后的第一次同步固定发送 `since=0` 以取得完整的分组名称（名称
不落盘），之后把上次应用的修订号作为 `since` 发送，服务端返回当前
`revision`、完整存活条目与分组、以及之后的条目/分组变更；删除以墓碑形式
出现在 `changes`/`group_changes` 中。查看器先按墓碑移除本地已保存设备并禁止
重新上传，再以服务端地址簿为基准合并本地 `devices.json`：服务端独有条目加入
本地地址簿，服务端名称、标签与分组只填补本地空值，最近连接提升为已保存；
本地已保存条目的名称/标签/分组连同上次读到的 `revision` 作为 `if_revision`
回传 `PATCH`，成功响应中的新修订号立即写回 `devices.json`，避免下一次同步
自冲突。服务端返回 409 时查看器不重试本地旧值：立即拉取全量快照，用服务器
名称/标签/分组/修订号覆盖该本地条目，条目已被删除则移除本地已保存行，并提示
“已刷新为服务器版本”；同步摘要单独显示冲突数。设备菜单里的标签编辑与
“移动到分组”同样携带当前修订号并走同一刷新路径。共享地址簿对话框的编辑与
删除也携带条目修订号；409 后自动重新读取共享地址簿、用服务器条目覆盖显示并
提示“已刷新为服务器版本”。共享对话框按授权范围控制操作：整本或条目所属
分组可写时才显示编辑/删除菜单，新增条目只能选择可写分组；授出/改权限/撤销
也可选择整本或具体分组，列表显示每条授权的范围。清空全部标签或把设备移出分组会在 `Device` 上记录
`tagsCleared`/`groupCleared` 并随 `devices.json` 持久化：离线合并不会用服务端
旧值回填，下一次同步把空列表或空分组作为显式更新上传，只有上传成功或服务端
本已为空时才撤销标记。本地新增、改名、保存最近连接、移动分组和删除都会尽力
即时推送，失败不
撤销本地修改；删除同时写入按服务地址与用户名
隔离的 `pending_deletions.json`，下次同步先重试待办，成功或 404 才清除，
网络失败保留并在摘要显示“待删除重试 N”，期间服务端仍返回的存活条目不会
被拉回。401 清除会话并回到登录表单，登出先吊销令牌。
切换服务地址会丢弃旧服务的会话。`since` 为 0、越界或来自被重建的数据库时
服务端回落到全量历史，避免漏掉墓碑；墓碑会复活于后续 `PATCH`。

配置 `--server-key` 后，查询也必须带 `Authorization: Bearer <server-key>`；
未带或错误时返回 `401 {"error":"server key was not accepted"}`。查看者代理与
Flutter 客户端都从同一份连接服务配置读取该密钥，打洞证明与中继令牌也从这里派生。

离线时查询仍返回 `id`、`online:false`、公钥、指纹、绑定与 `punch`，但不再返回
候选、共享载体与 `carrier_token`，避免把仍有租约价值的接入凭据暴露给所有人。

`binding` 是服务器用持久 Ed25519 身份签署的
`{"v":1,"id":…,"pk":…,"fp":…,"iat":…}`，格式为
`CHASTB1.<payload>.<signature>`（base64url）。查看者固定
`/v1/server` 的 `public_key` 后即可独立验证，不必只信任查询响应。

## NAT 行为与边界

- 公网地址由服务器在 UDP 会合端口观察得到，不信任客户端自报；主机的候选地址
  是其数据套接字到会合端口的映射。主机随后把同一套接字在中继端口上的映射与
  它会合映射比较：端口一致记为 `asymmetric`（锥形 NAT），不一致记为
  `symmetric`，尚无法判断时为 `unknown`。查看者在首次打洞前用
  `nat_probe`/`nat_probe_ack` 对会合与中继两个端口做同样的测试，结果随
  `punch_request` 上报；它在自己的 v4 直连预算上直接生效（对称时 1 s）。
- 任一方为 `symmetric` 时主机跳过公网 v4 打洞——对称 NAT 每个目的地分配新
  端口，观察到的候选必然打不通——但 UPnP 映射端点、IPv6 候选和同网段候选
  照常探测：它们不依赖那个逐目的地映射。这与 RustDesk 在对称 NAT 下仍尝试
  v6 与 intranet 路径的行为一致。
- 主机代理从绑定套接字枚举本机单播地址，作为 `local_addrs` 随 keepalive 上报；
  查询的 `candidates` 会把公网观察地址与局域网地址去重合并。局域网地址仅为
  提示，服务端不会用它替代观察地址。
- 同网段直达：查看者在 `punch_request` 里上报自己的局域网候选，服务器**仅在
  观察到的公网 IPv4 地址与主机一致，或双方观察地址都在 `--lan-mask` 网段内
  时**把它们转给主机。主机把局域网候选与公网候选并行探测，且不看对称 NAT
  结论——局域网路径不经过 NAT，这正是路由器不支持 hairpin 时唯一可行的直连。
  跨公网地址上报的局域网候选不会转发，避免让主机探测陌生内网；一端在网段内、
  另一端不在时服务端改写为 `symmetric` 并下发内网中继地址。这对应 RustDesk
  的 `FetchLocalAddr` 同网段路径与 `-m` 规则。
- 双方从**同一个**数据套接字向对方候选地址发 `punch_probe`，每轮使用一个新
  事务号；只有该事务号以 `punch_ack` 回来（或真实主机数据到达）才算直连
  成功，单向来包不锁定。探测间隔从 20 ms 按 1.5× 退避到 200 ms，窗口 3 s，
  对应 RustDesk `punch_udp` 的 `MAX_TIME`；请求本身发三次，等待窗口 3/6/9 s。
  该路径对锥形 NAT（全锥/受限/端口受限）有效。对称 NAT 下不同目的地的映射
  端口不同，公网 v4 直连可能失败，查看者代理在连接尝试结束后自动切
  中继；这是有意保留的回退，不伪装成"总能直连"。
- `--upnp` 是这种回退之外的可选补救：代理向本地 IGD 申请固定外部端口后，
  对方可以用“观察到的公网 IP + 映射外部端口”直接发探针，不必依赖对称 NAT
  的逐目的地映射。该端口由代理自报、经签名 keepalive 传给服务器，属于
  **提示而非可信地址**；服务器仍以 UDP 观察值为准，映射失败或路由器不响应
  SSDP 时行为与未启用时一致。目前只处理 IPv4 与 WANIPConnection/
  WANPPPConnection，不覆盖 IPv6 防火墙规则。
- TCP 打洞补充 UDP 被拦截的场景（`--tcp-punch-listen` 默认与 UDP 会合同端口，`off` 关闭）。
  主机通过独立会合控制保持在线和接收通知，无共享载体也可打洞；TCP/UDP 并行，
  选定后取消其他尝试，迟到链路和数据不能改变路径。对称 NAT 和代理遵循上述限制。
- TCP 链路与 UDP 直连一样按查看者隔离：主机为每条链路建一个 `tcp:<远端>`
  本地路由，链路关闭即撤销；一条链路的失败或超时不会影响其他查看者。
- 中继端口按主机分配，服务器重启后重新分配；主机代理会在续约时更新地址。
  `--state` 是 SQLite 对等数据库（默认 `chast-server-state.db`），重启后恢复
  ID 绑定与最近一次元数据（租约与中继端口不持久化，主机重新注册时再分配）。
  同一文件还保存查看者账号、登录令牌与每用户地址簿；`--state ""` 关闭持久化时
  这些路由返回 503，`/v1/server` 的 `accounts` 为 `false`。
  `--postgres-dsn`（或 `CHAST_POSTGRES_DSN`）非空时，账号、地址簿、审计与对等
  记录改用 PostgreSQL 并忽略 `--state`，详见下文“PostgreSQL 后端”。
  升级前遗留的 JSON 状态会被一次性导入：同路径的旧 JSON 改写为
  `<state>.legacy` 后原地建库；`<state>.db` 不存在而同目录有同名 `.json`
  时导入并把它改名为 `.json.imported`。WAL 旁文件 `.db-wal`/`.db-shm` 属于
  状态的一部分；备份时应停服，或用 SQLite 的在线备份接口，不要只复制主文件。
  状态库带前向版本化迁移：账号与对等记录分别在 `schema_migrations`/
  `registry_schema_migrations` 记录版本，启动只执行未应用的步骤；账号库当前
  为 v18（v3 增加分组嵌套与排序，v4 增加录制元数据，v5 增加刷新令牌重放
  标记，v6 增加 OIDC 身份关联，v7 增加账号组，v8 增加审计地点/路由，v9 增加
  主机审计身份与去重，v10 增加设备策略，v11 增加机器令牌，v12 增加退役签发
  `kid`，v13 增加策略对象/分配，v14 增加按设备单调策略版本序列，v15 增加
  地址簿组/全员共享目标，v16 增加账号级会话权限上限，v17 增加 LDAP 身份关联，
  v18 增加登录时间与最近活动时间）；没有版本表
  的旧库会自动补跑基线并补记 v1，版本高于当前二进制时服务端拒绝启动并提示
  升级（`schema version N is newer than this binary supports (M)`）。升级前
  应停止旧实例；只支持前向迁移，降级需从备份恢复。
- `--relay-servers a,b` 控制注册返回的中继入口：按轮询为新租约选择 `relay`，
  同时用 `relays` 下发全部端点（已拼上该租约的端口）。续约沿用
  `Host.RelayHost`，不会因刷新而漂移；地址被 `rs` 移除后才重新选择。
  每个中继端口在注册时用 `relay.Manager.BindHost` 按租约地址重新绑定 UDP/TCP
  监听，所以回包源地址等于查看者拨号地址；地址无法在本机绑定（例如域名指向
  别的机器）时退回 `--relay-listen` 并记录警告。列表属于本实例，不能用来
  指向独立的中继节点。
- 中继是 UDP，无拥塞控制；chast 的 QUIC 自身有拥塞控制与重传。中继会对每个
  端口限制活跃查看者数量为 1，并限制控制报文速率，降低开放反射风险。
- QUIC 初始包被填充到至少 1200 字节，中继按原样转发，不放大流量。

## 安全

- **传输安全**：chast 的 QUIC TLS 证书、指纹 pinning、一次性/可复用令牌和
  连接审批完全在端点上完成，服务器、中继或载体都无法解密视频与控制消息。
- **主机身份**：ID 与 Ed25519 公钥永久绑定；注册、keepalive、UDP 中继和
  TCP/WS 载体各自验证一次性挑战签名，nonce 30 s 过期且单次有效。服务端只
  保存公钥，`--key` 派生出的私钥不离开主机。
- **身份绑定**：服务器用持久 Ed25519 身份签署 `binding`；部署时应把
  `/v1/server` 的 `public_key` 交给查看者固定。Flutter 查看器现在会按服务器
  URL 自动固定（TOFU，首次连接展示指纹，变化需显式确认并写入本地审计），再把
  固定值经 `--server-pubkey` 传给代理复核；这样中间人无法伪造“某 ID 属于某
  公钥”。
- **服务端密钥**：`--server-key` 保护注册、查询、统计、指标和下线。查询不再是
  公开接口：没有密钥就无法枚举主机，也拿不到候选、共享载体与令牌。公钥换绑与
  指纹变更会被拒绝，管理员只能用 `DELETE /v1/identities/{id}` 显式重置。公网
  部署应启用原生 TLS（`--tls-cert`/`--tls-key` 或 `--acme-domain`）或在前置
  反向代理终止 TLS，避免 server-key 与注册签名之外的元数据明文传输。
- **会合、中继与载体认证**：配置 server-key 后，`punch_request` 必须携带
  `timestamp` 与 HMAC-SHA256 证明（`chast-punch-v1`，±60 s 时间窗），未通过
  验证的请求不会交换候选或触发打洞。UDP 中继要求查看者先发送 `relay_viewer`
  控制报文并出示查询得到的 `carrier_token`，来源地址才会被接纳，其他来源的
  数据报直接丢弃；TCP/WS 载体同样在首条 hello 校验该令牌。主机侧仍只有用注册
  公钥通过 `relay_hello`/载体挑战的链路才能占用槽位；查看者令牌只在该主机在线
  时由查询返回，租约失效后轮换。
- **TCP 打洞认证**：`tcp_punch-listen` 的协调端口单独验签：查看者出示
  server-key HMAC，主机出示 `chast-tcp-punch-v1` Ed25519 签名，nonce 一次性
  配对、±60 s 时间窗、按源 IP 限速；未通过验证的报到只收到 `error`，不会
  交换任何地址或触发主机。未认证主机报到无论 ID 不存在、离线或签名错误，
  均返回 `punch authentication failed`，避免用错误信息探测 ID。打洞出的 TCP 链路由主机签名
  （`chast-tcp-direct-v1`，覆盖 host id 与协调 nonce）作首条报文，查看者
  用查询得到的 host 公钥复核，随后还要在 `tcp_direct` 握手中回显同一 nonce；
  协调服务器既不能冒充主机，也不能把两个不同会话接在一起。
- **查询隐私**：离线主机仍返回身份与绑定（供查看者预校验），但不返回候选、
  共享载体与令牌；配置 server-key 后查询本身也需要 Bearer，`/v1/stats` 与
  `/metrics` 同样需要认证。
- **地址审计**：IP 变更只记录注册签名验证通过后的 HTTP 观察地址（或受信
  `--proxy-header`），不采信客户端自报；审计保存在内存中，只经回环管理通道
  读取或清空，清空不重置累计变更计数。
- **滥用限制**：会合端口对 `punch_request` 做按 IP 的固定窗口限速；HTTP API
  有按 IP 的令牌桶（`--api-rate`/`--api-burst`，超限 `429`）；注册另有按 IP
  的速率与不同 ID 数量限制（`--register-*`，超限 `429` + `Retry-After: 1`）
  和按 ID 的连续注册节流（`--register-id-throttle`，超限 `429` + `Retry-After`）；
  中继端口与共享载体在已有活跃查看者时拒绝新来源，并对握手/空闲超时强制
  关闭；所有计数暴露在 `/v1/stats` 与 `/metrics`。管理通道只绑定回环，不
  接受远程来源。
- **运维身份**：`chast-server-identity.key` 与 `chast-server-state.db` 含
  服务器私钥与主机公钥/元数据记录，应按服务账号权限保护；丢失身份文件会使
  既有 `binding` 全部失效。`hostname`/`platform`/`version` 是主机自报的
  展示字段，不参与注册签名；`alias`/`tags` 是运营者经 Bearer API 维护的
  服务端字段。这些展示信息都不能作为安全判断依据。

## 公网部署：TLS、限流、指标与管理

```sh
chast-server --http-listen 0.0.0.0:8443 --punch-listen 0.0.0.0:8444 \
  --relay-listen 0.0.0.0 --relay-ports 41000-41099 \
  --carrier-listen 0.0.0.0:8445 --advertise 203.0.113.5 \
  --relay-servers 203.0.113.5,203.0.113.6 \
  --software-version 2.1.0 \
  --software-url https://chast.example.com/software/chast-2.1.0.exe \
  --software-dir /var/lib/chast/releases \
  --server-key "$CHAST_SERVER_KEY" \
  --state /var/lib/chast/server.db --identity /var/lib/chast/identity.key \
  --tls-cert /etc/chast/fullchain.pem --tls-key /etc/chast/privkey.pem \
  --api-rate 50 --api-burst 100 --admin-listen 127.0.0.1:8446 \
  --register-max 30 --register-max-ids 300 --punch-log-max 100000 \
  --audit-retention-days 90 \
  --audit-archive-dir /var/lib/chast/archive \
  --rmem 4194304 \
  --relay-single-bandwidth 128 --relay-total-bandwidth 1024 \
  --relay-blacklist-speed 32 \
  --relay-blacklist-file /var/lib/chast/blacklist.txt \
  --relay-blocklist-file /var/lib/chast/blocklist.txt
```

- `--tls-cert` / `--tls-key` 同时给出时 HTTP API 直接以 HTTPS 监听（最低
  TLS 1.2），启动时加载证书，文件错误直接退出；只给一个视为配置错误。
  运行中替换这两个文件即可热加载（如 certbot 续期后）：服务端与
  `chast-relay` 在距上次检查至少 5 秒后的下一次握手时重新读取文件，内容
  变化才换用新证书并记录 `TLS certificate reloaded`。替换文件损坏或只有
  一半时保留上一份证书继续服务，日志按错误去重记录 `TLS certificate reload
  skipped`；证书与私钥必须成对替换，否则同样按坏文件处理。都不给则保持
  明文，适合已有反向代理终止 TLS 的部署。`/v1/server` 的 `tls` 字段反映
  当前模式。代理的 `--server https://…` 无需其他改动。
- `--tls-client-ca` 让 HTTPS 入口要求 mTLS：客户端证书必须由该 PEM CA 签发，
  否则 TLS 握手失败；它可与 `--tls-cert`/`--tls-key` 组合，也可在反向代理
  终止 TLS 时单独留给代理校验。客户端一侧：主机/查看者代理与 `chast-tunnel
  host|viewer` 用 `--tls-ca` 信任私有 CA（追加到系统根）、
  `--tls-client-cert`/`--tls-client-key` 出示客户端证书；`chast-relay` 接受
  同名的 `--tls-client-ca`，服务端用 `--relay-node-ca`/
  `--relay-node-client-cert`/`--relay-node-client-key` 访问要求 mTLS 的节点。
  三项都留空时完全沿用系统根与明文 HTTP，旧部署无需改动。`--tls-client-ca`
  与服务端证书/私钥一样按 5 秒间隔热加载：替换 PEM 后下一次握手即用新 CA
  池，坏文件保留旧池并记录 `TLS client CA reload skipped`；文件证书与
  `--acme-domain` 两种模式都生效。
- `--acme-domain`（逗号分隔的裸 DNS 名称）开启 ACME HTTP-01 自动申请与
  续期，替代 `--tls-cert`/`--tls-key` 与手工 certbot：证书和账户密钥缓存在
  `--acme-cache`（空时取 `--state` 同目录的 `acme-cache`，无状态文件时为
  `./acme-cache`），`--acme-http-listen`（默认 `:80`）只做挑战应答与到
  `https://<host>` 的 302 跳转，`--acme-email` 是注册到 CA 的联系邮箱；
  `--acme-directory-url` 可切 Let's Encrypt staging 或自建 ACME，
  `--acme-eab-kid`/`--acme-eab-key` 用于要求外部账户绑定的 CA。启用时禁止
  `--tls-cert`/`--tls-key`，可与 `--tls-client-ca` 组合；挑战监听端口不能与
  `--http-listen` 相同。缓存未命中时首次握手可能等待数秒完成签发，续期对该
  监听透明，`--tls-client-ca` 与文件证书模式一样按 5 秒间隔热加载；只支持
  HTTP-01，不含泛域名与 DNS-01。
- `--relay-servers`（空值回退 `--advertise`）列出本实例可达的中继入口，
  每项是主机名或 IP，不带端口；注册时轮询选中主入口，并以 `relays` 下发
  全部端点。多网卡或 NAT 多映射时，每个地址都必须路由到同一实例，且中继
  端口能按该地址绑定（也可用解析到本机的 DNS 名）；`rs`/`tg` 用于运行时
  查看、替换与预览，`aur` 仍控制是否强制中继。
- `--lan-mask`（逗号分隔 CIDR，可多项；裸地址按 /32 或 /128）打开 hbbs `-m`
  的网段规则：用观察到的双方地址做掩码判定，双方都在网段内（或观察 IP 相同）
  视为同内网，只给同内网配对交换内网候选并下发内网中继地址；一端在网段内、
  另一端不在时把交换的 NAT 类型改写为 `symmetric`，主机据此跳过 IPv4 打洞并
  回传 `relay_hint`，查询、UDP 打洞与 TCP 协调三处判定一致。`--local-ip` 是
  本实例内网中继地址，只对命中网段的一侧生效（独立中继节点租约仍用节点自己
  的地址），留空时按 `--advertise` 探测结果推导；未设 `--lan-mask` 时行为
  不变，只提示 `--local-ip` 未生效。
- `--punch-listen [::]:8444` 用一个双栈 socket 同时服务 IPv4 与 IPv6；
  `--advertise-v6` 指定下发的 IPv6 会合地址，留空时按注册连接的本地地址
  推导（只有连接本身走 IPv6 才会下发）。注册、单机/批量查询与 `/v1/server`
  增加 `punch_v6`，查询还增加 `candidate_v6` 与 `local_addrs_v6`；主机代理
  同时向两个会合地址发送 keepalive，各自维护映射，`keepalive` 挑战按地址族
  分开编号，避免两条映射互相覆盖。
- `--relay-listen-v6`（服务端与 `chast-relay` 同名）为每个中继端口在同一
  端口号上再开一组 IPv6 UDP/TCP 监听，例如 `--relay-listen 0.0.0.0
  --relay-listen-v6 ::` 得到双栈中继；只给 `--relay-listen ::` 是 IPv6-only，
  不会接受 IPv4。同一端口的两个族共用一份主机租约与统计，但查看者槽位、
  限速会话和 TCP 载体连接按族独立，因此 v4/v6 查看者可同时使用同一端口。
  主机代理向 `relays` 里的每个端点发 `relay_hello`，两族监听都能接受该主机
  的 `relay_challenge/auth`；查看者按自己 socket 的地址族选择端点。
  `relays` 由 `--advertise`/`--relay-servers` 加 `--advertise-v6` 组成，主
  入口仍是轮换选中的 IPv4 地址。
  主机代理的 punch socket 与本地转发目标可以不同族（2026-10-31 起）：绑
  `[::1]` 时若 `--local` 仍是默认 `127.0.0.1`，代理会额外打开一个仅用于
  本地转发的同族 socket，本地回包再经 punch socket 送回查看者；通配 `[::]`
  仍按双栈处理，原有配置行为不变。会合与打洞本身仍需要服务器提供可达的
  地址族（`--punch-listen [::]` + `--advertise-v6`，或 IPv4 会合）；无
  IPv4 回环的纯 IPv6 主机应让 `--local` 与 C++ 主机监听都使用 `::1`。
- 中继容量：每个获租主机独占一个 `--relay-ports` 端口（同一端口的 v4/v6
  监听共用租约），所以端口池大小就是并发获租主机数的上限；需要更多主机时
  扩大范围或部署 `--relay-nodes`（每个节点自带端口集合）。池耗尽时注册
  不再失败（2026-11-12 起）：主机保持在线，响应不带 `relay`/`relays`/
  `carrier`，只走直连打洞，服务端记 `relay ports exhausted` 警告并累加
  `/metrics` 的 `chast_relay_lease_missing_total`；端口释放后下一次续约
  自动重新获租。`--relay-only` 部署没有直连兜底，池耗尽仍返回 503。
- `--carrier-listen-v6` 为共享载体在同一端口号上再开一组 IPv6 TCP 监听，
  例如 `--carrier-listen 0.0.0.0:8445 --carrier-listen-v6 ::`；`--advertise-v6`
  同时给出时，注册、查询与 `/v1/server` 会在 `carrier` 之外下发
  `carrier_v6`。只开监听而不配置 `--advertise-v6` 时仍只公布 IPv4 端点（启动
  日志会警告）。主机与查看者代理按本机可达的地址族排序两个端点，首选端点
  拨号失败时自动回退到另一个，路径事件报告实际使用的端点；`chast-relay`
  的节点租约同样带 `carrier_v6`，旗标同名。
- `--software-version` 与 `--software-url` 必须同时设置，对应 hbbs 的
  `SoftwareUpdate`：服务端在注册、单机/批量查询与 `/v1/server` 中附带
  `software{version,url}`；主机与查看者代理发现自身版本不同时记录
  `software update available`。URL 只接受绝对的
  `http`/`https` 地址，未配置时响应中不出现该字段。
- `--software-dir` 让服务端自己托管更新文件：目录下的单层文件以
  `GET/HEAD /software/{name}` 只读公布，文件名限 `[A-Za-z0-9._-]`，无目录
  列表，`..`、子路径与非法名称一律 404。启动时读取 `--software-url` 指向的
  文件，计算 SHA-256 与大小，并用服务器身份对
  `chast-software-v1` 域下的版本、URL、摘要与大小签名，随 `software` 块
  下发 `sha256`/`size`/`signature`；客户端固定服务器公钥即可同时校验通告
  与下载内容。设置该旗标时 URL 必须指向 `/software/` 下的文件名；URL 在
  `/software/` 下但未设置目录时启动只警告，由其他主机负责下载。
  若同时设置 `--software-publisher-key`，服务端启动时还会读取安装器旁的
  `<name>.pubsig`，要求其中的 key id 命中固定集合且签名覆盖同一组版本、
  URL、摘要和大小；缺少或错误时服务端拒绝启动。该文件由
  `chast-publish -key <seed> -file <software dir>/<name> -version <version>
  -url <public URL>` 生成；使用 `tools/package-windows.ps1 -PublisherKey ...
  -SoftwareURL <public URL>` 时打包脚本会自动生成 `.pubsig`。主机的第二道
  发布者校验使用安装器清单 `.release-manifest`/`.sig`，与 `.pubsig` 是
  两条独立签名：前者绑定安装器字节，后者绑定更新通告字段。
- `chast-tunnel host --auto-update` 让主机代理自动应用上述通告：必须同时
  给出 `--server-pubkey`，否则启动直接失败；收到带摘要与签名的通告后先按
  签名校验版本/URL/摘要/大小，再下载到 `--auto-update-dir`（默认可执行文件
  旁的 `updates` 目录，继承安装目录 ACL），边下载边核对 SHA-256 与长度，
  一致才改名为最终文件；启动安装器前再按路径重算一次摘要，文件若在下载后
  被替换就拒绝执行。对于单文件安装器，代理还会从同一 URL 追加下载
  `.release-manifest` 与 `.release-manifest.sig`；配置了发布公钥时先复验，
  否则由安装器用内置公钥复验。缺少边车或验签失败不会启动安装器。安装器
  以分离进程启动，每个版本最多尝试一次。未固定公钥、签名不符、超限、
  下载失败、摘要复核失败或启动失败都只记日志
  （`software update rejected`/`download failed`/`no longer matches`/
  `launch failed`），不执行任何下载文件，也不影响注册与远程会话。
- 查看器在已固定服务器身份（`ServerIdentityStore`）时，把更新对话框的
  “下载并安装”交给同目录的 `chast-tunnel apply-update`：helper 用 pin 验签、
  并用 `chast-tunnel.exe` 内置的发布公钥集合校验通告的 `publisher_sig`
  （生产打包时编入；无内置公钥的开发构建才使用 `CHAST_PUBLISHER_KEYS`）、
  流式下载核对 SHA-256 与长度、安装前再按路径复核一次摘要、等待查看器 PID
  退出、把当前 exe 改名为 `*.old-<纳秒>` 备份、换入新文件并启动，成功后删除
  备份；新文件无法启动时还原并重启旧文件。`apply-update` 拒绝替换正在运行
  的自身；缺 pin、签名不符与被篡改的大小都在下载前拒绝。未固定身份或通告
  不带签名时只显示横幅与“复制下载地址”。
- `--api-rate`（默认 50 请求/秒）与 `--api-burst`（默认 100）是所有 HTTP
  路径共用的按 IP 令牌桶，`--api-rate 0` 关闭。超限返回 `429` 和
  `Retry-After: 1`，计入 `chast_http_rate_limited_total`。默认按 TCP 对端
  计费；前置可信代理时用 `--proxy-header X-Forwarded-For` 取最后一跳地址，
  **仅在代理会覆盖该头时启用**，否则客户端可伪造来源绕过限流。
- `--relay-proxy-header`（默认空）让中继端口与共享载体的 WebSocket 握手信任
  指定头（如 `X-Real-IP`，也接受逗号列表的 `X-Forwarded-For`）作为查看者 IP，
  供中继黑白名单、限速、审计和统计使用；只替换 IP，端口仍取代理连接本身，
  传输凭据的重放绑定不受影响。空值使用 socket 对端地址；**仅当中继/载体 WS
  只能由会覆盖该头的反向代理访问时启用**，直接暴露时开启会被客户端伪造来源。
  `chast-relay` 同名旗标，作用于它自己的中继与共享载体监听。
- `--register-id-throttle`（默认 3）与 `--register-id-throttle-window`（默认
  6s）按主机 ID 限制连续注册，对齐 hbbs 对同一 peer 的回 `TOO_FREQUENT`：
  签名与元数据校验通过后计数，窗口内第 4 次起返回 `429` 与 `Retry-After`，
  静默满窗口后重置；`--register-id-throttle 0` 关闭。计数只在认证通过的请求
  上累计，未持有主机私钥的请求返回 `401` 且不消耗配额。状态经 `/v1/stats`
  的 `registration_throttle` 与 `/metrics` 的
  `chast_register_id_throttled_total`/`chast_registration_tracked_ids` 暴露。
  主机续约间隔为 `--host-ttl` 的一半（最少 5 s），因此 `--host-ttl` 低于约
  13 s 时续约会落进同一窗口，需调大 `--register-id-throttle` 或设为 0。
- `--login-max-failures`（默认 5）、`--login-window`（默认 10m）与
  `--login-lockout`（默认 1m）控制账号登录失败锁定：同一用户名+客户端 IP
  在窗口内达到失败次数后锁定该键，锁定期间登录返回 `429` 与 `Retry-After`。
  `--login-max-failures 0` 关闭；启用时窗口与锁定时长至少 1s。计数持久化在
  `state.db` 的 `login_locks` 表，重启后仍生效，同库实例共享；无持久状态时
  退回进程内存。来源地址与 HTTP 限流一致，可受 `--proxy-header` 影响。
- `--smtp-addr`（默认空，关闭邮件找回）、`--smtp-from`（发件人，设置
  `--smtp-addr` 时必填）、`--smtp-user`/`--smtp-pass`（可选 PLAIN 认证）与
  `--smtp-tls`（默认 `starttls`，可选 `implicit` 或 `none`）配置找回邮件的
  发信通道；密码建议放在 `--env-file` 而不是命令行。`--recovery-url` 指定
  重置链接指向的绝对 http(s) 页面（令牌始终也在邮件正文中），
  `--recovery-ttl`（默认 30m）控制令牌有效期且至少 1m。设置 SMTP 但缺少
  发件人、只给认证/发件人却未配置服务器、或链接不是绝对 http(s) 时启动失败。
  同一 SMTP 发送账号邀请；`--invitation-ttl`（默认 7d，至少 1m）控制邀请有效期，
  `--invitation-url` 可设为公开接受页面（通常为 `https://<server>/admin/invite.html`）。
  邮件始终附一次性代码；页面链接把代码放在 URL fragment 中，页面读取后会立即从地址栏移除。
  邀请只能创建普通 `user` 账号，接受时完成邮箱验证；管理台“账号”页可创建、查看和撤销邀请。
  同一 SMTP 也发送两步验证的登录邮件码（`POST /v1/account/login/email`，
  复用 `--recovery-ttl`）；未配置 SMTP 时该接口返回 503。
- `--sms-url`（默认空，关闭短信找回）指定接收 `{"to","text","from"}` JSON
  的 HTTP 短信网关地址；`--sms-token` 以 Bearer 头认证、`--sms-from` 作为
  可选发送方标识，`--sms-ttl`（默认 10m，范围 1m–1h）控制验证码有效期。
  只给 token/from 而未配置 URL、URL 不是绝对 http(s)、或 token/from 含
  控制字符时启动失败。网关须返回 2xx；非 2xx 或超时只记日志并按发送失败
  处理（对外仍是 202），令牌同样建议放在 `--env-file`。同一网关也发送两步
  验证的登录短信码（`POST /v1/account/login/sms`，复用 `--sms-ttl`）；未配置
  网关时该接口返回 503。
- `--webauthn-rp-id`（默认空，关闭安全密钥）是 WebAuthn 依赖方标识（裸主机名）；
  `--webauthn-origin` 是逗号分隔的 `scheme://host[:port]` 白名单。两者必须同时
  设置，缺一即关闭，相关接口返回 503。每个 origin 的主机必须等于 rp-id 或是其
  子域，clientDataJSON 里的 origin 必须与白名单逐字匹配。查看器以 Windows
  Hello 平台认证器完成注册与断言，服务端只保存 COSE 公钥，不校验证书链。
- `--ldap-url`（默认空，关闭目录登录）指定 `ldap://` 或 `ldaps://` 服务器，
  必须与 `--ldap-base-dn` 同时设置；`--ldap-bind-dn`/`--ldap-bind-password`
  是检索用的服务账号（都空则匿名检索），`--ldap-filter` 默认 `(uid=%s)`，
  其中唯一的 `%s` 接收转义后的登录名（AD 常用
  `(sAMAccountName=%s)`），`--ldap-email-attr`（默认 `mail`）在首次建号时
  复制为找回邮箱。`--ldap-starttls` 在 `ldap://` 上先升级 TLS，
  `--ldap-insecure` 跳过证书校验（仅测试环境），`--ldap-timeout`（默认 8s）
  限制单次登录。登录先用本地密码，失败后再做目录 bind+search；已被目录
  接管的账号反过来只接受目录密码，目录侧禁用/锁定在下次登录生效。目录
  不可达返回 503 且不计入失败锁定，错误密码按本地失败计数。
  `--ldap-auto-create`（默认 true）在首次登录建号（随机本地密码、角色
  user，空库首个为 admin）；已存在的同名本地账号不会被目录接管。
- `--audit-retention-days`（默认 0，只保留行数上限）在启动时与每 6 小时按时间
  清理 `audit_events`、`connection_events` 与 `file_events` 中早于该天数的行，
  启动清理后只在确有删除时记录一行日志；管理台 `audit prune <days>` 可随时
  手工执行。值为 0 或负数表示不按时间清理，只保留行数上限。
- `--audit-archive-dir`（默认空，关闭）把账号安全审计、连接与文件传输历史
  追加到该目录的 `<stream>-<UTC 日>.jsonl`（见上文“审计”小节）；目录不存在
  时以 0700 创建，文件以 0600 追加。它依赖 `--state`，未启用持久状态时启动
  失败。`--audit-archive-interval`（默认 1h）是扫描间隔，启动时先同步归档
  一次；检查点持久化在 `archive_checkpoints` 表，重启不重复已有行。先写文件
  并 `fsync` 再推进检查点，进程崩溃最多产生可去重的重复行；归档不替代保留
  清理，两者独立运行。已关闭的日文件默认 gzip（`--audit-archive-compress`，
  默认 true）；`--audit-archive-retention-days`（默认 0，永久保留）按 UTC 日
  删除窗口外的归档文件；压缩与清理在每次归档开始时先执行，失败只记日志。
- `--audit-archive-remote`（默认空，关闭）把已关闭的日文件 HTTP PUT 到
  `<url>/<文件名>`，`--audit-archive-remote-token` 作为 Bearer 令牌。每个
  文件每轮重试 3 次（1 s、2 s），2xx 后写 `<文件名>.delivered` 标记；启用
  投递后 `--audit-archive-retention-days` 只删除已投递文件。URL 只接受
  http/https，拒绝内嵌凭据、查询与片段；令牌不能单独设置。端点必须直接
  答 2xx（客户端不跟随重定向，3xx 直接失败），接收方按文件名或
  `X-Chast-Audit-Sha256` 去重。
- `--audit-archive-s3-endpoint`（默认空，关闭）改为直接投递到 S3 兼容
  存储，需同时给出 `--audit-archive-s3-bucket`、`--audit-archive-s3-access-key`
  与 `--audit-archive-s3-secret-key`；`--audit-archive-s3-region`（默认
  `us-east-1`）与 `--audit-archive-s3-session-token`（默认空）可选。
  `--audit-archive-s3-addressing`（默认 `path`）选择 `path` 或 `virtual`
  寻址：`virtual` 把桶放进主机名，要求端点可解析为 DNS 名（AWS 新桶
  需要），签名的 host 与实际请求一致。请求用
  SigV4 签名、走 path-style `<endpoint>/<bucket>/<文件名>` 或 virtual-style
  `<bucket>.<endpoint-host>/<文件名>`，其余投递、标记
  与保留语义同 `--audit-archive-remote`，两者互斥且同样依赖
  `--audit-archive-dir`。secret key 与会话令牌会出现在进程列表里。
- `--addressbook-tombstone-days`（默认 0，保留全部）在启动与每 6 小时删除
  早于该天数的地址簿条目与分组墓碑（管理台 `ab prune <days>` 可手工执行），
  存活条目不删除。离线时间超过保留窗口的客户端会错过墓碑，需一次整本快照
  才能收敛，因此窗口应长于最长预期离线时间。
- `--recordings-dir`（默认空，关闭归档）把账号上传的查看器录制存到该目录：
  每个账号一个子目录，文件名是随机 ID，元数据在状态库 `recordings` 表
  （schema v4）。单文件上限由 `--recordings-max-mb`（默认 2048，0 不限）、
  账号配额由 `--recordings-quota-mb`（默认 8192，0 不限）控制，两者都在
  拷贝时强制，不信任 `Content-Length`。`--recordings-retention-days`
  （默认 30，0 永久保留）在启动与每 6 小时删除过期文件；同一轮清理还会
  移除账号删除后遗留的目录、丢失元数据的 MP4 与中断的半成品上传。它依赖
  `--state`，未启用持久状态时启动失败；删除账号会级联删除元数据，文件由
  下一轮清理回收。
- `--geoip-file`（默认空）读取离线 GeoIP 表，把登录来源映射为“登录地点”。
  文件为 UTF-8 文本，每行 `CIDR 地点`（如 `203.0.113.0/24 Tokyo, JP`），
  `#` 开头为注释；支持 IPv4 与 IPv6，按最长前缀匹配，`::ffff:` 映射地址归一
  为 IPv4。命中结果写入账号安全审计（`location`）与登录会话
  （`login_ip`/`location`），管理台审计与查看器设备会话对话框都会显示。
  留空、文件未命中或未配置时地点为空，行为与之前相同。服务端不做在线查询，
  也不内置地点数据：识别效果取决于运维提供的表；来源地址同样受
  `--proxy-header` 影响，启用前应确认代理会覆盖该头。管理台 `rg`
  （`reload-geo`）重新读取同一路径并原子换表，失败保留旧表，无需重启。
- `--log-file`（默认空）在 stderr 之外再把 slog 文本日志追加到文件；留空只写
  stderr。`--log-max-size`（默认 100，单位 MiB）写满后把当前文件重命名为
  `<name>.<20060102-150405.000000000>` 并新建，`--log-compress`（默认开）把
  轮转文件 gzip 为 `.gz`。`--log-max-backups`（默认 5，0 保留全部）与
  `--log-max-age`（默认 0，不按年龄删除）在每次轮转和重启打开时按目录内容
  统一清理，进程被杀后残留的归档也受同一策略约束。`chast-relay` 提供同名
  旗标。
- `--trace-endpoint`（默认空，关闭）把 span 以 OTLP/HTTP JSON 批量 `POST`
  到 `<endpoint>/v1/traces`（每 2 s 或 128 条一批），`--trace-sample`
  （默认 1，范围 0..1）控制本地采样，`--trace-service`（默认 `chast-server`
  / `chast-relay`）作为资源 `service.name`。除 HTTP 请求 span 外，会合
  `punch` span 和 `relay.session` span（UDP、per-port carrier、共享 carrier，
  结束时带字节数与降速/封禁结果）使用 `tracing.DeriveTraceID("host", host_id)`
  作为 trace ID，因此同一主机的会合与中继会话落在同一条 trace；RustDesk
  兼容客户端没有跨进程 traceparent 时按属性 `chast.host_id`、`chast.nonce`
  与 `relay.session_key` 区分阶段。请求带上游 `traceparent` 时沿用其 trace
  ID 与采样位，否则新建 trace；响应总带 `traceparent`，便于把客户端日志
  与导出的 span 关联。导出失败或队列满只丢弃 span，不阻塞业务；退出时最多
  等待 3 s 冲刷。采样率、collector 端点与服务名在进程启动时读取，修改后
  需重启进程生效。`chast-relay` 旗标相同，覆盖节点控制面与中继会话。
- 数据面 span 的队列状态在 `/metrics` 暴露：`chast_trace_queue_depth`、
  `chast_trace_queue_capacity` 与 `chast_trace_spans_dropped_total`（队列满
  丢弃数）。`chast-relay` 的 `/metrics` 还输出 `chast_relay_bytes_total` 与
  策略计数，认证方式同 `/v1/stats`。
- SQLite 语句通过 `internal/dbmetric` 驱动包装计时，不改变各存储的
  `database/sql` 调用方式；`/metrics` 输出 `chast_db_queries_total{op}`、
  `chast_db_query_errors_total{op}`、`chast_db_slow_queries_total{op}`（默认
  100 ms）、`chast_db_query_duration_seconds_total{op}` 与
  `chast_db_query_duration_seconds_max{op}`。单连接池的排队情况由
  `chast_db_pool_wait_total{db}`、`chast_db_pool_wait_seconds_total{db}`、
  `chast_db_pool_in_use{db}` 与 `chast_db_pool_open_connections{db}` 反映，
  等待数持续上升即 SQLite 写队列积压。PostgreSQL 后端复用同一组指标，此时
  `db="account"`/`db="registry"` 的等待与 `in_use` 反映连接池饱和而非
  SQLite 写锁；包装层同时把 SQLite 风格的 `?` 占位符、`COLLATE NOCASE` 与
  布尔字面量改写为 pgx 可执行的语句，对调用方透明。
- `GET /metrics` 输出 Prometheus 文本格式，配置 `--server-key` 后需要 Bearer
  认证。API 请求延迟以 `chast_http_request_duration_seconds` 直方图暴露，
  按端点分标签，分桶 0.001–10 秒加 `+Inf`，同时给出 `_sum`/`_count`。采集器示例：

```yaml
scrape_configs:
  - job_name: chast-server
    scheme: https
    static_configs:
      - targets: ["rendezvous.example.com:8443"]
    authorization:
      credentials: "<server-key>"
```

- 指标标签不含主机 ID 与客户端地址：`endpoint` 来自路由模式、`code` 为状态
  码，基数受控。`/v1/stats` 保留为 JSON 快照，二者读取同一份注册表与中继
  统计。
- 配置来源按 hbbs 的顺序叠加：命令行显式参数 > `--config` 指定的 INI >
  `--env-file` 指定的 dotenv（默认 `.env`，缺失时跳过，`--env-file ""` 关闭）
  > 环境变量。INI 只读 `key=value`，分节头与 `#`/`;` 注释被忽略；dotenv
  额外接受 `export ` 与成对引号。键名大小写不敏感、`-` 与 `_` 等价，并且
  优先匹配 `CHAST_<KEY>` 再匹配 `<KEY>`，例如 `CHAST_HOST_TTL=90s`、
  `relay-single-bandwidth=64`。布尔参数也接受 `Y/N`。坏值在启动时报
  `config <flag>=<value>: …` 并退出，不会带病运行。`chast-relay` 使用同一套
  来源与优先级。RustDesk 的运维键名可以直接沿用：`BIND`/`PORT` 合并为
  `punch-listen`（`PORT` 覆盖 `BIND` 内的端口，仅给 `PORT` 时保留当前主机）、
  `RELAY-SERVERS`→`relay-servers`、`RMEM`→`rmem`、`TEST_HBBS`→`test-punch`、
  `ALWAYS_USE_RELAY`→`relay-only`、`MAX_PUNCH_REQUESTS`→`punch-log-max`
  （保留记录条数，与 RustDesk 同名参数同义；chast 自己的限速仍是
  `punch-rate-max`）。
  同一来源内 canonical 键（如 `punch-listen`）优先于别名；显式 flag 始终最高。
- `--rmem` 为会合套接字、每个中继 UDP 端口（含按租约地址重绑后的端口）统一
  请求 `SO_RCVBUF`，`0` 保持系统默认。设置失败只写警告并继续启动，与 hbbr
  一致；实际生效值由内核回读，`/v1/server` 的 `punch_udp_read_buffer` /
  `relay_udp_read_buffer`、`/v1/stats` 的 `relay.udp_read_buffer_bytes` 与
  `/metrics` 的 `chast_punch_udp_read_buffer_bytes` /
  `chast_relay_udp_read_buffer_bytes` 暴露。中继侧取所有套接字中的最小值；
  `0` 表示使用系统默认或无法回读。共享载体只有 TCP/WebSocket，没有 UDP 侧。
- 名单文件路径留空时，两个二进制都会探测工作目录下的 `blacklist.txt` 与
  `blocklist.txt`，存在则加载并在启动日志给出实际路径；显式路径始终优先。
  这样 `hbbr` 风格的 `./blacklist.txt` 部署无需再传参数，未找到文件时名单
  只保留在内存中，控制台增删后仍会原子回写到已加载的路径。
- `--test-punch`（别名 `TEST_HBBS`，默认 `auto`）在启动时做一次真实 UDP 自检：
  `auto` 或空值在 `--advertise` 未配置或为回环地址时探测本机监听地址，否则记录
  跳过原因；`no`/`off`/`false`/`0`/`disable` 关闭；显式 `host:port` 无条件
  探测。自检会注册一个临时 ID，每秒重发一次签名 keepalive，12 s 内无应答则
  打印目标与最后错误并退出，成功时日志记录 RTT。探测目标不是 `chast-relay`：
  节点没有会合端口，其 UDP 中继端口需要有效租约才应答。

### PostgreSQL 后端

状态需要离开单机 SQLite 时，给 `chast-server` 传 `--postgres-dsn`（或设置
`CHAST_POSTGRES_DSN`）。非空 DSN 同时接管账号、令牌、地址簿、审计/连接/文件
历史、登录限速、录制元数据、归档检查点与对等记录，`--state` 被忽略；
`--state ""` 的“无持久化”语义不再适用。

```sh
chast-server --postgres-dsn "postgres://chast:secret@db.example.com:5432/chast?sslmode=require" \
  --server-key "$CHAST_SERVER_KEY" --identity /var/lib/chast/identity.key \
  --audit-archive-dir /var/lib/chast/archive
```

- 驱动为 pgx v5；目标库需支持 ICU（官方发行版默认支持）。首次启动会创建
  非确定性排序规则 `chast_nocase`（`provider = icu, locale = 'und-u-ks-level2',
  deterministic = false`），用于复现 SQLite `COLLATE NOCASE` 的用户名/邮箱
  大小写不敏感比较与唯一索引；`CREATE COLLATION` 需要超级用户或该库的
  `CREATE` 权限，权限不足时启动失败并在日志给出原因。
- 无需单独的迁移命令：启动时账号库与对等库分别以 `schema_migrations` /
  `registry_schema_migrations` 记录版本，只执行未应用步骤；多个实例同时冷
  启动时用 PostgreSQL 会话级 advisory lock 串行化建表。PostgreSQL 支持从
  当前 schema 开始（账号基线 v8、对等基线 v1），不支持从 SQLite 文件在线
  搬迁；迁移只前向追加，新增迁移必须同时补到 SQLite 与 PostgreSQL 两份列表。
  版本高于二进制支持范围时拒绝启动。
- 连接池不再限制为单连接，并发由数据库行锁与每登录键的
  `pg_advisory_xact_lock` 串行化；`/metrics` 的 `chast_db_pool_*` 指标可用于
  判断池容量。
- 备份用 `pg_dump`/`pg_restore`。录制 MP4、审计 JSONL 归档、ACME 缓存与
  `--identity` 仍在本机目录，不随数据库迁移；恢复时数据库与这些目录要一起
  备份。
- 集成测试由 `CHAST_TEST_POSTGRES_DSN` 门控：

```sh
CHAST_TEST_POSTGRES_DSN="postgres://postgres@127.0.0.1:5432/chast_test?sslmode=disable" \
  go test ./internal/account ./internal/registry
```

  测试会在目标库建表并写入临时账号/主机，结束后清理自己创建的行；请使用
  专用测试库，不要指向生产库。

### 独立中继节点（chast-relay）

中继负载需要离开 hbbs 所在机器时，部署一个或多个 `chast-relay`：

```sh
chast-relay --http-listen 0.0.0.0:8447 --relay-listen 0.0.0.0 \
  --relay-ports 41000-41099 --carrier-listen 0.0.0.0:8448 \
  --advertise 203.0.113.7 --key "$CHAST_RELAY_NODE_KEY" \
  --node-id relay-1 --admin-listen 127.0.0.1:8449 --rmem 4194304 \
  --relay-single-bandwidth 128 --relay-total-bandwidth 1024 \
  --relay-blacklist-speed 32 \
  --tls-cert /etc/chast/relay-fullchain.pem --tls-key /etc/chast/relay-privkey.pem
```

- 节点同样接受全部中继策略参数与名单文件，策略在节点本地执行，不改变控制面
  或数据面协议。`--admin-listen`（默认 `127.0.0.1:8449`，空值禁用）提供与
  hbbs 相同的一行命令控制台（`stats`、`hosts` 摘要、`sb/tb/ls/dt/t`、
  `ba/br/b`、`Ba/Br/B`、`u`），只绑定回环。控制台要求首行
  `auth <token>`：`--admin-token` 可显式指定，缺省时启动随机生成并记录
  `admin console token generated` 日志；令牌错误或缺失只回 `unauthorized`。

- `--key` 必填，与 hbbs 的 `--relay-node-key` 相同；控制面 `/v1/leases`、
  `/v1/leases/{id}`、`/v1/stats` 都要求 Bearer key，`/healthz` 公开。
  `--tls-cert`/`--tls-key` 让控制面直接走 HTTPS，也可放在反向代理后；
  `--tls-client-ca` 再要求客户端证书由该 CA 签发（hbbs 侧用
  `--relay-node-ca`/`--relay-node-client-cert`/`--relay-node-client-key`
  配套）。
- `--relay-ports` 是节点预绑定的 UDP/TCP 端口集合，端口在租约申请后按
  `--advertise` 解析出的本机地址重绑；`--carrier-listen` 非空时节点提供共享
  载体并在租约响应里返回其地址。`--carrier-listen-v6` 与 `--advertise-v6`
  让节点同时公布 IPv6 载体端点（`carrier_v6` 与 `carrier` 同端口），要求
  两者都配置；只有 `--carrier-listen-v6` 时节点仍按 IPv4 公布。
  `--lease-janitor` 控制到期租约的清理周期。
- 节点只保存 hbbs 下发的公钥与 `carrier_token`，`relay_hello`/`relay_auth`
  与载体握手都在节点本地校验，不需要回连 hbbs。响应里的 `relay`、
  `carrier` 必须从主机和查看者都可达，否则它们仍会拨到节点但连接失败。
- 节点租约 TTL 由 hbbs 传 `2 × --host-ttl`，节点接受 5 s–1 h；hbbs 短暂
  不可用时主机不会立刻失去中继槽位。

hbbs 侧：

```sh
chast-server ... \
  --relay-nodes http://relay-1:8447,https://relay-2:8447 \
  --relay-node-key "$CHAST_RELAY_NODE_KEY" \
  --relay-node-regions "http://relay-1:8447=Europe/Berlin,https://relay-2:8447=us-east" \
  --geoip-file /etc/chast/geoip.txt \
  --relay-node-health 10s
```

- 注册时先向该主机上次使用的节点续租，保持端口和查看者不变；首选节点不可用
  时按轮询尝试其余健康节点；全部失败则记录警告并回退本机
  `--relay-servers`/`--carrier-listen`。切换节点或回退时异步释放旧租约。
- `--relay-node-regions` 把节点与 `--geoip-file` 的位置文本绑定：主机注册时用
  其来源 IP 的位置在健康节点中优先选择同区域的节点，再回退其余节点；没打标签
  的节点照常参与轮询，标签写错只会失去偏好、不会让注册失败。标签比较忽略大小
  写和首尾空格，同一 URL 不能配两个不同标签。主机换网后在下一次注册时按新位置
  重新挑选；为了不打断在线查看者，上次使用的节点仍排在最前。
- 健康探测每 `--relay-node-health`（默认 10 s）请求 `/healthz`，缓存 RTT、
  租约数和共享载体已连接的主机列表。节点失效后 `rs` 显示 `status=down` 与
  最近错误；已有租约要等主机下一次注册刷新才会迁移，已有查看者不迁移。
- `/v1/server` 与 `/v1/stats` 增加 `relay_nodes`（节点 URL、区域标签、健康、
  租约、载体链接数、RTT）；`/metrics` 增加 `chast_relay_nodes` 与
  `chast_relay_nodes_healthy`。管理通道 `hosts` 增加 `node=`，`rs` 先列
  节点再列本机地址，`tg` 优先返回下一个健康节点。
- 中继治理：`--relay-single-bandwidth`（默认 128）、`--relay-total-bandwidth`
  （默认 1024）、`--relay-blacklist-speed`（默认 32）都以 Mbit/s 计，`0`
  表示该维度不限；`--relay-downgrade-threshold`（默认 0.66）与
  `--relay-downgrade-after`（默认 30m）控制持续高带宽会话的自动降级。
  名单文件可选：`--relay-blacklist-file` 命中后限速，
  `--relay-blocklist-file` 命中后拒绝新会话并断开已有会话；每行取第一个字段，
  支持 `ip note` 写法。两者留空时自动加载工作目录下的 `blacklist.txt` /
  `blocklist.txt`，启动日志给出实际路径；未找到文件时名单只在内存中，控制台
  增删后原子回写到显式路径。节点同样接受 `--rmem`，其生效值出现在启动日志与
  租约统计的 `relay.udp_read_buffer_bytes` 中。
- 节点控制协议：

  | 方法 | 路径 | 认证 | 说明 |
  | --- | --- | --- | --- |
  | `POST` | `/v1/leases` | Bearer key | `{"id","public_key","carrier_token","ttl_sec"}`，幂等续约；返回 `relay`、`carrier` 与可选的 `carrier_v6` |
  | `DELETE` | `/v1/leases/{id}` | Bearer key | 释放租约、端口与链路 |
  | `GET` | `/healthz` | 无 | `{"ok","node","leases","linked"}` |
  | `GET` | `/v1/stats` | Bearer key | 租约、UDP/TCP 端口与共享载体计数 |

### 管理通道、审计与运行时开关

```sh
chast-server ... --admin-listen 127.0.0.1:8446 \
  --register-max 30 --register-window 60s \
  --register-max-ids 300 --register-id-window 24h \
  --register-id-throttle 3 --register-id-throttle-window 6s \
  --punch-log-max 100000
```

- `--admin-listen`（默认 `127.0.0.1:8446`，空值禁用）只接受回环绑定，启动
  时校验监听地址，连接来源不是回环直接关闭。`--admin-token` 指定控制台
  令牌，缺省时启动随机生成（16 字节）并打印 `admin console token generated`
  日志。协议与 hbbs 相近但先认证：首行 `auth <token>`（常量时间比较），
  通过后再发一行明文命令（≤1 KiB），处理完写回纯文本并关闭；令牌缺失或
  错误只回 `unauthorized`。默认命令如下：

  | 命令 | 说明 |
  | --- | --- |
  | `h` | 命令帮助 |
  | `stats` | 主机/身份、中继端口与流量、阻断、打洞日志、IP 变更审计、中继地址与节点健康数 |
  | `hosts [count]` | 当前租约（默认 20），含在线、候选、中继端口与 `relay_host`、`node`、载体链路、最近 keepalive |
  | `peers [count]` | 持久对等记录（默认 20），含在线状态、主机名、平台、版本、别名/标签与最近注册时间；离线主机也在列表中 |
  | `alias <id> [text]` | 设置或清除运营者别名（省略 `text` 清除，最长 128 字符） |
  | `tags <id> [tag1,tag2]` | 设置或清除标签（省略列表清除，最多 16 个、每个 32 字符） |
  | `user`/`user list` | 列出账号、角色、ID、创建时间与找回邮箱/手机；被封禁账号带 `banned=true`；`--state ""` 时提示需要持久状态 |
  | `user add <name> [password]` | 新建账号；省略密码时生成 18 字节随机密码并只打印一次 |
  | `user passwd <name> [password]` | 重置密码并吊销该账号的全部令牌 |
  | `user role <name> admin\|operator\|readonly\|user` | 设置账号角色（admin 管理账号、operator 管设备、readonly 只读、user 仅看器）；写入 `role_change` 审计，最后一个 admin 不能降级 |
  | `user ban <name>` / `user unban <name>` | 封禁/解封账号；封禁立即吊销全部会话并写入 `account_ban` 审计，解封写入 `account_unban`；最后一个可用 admin 不能封禁 |
  | `user 2fa <name> off` | 清除账号的两步验证密钥（验证器丢失时的人工出口），下次登录只需密码；重置写入 `2fa_reset` 审计 |
  | `user unlock <name>` | 清除该用户名在所有客户端 IP 上的登录失败与锁定记录（大小写不敏感），写入 `login_unlock` 审计 |
  | `user email <name> <email\|->` | 设置或清除账号的找回邮箱（`-` 清除，唯一且大小写不敏感）；写入 `account_email` 审计 |
  | `user phone <name> <phone\|->` | 设置或清除账号的找回手机（`-` 清除，归一后 6–15 位数字且唯一）并作废未用验证码；写入 `account_phone` 审计 |
  | `user sms <name>` | 签发 8 位短信验证码并交给网关（不打印验证码），写入 `account_recover` 审计；未配置网关、未设手机或发送失败会提示 |
  | `user recover <name>` | 生成一次性密码重置令牌：配置 SMTP 时直接发信，否则打印令牌与可选链接一次；有效期默认 30m，旧令牌立即失效；写入 `account_recover` 审计 |
  | `user del <name>` | 删除账号及其令牌与地址簿；最后一个 admin 且还有其他账号时拒绝 |
  | `ab <username> [count]` | 查看某账号的地址簿（默认 20 条），含名称、标签与更新时间 |
  | `ab prune <days>` | 删除早于指定天数的地址簿条目与分组墓碑并输出两类行数；存活条目不受影响，`0` 或负数被拒绝 |
  | `audit [count]` | 按时间倒序查看账号安全审计（默认 20 条，最多 200 条），含登录、登出、改密、两步验证、会话撤销与改名、角色变更、封禁/解封、手动解锁、用户名、结果、IP 与说明 |
  | `audit prune <days>` | 删除早于指定天数的账号安全审计、连接与文件传输记录，输出三类删除行数；`0` 或负数被拒绝 |
  | `audit archive [run]` | 查看归档目录、远端投递目标与各流最后已归档 ID；`run` 立即归档一次并输出三类新增行数、写入文件数、压缩数、清理数与投递数；未配置 `--audit-archive-dir` 时提示如何启用 |
  | `connections [count]` | 按上报顺序倒序查看查看器上报的连接记录（默认 20 条，最多 200 条），含用户名、对端、方向、结果、IP、时长与说明 |
  | `transfers [count]` | 按上报顺序倒序查看文件传输记录（默认 20 条，最多 200 条），含用户名、对端、方向、文件名/大小/数量、结果、IP 与说明 |
  | `punch-requests`/`pr [start] [count]`、`pr -` | 分页查看/清空打洞日志 |
  | `ip-blocker`/`ib`、`ib <ip>`、`ib -` | 阻断表摘要、单 IP 计数、清空跟踪 |
  | `ip-changes`/`ic [id\|start] [count]`、`ic <id> -`、`ic -` | 分页查看、单主机详情/删除或清空 IP 变更审计 |
  | `relay-servers`/`rs [a,b \| -]` | 查看节点状态与本机地址列表，替换或重置本机列表（仅影响后续分配） |
  | `test-geo`/`tg <ip1> [ip2]` | 校验 IP 参数并预览下一次分配：优先下一个健康节点，否则本机轮换地址 |
  | `reload-geo`/`rg` | 重新读取 `--geoip-file` 并原子换表，输出前缀数与路径；文件损坏时保留旧表并输出错误，未配置时提示 |
  | `relay-only`/`aur [Y\|N]` | 查看或切换强制中继（即时生效，无需重启） |
  | `blacklist-add`/`ba <ip[ip...]>`、`blacklist-remove`/`br <ip\|all>`、`blacklist`/`b [ip]` | 黑名单：命中地址按 `--relay-blacklist-speed` 限速；`b` 列出或查询 |
  | `blocklist-add`/`Ba <ip[ip...]>`、`blocklist-remove`/`Br <ip\|all>`、`blocklist`/`B [ip]` | 阻断名单：命中地址的新会话被拒，已有会话在 1 s 内断开 |
  | `single-bandwidth`/`sb`、`total-bandwidth`/`tb`、`limit-speed`/`ls` | 查看或设置单会话/总带宽/黑名单速度（Mbit/s，`0` 不限） |
  | `downgrade-threshold`/`dt`、`downgrade-start-check`/`t` | 查看或设置降级阈值（0–1）与启动检查时间（秒） |
  | `usage`/`u` | 每个活动会话的 IP、键、时长、字节、峰值/平均/当前速率、降级与黑名单标记 |

- 注册阻断在 server-key、JSON 与 ID 校验之后、公钥与签名验证之前执行，
  因此坏公钥、坏签名的洪泛同样计入。默认同一 IP 每 60 s 最多 30 次尝试，
  第 31 次返回 `429`；同一 IP 每 24 h 最多 300 个不同 ID，超过后只拒绝新
  ID，已见 ID 仍可续约，避免共用出口 NAT 的既有主机被锁死。两个上限设为
  `0` 可分别关闭。
- 打洞日志只在目标在线、会合服务准备回复双方时记录
  `time/from_ip/to_ip/id`；同一 `from_ip + to_id` 在 60 s 内只记一条
  （只扫描最近 30 条）。`--punch-log-max 0` 关闭记录，写满后覆盖最旧条目。
- IP 变更审计对齐 hbbs 的 `IP_CHANGES`：每个 ID 的首次注册观察只建立基线；
  180 s 窗口内出现第二个地址时以“旧地址 + 新地址”建立条目，窗口滚动后只
  保留新地址，条目在 360 s 后剪枝。单地址条目不显示也不计数，但保留在内存
  中，避免自动指标抓取把进行中的审计清空。`ic` 输出
  `id age=… ips=ip:count,…`；`ic <id> -` 同时删除基线与条目（下次观察重新
  建基线），`ic -` 清空全部但保留累计 `changes`。
- 中继地址列表：`rs` 打印当前列表，`rs a,b` 立即替换（只影响新租约，已有
  租约保留 `relay_host`，直到地址被移除后的下一次续约），`rs -` 恢复启动时
  的列表；带端口、URL 或路径的项会被拒绝。配置 `--relay-nodes` 后 `rs` 先
  输出每个节点的 `status`/`leases`/`linked`/`rtt_ms` 与可选 `error`，再列本机
  地址。`tg` 与 hbbs 的 `test-geo` 形式一致，优先返回下一个健康节点的
  `next=<node URL>`（不消耗节点轮换），没有健康节点时退回本机地址并消耗一次
  轮换。`rg` 与 hbbs 的 `reload-geo` 对应：重新解析启动时的 `--geoip-file`，
  成功后新登录地点与中继区域选择立即使用新表，失败保留旧表；未配置时提示。
- 计数：`/v1/stats` 的 `registration_blocked`、`punch_requests`、
  `ip_changes`（`tracked`/`changes`）、`relay_servers` 与 `relay_nodes`；
  `/metrics` 的 `chast_register_blocked_total{reason}`、
  `chast_registration_tracked_ips`、`chast_punch_requests_total`、
  `chast_punch_requests_deduped_total`、`chast_punch_log_entries`、
  `chast_ip_change_events_total`、`chast_ip_change_tracked`、
  `chast_punch_udp_read_buffer_bytes`、`chast_relay_udp_read_buffer_bytes`、
  `chast_relay_servers`、`chast_relay_nodes` 与
  `chast_relay_nodes_healthy`；中继策略另见
  `chast_relay_single_bandwidth_bps`、`chast_relay_total_bandwidth_bps`、
  `chast_relay_blacklist_speed_bps`、`chast_relay_policy_blacklist`、
  `chast_relay_policy_blocklist`、`chast_relay_policy_sessions`、
  `chast_relay_limited_bytes_total`、
  `chast_relay_rate_dropped_total{unit}`、
  `chast_relay_blocked_sessions_total`、
  `chast_relay_downgraded_sessions_total` 与
  `chast_carrier_blocked_total`。

### Web 管理台

同一 HTTP 监听还提供内嵌管理台，适合没有 SSH/回环终端的环境：

- 浏览器打开 `https://<http-listen>/admin/`（默认监听 `0.0.0.0:8443`，
  本机可开 `http://127.0.0.1:8443/admin/`）。登录方式有三种：
  - **服务器密钥**：输入 `--server-key`，等价于超级管理员，跳过全部角色检查。
  - **账号**：用户名 + 密码（+ 两步验证码或恢复码），调用
    `POST /v1/account/login` 取得访问/刷新令牌。仅 `readonly`、`operator`、
    `admin` 角色可以进入管理台；`user` 账号登录后会被立即登出并提示无权限。
    两步验证框可选“自动识别 / 验证器 / 邮箱验证码 / 短信验证码 / 恢复码”；
    选择邮箱或短信后可点“发送验证码”，页面调用
    `POST /v1/account/login/email` 或 `/login/sms`（同样校验密码并计入登录
    锁定）发一次性码，未配置 SMTP/短信网关时提示 503。登录被拒时页面统一用
    中文提示（401 凭据/验证码、403 封禁、429 锁定、503 未启用账号库），
    429/503 也保留登录表单而不是锁屏。
    访问令牌过期时页面自动调用 `/v1/account/refresh` 轮换，刷新令牌有效期内
    无需重新输入密码；退出时调用 `/v1/account/logout`。
  - **单点登录**：服务端配置 `--oidc-issuer`/`--oidc-client-id`/
    `--oidc-redirect-url` 后，登录页显示“使用 <提供方名称> 登录”。页面调用
    `/v1/account/oidc/begin` 在新标签页打开身份提供方，浏览器回调完成后轮询
    `/v1/account/oidc/poll` 取得访问/刷新令牌，再走与账号登录相同的角色/分组
    校验；首次登录是否自动建号由 `--oidc-auto-create` 决定。弹窗被拦截时
    页面会给出可点击的登录链接。管理台在 begin 时附带 `client: "console"`
    提示，浏览器回调页据此把结尾文案改为“可关闭本页并返回 chast 管理台”，
    查看器发起的登录仍显示“返回 chast 查看器”。
  凭据只放在浏览器 `sessionStorage`，关闭标签页即清除；页面不写 cookie、
  不在服务端建会话，所有请求仍是同源 `Authorization: Bearer` 调用公开 API。
  凭据失效或服务端拒绝时，任一 401 都会回到登录界面。
- 控制台角色（`readonly` < `operator` < `admin`）：
  - `readonly`：总览、设备、录制、审计、服务器五个页签只读，可翻页与导出
    CSV，录制可跨账号列出、按属主过滤并下载；设备行显示“只读”且没有
    编辑/重置按钮；账号登录时另有只作用于本人的“我的账号”页签。
  - `operator`：在只读之上可编辑别名/标签、重置身份、移除租约，并可删除
    任意账号的录制；这些写操作分别写入 `device_labels`、`device_reset`、
    `device_lease_remove`、`recording_delete` 审计并记录操作者用户名，其中
    录制删除记在属主名下并在 `detail` 注明操作者。
  - `admin`：多出“账号”页签，可创建账号并指定角色、改角色、封禁/解封、
    重置密码（可生成一次性密码）、重置两步验证与删除，并可设置账号的
    “会话权限”（对该账号在受管设备上的新会话生效，与设备策略取交集）；
    账号表另有“找回方式”列与对话框：管理员可不经用户密码设置或清除
    找回邮箱/手机（`POST /v1/accounts/{username}/email|phone`），并对已登记
    手机或邮箱的账号发送重置短信/重置邮件（`POST /v1/accounts/{username}/sms|recover`，
    未配置网关或邮件时提示 503）；最后一个 admin 的保护与 API 一致。
  - 服务器密钥在任何页签都不受限制；主机注册、查询、指标等
    host-only 接口仍只接受服务器密钥。
- 页面分九个页签：总览（注册/身份/中继/打洞计数、中继节点健康、带宽与名单
  策略、端口分配）、设备（`GET /v1/identities` 全量含离线；ID/主机名/别名/
  标签搜索与仅在线过滤；按角色提供编辑别名/标签、重置身份或只释放租约）、
  设备策略（策略对象、策略分配与逐设备生效结果三块；手动设备覆盖优先于分配，
  表格显示来源与主机回执）、账号（仅 admin）、我的账号（仅账号登录：概要、
  修改密码、账号找回、两步验证与恢复码、安全密钥、登录会话）、分组（账号组与设备成员关系）、
  录制（跨账号列出、按属主过滤、查看用量与单文件上限、下载与按角色删除）、
  审计（账号安全事件、连接、文件传输三类，`before_id` 游标翻页与 `format=csv`
  下载）、服务器（版本、公钥、TTL、TLS/中继模式、软件更新签名与会合服务器
  列表）。
- “我的账号”页签直接调用账号自助接口：`GET /v1/account` 显示角色、邮箱/手机
  与 2FA/恢复码状态；`POST /v1/account/password` 改密（原密码错误提示，成功后
  其他设备会话被撤销，当前令牌保留）；两步验证按 `2fa/start` → `2fa/enable`
  展示密钥与 `otpauth://` 链接，已启用时可用 `2fa/disable` 关闭、用
  `2fa/recovery` 生成一次性恢复码（面板可“下载文件”，保存为
  `chast-recovery-codes-<用户名>.txt`）；登录会话来自
  `GET /v1/account/sessions?limit=20&offset=N`，显示登录时间、最近活动与
  在线/离线，当前会话单独标记“当前会话”，列表支持上下页；可 `PATCH` 改名、
  `DELETE` 撤销其他设备，或按 `sessions/revoke-others` 一键撤销其余会话。
  `online` 只表示最近 5 分钟有已认证请求，不表示长连接。server-key 登录没有
  账号主体，该页签保持隐藏。
- “账号找回”一栏调用 `POST /v1/account/email` 与 `POST /v1/account/phone`：
  保存或清除找回邮箱/手机都需要当前密码，空值即清除；手机号按服务端规则去掉
  空白/`-`/`(`/`)`/`.` 与开头 `+` 后校验 6–15 位数字。原密码错误提示 403、
  被其他账号占用提示 409、非法值提示 400；保存后概要立即刷新。
- “我的账号”里的安全密钥一栏调用 `/v1/account/webauthn/*`：`GET
  /v1/account/webauthn/credentials` 列出已登记密钥（名称、算法、登记/最近
  使用时间）；登记时先 `POST /v1/account/webauthn/register/begin`（需当前
  密码）取挑战与 `exclude_credentials`，再由 `navigator.credentials.create`
  生成凭据并把 `client_data_json`/`attestation_object` 以 base64url 提交到
  `register/finish`；删除调用 `credentials/remove`（同样需当前密码）。服务器
  未配置 `--webauthn-rp-id`/`--webauthn-origin` 时该栏显示“服务器未配置”并
  隐藏表单，不阻塞其他自助功能。
- 集中策略 API（admin `devices` 资源，写操作记审计）：
  `GET/POST /v1/policies`、`GET/PUT/DELETE /v1/policies/{id}` 管理命名策略
  对象（名称唯一、模式、权限上限、允许用户/组、对象版本）；
  `GET/POST /v1/policy-assignments`、`DELETE /v1/policy-assignments/{id}`
  把对象分配到 `all`/`group`/`device`（同一范围唯一，优先级 -10000..10000）；
  `POST /v1/policy-assignments/bulk` 在单个事务里为 1..200 台设备建 `device`
  分配，重复或已有分配的设备回列在 `skipped` 而不是让整批失败，配额超限整批
  回滚，一批只写一条审计并只 reconcile 一次。管理台“新建分配”在 `device`
  范围接受多台设备 ID（逗号、空格或换行分隔，去重后一次最多 200 台），一次
  调用该批量接口并提示创建/跳过数量。
  服务端按优先级降序、同优先级 `device > group > all` 解析并物化到
  `device_policies`，手动 `PUT /v1/device-policies/{peer}` 覆盖分配，删除手动
  策略后回退；生效版本由 `device_policy_versions` 按设备单调分配，回退不会
  降低版本。变更经 `GET /v1/hosts/{id}/events` 推送 `policy` 或
  `managed=false`，账号库 schema 当前为 v18。账号级会话权限
  （`POST /v1/accounts/{username}/permissions`）在签发接入票据时与设备策略
  上限取交集，因此只收紧不放宽；未受管设备由主机本机认证，不受服务端票据
  约束。
- 策略对象 JSON 导入/导出（admin `devices` 资源，仅全局范围）：
  `GET /v1/policies/export` 按名称导出可移植对象，固定返回
  `format=chast-policy-objects`、`version=1`，不包含本地 `id`、对象版本、
  时间戳或更新者。`POST /v1/policies/import` 接受同一格式并可带
  `conflict=reject|update`：

  ```json
  {
    "format": "chast-policy-objects",
    "version": 1,
    "conflict": "reject",
    "policies": [
      {
        "name": "lab profile",
        "mode": "restricted",
        "permission_ceiling": 5,
        "allowed_users": ["alice"],
        "allowed_groups": ["lab"]
      }
    ]
  }
  ```

  默认 `reject` 在任一同名对象存在时返回 409，整包不写入；`update` 创建新
  对象、更新内容变化的同名对象，并把内容相同的对象放入 `unchanged`，未变对象
  不升版本、不改更新时间。所有校验完成后才开启写事务，创建、更新及子表替换
  同事务提交；成功响应分别回列 `created`、`updated`、`unchanged`。请求体限
  1 MiB，拒绝未知字段和尾随 JSON，`policies` 必须存在但可为空，单包最多 256
  个对象；只导入策略对象，不导入分配。有变化时服务端使策略缓存失效、全量
  reconcile 并记 `policy_object_import` 审计。管理台“设备策略”的策略对象区
  提供“导出 JSON”“导入 JSON”和同名拒绝/同名更新选择，前端同样限制 1 MiB。
- 地址簿分组 JSON 导入/导出：`GET /v1/addressbook/groups/export` 只导出当前
  账号的存活分组结构，`POST /v1/addressbook/groups/import` 接受同一格式并可带
  `conflict=reject|skip|update`（省略为 `reject`）：

  ```json
  {
    "format": "chast-addressbook-groups",
    "version": 1,
    "conflict": "reject",
    "groups": [
      {"id": "lab", "name": "Lab", "parent_id": "", "position": 0},
      {"id": "windows", "name": "Windows", "parent_id": "lab", "position": 1}
    ]
  }
  ```

  分组项只含 `id`、`name`、`parent_id` 与 `position`；设备 ID、设备列表、
  成员关系、名称备注标签、连接参数、修订号、时间戳和墓碑都不进入文档。
  导入先验证格式、类型、ID、名称、重复 ID、父级、自引用、环、深度 8 和
  256 项上限，再读取账号存活分组形成最终合并树；全部校验完成后才开启写事务。
  `reject` 遇到已有 ID 返回 409 且不创建同包中的其他分组；`skip` 保留已有
  分组；`update` 更新变化项，内容相同的项回列 `unchanged` 且不重写。实际
  创建/更新共享一个新修订号和时间戳，成功响应分别回列 `created`/`updated`/
  `skipped`/`unchanged`，审计动作为 `address_book_group_import`。查看器分组
  对话框提供导出预览、复制 JSON、粘贴导入和三档冲突选择，导入成功后重新同步
  地址簿；不新增文件选择依赖。
- 总览与设备页每 15 s 自动刷新，页面隐藏时暂停；账号、录制与审计表格不
  自动刷新，避免翻页或输入时被打断。
- 静态资源在编译时用 `//go:embed` 打入二进制，只放行上述三个文件名；CSP
  禁止内联脚本、内联样式与外部资源，页面用 DOM 构建函数而不是 `innerHTML`。
  公网部署仍应经 TLS（或反向代理）访问并设置非空 `--server-key`，否则任何
  能访问端口的人都能读取和改写管理数据。

## 目录

```
server/
  cmd/chast-server/      服务端（HTTP + 会合 + 中继 + 共享载体）
  cmd/chast-relay/       独立中继节点（hbbr 等价物：控制面 + UDP/TCP 中继 + 载体）
  cmd/chast-tunnel/      主机/查看者隧道代理
  internal/identity/     Ed25519 身份、挑战消息与服务器绑定
  internal/wire/         控制报文编解码
  internal/registry/     主机注册表、永久身份、租约与中继端口分配
  internal/rendezvous/   UDP 会合、打洞协调、限速
  internal/relay/        UDP 中继与 TCP/WebSocket 载体
  internal/relaynode/    节点租约、本地挑战与健康/统计
  internal/relaypool/    hbbs 侧节点 URL、健康探测、轮换与粘性租约
  internal/carrier/      载体帧编解码与 WebSocket 升级
  internal/api/          HTTP API
  internal/agent/        代理的注册、保活、路径选择与转发
  internal/admin/        回环明文管理通道
  internal/webadmin/     内嵌 Web 管理台（静态资源、CSP 与严格白名单）
  internal/abuse/        注册速率与 ID 洪泛阻断
  internal/punchlog/     打洞请求环形审计日志
  internal/ipchange/     公网地址变更审计（hbbs IP_CHANGES）
  internal/relayaddr/    中继地址列表、轮换与粘性分配
  internal/logging/      slog 文件日志轮转、gzip 归档与清理
  internal/tracing/      OTLP/HTTP JSON span 导出（零第三方依赖）
```

## 构建与运行

```sh
cd server
go build ./cmd/chast-server ./cmd/chast-relay ./cmd/chast-tunnel
go test ./...
```

本机验证（服务器、主机代理、查看者代理和 chast 都在同一台机器）：

```sh
chast-server --http-listen 127.0.0.1:8443 --punch-listen 127.0.0.1:8444 \
  --relay-listen 127.0.0.1 --relay-ports 41000-41009 \
  --carrier-listen 127.0.0.1:8445 \
  --advertise 127.0.0.1 --server-key dev-secret \
  --state chast-server-state.db --identity chast-server-identity.key

# 主机：--local 指向 chast-host 的 QUIC 监听端口；
# --carrier 指向 chast-host 的 TCP 载体监听（P+1），没有则禁用该回退
chast-tunnel host --server http://127.0.0.1:8443 --server-key dev-secret \
  --id devbox --key host-secret --local 127.0.0.1:4433 \
  --carrier 127.0.0.1:4434 --listen 127.0.0.1:14434

# 查看者：本地 QUIC 客户端连接 127.0.0.1:24434
chast-tunnel viewer --server http://127.0.0.1:8443 --server-key dev-secret \
  --id devbox --listen 127.0.0.1:24434 --mode auto

# 查看者客户端（令牌来自 chast-host 的输出）
chast-quic connect --host 127.0.0.1 --port 24434 --token <token>
```

`--mode relay` 强制中继，`--mode direct` 只走打洞直连（UDP 或 TCP），
`--mode carrier` 强制共享载体，`--mode tcp` 只走打洞后的 TCP 链路，用于分别
验证各条路径。默认 TCP 打洞协调与 `--punch-listen` 同端口号；`--tcp-punch-listen
off` 关闭，显式地址可单独监听。`--upnp` 让主机或查看者尝试在本地网关上
映射自己的 UDP 端口并随查询/打洞交换（缺省关闭；没有 IGD 时只记警告）。服务器加 `--relay-only` 后不再下发直连候选，
效果类似 RustDesk 的 `ALWAYS_USE_RELAY`；`--state ""` 与 `--identity ""` 用于
一次性测试；`--host-ttl` 和 `--offline-after` 控制租约与在线判定；
`--carrier-listen ""` 关闭共享载体。`--relay-servers` 在本机回环可省略
（默认取 `--advertise`）；验证地址轮换时加 `--relay-servers
127.0.0.1,127.0.0.2`，再用管理通道 `rs`/`tg` 查看分配。IP 变更审计默认
启用（180 s 窗口、360 s 保留，上限 65536 个 ID）。
`chast-tunnel host --help` / `viewer --help` / `discover --help` /
`apply-update --help` 列出全部参数。`host` 与 `viewer` 都支持
`--server-key-stdin`：解析参数后从 stdin 第一行读取并去掉 CRLF，空密钥或
读取失败直接退出；`--server-key` 仅保留给手工调试，它会出现在进程命令行。
嵌入调用应使用 stdin 传递密钥（Flutter 查看器已这样做）；托盘主机目前仍从
`host.ini` 读取后经 `--server-key` 传递。

### Windows 安装器

`chast-setup.exe` 支持 `--machine`（Program Files、全用户服务）和默认的
按用户安装。覆盖安装前会先检查安装卷可用空间、安装根内的运行进程、Windows
待重启状态和已安装版本，再停止已注册的 `chast-host` 服务；停服后若安装根内
仍有残留进程，会重启服务并中止安装。降级默认拒绝，确认回滚方案后才可用
`--allow-downgrade` 放行；该开关只对 1–4 段纯数字版本生效，`dev` 构建跳过
版本比较并记录原因。

安装/卸载日志始终写在安装根之外，`--quiet` 只抑制控制台进度：

- 机器级：`%ProgramData%\chast\logs\install-<时间>.log`（卸载为
  `uninstall-<时间>.log`）；
- 用户级：`%LocalAppData%\chast\logs\` 下的同名文件。

失败时错误信息会带上实际日志路径。在线自动更新不属于当前交付范围；发布与
离线验签流程见[不依赖公共 CA 的发布与设备信任方案](../docs/release-signing-without-ca-2026-12-03.md)。

## 查看者集成（Flutter）

M4.1 起 Flutter 查看者不再要求手工启动查看者代理：会话页启动随包的
`chast-tunnel.exe viewer`，代理监听 `127.0.0.1:0`，把系统分配的 UDP 端口经
stdout 事件交回，`ViewerEngine` 再连接该端口。代理默认从查看者可执行文件
同目录查找，可用 `CHAST_TUNNEL` 环境变量指定其他路径。

更新也由这个可执行文件完成：首页更新对话框调用 `TunnelAgent.applyUpdate`，
以 `apply-update --version/--url/--sha256/--size/--signature/--server-pubkey
--target <查看器 exe> --wait-pid <当前 PID>` 分离启动 helper 后退出；helper
等待该 PID 消失再换入新映像并重新启动查看器。

stdout 是面向嵌入方的 JSON Lines 事件流（诊断仍在 stderr）：

```json
{"event":"ready","listen":"127.0.0.1:52144","host":"devbox","path":"connecting","direct":"198.51.100.7:51234","relay":"203.0.113.5:41007","carrier":"203.0.113.5:8445","carrier_token":"<32 hex>"}
{"event":"path","path":"direct","remote":"198.51.100.7:51234","direct":"198.51.100.7:51234","relay":"203.0.113.5:41007"}
{"event":"path","path":"relay","remote":"203.0.113.5:41007","direct":"198.51.100.7:51234","relay":"203.0.113.5:41007","carrier":"203.0.113.5:8445","carrier_token":"<32 hex>"}
```

`ready` 表示本地监听已就绪，`path` 在首次选定路径或 `auto` 回退到中继时输出。
`carrier`/`carrier_token` 由认证查询取得；会话页在二者存在时优先把共享载体
交给载体桥，否则回退到中继端口的 TCP 载体或直连的 `host:(P+1)`。查询带了
`carrier_v6` 时，代理在内部完成地址族选择与回退，事件里的 `carrier` 是实际
使用的端点。
证书指纹 pin 使用逻辑身份 `server:<url>/<id>`，不是代理的 loopback 端口。

## 局域网发现（M11 P2-2）

RustDesk 在受控端启动监听、由查看器广播 `PeerDiscovery` 得到同网段主机列表
（`src/lan.rs`）。我们采用同样的“主机应答、查看器广播”模型，但格式独立：

- 端口 UDP `21129`（`lan.DefaultPort`）；RustDesk 用 `21119`
  （`RENDEZVOUS_PORT + 3`），两边报文格式不兼容，因此不复用其端口。
- 报文是 ASCII magic `CHASTL1\n` 加一行 JSON，`type` 为 `ping` 或 `pong`；
  单包上限 2048 字节，超长或字段非法直接丢弃。ping 只带 `type`，pong 额外
  带 `id`/`hostname`/`username`/`platform`/`version`/`mac`。
- 主机侧随 `chast-tunnel host` 启动，默认开启；`--lan-discovery=false` 关闭，
  `--lan-port` 改端口。应答端只回答合法 ID 的 ping，忽略自己的 ID；对每个
  来源做 5 个突发、每秒补 1 个的令牌桶限速，避免被放大利用。
- 查看器侧用独立子命令探测，不需要已配置连接服务：

```sh
chast-tunnel discover                       # 默认 1.5 s，表格输出
chast-tunnel discover --json --timeout 3s   # JSON 数组，便于 GUI 集成
chast-tunnel discover --port 21130 --target 192.168.8.20:21129
chast-tunnel discover --id devbox           # 过滤自己
```

查看器首页“我的设备”右侧的“扫描”按钮就是这条命令的 GUI 入口
（`app/lib/lan_discovery.dart`）：列出应答主机，勾选后把 ID/主机名/MAC
写入地址簿。保存要求已配置连接服务——pong 里的地址是发现端口，不是主机
的 QUIC 端口，不能当作直连地址保存。

探测目标包括 `255.255.255.255`、每张在线非回环 IPv4 网卡的定向广播和
`127.0.0.1`，发送两次（间隔 400 ms）。同一主机的多份 pong（例如真实网卡与
回环同时收到）按 ID 合并为一条，`addresses` 保留全部来源，`address` 优先选
非回环地址。JSON 形如：

```json
[{"id":"devbox","address":"192.168.8.20:21129","addresses":["192.168.8.20:21129","127.0.0.1:21129"],"hostname":"DESKTOP-XXXX","username":"user","platform":"windows/amd64","version":"dev","mac":"18:31:bf:b2:cc:8a"}]
```

安全边界：发现是**未认证**的，和 RustDesk 一样只用于“找到同网段主机”，
返回内容只有展示元数据，不含密钥、密码、令牌或中继分配；发现结果不会授权
连接，连接仍要经过扫描/密码/审批与证书指纹。UDP 21129 只在需要局域网发现时
需要放行：托盘“允许防火墙”为 `chast-tunnel.exe` 增加该端口的按程序 UDP
入站规则，禁用隧道服务或卸载时删除。主机托盘会自动启用发现（与 RustDesk
受控端默认监听一致），不需要额外配置。

验证（2026-10-26，单机真实进程）：`chast-server` + `chast-tunnel host`
（`id=lanhost`）+ `chast-tunnel discover` 在真实网卡 `192.168.8.20` 的广播上
得到一条合并结果，主机名/用户名/平台/版本/MAC 与主机一致；`--lan-discovery=false`
时 `[]`；`--id lanhost` 自过滤为 `[]`；21129 被占用时主机日志
`LAN discovery unavailable` 但仍正常上线。Flutter 侧 `LanDiscovery.scan()`
用同一 `chast-tunnel.exe discover --json` 跑真实进程，解析出同一条记录并
验证了自过滤；`internal/lan` 单测覆盖应答、坏包、限速与合并；`flutter analyze`
与 276 项 Flutter 测试通过。边界：单机广播会被本机网卡和回环各收一份（已按
ID 合并），跨子网、双机与混合 IPv6-only 局域网仍需实机复核；GUI 的扫描
对话框由 widget 测试覆盖，尚未做人工点击验收。

## 主机集成（托盘）

M4.2 起 `chast-host.exe`（Win32 托盘）自己托管主机代理：HostServer 成功监听后
启动随包的 `chast-tunnel.exe host`，停止共享、重载设置或退出托盘时先停代理，
因此服务端不会在主机停服后仍显示在线。代理默认从 `chast-host.exe` 同目录查找，
可用 `CHAST_TUNNEL` 覆盖。

连接服务配置保存在 `host.ini`：

```ini
tunnel=1
server_url=https://rendezvous.example.com
server_key=...
tunnel_id=devbox
tunnel_key=...
tunnel_old_id=
tunnel_listen=[::]:14434
carrier=1
```

- `server_url` 为空表示不注册（仅局域网直连）；`tunnel=0` 时不启动代理。
- `tunnel_id`/`tunnel_key` 首次启动按机器名自动生成（密钥 16 字符，可修改）；
  `tunnel_key` 派生 Ed25519 私钥用于注册与挑战签名，从不上传，服务端只保存
  公钥和 SHA-256 派生后的身份绑定。
- `tunnel_old_id` 只用于改 ID 后的服务端迁移：托盘/服务在 `tunnel_id` 变化时
  自动填入旧值，代理以 `--old-id` 提交并回显 `migrated_from`，确认后自动清空；
  正常情况下为空。
- `tunnel_listen` 必须与主机 QUIC 的 `port` 不同（两者都是 UDP 监听），默认
  `[::]:14434`（双栈，IPv4 与 IPv6 打洞共用；没有 IPv6 的系统自动回退到
  `0.0.0.0:14434`）。`carrier=1`（默认）让 HostServer 在 `port+1` 上监听 TCP/WS
  载体；托盘“允许防火墙”为主机端口与隧道端口各建一条按程序限定的 UDP 入站
  规则，并加一条载体 TCP 规则和一条 `chast-tunnel.exe` 的 21129/UDP 局域网
  发现规则；禁用隧道服务时会删除这些规则。

主机代理的 stdout 同样只输出 JSON Lines 机器事件（字段随事件可选）：

```json
{"event":"ready","listen":"127.0.0.1:14434","host":"devbox","punch":"198.51.100.7:51234","relay":"203.0.113.5:41007"}
{"event":"relay","listen":"127.0.0.1:14434","host":"devbox","punch":"198.51.100.7:51234","relay":"203.0.113.5:41007"}
{"event":"viewer","listen":"127.0.0.1:14434","host":"devbox","path":"direct","remote":"198.51.100.7:51234","relay":"203.0.113.5:41007"}
```

迁移成功后 `ready`（以及同一进程内的后续事件）带 `"migrated_from":"<旧 id>"`
字段，托盘与服务据此清空 `tunnel_old_id`。

`ready` 在注册与中继绑定完成后输出；`relay` 在重新注册后中继端点变化时输出；
`viewer` 在查看者首次出现或路径变化时输出。HostServer 看到的对端永远是代理的
loopback 地址，所以路径由代理按数据报来源判定（来源等于分配到的中继端点即
`relay`），托盘只在 HostServer 正在串流时展示“最近路径”。

## 验证记录

2026-10-21，在单机回环上跑通完整链路：`chast-server` + `chast-tunnel host` +
`chast-tunnel viewer` + `chast-quic`（DXGI 采集 → oneVPL 编码 → QUIC → D3D11VA
解码），查看者断言端到端帧数与摘要。服务端使用 `--server-key dev-secret`，
主机 `--id devbox --key host-secret`，令牌由 `serve --token auto --token-reuse`
生成。

- 直连（`viewer --mode direct`）：`sender: frames=201 encoded=201 ... peer
  received=201 decoded=201 digest=E198527DF2B2B548`，退出码 0；同一时刻中继
  统计为 `to_host_bytes:0, to_viewer_bytes:0`，说明数据没有经过中继。
- 中继（`viewer --mode relay`）：`frames=202 ... received=202 decoded=202
  digest=90C686753B88E5A2`，退出码 0；中继端口 41000 统计为
  `to_host_bytes:16402, to_viewer_bytes:2501405`，`viewer` 为查看者代理地址。
- HTTP：`GET /v1/hosts/devbox` 返回 `online:true`、主机候选地址、中继地址
  `127.0.0.1:41000` 和会合地址 `127.0.0.1:8444`；查看者代理正是用这组信息
  完成打洞与回退。
- 自动化：`go test ./...` 覆盖控制报文、注册表、HTTP API、会合与中继以及
  `internal/agent` 的三种模式；其中 agent 测试用真实 UDP 回显和进程内服务器，
  分别断言直连路径不经过中继、强制中继路径双向转发、`auto` 在直连失败后回退，
  以及未知主机、错误密钥、第二查看者 `busy` 等失败路径。

注：本条记录早于 P0 查看者鉴权。服务端启用 `--server-key` 后，查看者代理也必须
带同一密钥（见“查看者鉴权（P0）”验证记录）。

2026-10-22，M4.1 的 Flutter 集成在同样的单机回环上复测：Dart `TunnelAgent`
启动 `chast-tunnel viewer --listen 127.0.0.1:0`，`chast-quic connect` 连接
`ready` 事件给出的本地端口。直连模式 `received=201 decoded=201 digest=A188ABD0B85F082B`，
中继计数全 0；强制中继 `received=202 decoded=202 digest=E092051892076F56`，
中继统计 `to_host_bytes:18054, to_viewer_bytes:2575942`。两次均无 CRC、解码、
序号或协议错误，代理报告的最终路径分别为 `direct` 与 `relay`。

2026-10-22，M4.2 的托盘主机集成在单机回环上验证：`chast-host --tray` 读取
`host.ini` 后自动启动同目录 `chast-tunnel host`，`GET /v1/hosts/m42-host` 返回
`online=true`、候选 `127.0.0.1:16434`、中继 `127.0.0.1:41100`、会合观察地址
`127.0.0.1:18444` 与指纹 `C2F256…6421`；托盘显示“连接服务：已在线 · 中继
127.0.0.1:41100 · 设备 ID m42-host”。

- 直连：`chast-tunnel viewer --mode direct` 输出 `path=direct`，
  `chast-quic connect` 得到 `received=603 decoded=603 keyframes=1 crc-errors=0
  decode-errors=0 gaps=0 digest=610B8EF3346AD47C`；托盘显示“最近路径：直连 ·
  127.0.0.1:24434”，同期中继计数为 0。
- 中继：`--mode relay` 输出 `path=relay, remote=127.0.0.1:41100`，
  `received=603 decoded=603 keyframes=1 crc-errors=0 decode-errors=0 gaps=1
  digest=659B01211DD715C6`；首帧序号 1708 是中途加入已在运行的编码流，不是丢帧。
  托盘显示“最近路径：经中继 · 127.0.0.1:41100”；`/v1/stats` 的 41100 端口为
  `to_host_bytes:35677, to_viewer_bytes:10594896, dropped:0`。
- 清理：`WM_COMMAND` 退出托盘后 `chast-host`/`chast-tunnel` 进程均消失；注册在
  TTL（约 50 s）后从 API 消失（`host is not registered`）。
- 防火墙：`chast-host.exe --firewall 46333 16434` 实测生成两条按程序限定的 UDP
  入站规则（`chast host`/`chast tunnel`），验证后删除。
- 自动化：`go test ./...` 覆盖主机代理的 `ready`、直连/中继分类与切换去重；
  `ctest -C Release` 5/5 通过，其中 `host_tunnel` 覆盖事件解析、参数引用与子进程
  生命周期。

2026-10-24，服务端对齐阶段（持久身份、挑战应答、共享载体）在单机回环上验证：

- 共享载体 TCP：`chast-server --carrier-listen 127.0.0.1:8445`，主机代理建立
  `CHASTT-HOST2` 链路后，`chast-quic connect --transport tcp --carrier
  127.0.0.1:8445 --carrier-id devbox --carrier-token <lookup token>` 得到
  `received=692 decoded=692 keyframes=1 crc-errors=0 decode-errors=0 gaps=0
  digest=B2A69C6EA526D137`，`transport=tcp`；桥统计 out=4126/in=10562 个数据报。
- 共享载体 WebSocket：同样 692 帧、摘要 `EB0FC78F17BE208E`，`transport=ws`；
  桥统计 out=4274/in=10595。
- 负向：错误 `carrier_token` 被拒绝；缺少 token 的桥在构造时报错；
  `/v1/stats` 的 `relay.shared_carrier` 显示
  `{"addr":"127.0.0.1:8445","hosts":0,"host_links":10,"viewers":0,"busy":0,
  "rejected":1,"to_host_bytes":401418,"to_viewer_bytes":23022144}`。
- 自动化：`go vet ./...`、`go build ./...`、`go test ./...` 通过；
  `chast-carrier-test` PASS（共享 hello 魔数、host id + token、缺 token 拒绝）；
  `ctest -C Release` 20/20；`flutter analyze` 无问题、`flutter test` 106 项通过。
- 身份：注册签名、公钥换绑拒绝、离线查询返回绑定、keepalive/relay 挑战的
  一次性与过期、共享载体主机认证与令牌轮换由 Go 单测覆盖；服务器身份的
  `binding` 可用 `/v1/server` 的 `public_key` 独立验证。

2026-10-25，运维能力（原生 TLS、HTTP 限流、Prometheus 指标）在单机回环上验证：

- 明文：`--api-rate 2 --api-burst 3` 下连续 `/healthz` 得到
  `200,200,429,429`，1.2 s 后恢复 `200`；`/v1/server` 返回 `"tls":false`；
  `/metrics` 含 `chast_server_info{...tls="false"} 1`、`chast_hosts`、中继/
  载体与 `chast_http_requests_total` 计数，未带 server-key 时为 401。
- HTTPS：自签证书（SAN `IP:127.0.0.1`）下用 `--tls-cert`/`--tls-key` 启动，
  `curl --cacert cert.pem https://127.0.0.1:18446/healthz` 返回 200，
  `/v1/server` 带 `"tls":true`；`openssl s_client` 分别协商 TLSv1.3 与
  TLSv1.2 且证书校验通过；同一端口收到明文 HTTP 请求时返回 Go 标准 400
  `Client sent an HTTP request to an HTTPS server.`。
- 自动化：`go vet ./...`、`go build ./...`、`go test ./...` 通过；
  `internal/ratelimit` 覆盖突发/补充/隔离/回收，`internal/api` 覆盖 429、
  `Retry-After`、代理头取址、指标内容与鉴权，`cmd/chast-server` 用真实 TLS
  监听完成 HTTPS 探测并断言最低 TLS 1.2。

2026-10-25，载体在线、强制中继与查看者回退（M10.3）在单机回环上验证：

- 服务器 `--relay-only --offline-after 5s`，主机 `devbox` 带本地载体、
  `relaybox` 不带载体、keepalive 300 ms；`GET /v1/hosts/devbox` 返回
  `online:true`、`relay_only:true`、`nat_type:"symmetric"`、
  `transport:"carrier"`、有效 `carrier_token`，且没有
  `candidate`/`candidates`/`local_addrs`；`relaybox` 返回
  `transport:"relay"`。`chast-tunnel viewer --mode carrier` 监听
  `127.0.0.1:19200`，UDP 回环数据报往返成功；`--mode auto` 对 `relaybox`
  走 UDP 中继并往返成功；`--mode direct` 以
  `server forces relay; direct mode is unavailable` 退出（exit 1）。
- 仅载体在线：服务器 `--offline-after 1s`，主机 keepalive 5 s，等待 3 s 后
  `last_seen_ms` 已远超离线窗口，查询仍返回 `online:true`、
  `transport:"carrier"` 和令牌，且无直连候选；同一主机经载体完成数据报往返。
- 自动化：`go vet ./...`、`go build ./...`、`go test ./...` 通过；
  `internal/relay` 新增 `HostLinked` 翻转与查看者保活应答测试；
  `internal/api` 覆盖 `relay_only`/`transport`；`internal/agent` 覆盖载体模式
  往返与断链重连、UDP 停更后经载体在线、强制中继下 `auto` 选中继与 `direct`
  报错。C++/Flutter 未改动，不重跑全量。

2026-10-25，管理通道、打洞审计与注册防滥用（M10.4）在单机回环上验证：

- 服务器 `--admin-listen 127.0.0.1:18446 --offline-after 5s --register-max 3
  --register-window 60s --register-max-ids 5 --punch-log-max 100`，主机
  `devbox` keepalive 2 s，查看者 `--mode auto`。管理通道 `stats` 显示
  `hosts=1`、`punch_log stored=1 total=1`；`hosts` 显示 `devbox` 在线、
  候选 `127.0.0.1:19434`；`pr` 输出
  `2026-10-24T16:33:12Z 127.0.0.1 -> devbox@127.0.0.1`；`pr 0 1` 分页
  正常，`pr -` 返回 `cleared`，重启查看者后新打洞再次入账（清空后
  `stored=1 total=2`，说明清空保留累计计数）。
- `aur Y` 后 `/v1/hosts/devbox` 返回 `relay_only:true`、
  `transport:"relay"`、无 `candidate`/`candidates`，`nat_type:"symmetric"`；
  `/v1/server` 同步 `relay_only:true`；`aur N` 后恢复 `transport:"direct"`
  与候选，无需重启。
- `regflood -n 4` 对同一 IP 得到 `200,200,200,429`；`ib 127.0.0.1` 显示
  `count=4 ids=3`、摘要 `rate_blocked=1`；`/v1/stats` 的
  `registration_blocked` 为
  `{"tracked_ips":1,"rate_blocked":1,"id_blocked":0}`，`/metrics` 的
  `chast_register_blocked_total{reason="rate"} 1` 与之一致；`ib -` 返回
  `cleared 1`。
- 负向：`--admin-listen 0.0.0.0:18456` 启动即失败
  `admin listen "0.0.0.0:18456" must be a loopback address`；非回环来源
  由 `internal/admin` 测试覆盖。
- 自动化：`go vet ./...`、`go build ./...`、`go test ./... -count=1` 通过；
  `internal/punchlog` 覆盖顺序/分页/去重/容量/清空，`internal/abuse` 覆盖
  窗口滚动、ID 洪泛与淘汰，`internal/admin` 覆盖命令与来源校验，
  `internal/api` 覆盖 429、已见 ID 续约与原子 `relay_only`，
  `internal/rendezvous` 覆盖打洞入账与目标离线不入账。

2026-10-25，IP 变更审计与中继地址轮换（M10.5）在单机回环上验证：服务器
`--relay-listen 0.0.0.0 --relay-servers 127.0.0.1,127.0.0.2`，主机
devbox/devbox2/devbox3、`--mode relay` 查看者与 UDP 回显目标。

- 轮换与粘性：devbox 注册得到 `127.0.0.1:41100`，devbox2 得到
  `127.0.0.2:41101`；两者注册响应都带两个端点的 `relays`，主机日志为
  `relay challenge set updated endpoints="[127.0.0.1:41100 127.0.0.2:41100]"`；
  两个主机的中继查看者都完成 UDP 回显往返。
- 源地址：`netstat` 显示端口按租约绑定到分配地址
  （`UDP/TCP 127.0.0.1:41100`、`127.0.0.2:41101`）。修复前通配监听按路由
  选择源地址，访问 `127.0.0.2:41101` 的查看者收到来自 `127.0.0.1:41101`
  的回包并丢弃；`relay.Manager.BindHost` 在注册时重绑 UDP/TCP 监听后回包
  源地址与目标一致。devbox 从 `127.0.0.4` 重启注册仍保持
  `127.0.0.1:41100`，再次探测正常。
- IP 审计：devbox 在重启加入 `127.0.0.4` 后为
  `ips=127.0.0.1:4,127.0.0.2:2,127.0.0.4:2`，devbox2 为
  `127.0.0.1, 127.0.0.3`。回环下 HTTP 注册源固定为 `127.0.0.1`、keepalive
  源是主机绑定地址，因此同一主机在两个地址间交替计数；生产环境两条通路
  看到同一个公网地址，不会产生这种抖动。
- 管理通道：`rs` 列出两个地址；`rs 127.0.0.2` 后已有 devbox/devbox2 的
  `relay_host` 保持不变，新注册的 devbox3 得到 `127.0.0.2:41102` 且中继
  回显正常；`rs -` 恢复两地址；`rs bad:123` 被拒绝
  （`must not include a port`）；`tg 192.0.2.10 192.0.2.11` 返回
  `next=127.0.0.1` 并消耗一次轮换；`ic 0 1` 分页、`ic devbox2 -` 删除、
  `ic -` 清空（`cleared 2`，`changes` 保持 15）。
- 指标与接口：`/metrics` 输出 `chast_ip_change_events_total 14`、
  `chast_ip_change_tracked 3`、`chast_relay_servers 2`；`/v1/stats` 的
  `ip_changes` 与 `relay_servers` 与之一致；`/v1/server` 的
  `relay_servers`、查询响应的 `relay`、`hosts` 的 `relay_host` 均与分配
  一致。
- 自动化：`go vet ./...`、`go build ./...`、`go test ./... -count=1` 通过；
  `internal/ipchange` 覆盖基线/窗口/剪枝/分页/删除/清空，
  `internal/relayaddr` 覆盖规范化、轮询、粘性续约、替换与重置，
  `internal/relay` 覆盖 `BindHost` 回包源地址，`internal/admin` 与
  `internal/api` 覆盖新命令、新字段与注册轮换。

2026-10-25，独立中继节点（M10.6）在单机回环上验证：

- 拓扑：`chast-relay`（控制面 `127.0.0.1:18447`、端口 `41100-41199`、载体
  `127.0.0.1:18448`、`--advertise 127.0.0.1`）与 `chast-server`
  （`--relay-nodes http://127.0.0.1:18447 --relay-node-key … --relay-node-health
  1s --host-ttl 30s`，本机中继 `41200-41299` 作为回退），主机/查看者代理与
  UDP 回显目标；协议仍 v23，代理未改动。
- 远程租约：devbox 得到 `relay=127.0.0.1:41100`、`carrier=127.0.0.1:18448`；
  节点 `/healthz` 返回 `leases:1`；`/v1/server`、`/v1/stats` 的 `relay_nodes`
  与 `/metrics` 的 `chast_relay_nodes 1`、`chast_relay_nodes_healthy 1` 一致。
- 数据面：`viewer --mode relay` 经节点往返三次成功，节点该端口统计
  `to_host_bytes:51, to_viewer_bytes:51`，hbbs 本机中继端口计数为 0；
  `hosts` 显示 `node=http://127.0.0.1:18447`，`rs` 为
  `status=up leases=1 linked=0`，`tg` 返回 `next=http://127.0.0.1:18447`。
- 故障与回退：停止节点后 `rs` 变为 `status=down` 并带连接拒绝错误；主机下次
  续租回退本机中继（`relay=127.0.0.1:41200`、`node=-`、`assigned=1`），本地
  中继回显三次成功。
- 恢复：重启节点后主机续租迁回 `127.0.0.1:41100`，本机端口释放
  （`assigned=0`），新查看者经节点回显三次成功。
- 共享载体：本地载体桥就绪后节点 `/healthz` 返回 `linked:["devbox"]`，
  `hosts` 显示 `carrier=true`；`viewer --mode carrier` 建立
  `carrier 127.0.0.1:18448` 路径并完成 UDP 回显，节点 `/v1/stats` 的
  `shared_carrier` 为 `hosts:1, viewers:1, to_host_bytes:45,
  to_viewer_bytes:45`；连续 10 次 carrier viewer 启动均成功。
- 自动化：`gofmt -l .` 无输出，`go vet ./...`、`go build ./...`、
  `go test ./... -count=1` 通过。

2026-10-25，中继带宽限制、黑名单与降级（M10.7）在单机回环上验证：

- 拓扑：`chast-relay`（控制面 `127.0.0.1:18547`、端口 `41300-41399`、载体
  `127.0.0.1:18548`、控制台 `127.0.0.1:18549`）与 `chast-server`（API
  `127.0.0.1:18543`、管理台 `127.0.0.1:18546`、本机中继 `41400-41499`，
  `--relay-nodes http://127.0.0.1:18547`），主机/查看者代理与 UDP 回显目标；
  协议仍 v23，代理未改动。
- 参数与呈现：节点 `--relay-single-bandwidth 0.08 --relay-total-bandwidth 100
  --relay-blacklist-speed 0.05`，`dt 0.01`/`t 3` 后 `stats` 为
  `single_bps=83886 total_bps=104857600 blacklist_bps=52428 ratio=0.01
  after=3s`；hbss 以 `64/512/16` 启动，`/v1/stats` 的 `relay.policy` 与
  `/metrics` 的 `chast_relay_single_bandwidth_bps` 等一致。节点与 hbss 的
  `h/stats/sb/tb/ls/dt/t/b/B/u`、`ba/br/Ba/Br/all` 均可用，文件回写生效。
- 阻断：会话前 `Ba 127.0.0.1` 使查看者探针无回包（`blocked_sessions=1`、
  端口 `dropped=1`），`Br` 后 3 次往返成功（双向各 21 字节）。会话进行中新
  增阻断的查看者槽位释放由集成测试覆盖。
- 限速与降级：`sb 0.08` 下 burst 400 × 1400 B 只收到 4 个回包；节点计数
  `limited_bytes=319200`、`rate_dropped_datagrams=228`、
  `rate_dropped_bytes=319200`、`downgraded_sessions=1`，`u` 为
  `downgraded=true`；端口 `41300` 为 `to_host=58821 to_viewer=5621
  dropped=229 blocked_sessions=1`。
- 运行时名单：`ba 127.0.0.1` 后 `u` 显示 `blacklisted=true`，`br all` 后恢复
  `false`；预置 `seed-blacklist.txt`/`seed-blocklist.txt` 的第二个节点启动后
  `b`/`B` 各含一条，`stats` 为 `blacklist=1 blocklist=1`。
- 故障回退：停止节点后主机续租回退 `127.0.0.1:41400`，新查看者路径重复阻断
  与 burst：`/metrics` 的 `chast_relay_limited_bytes_total 338800`、
  `chast_relay_rate_dropped_total` 为 `242`（`bytes` 338800）、
  `chast_relay_blocked_sessions_total 1`、
  `chast_relay_downgraded_sessions_total 1`，端口 `41400` 为
  `to_host=49021 to_viewer=15421 dropped=243 blocked_sessions=1`。
- 自动化：`gofmt -l .` 无输出，`go vet ./...`、`go build ./...`、
  `go test ./... -count=1` 通过；`internal/relay/policy_test.go` 覆盖令牌桶、
  名单、降级、命令与配置，`policy_relay_test.go` 覆盖 UDP 限速、阻断拒绝与
  释放、每端口与共享载体阻断，`internal/admin` 覆盖 `PolicyOnly` 控制台，
  `internal/api` 覆盖策略指标。

2026-10-25，配置来源、UDP 接收缓冲、默认名单与启动自检（M10.8）在单机回环上验证：

- 拓扑：`chast-server` 在 `build/m108` 工作目录读取 `config.ini`、`.env` 与
  进程环境变量，`--punch-listen 127.0.0.1:18444`、`--relay-ports
  42100-42102` 为显式参数；管理台 `127.0.0.1:18446`，工作目录预置
  `blacklist.txt`/`blocklist.txt`。
- 优先级：显式 `--punch-listen`/`--relay-ports` 覆盖 INI 的
  `18443`/`42000-42002`；INI 的 `http-listen=18843` 与 `rmem=1048576` 覆盖
  `.env` 的 `18842`/`524288` 和环境变量的 `18841`/`262144`；`.env` 的
  `ALWAYS_USE_RELAY=Y` 覆盖环境变量的 `N`，`/v1/server` 为
  `relay_only:true`。去掉 `--config` 后 `.env` 的 18842/18442/524288/Y 覆盖
  环境变量的 18841/18441/262144/N，自检目标 `127.0.0.1:18442`。
- 生效值：`/v1/server` 的 `punch_udp_read_buffer` 与
  `relay_udp_read_buffer` 均为 `1048576`，`/v1/stats` 的
  `relay.udp_read_buffer_bytes` 与 `/metrics` 的
  `chast_punch_udp_read_buffer_bytes`/`chast_relay_udp_read_buffer_bytes`
  一致。
- 默认名单：启动日志输出 `using the default relay blacklist file
  path=blacklist.txt` 与 `blocklist.txt`；`/v1/stats` 为 `blacklist:1
  blocklist:1`，管理台 `b`/`B` 分别返回 `203.0.113.9` 与 `198.51.100.7`。
  `chast-relay` 同样加载两份名单，ready 日志为 `rmem=1048576
  relay_read_buffer=1048576`。
- 自检：`TEST_HBBS=auto` 回环启动输出 `startup punch self-check passed
  target=127.0.0.1:18444 rtt=2ms`；`--test-punch 127.0.0.1:18449`（关闭端口）
  运行 12 s 后 `exit=1`，报 `no keepalive acknowledgement … within 12s`。
- 自动化：改动文件经 LF 规范化后 `gofmt -l` 无输出，`go vet ./...`、
  `go build ./...`、`go test ./... -count=1` 通过（18 个有测试的包）。
  共享载体只有 TCP/WebSocket，`--rmem` 不作用于不存在的“载体 UDP 侧”。

2026-10-25，查看者鉴权（P0）在单机回环上验证：

- 拓扑：`chast-server --server-key dev-secret --http-listen 127.0.0.1:18853
  --punch-listen 127.0.0.1:18453 --relay-ports 42200-42202
  --carrier-listen 127.0.0.1:18855 --advertise 127.0.0.1`；主机代理
  `chast-tunnel host --server-key dev-secret --id devbox` 注册成功，ready 为
  `relay=127.0.0.1:42200`。
- 查询：`GET /v1/hosts/devbox` 不带 Authorization 与带错误密钥均返回 401，
  正确密钥返回 200；无密钥启动的同一查询返回 200。
- 打洞证明：带密钥的查看者 `--mode auto` 得到 `path=direct,
  remote=127.0.0.1:14453`；不带密钥与带错误密钥的查看者都在 `lookup` 阶段退出，
  报 `server key was not accepted`。
- 中继令牌：带密钥的查看者 `--mode relay` 输出 `relay viewer token accepted`，
  服务器同时记录 `relay viewer authenticated port=42200`；无密钥服务器的查看者
  `--mode relay` 也正常就绪，说明未启用密钥时保持开放行为。
- 别名：`MAX_PUNCH_REQUESTS=12` 的 ready 为 `punch_log_max=12`（限速仍为
  `punch_rate_max=30`）；`TEST_HBBS=no` 输出 `startup punch self-check skipped
  reason=disabled`；默认 `auto` 输出 `startup punch self-check passed
  target=127.0.0.1:18463 rtt=2ms`。
- 客户端：`flutter analyze` 无问题，`flutter test` 110 项通过；服务端
  `go vet ./...`、`go build ./...`、`go test ./... -count=1` 通过。

2026-10-25，SQLite 对等记录（P1）在单机回环上验证：

- 服务端以 `--state build/p1/smoke/state.db --server-key dev-secret` 启动，
  主机代理注册 `smoke-pc`；`GET /v1/hosts/smoke-pc` 返回
  `hostname=DESKTOP-CNH1LC8 platform=windows/amd64 version=dev`，管理台
  `peers` 为 `smoke-pc online=true hostname=DESKTOP-CNH1LC8 ...`；
  `DELETE /v1/hosts/smoke-pc` 释放租约后查询返回 `online=false`，元数据仍在。
  状态文件头为 `SQLite format 3.`，同时存在 WAL/SHM 旁文件。
- 持久化：用同一 `state.db` 启动第二个服务端，查询与 `peers` 仍返回
  `smoke-pc`（包含元数据与 `last_seen_ms`），证明记录跨重启而不是只存在于
  租约内。
- 迁移：把版本 1 JSON 写成 `legacy-state.json`，以
  `--state build/p1/smoke/legacy-state.db` 启动；`legacy-pc` 可立即查询，
  JSON 被改名为 `legacy-state.json.imported`，新库为 SQLite；缺少元数据的旧
  记录在 `peers` 中显示 `-`。
- 自动化：`go vet ./...`、`go build ./cmd/chast-server ./cmd/chast-relay
  ./cmd/chast-tunnel`、`go test ./... -count=1` 通过；`internal/registry`
  新增元数据持久化、原地/旁路 JSON 迁移与损坏库用例，`internal/api` 覆盖
  元数据查询与离线记录，`internal/admin` 覆盖 `peers`。

2026-10-25，批量在线查询（P1）在单机回环上验证：

- 两个主机代理 `batch-a`/`batch-b` 注册后，
  `GET /v1/hosts?ids=batch-a,batch-b,ghost,batch-a` 返回两个在线条目；
  重复的 `batch-a` 只出现一次，未知的 `ghost` 进入 `missing`，每条都带
  `binding`、`hostname`、`platform`、`version` 与在线时的 `carrier_token`。
- 未带密钥返回 401，非法 ID 返回 400；`DELETE /v1/hosts/batch-b` 后同一
  批量查询返回 `batch-b online=false`，元数据与 `last_seen_ms` 保留，且不再
  下发共享载体与令牌。
- 自动化：`internal/api` 新增 `TestBatchLookup`，覆盖去重、`missing`、
  鉴权、非法 ID、200 个上限与超限拒绝；`go test ./... -count=1` 通过。

2026-10-25，对等别名与标签（P1）在单机回环上验证：

- 主机 `label-pc` 在线时查询为 `alias=- tags=`；
  `PATCH /v1/identities/label-pc` 提交
  `{"alias":"Studio PC","tags":["office","prod","office"]}` 返回
  `{"id":"label-pc","alias":"Studio PC","tags":["office","prod"]}`，重复标签被去重。
- 查询与管理台 `peers` 随即显示 `alias=Studio PC tags=office,prod`；停掉主机并
  用同一 `state.db` 重启服务端后，查询返回 `online=false`，但别名与标签仍在，
  证明标签随持久记录保存而不是只存在于租约内。空字符串与空数组分别清除别名
  与标签；续约不会覆盖运营者设置。
- 自动化：`internal/registry` 覆盖标签持久化、续约保留、清除与旧库原地加列；
  `internal/api` 覆盖鉴权、未知身份、空请求、部分更新、批量返回与清除；
  `internal/admin` 覆盖 `alias`/`tags` 命令与 `peers` 输出。
- 查看器：`ServerApi.updateLabels` 对同一实例提交
  `{"alias":"设计室","tags":["office","design"]}` 后批量查询回读一致，清空别名
  与标签后再次查询返回空值；`flutter test` 覆盖 PATCH 方法/路径/Bearer/去重、
  401 与响应身份不符，以及设备菜单打开对话框、保存后刷新、失败保留对话框
  （全量 121 项，`flutter analyze` 与 Windows Release 构建通过）。

2026-10-25，软件更新通告（P1）在单机回环上验证：

- 服务端以 `--software-version 2.1.0 --software-url
  https://downloads.example.com/chast-2.1.0.exe` 启动后，`/v1/server`、注册、
  单机查询与批量查询都返回同一 `software` 块；未配置时该字段完全不出现。
- 版本为 `dev` 的主机代理注册时记录一次
  `software update available version=2.1.0 current=dev url=...`；keepalive
  续约没有重复记录。相同配置下启动查看者代理，lookup 后同样记录一次提示。
  查看器首页收到不同版本时显示“可更新到 2.1.0”横幅，可打开下载地址并复制，
  关闭后仅对该版本隐藏；`flutter test` 覆盖横幅、对话框与忽略行为。
- 只给一个 flag 或使用非 http/https URL 时启动即失败：
  `--software-version and --software-url must be set together` /
  `--software-url must be an absolute http or https URL`。
- 自动化：`internal/api` 覆盖四个响应位置与默认缺省，`internal/agent` 覆盖
  版本比较与续约去重；`go vet`、三程序构建与全量测试通过。

2026-10-27，软件更新托管与签名在单机回环上验证：

- 以 `--software-version 2.2.0 --software-url
  http://127.0.0.1:19043/software/chast-2.2.0.exe --software-dir <dir>`
  启动后，日志记录 `software update artifact name=chast-2.2.0.exe size=28
  sha256=4edd...`，ready 行带目录与摘要。
- `/v1/server` 的 `software` 块同时给出 `sha256`、`size` 与 `signature`；
  `GET /software/chast-2.2.0.exe` 返回 200，内容与源文件逐字节一致且
  SHA-256 相同；缺失文件与 `/software/` 目录路径均为 404。
- 用响应里的 `public_key` 重建 Ed25519 公钥，按 `chast-software-v1` 的
  长度前缀规范消息用 OpenSSL 验签成功；把版本改为 9.9.9 后验签被拒。
- 自动化：`internal/software` 覆盖文件名规则、URL 解析、摘要、HEAD/Range
  与路径穿越 404；`internal/api` 覆盖托管下载、注册/`/v1/server`/单机查询
  的摘要与签名（`identity.Verify`）；全量测试通过。

2026-10-25，账号与账号地址簿（P1）在单机回环上验证：

- 管理台 `user add livetest LivePass123` 返回
  `livetest created id=805d290cfabf6a79e671bada87f5629d`；`user list`
  只列出用户名、ID 与创建时间，不回显密码；省略密码的 `user add` 生成一次
  性随机密码，输出中的密码可直接登录。
- `POST /v1/account/login` 错误密码返回 401；当时正确密码返回 720 h 令牌，
  2026-10-26 起改为 30 min 访问令牌加 720 h 刷新令牌（见下文）。
  用运营者 `server-key` 访问 `GET /v1/account` 得到 401，证明两类凭据不通用。
  用户名 `LiveTest` 与 `livetest` 登录到同一账号。
- 地址簿：新账号 `{"peers":[]}`；`PATCH /v1/addressbook/peers/devbox`
  提交 `{"name":"办公室","tags":["lab","lab","vip"]}` 后回读为
  `name=办公室 tags=lab,vip`；只提交 `tags` 时名称保留；删除不存在的条目为
  404，非法 ID 为 400。
- 令牌：`POST /v1/account/logout` 返回 204，随后同一令牌访问
  `GET /v1/account` 为 401。
- 持久化：用同一 `state.db` 重启服务端后，重启前签发的令牌仍可读取地址簿，
  中文名称与标签不变，密码登录仍返回同一用户 ID；管理台 `ab livetest`
  显示 `devbox name=办公室 tags=remote ...`。
- 自动化：`internal/account` 覆盖密码/令牌生命周期、PBKDF2-SHA256 标准向量
  `password/salt/1`、模拟时钟下的令牌过期、用户隔离、部分更新、重开数据库与
  级联删除；`internal/api` 覆盖登录失败/成功、server-key 拒绝、地址簿增删改查
  与 503；`internal/admin` 覆盖生成密码、`user`/`ab` 命令与无账号存储时的提示。
  `go vet ./...`、`go test ./... -count=1`、三程序构建均通过。
- 查看器接入（2026-10-25，同一回环）：`app/tool/account_sync_smoke.dart`
  用真实 `ServerApi`、`AccountSessionStore` 与 `DeviceStore` 验证登录、非法
  令牌 401、地址簿
  中文名/标签去重、服务端独有条目及标签合并、本地名称/标签冲突上传、仅本机
  条目及标签上传、正修订号、`since` 增量只返回之后的变更、清空标签保留名称、
  分组创建/改名/移动、失效本地分组归一且不误传、分组增量游标、删组解绑、
  未知分组 404、非法分组 ID 400、删除墓碑、墓碑移除本地条目且不重传、已追平
  游标无变更、离线删除待办持久化、
  待办抑制存活条目且禁止重传、重试成功后清理、删除探针、登出后
  401、会话文件保存/读取/清除，共 29 项；用同一 `state.db` 重启服务端后，
  `account.json` 中的令牌、修订号、标签、分组名与成员关系仍保留，重启后的
  条目与分组删除可通过持久化游标读到墓碑（5 项）。查看器设备菜单新增“账号
  标签”对话框，按逗号拆分、去重并校验 16/32 字符上限；标签随 `devices.json`
  持久化，卡片优先显示账号标签。Flutter `flutter analyze`、全量 186 项测试与
  Windows Release 构建通过。
- 共享地址簿（只读/读写/完全控制，2026-10-25，同一回环）：
  `address_book_grants` 表保存 owner/grantee 授权（复合主键、禁止自共享）与
  `permission`（read/write/control），旧库启动时自动补列并默认 read。
  `POST /v1/addressbook/grants` 按用户名不区分大小写授权、重复授权幂等，可带
  `permission` 升级/降级；`GET /v1/addressbook/grants` 返回授出/收到两组授权与
  权限；`DELETE /v1/addressbook/grants/{username}` 撤销（不存在 404）；
  `GET /v1/addressbook/shared` 返回授权给我的完整地址簿。读写权限还可
  `POST /v1/addressbook/shared/{owner}/peers` 向属主地址簿新增条目（可选
  `if_revision` 属主地址簿修订号，冲突 409），并可用
  `PATCH`/`DELETE /v1/addressbook/shared/{owner}/peers/{id}` 修改或删除已有
  条目（属主修订号推进，删除写墓碑）；完全控制还可
  `GET`/`POST`/`DELETE /v1/addressbook/shared/{owner}/grants` 管理该地址簿的
  授权（含自撤销）。权限不足 403，未知属主/无授权统一 404。管理台建
  `smoke-owner`、`smoke-grantee`、`smoke-control` 后，用
  `dart run tool/account_sync_smoke.dart <url> smoke-owner <pass> share
  smoke-grantee <pass> smoke-control <pass>` 验证默认只读、只读改/删/新增/列
  授权 403、升级读写后改属主条目、新增条目落入属主地址簿且不复制给被授权者、
  墓碑删除、升级完全控制后列/授/撤第三方授权、第三方只读 403、完全控制者
  自撤销、属主重新授权、自共享 400、未知用户 404、撤销与重复撤销等，共 34
  项；原有账号探针 29 项与同一 `state.db` 重启后的
  5 项持久化检查仍通过。Grants 与权限校验也由 `internal/account`/`internal/api`
  的重开数据库、共享写/新增与错误码用例覆盖。查看器侧栏“共享地址簿”对话框显示
  权限徽标，授出时可选只读/读写/完全控制并调整已有授权；读写/完全控制下可
  新增条目并编辑名称/标签或删除，完全控制可打开“管理授权”子对话框授出/撤销
  授权；加载失败可重试。Flutter `flutter analyze`、全量 186 项测试与 Windows
  Release 构建通过。
- 地址簿分组（2026-10-25，同一回环）：`address_book_groups` 表按
  `(user_id, group_id)` 保存名称、更新时间、修订与墓碑，`address_book` 增加
  `group_id` 列（旧库启动自动补列）；`PATCH`/`DELETE
  /v1/addressbook/groups/{id}` 创建、改名、删除分组，删组先写分组墓碑，再按
  条目 ID 顺序逐个解绑并推进修订。账号探针新增 8 项：名称去空白、改名推进
  修订、移动后 `group_id` 出现在快照、存活分组保留而失效本地分组归一且不误
  传、已追平游标无分组变更、删组墓碑并解绑、重复删除 404、非法分组 ID 400，
  合计 29 项；重启探针验证分组名与成员关系跨重启、删组后墓碑可见。查看器
  新增“分组”管理对话框（新建/改名/删除，删除提示组内设备只会移到未分组）、
  设备菜单“移动到分组”、分组分区与折叠、未分组分区；分组名只在内存中缓存，
  因此每次启动后的首次同步读取全量地址簿。`flutter analyze`、全量 186 项
  Flutter 测试与 Windows Release 构建通过。
- 分组共享与 ACL（2026-10-26，服务端/API 单测与查看器组件测试）：授权主键扩为
  `(owner, grantee, group_id)`，旧库在 `Open` 时整表重建迁移，老行归为整本授权；
  `GET /v1/addressbook/shared` 按范围过滤 `peers`/`groups` 并返回 `scopes`，
  同一分组取整本与分组授权中的最高权限。共享改/删/新增按条目所属分组校验，
  分组级授权不能管理授权，删除分组在同一事务撤销该分组授权。`DELETE
  /v1/addressbook/grants/{user}` 不带查询参数仍撤销整对共享，带 `?group_id=`
  （可为空串）只撤销单一范围。查看器共享对话框与“管理授权”子对话框可选择
  范围并显示授权范围；只有可写分组的条目显示编辑/删除菜单，新增条目只能落到
  可写分组。验证：`go test ./internal/account/ ./internal/api/` 通过；
  `flutter analyze --no-pub` 无告警，`flutter test` 264 项全通过。单机回环用
  `dart run tool/account_sync_smoke.dart <url> smoke-owner <pass> share
  smoke-grantee <pass> smoke-control <pass>` 跑真实 HTTP 服务，44 项检查全部
  通过，其中 11 项覆盖分组范围：只授权一组时其他分组与条目不可见、组内只读
  不能改、带写只能改本组、跨组新增 403、组级 `control` 不能管理授权、
  `DELETE ?group_id=` 只撤销单一范围、删组即撤权。服务端单测另覆盖旧库迁移、
  整本+分组叠加、重复撤销与越权错误码。
- 地址簿搜索与标签筛选（2026-10-25，本机组件测试）：首页“我的设备”新增
  搜索框与标签芯片，大小写不敏感匹配名称、设备 ID、账号标签、主机别名与
  主机自报标签；芯片取卡片实际展示的标签，多选按并集匹配并与搜索同时生效。
  `home_page_test` 新增 3 项，覆盖搜索/清除、芯片单选/多选/“全部”复位、
  无匹配空状态与“清除筛选”、分组标题与成员计数随筛选收窄、空分组隐藏、
  复位还原，以及主机别名/主机标签的搜索与筛选。`flutter analyze`、全量
  186 项 Flutter 测试与 Windows Release 构建通过。
- 离线清空标签与分组（2026-10-25，本机组件测试）：`Device` 新增
  `tagsCleared`/`groupCleared` 持久化标记，区分“没有偏好”与“显式清空”。
  `DeviceStore` 在清空时置位、写入非空值时清除、触摸时保留，`markPushSettled`
  在上传成功后撤销；`planAddressBookSync` 对显式空值发送空标签/空分组而不是
  回填服务端值，服务端本已匹配时直接撤销标记且不产生上传；首页在即时推送与
  同步上传成功后落盘撤销。`device_store_test` 新增 1 项、`address_book_sync_test`
  新增 2 项、`home_page_test` 新增 2 项，覆盖离线清空、重试不上传、恢复后
  上传空值与标记撤销。`flutter analyze`、全量 186 项 Flutter 测试与 Windows
  Release 构建通过。
- 已知限制：共享条目没有保存密码
  或导入导出；共享只共享条目，连接目标仍需目标主机自己的密码与审批。地址簿
  已支持按分组共享，但分组不支持嵌套或拖拽排序；
  分组名称只在查看器内存中缓存，重启后的首次同步必须全量读取，离线时只能
  保留旧分组 ID 且无法新建/改名/删除分组；账号标签仍只是逐设备标签，没有按
  组授权；搜索与标签筛选只作用于“我的设备”，不覆盖最近连接、共享地址簿或
  分组标题，只做大小写不敏感子串匹配，没有拼音/模糊、按分组/在线状态筛选，
  筛选状态不跨重启保存。地址簿条目级乐观并发控制覆盖查看器对自有地址簿的
  `PATCH` 与共享编辑/删除，分组级覆盖改名/删除；省略 `if_revision` 的旧客户端、
  共享新增仍是最后写入者优先；冲突后查看器放弃本地未上传的旧值并采用服务器版本，
  不提供逐字段合并或自动重试；墓碑长期保留，尚未按时间或已同步水位清理；查看器只在已保存
  条目上应用删除，最近连接不受墓碑影响；删除已有按账号隔离的本地待办并在每次
  同步前重试（成功/404 清理，401 保留）；清空标签/分组的意图会持久化并在恢复
  后上传，但跨设备同时编辑的意图在 409 后会被服务器版本替换；访问令牌与刷新令牌
  都以明文保存在 `account.json`，刷新令牌轮换但文件本身未加密；登录地点默认只记录
  IP，配置 `--geoip-file` 时按离线表补充，地点质量与更新由运维负责；密码可在查看器自助修改，忘记密码可用邮件令牌或短信验证码在查看器登录页自助重置，
  或由回环管理台重置；账号对话框可设置/清除找回邮箱与找回手机；账号级 TOTP
  两步验证、一次性恢复码、短信登录码与邮件登录码已支持，WebAuthn 安全密钥
  （密码 + Windows Hello/FIDO2）也已于 2026-10-28 补齐（P2-19），查看器只显示
  TOTP 密钥文本、不提供二维码扫描；登录失败
  锁定已持久化到 `state.db`（重启保留、同库实例共享，空闲 30 分钟清理），
  跨实例失败通过 `BEGIN IMMEDIATE` 事务原子累计；操作者可用管理台
  `user unlock <name>`
  手动清除某个用户名的全部锁定；账号安全审计持久化登录、登出、
  改密、两步验证、会话撤销与改名；查看器上报的连接与文件传输审计已持久化
  （查看器按轮询窗口聚合文件、保留最新 10000 条、按数量而非
  时间清理、不能导出；主机侧入站会话与逐文件完成事件已由签名审计上报补齐），
  但没有传输中的实时进度；
  地址簿只保存
  peer ID、名称、标签与分组 ID，不保存连接参数；按组授权与最多 200 条原子
  批量移动以及仅含分组结构的严格 JSON 导入/导出均已实现；导入不会携带共享
  授权或设备数据，跨账号共享簿仍需按现有授权流程单独管理。

2026-10-26，查看器固定服务器公钥在单机回环上验证（`--server-key testkey`）：

- Flutter 查看器新增独立于主机证书 `TrustStore` 的服务器身份记录
  （`%APPDATA%\chast\server_identities.json`）与追加式审计
  （`server_identity_audit.jsonl`）。地址簿在线轮询比对查询响应的
  `server_public_key`；显式连接先读 `/v1/server`，首次展示完整指纹做 TOFU，
  公钥变化必须在对话框中确认才轮换，取消即不启动代理。
- 匹配固定：主机 `--server-pubkey <A>` 注册成功，查看器代理带同一固定值解析
  到候选并完成打洞，事件流为 `{"event":"path","path":"direct",
  "remote":"127.0.0.1:18454"}`。
- 错误固定：查看器在查询阶段退出，`lookup came from an unexpected server
  identity`，没有进入打洞。
- 服务器身份轮换：服务端改用另一份 `-identity` 后 `/v1/server` 返回不同
  `public_key`；固定旧身份的查看器查询被同一错误拒绝，固定旧身份的主机刷新
  注册被拒（`registration refresh was not trusted ... server identity does
  not match the pinned --server-pubkey`）。
- 自动化：`flutter analyze` 无问题，`flutter test` 260 项通过；新增指纹解析/
  格式化、TOFU→轮换→清除审计、查询门禁、会话页确认对话框与不改写查询结果的
  用例。

2026-10-26，令牌生命周期（P1）在单机回环上验证：

- 登录与刷新返回同一结构：30 min 访问令牌（`expires_in_ms=1800000`）+
  720 h 刷新令牌（`refresh_expires_in_ms=2592000000`）。`user_tokens` 保留
  会话行与长会话过期时间，新增 `access_expires_at` 区分访问有效期；
  `refresh_tokens` 按令牌哈希保存 `session_id`/`rotated_at`/`replaced_by`，
  服务端可区分“访问过期但会话有效”和“会话结束”。
- `POST /v1/account/refresh` 用刷新令牌换一对新令牌，同时轮换访问令牌与刷新
  令牌；被轮换掉的刷新令牌再次使用视为泄漏（`ErrRefreshReused`），整个会话
  立即撤销，新访问令牌也失效。登出、撤销会话、改密、管理员重置密码都会同步
  删除刷新令牌；旧库 `access_expires_at=0` 的行仍按原长有效期工作。
- 查看器：`AccountSession` 保存刷新令牌与刷新过期时间，访问令牌剩余不足 2 分钟
  时自动刷新（每分钟检查一次），刷新失败且 401 才清空会话，网络错误保留会话
  稍后重试；旧 `account.json` 没有刷新字段仍可加载。
- 验收（`build/token-accept` 隔离 `state.db`，服务端 127.0.0.1:18643，
  `app/tool/account_sync_smoke.dart`）：39 项检查全过，末尾为
  `ok refresh rotates both tokens`、`ok the renewed token reads the account`、
  `ok the old access token is rejected after rotation`、
  `ok a replayed refresh token is rejected`、
  `ok a replay revokes the rotated session`，随后
  `account sync smoke checks passed`；管理台 `audit` 可见
  `session_refresh ok detail=rotated`、
  `session_refresh failed detail=replay; session revoked` 与
  `session_refresh failed detail=invalid token`。
- 自动化：`go vet ./...`、`go test ./... -count=1`、三程序构建通过；
  `flutter analyze --no-pub` 无告警，`flutter test` 270 项全通过。

2026-10-26，UPnP 端口补充（P1）实现并验证：

- 字段：`keepalive_auth`、`punch_request`、`punch_peer` 与 `GET /v1/hosts/{id}`
  增加可选 `upnp_port`（缺省或 0 表示未映射）。服务端只校验 0..65535，不把它
  当作可信地址：查询的 `candidate` 仍来自 UDP 观察，映射端口单独返回，供对方
  拼出“观察 IP + 映射外部端口”的额外探针目标；离线主机与 `relay_only` 下
  不返回该字段。
- 客户端：`chast-tunnel host|viewer --upnp` 通过 SSDP（239.255.255.250:1900）
  发现本地 IGD，读取设备描述后优先选择 WANIPConnection:1，其次 :2、
  WANPPPConnection:1/:2；SOAP `AddPortMapping` 使用 UDP、内外同端口、租期
  1800 s，每 15 min `Renew` 续租，代理退出时 `DeletePortMapping`（714
  “无此条目”视为成功）。外部端口冲突（718）时顺序尝试内部端口后的 19 个
  端口，全部失败才放弃并回退到原有直连/中继路径。
- 打洞：主机的 `punch_peer` 会向查看者上报的映射端口发探针，查看者也会把
  主机的映射端口加入候选，因此对称 NAT 一侧在网关允许入站时仍可能直连；
  该端口只经签名 keepalive 传回服务器，网络上的其他来源无法伪造后让主机
  向任意地址打洞。
- 单测：`internal/upnp` 用 httptest 假 IGD 覆盖描述遍历与 WAN 服务优先级、
  相对控制 URL、LOCALIP 推导、LOCATION 解析、添加/续租/删除/查询外部 IP、
  718 换端口、非法端口与 714 删除容错；`internal/agent` 覆盖候选拼装（仅
  IPv4，端口越界或格式错误返回空）；`internal/rendezvous` 覆盖映射端口从
  注册到 punch 的双向转发与 `-1`/`70000` 拒绝；`internal/api` 覆盖查询返回
  `upnp_port`。
- 边界：本机没有 UPnP 网关，真实发现返回 `no UPnP Internet Gateway Device
  answered`，因此真实路由器上的映射、续租与对称 NAT 直连尚未实测，现有证据
  是假 IGD 的协议级单测与回环上的字段转发；只处理 IPv4；映射在路由器管理页
  可见内部地址与端口。

2026-10-26，登录地点（GeoIP）实现并验证：

- 设计：不引入第三方库或在线服务，新增 `--geoip-file` 指向离线表。每行
  `CIDR 地点`，`#` 注释、UTF-8（容忍 BOM），按前缀长度倒序做最长前缀匹配；
  IPv4、IPv6 与 `::ffff:` 映射地址共用同一套规则。未配置或文件为空时
  `Locator` 为 nil，所有地点为空，服务端行为与之前完全一致。
- 落库：`user_tokens` 增加 `login_ip`/`login_location`，`audit_events` 增加
  `location`；迁移只加列（旧行缺省 `''`）。登录成功时 `SetSessionOrigin`
  写入来源地址与地点，`recordAudit` 同时写 `location`。`GET
  /v1/account/sessions` 返回 `login_ip`/`location`，`/v1/audit` 的每条事件
  也带 `location`；管理台文本为 `ip=… location=…`，空地点显示 `-`。
- 查看器：`AccountDeviceSession` 解析 `login_ip`/`location`，设备会话对话框
  显示 `登录地点 <地点> · <IP>`；只有其中一项时只显示该项，两项都为空时
  不显示该行（兼容未配置 GeoIP 的旧服务端）。
- 单测：`internal/geoip` 覆盖最长前缀（`/0`、`/24`、`/32`、IPv6）、BOM、
  IPv4-mapped、坏行与缺文件；`internal/account` 覆盖来源地址/地点落库与
  审计；`internal/api` 用临时表（`127.0.0.0/8 → Local lab`）验证登录后
  会话列表与审计同时带地点。`go vet ./...` 与受影响包测试通过；Flutter
  `analyze` 无告警、270 项测试通过，设备会话对话框新增地点展示断言。
- 真实进程验收（`build/geoip-accept` 隔离 `state.db`，表含
  `127.0.0.0/8 Local lab`）：管理台 `user add` 建号，登录返回 30 min 访问
  令牌；`GET /v1/account/sessions` 给出 `login_ip=127.0.0.1`、
  `location=Local lab`，管理台 `audit` 同一条登录记录带
  `location=Local lab`。
- 边界：地点质量取决于运维提供的表（可从 GeoLite2/IP2Region 等导出，本项目
  不分发数据、不做在线查询）；地点只用于展示与审计，不参与拦截或计费；
  来源地址仍受 `--proxy-header` 影响。

2026-10-27，mTLS 与私有 CA 实现并验证：

- 服务端与节点：`--tls-client-ca` 把 HTTPS 入口切到
  `RequireAndVerifyClientCert`，`--tls-cert`/`--tls-key` 仍负责服务端证书，
  `chast-relay` 接受同名额旗标。客户端一侧：代理与 `chast-tunnel host|viewer`
  用 `--tls-ca` 把私有 CA 追加到系统根、`--tls-client-cert`/
  `--tls-client-key` 出示客户端证书；节点池用 `--relay-node-ca`/
  `--relay-node-client-cert`/`--relay-node-client-key`，独立 transport 只作用于
  节点请求。三项都留空时沿用系统根，旧部署无需改动。
- 单测：`internal/netutil` 用临时 CA 签发服务端/客户端证书，验证无客户端
  证书的握手被拒、带证书请求回显客户端 CN，以及 `ClientTLSConfig` 的空值、
  缺文件、坏 PEM 与证书/密钥不配对；`internal/relaypool` 用
  `httptest.NewTLSServer` 验证未配置 CA 时节点被判不健康、配置 `RootCAs` 后
  健康探测与租约申请都经 HTTPS 成功。
- 回环实测（临时 CA，服务器与中继都要求客户端证书）：`openssl s_client`
  不带证书时两端都返回 `alert certificate required`，带证书时 `/healthz`
  与 `/v1/server` 返回 200；服务器经 `--relay-nodes https://…` 与
  `--relay-node-*` 把节点探测为 `healthy:true`；`chast-tunnel host` 与
  `viewer` 带 `--tls-ca`/`--tls-client-cert`/`--tls-client-key` 依次就绪，
  主机拿到 mTLS 节点租约 `relay=127.0.0.1:41400`，查看者解析到同一主机并
  选中 direct；不带客户端证书的主机代理以 `register: POST /v1/hosts: …
  tls: certificate required` 退出（exit 1）。
- 边界：只在回环用临时 CA 验证；真实企业 CA 未覆盖，证书热加载见下文，
  当时 ACME 未覆盖（后由 P2-20 补齐，见下文）。

2026-10-27，内嵌 Web 管理台（M11 P2-13）实现并验证：

- 实现：`internal/webadmin` 用 `//go:embed` 打包 `index.html`/`app.js`/`style.css`，
  `GET /admin/` 只放行这三个文件名（`GET`/`HEAD`，其他路径 404、其他方法 405），
  并附加 CSP、`nosniff`、`no-store`、`no-referrer` 与 `X-Frame-Options: DENY`；
  `GET /admin` 301 到 `/admin/`。页面无内联脚本/样式、无 `innerHTML`，登录只需
  server-key 并保存在 `sessionStorage`；新增 `GET /v1/identities` 提供全量身份、
  搜索、在线过滤与分页。
- 单测：`internal/webadmin` 覆盖挂载、资源类型、HEAD 无 body、POST/PUT 405 +
  `Allow`、未列名与穿越路径 404，并扫描资源禁止内联事件/`<style>`/`innerHTML`/
  `document.write`/`insertAdjacentHTML`/`eval`；`internal/api` 通过真实服务器
  验证 `/admin/` 200 与安全头、`/admin` 301、`app.js` 类型、POST 405 与缺失
  资源 404。
- 回环实测（`127.0.0.1:21990 --server-key admin-secret`，隔离身份与状态库）：
  curl 确认 `/admin/` 响应头、`/admin` 301、无 Bearer 的 `/v1/stats` 401；
  浏览器打开管理台，错误密钥显示提示，正确密钥进入总览（计数卡、策略与端口）；
  设备编辑别名/标签后刷新仍保留；创建账号、最后一个 admin 封禁被 409 拒绝并
  显示原因、普通账号封禁/解封成功；审计页出现 `account_create`/`account_ban`/
  `account_unban`，三类记录按游标翻页；`/v1/audit?format=csv` 带 key 返回整表、
  无 key 401。
- 顺带修复：`internal/relay` 的 `newPortSet` 在端口 0 的 TCP twin 绑定失败时
  没有按注释重试，Windows 上并发测试会偶发 `socket … forbidden`；现在端口 0
  的绑定失败最多重试 10 次。
- 边界：只在 Chromium 内核浏览器与回环验证；未自动化浏览器下载（CSV 仅验证
  服务端导出），也没有多运营者权限区分——页面只接受 server-key，账号管理
  API 的 admin 账号令牌未在页面使用。

2026-10-27，TLS 证书热加载（M11 P2-14）实现并验证：

- 实现：`netutil.LoadReloadingTLSConfig` 用 `GetCertificate` 回调替代静态
  证书，按 `CertificateReloadInterval`（5 秒）惰性重读 `--tls-cert`/
  `--tls-key`；对两份 PEM 求 SHA-256，内容变化才原子替换并记
  `TLS certificate reloaded`。新文件读取或解析失败时保留旧证书，日志按错误
  文本去重记录 `TLS certificate reload skipped`；`chast-server` 与
  `chast-relay` 都改用该加载器，未设置轮转间隔时回退到原有的启动加载。
- 单测：`internal/netutil` 覆盖真实 TLS 握手下的证书替换（20 ms 间隔，序列号
  从旧变新）、坏文件替换后 150 ms 内仍出示旧证书且恢复有效文件后继续轮换、
  空旗标返回 nil、只给证书报错、mTLS 字段与缺失 CA 报错、间隔 0 回退静态模式。
- 回环实测（真实 `chast-server` 进程，`openssl` 自签 `first-cert`）：HTTPS
  `/healthz` 200 且对端主题为 `CN=first-cert`；把 cert/key 换成 `second-cert`
  后 6 秒内新握手得到 `CN=second-cert`，日志出现 `TLS certificate reloaded`；
  把 `cert.pem` 写成垃圾内容后仍出示 `CN=second-cert`，日志出现
  `TLS certificate reload skipped … failed to find any PEM data`。
- 边界：`--tls-client-ca` 当时仍只在启动时读取（2026-10-28 由 P2-26 补齐，
  文件证书与 ACME 两种模式均热加载）；当时没有 ACME 自动申请，续期依赖
  外部工具替换文件（ACME 已于 2026-10-28 由 P2-20 补齐）。

2026-10-28，邮箱与密码找回（M11 P2-15）实现并验证：

- 实现：`users.email` 唯一（大小写不敏感），`password_resets` 只存令牌
  SHA-256、单账号仅一个未用令牌，`--recovery-ttl` 默认 30 分钟；API 提供
  自助设置邮箱、找回申请（固定 202、IP+用户名每分钟限流）与凭令牌重置
  （成功吊销全部会话）；管理 API 与回环管理台可代设邮箱、生成或发送重置
  令牌；`internal/mail` 实现 SMTP（STARTTLS 默认、隐式 TLS、无 TLS 三种模式
  与可选 PLAIN 认证），`chast-server` 新增 `--smtp-*`、`--recovery-url` 与
  `--recovery-ttl`。
- 单测：`internal/account` 覆盖邮箱归一/唯一/清除与令牌单活、过期、重放；
  `internal/mail` 覆盖三种 TLS 模式、认证头与错误；`internal/api` 覆盖自助与
  管理改邮箱、完整找回流程（邮件字段、未知用户/无邮箱/发信失败均 202、限流
  不发第二封、弱密码 400、成功后旧令牌 401、令牌复用/过期/被替换 400）；
  `internal/admin` 覆盖 `user email`/`user recover` 与无 SMTP 时的线下令牌。
- 回环实测（真实 `chast-server` + 临时 SMTP sink）：`user add` 后设置邮箱，
  `POST /v1/account/recover` 收到含令牌与链接的邮件，重复请求被限流且不再
  发信，未知用户同样 202；`recover/complete` 返回 200，旧访问令牌随即 401，
  令牌重放 400，旧密码登录 401、新密码 200；管理台 `user recover` 发送第二封
  邮件，`user list` 显示邮箱。
- 查看器（2026-10-28，组件测试）：账号对话框新增“找回邮箱”（进入时读取
  当前邮箱，设置/清除都要当前密码，非法地址与重复邮箱就地提示），登录页
  新增“忘记密码？”两步对话框（申请后固定进入令牌页并提示查收，令牌与新
  密码一次提交，成功后回填用户名并提示重新登录）；`server_api_test` 覆盖
  三个新接口的负载、202 无密钥请求与 400/409 错误映射，`recovery_dialog_test`
  覆盖读取/保存/清除/格式校验/加载失败仍可保存与申请失败留在表单，
  `home_page_test` 覆盖入口可见与重置后回到登录表单。`flutter analyze`
  无问题，全量 318 项 Flutter 测试与 Windows Release 构建通过。
- 边界：没有账号自助注册；WebAuthn 安全密钥已于 2026-10-28 补齐（见 P2-19），
  查看器不内嵌重置页
  （`--recovery-url` 指向外部页面），令牌需手工粘贴；限流按进程内存计数，
  多实例不共享；用户删除后令牌级联删除。

2026-10-28，短信找回（M11 P2-16）实现并验证：

- 实现：`users.phone` 归一后唯一，`phone_resets` 只存 8 位验证码的 SHA-256、
  单账号仅一个未用验证码（默认 10 分钟、`--sms-ttl` 1m–1h、5 次错误即作废）；
  API 提供自助设置手机、找回申请（固定 202、IP+用户名每分钟限流）与凭用户名、
  验证码和新密码的重置（成功吊销全部会话）；管理 API 与管理台可代设手机、
  签发并发送验证码；`internal/sms` 实现通用 HTTP webhook（POST JSON
  `{to,text,from}`、可选 Bearer、10s 超时、2xx 判定），`chast-server` 新增
  `--sms-url`/`--sms-token`/`--sms-from`/`--sms-ttl`。
- 单测：`internal/account` 覆盖号码归一/唯一/清除、验证码单活、过期、错误
  5 次作废与改绑作废旧码；`internal/sms` 覆盖配置校验、请求字段、控制字符
  拒绝、网关 429 与超时；`internal/api` 覆盖自助/管理改手机、完整短信找回
  （未知用户/未设手机/限流/网关失败均 202、弱密码 400 不消耗验证码、成功后
  旧令牌 401、验证码重放/过期 400）；`internal/admin` 覆盖 `user phone`/
  `user sms` 与未配置网关时的错误。
- 回环实测（真实 `chast-server` + 本地 HTTP 短信网关）：管理 API 建号并归一
  手机，找回请求 202 且网关收到一条带 Bearer、发送方与 8 位验证码的 JSON；
  重复请求与未知用户/未设手机账号均 202 且不再发信；错误验证码与弱密码 400，
  正确验证码（带短横线）200，旧密码 401、旧会话 401、新密码 200，重放 400；
  管理 `POST /v1/accounts/alice/sms` 发送第二个验证码并完成第三次改密，改绑/
  清空手机与非法号码按 400/200 生效。
- 查看器（2026-10-28，组件测试）：账号对话框新增“找回手机”（读取/设置/
  清除，需当前密码，非法号码与重复号码就地提示）；“忘记密码？”增加邮箱/
  短信通道切换，短信模式校验 8 位验证码并提示查收；`server_api_test` 覆盖
  三个新接口、手机解析与错误映射，`recovery_dialog_test` 覆盖读取/保存/
  清除/格式校验与短信通道完整流程，`home_page_test` 覆盖入口可见。
  `flutter analyze` 无问题，全量 329 项 Flutter 测试与 Windows Release
  构建通过。
- 边界：网关是通用 JSON webhook，不内置任何短信服务商的签名、模板或回执；
  验证码只存哈希且不打印，网关不可用时不重试也不入队；限流按进程内存计数，
  多实例不共享。

2026-10-28，短信登录码（M11 P2-17）实现并验证：

- 实现：`login_sms_codes` 只存 8 位验证码的 SHA-256，单账号仅一个未用验证码
  （默认 10 分钟、`--sms-ttl`、5 次错误即作废）；`POST /v1/account/login/sms`
  先校验密码再签发并发送，对外一律 202（未启用两步验证、未绑手机、网关失败均
  不泄露），密码错误 401、封禁 403、IP+用户名每分钟限流；限流检查在生成新码
  之前，避免拒绝请求让已发出的验证码失效；登录接受 `sms_code`，与 TOTP/恢复码
  的优先级为 TOTP > 恢复码 > 短信码，消费在签发令牌的同一事务内完成；密码、
  手机、两步验证变更与封禁都会清空未用登录码。`internal/sms` 新增
  `SendLoginCode`，复用同一网关与 Bearer 配置。
- 单测：`internal/account` 覆盖密码校验、封禁、未启用两步验证/未绑手机、
  验证码单活、过期、错误 5 次作废、重放与清理；`internal/sms` 覆盖登录码
  请求字段与控制字符拒绝；`internal/api` 覆盖完整登录流程（错误密码/未知账号
  401 不发信、202 发信、重复请求 429 不换码、缺码 401 `required`、错码/重放
  401 `invalid`、带空格验证码成功、未绑手机 202 不发信且仍要求两步验证、
  封禁 403、未配置网关 503）与审计。
- 回环实测（真实 `chast-server` + 本地 HTTP 短信网关）：网关收到带 Bearer 与
  8 位验证码的 JSON；重复请求 429 且不替换验证码，随后用首次收到的验证码
  登录成功；验证码重放 401；未绑手机与未启用两步验证的账号 202 且不发信；
  封禁账号请求 403；审计记录 `login SMS sent`/`login SMS throttled`/
  `login SMS unavailable`。
- 查看器（2026-10-28，组件测试）：登录表单在服务端要求两步验证时可切换到
  短信验证码，自动请求并显示“已发送”提示，支持重新发送与 8 位数字校验；
  `server_api_test` 覆盖发送接口、验证码优先级与错误映射，`home_page_test`
  覆盖请求、输入与登录全流程。`flutter analyze` 无问题，全量 332 项 Flutter
  测试与 Windows Release 构建通过。
- 边界：短信通道依赖用户已绑定手机，未绑定时仍只能用 TOTP 或恢复码；验证码
  与找回短信共用网关与有效期；限流按进程内存计数，多实例不共享。邮件备用
  通道随后由 P2-18 补齐。

2026-10-28，邮件登录码（M11 P2-18）实现并验证：

- 实现：登录码抽成通用通道（`internal/account/login_code.go`），短信与邮件
  共用密码校验、封禁检查、单活替换、5 次错误作废、过期清理和常量时间比较，
  仅表名、哈希域（`login-sms:`/`login-email:`）、目标字段与缺失错误不同；
  `login_email_codes` 只存 8 位验证码的 SHA-256，单账号仅一个未用验证码，
  有效期复用 `--recovery-ttl`（默认 30 分钟）。`POST /v1/account/login/email`
  先校验密码再签发并调用 `internal/mail` 新增的 `SendLoginCode` 发送，对外
  一律 202（未启用两步验证、未绑邮箱、SMTP 失败均不泄露），密码错误 401、
  封禁 403、IP+用户名每分钟限流；限流检查在生成新码之前，避免拒绝请求让已
  发出的验证码失效。登录接受 `email_code`，优先级 TOTP > 恢复码 > 短信码 >
  邮件码，消费在签发令牌的同一事务内完成；密码、邮箱、两步验证变更与封禁
  都会清空未用邮件登录码。
- 单测：`internal/account` 覆盖密码校验、封禁、未启用两步验证/未绑邮箱、
  验证码单活、过期、错误 5 次作废、重放、换邮箱/改密/重置两步验证后的清理，
  以及 TOTP/短信/邮件同时提供时的优先级；`internal/mail` 覆盖登录码邮件的
  收件人、主题、账号名、8 位验证码、有效期与头注入拒绝；`internal/api`
  覆盖完整登录流程（错误密码/未知账号 401 不发信、202 发信、重复请求 429
  不换码、缺码 401 `required`、错码/重放 401 `invalid`、带空格验证码成功、
  未绑邮箱 202 不发信且仍要求两步验证、封禁 403、未配置 SMTP 503）与审计。
- 回环实测（真实 `chast-server` + 本地 SMTP sink，`--smtp-tls none`）：管理台
  建号并设置邮箱、经 API 启用 TOTP 两步验证后，请求邮件码返回 202 且 sink
  收到含 `To`、`Subject: chast login code`、账号名、8 位验证码与 `30m0s` 的
  邮件；错误密码、未知账号与重复请求（429）都不发信且不替换首次验证码，
  带空格的首次验证码登录成功，重放 401；未绑邮箱账号与未启用两步验证账号的
  请求均 202 且不发信（后者登录不要求两步验证）；封禁账号 403；审计记录
  `login email sent`。
- 查看器（2026-10-28，组件测试）：登录表单在服务端要求两步验证时可切换到
  邮件验证码，自动请求并显示“已发送”提示，支持重新发送与 8 位数字校验，
  可在 TOTP/恢复码/短信/邮件之间切换；`server_api_test` 覆盖发送接口、验证码
  优先级与错误映射，`home_page_test` 覆盖请求、输入与登录全流程。
  `flutter analyze` 无问题，全量 335 项 Flutter 测试与 Windows Release
  构建通过。
- 边界：邮件通道依赖用户已绑定找回邮箱，SMTP 失败不重试；限流按进程内存
  计数，多实例不共享。

2026-10-28，WebAuthn 安全密钥（M11 P2-19）实现并验证：

- 实现：初始版本密码仍是第一因素，Windows Hello / FIDO2 平台认证器作为第二因素；
  只改 HTTP 账号 API，会话协议保持 v27。`internal/webauthn` 用极简 CBOR
  解码支持 ES256/RS256/EdDSA，校验 clientDataJSON 的
  type/challenge/origin/crossOrigin、rpIdHash、UP 与签名，attestation
  接受 `none`/`packed` 但不校验证书链；挑战 32 字节、5 分钟、按
  `(user_id, purpose)` 单活，登录成功与签发令牌同一事务消费，重放必然失败；
  签名计数非零回退拒绝。六个接口见 HTTP 表；`--webauthn-rp-id` 与
  `--webauthn-origin` 缺一关闭，相关路由返回 503。无凭据的登录 begin 返回
  202 以免枚举；`user reset-2fa` 与删号清空凭据与挑战，封禁保留凭据但登录
  403，改密不删除凭据。审计记录 `webauthn_register`/`webauthn_remove`/
  `login webauthn`。
- 单测：`internal/webauthn` 覆盖三种算法、origin/rpId/challenge/UP/计数器/
  格式错误；`internal/account`/`internal/api` 覆盖注册、列表、删除、登录、
  202、限流、封禁、重放与审计。
- 回环实测：新增 `cmd/chast-webauthn-smoke`，用 `webauthntest` 软件认证器
  连接真实 `chast-server`（隔离 `state.db`，`--webauthn-rp-id 127.0.0.1`，
  `--webauthn-origin http://127.0.0.1:18443`）完成 18 项检查全部通过：
  管理台建号 → 密码登录 → 错误密码拒绝注册 → 注册选项 → 保存凭据 → 列表 →
  第二次注册的排除列表 → 登录 begin → 断言登录并签发访问/刷新令牌 → 令牌
  可用 → 重放 401 → 篡改签名 401 → 失败后挑战仍可用 → 错误密码拒绝删除 →
  删除 204 → 列表清空 → 无凭据 begin 202 → 审计包含三类事件。
- 查看器（2026-10-28，组件测试）：账号对话框新增“安全密钥（Windows Hello）”，
  可查看平台认证器可用性、列出/注册/删除凭据（注册与删除都要求当前密码）；
  登录表单在要求两步验证时新增“使用安全密钥”，以密码 + 断言完成登录。
  `webauthn_api_test` 覆盖六个接口的负载与错误映射，`security_key_test` 覆盖
  原生桥参数、平台错误码与完整登录，`security_key_dialog_test` 覆盖列表、
  注册、删除与失败重试，`home_page_test` 覆盖安全密钥登录入口。
  `flutter analyze` 无问题，全量 354 项 Flutter 测试与 Windows Release 构建
  通过。
- 边界：真实 Windows Hello 弹窗需要已配置 PIN/生物识别的机器人工验收（当前
  测试机不具备）；attestation 不校验证书链，安全模型依赖注册时的密码认证；
  初始版本不支持 passkey 无密码登录（同日补齐，见下一条）与跨设备同步。

2026-10-28，WebAuthn 免密码登录（M11 P2-19 扩展）实现并验证：

- 实现：新增 purpose `login-passwordless`，与密码版 `login` 各自单活，二者
  互不替换也互不重放；共用既有凭据表、断言校验、令牌签发、限流与封禁逻辑。
  begin 只收 `username`，账号存在且有凭据时签发 5 分钟挑战并返回 `rp_id` 与
  凭据列表；未知账号与无凭据统一 202 `{"status":"accepted"}` 且不计限流失败，
  避免账号枚举与把无密钥账号误锁；封禁账号照常拿到挑战，只有在密钥持有者
  提交有效断言后才由完成阶段返回 403，未认证探测看不到封禁状态。删除凭据
  同时清掉两种登录挑战。
- 接口：`POST /v1/account/login/webauthn/passwordless/begin|finish`，见 HTTP 表；
  仍需 `--webauthn-rp-id` 与 `--webauthn-origin`，否则 503；会话协议保持 v27。
- 单测：`internal/account` 覆盖未知账号/无凭据、双 purpose 并存、跨 purpose
  完成拒绝、重放、封禁完成 403 与删除凭据清挑战；`internal/api` 覆盖 202
  防枚举、空用户名 400、跨 purpose 401、令牌可用、重放 401、封禁 403、审计
  与限流 429。
- 回环实测：扩展 `cmd/chast-webauthn-smoke`，真实 `chast-server`（隔离
  `state.db`，`--webauthn-rp-id 127.0.0.1`，
  `--webauthn-origin http://127.0.0.1:18443`）一次运行完成 25 项检查全部
  通过，新增覆盖：免密码 begin 提供已注册凭据 → 断言完成并签发访问/刷新
  令牌 → 令牌可用 → 重放 401 → 未知账号 begin 202 → 删除凭据后免密码
  begin 202；审计同时包含 `password+security-key` 与
  `passwordless-security-key device=...`。
- 查看器（2026-10-28，组件测试）：主登录表单新增“使用安全密钥登录”，只要
  用户名即可发起；`loginWebAuthnPasswordlessBegin/Finish` 与
  `loginWithSecurityKeyOnly` 复用原生断言桥，无密钥账号提示“该账号未注册
  安全密钥”；`webauthn_api_test`、`security_key_test`、`home_page_test`
  覆盖接口负载、错误映射与完整登录。`flutter analyze` 无问题，全量 388 项
  Flutter 测试与 Windows Release 构建通过。
- 边界：用户名仍是必填（用用户名选中凭据），不做无用户名的可发现凭据
  （passkey）流程——查看器原生桥拒绝空 allow-list，且匿名挑战需要新的
  数据库结构与反枚举策略；跨设备同步仍不支持。

2026-10-28，ACME 自动证书（M11 P2-20）实现并验证：

- 实现：`--acme-domain` 用 `golang.org/x/crypto/acme/autocert` 为 HTTP API
  自动申请与续期证书（HTTP-01），支持多域名、联系邮箱、EAB 与自定义 ACME
  目录；缓存目录默认在 `--state` 同目录，证书缓存命中即用、未命中才签发，
  续期透明。`--acme-http-listen` 独立监听挑战与 HTTPS 跳转，不暴露业务 API；
  与 `--tls-cert`/`--tls-key` 互斥，可与 `--tls-client-ca`（mTLS）组合。
  校验：域名为裸 DNS 名（拒绝通配符/IP/端口/无点），其它 `--acme-*` 旗标
  依赖域名，EAB 必须成对，挑战端口不能与 `--http-listen` 相同。
- 单测：`internal/acmecert` 覆盖域名解析与非法输入、EAB 四种 base64 编码、
  五个无效配置、缓存证书命中与白名单外主机拒绝、mTLS 组合与缺失 CA、
  挑战监听的 302/404/403。
- 回环实测：预置自签 `acme.test` 到缓存目录，`chast-server --acme-domain
  acme.test --acme-cache <dir> --acme-http-listen 127.0.0.1:18450
  --http-listen 127.0.0.1:18443` 启动成功；`curl -k --resolve
  acme.test:18443:127.0.0.1 https://acme.test:18443/v1/server` 返回
  `"tls":true`，启动日志含 `ACME manager configured`、`ACME HTTP-01
  listening` 与 ready 行 `acme=acme.test acme_http=127.0.0.1:18450`；
  挑战监听对 `/` 返回 302 `Location: https://acme.test/`、未知挑战 404。
  六项负向校验（与文件证书并用、只给邮箱、同端口、`localhost`、EAB 半对、
  空挑战地址）均在启动前退出 1 并给出对应错误。
- 边界：真实 CA 签发需要公网域名、DNS 解析与 CA 可达的 80 端口，保留人工
  验收（可先用 `--acme-directory-url` 演练 staging）；只支持 HTTP-01，
  不含泛域名、DNS-01 与 TLS-ALPN-01。

2026-10-28，ACME 模式客户端 CA 热加载（M11 P2-20 补强，协议无变化）：

- 实现：把 P2-26 的客户端 CA 重载逻辑提取为 `netutil.ClientCAReloader`
  （启动时加载一次，按 5 秒间隔惰性重读，摘要变化才换池，坏文件按错误去重
  记录 `TLS client CA reload skipped`），文件证书模式与 ACME 模式共用。
  `acmecert.Manager.TLSConfig` 改为接收轮换间隔，同样安装
  `GetConfigForClient`：每次握手 `Clone` autocert 的基础配置并换上当前 CA
  池，不修改共享配置；`chast-server` 的 ACME 分支传入
  `netutil.CertificateReloadInterval`。
- 单测：`internal/acmecert` 新增轮换与静态间隔两组测试，用自建 CA A/B 及
  各自签发的客户端证书验证 `GetConfigForClient` 返回独立副本、初值为 A、
  替换后只信任 B、坏文件保留 B、间隔 0 不重读；`internal/netutil` 原有
  mTLS 热加载测试继续覆盖文件证书模式。
- 回环实测（真实 `chast-server --acme-domain acme.test` + 预置缓存证书 +
  `--tls-client-ca`）：初始 CA 为 A 时客户 A 访问 `/v1/server` 200、客户 B
  被拒（`tls: certificate required`）；把 CA 文件换成 B 并等待 6 秒后客户 B
  200、客户 A 被拒，日志出现 `TLS client CA reloaded`；把文件写成垃圾后客户
  B 仍 200，日志出现 `TLS client CA reload skipped … contains no
  certificates`；恢复后继续 200，全程未重启且 ACME 证书服务不中断。
- 边界：与 P2-26 相同，只在回环用临时 CA 验证；真实企业 CA 链与 CA 轮换
  窗口内的并发握手未压测。

2026-10-28，版本化 schema 迁移（M11 P2-21）实现并验证：

- 实现：新增 `internal/schemamig` 前向迁移框架；账号库用 `schema_migrations`、
  对等库用 `registry_schema_migrations` 记录 `version`/`name`/`applied_at`。
  `account.Open` 与 `registry.NewStore` 只执行尚未记录的步骤，基线 v1 为原有
  幂等建表、加列与回填（授权范围重建、会话 ID、管理员角色、地址簿修订、
  `peers` 的 alias/tags），旧库启动时自动补记 v1。库版本高于二进制支持时
  启动退出 1，错误为 `schema version N is newer than this binary supports
  (M); upgrade the server binary`。
- 单测：`internal/schemamig` 覆盖全新库、重复运行不重跑、只补缺失步骤、
  未来版本返回 `TooNewError` 且不执行步骤、空列表/跳号/缺 Apply/非法表名；
  `internal/account` 重开不重跑回填并拒绝 v2；`internal/registry` 记录 v1、
  重开单行并拒绝 v2；原有旧库迁移、并发打开与 JSON 导入用例全部保持通过。
- 回环实测：全新 `--state state.db` 启动后两张版本表均为 `version=1
  name=baseline`；重启 ready；删除两张表后重启自动补记（模拟旧库升级）；
  分别向 `schema_migrations`/`registry_schema_migrations` 写入 v2 后启动，
  均退出 1 并打印上述错误；`go vet ./...`、`go test ./... -count=1`、
  `go build ./...` 通过。
- 边界（2026-10-28 当时）：只做前向迁移，无回滚/降级路径；Postgres 后端当时
  仍未实现，开发机无 PostgreSQL/Docker，无法做真实库验收；升级需停止旧实例，
  不支持新旧二进制同时写同一状态库。2026-11-14 后续已在 PostgreSQL
  13.23/14.25 真库通过账号 v18、对等 v3 集成测试、v17→v18 迁移、13→14
  `pg_dump`/`pg_restore` 与双实例空库冷启动；生产部署、权限/TLS/高可用和
  PostgreSQL 上的完整 ACL 整链仍未验收。证据见
  `docs/postgres-acceptance-2026-11-14.md`。

2026-10-28，查看器录制归档（M11 P2-29）实现并验证：

- 实现：`--recordings-dir` 开启后，账号可用 `POST /v1/account/recordings`
  上传原始 MP4（元数据在查询串），服务端边写边算 SHA-256，按账号存到
  `<dir>/<userID>/<32-hex id>.mp4`，元数据在 schema v4 的 `recordings` 表；
  单文件上限 `--recordings-max-mb`、账号配额 `--recordings-quota-mb` 在拷贝
  时强制、不信任 `Content-Length`，`--recordings-retention-days` 在启动与
  每 6 小时清理时删除过期文件、遗留目录与半成品；`GET /v1/account/recordings`
  返回列表与用量/配额/单次上限，`GET/DELETE /v1/account/recordings/{id}`
  下载（RFC 5987 名称）与删除，上传/删除写 `recording_upload`/
  `recording_delete` 审计，跨账号读取/删除返回 404 并记失败删除审计。
- 单测：`internal/recordings` 与 `internal/account` 覆盖配额、上限、SHA-256、
  保留清理、账号隔离、审计与 schema v4 迁移。
- 回环实测（`127.0.0.1:18943 --server-key rec-secret --recordings-dir
  recordings --recordings-max-mb 64 --recordings-quota-mb 128`，账号
  alice/bob）：空体 400；5.1 MB 上传 201，返回的 SHA-256 与本地 `sha256sum`
  一致、UTF-8 名称在 `Content-Disposition` 以 RFC 5987 回传；列表与用量正确；
  下载 5,135,050 字节且 SHA-256 完全一致；删除 204 后下载 404、磁盘文件消失、
  列表为空且用量归零；审计含 `recording_upload` 与 `recording_delete`（成功）；
  bob 读取/删除 alice 的录制均 404，删除记 `success=false`。查看器
  `ServerApi.uploadRecording/listRecordings/downloadRecording/deleteRecording`
  对同一进程完成上传→列表→下载（逐字节与 SHA-256 比对）→删除。
  `go build ./...`、`go vet ./...`、全量 `go test ./...` 与 Flutter 全量
  382 项测试、Windows Release 构建通过。
- 边界（2026-10-28 当时）：配额/单文件上限与保留期清理由单测覆盖，回环未制造
  超大文件；上传超时（查看器侧 10 分钟）与大文件断点续传未实现，中断的半成品
  由清理轮次删除。

2026-11-14，大文件录制归档支持断点续传：

- API：`POST /v1/account/recordings/uploads` 以 JSON 元数据（`name`、`peer_id`、
  `size`、`started_at_ms`、`duration_ms`）创建上传，返回 upload id 与当前偏移；
  `GET .../uploads/{id}` 查询持久偏移，`PATCH` 携带 `X-Upload-Offset` 和精确
  `Content-Length` 追加 1 B–32 MiB，`POST .../complete` 校验完整长度、计算
  SHA-256 并发布录制，`DELETE` 丢弃未完成会话。偏移落后或超前返回 409 和实际
  偏移；跨账号访问统一 404。旧 `POST /v1/account/recordings` 保留兼容。
- 存储：活动会话状态和 `.part` 位于账号目录，偏移直接取 `.part` 的持久大小，
  因而服务重启后仍可续传；开始会话按声明大小预占配额，完成时数据库事务再按
  实际字节校验。每账号最多 8 个活动会话；分片短写、超写或同步失败会截断回原
  偏移。录制完成时先落正式文件，再插入元数据，插入失败会恢复分片。
- 客户端：`ServerApi.uploadRecording` 默认开始上传会话、按 8 MiB 分片发送；
  网络超时或断线后查询服务端偏移重试，单请求有独立超时，不再让整个大文件和
  一个 10 分钟总预算绑定。完成响应丢失时刷新账号录制列表，用名称、大小、
  对端与时间元数据核对是否已发布；会话结束或终端失败后 best-effort 删除未完成
  上传。服务端不暴露新路由时自动回退旧单次流式上传。
- 验证：`TestResumableUploadSurvivesArchiveRestart` 覆盖服务重启、未完成拒绝、
  SHA-256 和完成后会话消失；短分片测试同时覆盖 Windows 截断回滚与跨账号隔离。
  HTTP 测试覆盖开始→两次 PATCH→状态→完成→下载字节/SHA-256、丢失响应后按持久
  偏移恢复、409 实际偏移、400 未完成、404 跨账号、DELETE、配额预占、32 MiB
  分片上限、8 会话上限和匿名 401。Flutter 覆盖中断重试、完成响应丢失核对和
  旧服务端回退；全量 763/763 通过。真实 `chast-server.exe` 回环在 1,048,576 B
  首片后强杀并重启，从相同偏移续传至 2,109,497 B，下载逐字节与 SHA-256 一致，
  跨账号上传/成品均 404。
- 边界：活动会话使用现有 24 小时 orphan 阈值；连续 24 小时无写入的会话可能在
  下一次清理轮次被删除，不是永久续传。上传锁是进程内锁，多个服务进程不应同时
  写同一个 recordings 目录；共享目录的多实例方案仍需外部租约。真实跨 NAT
  长断线、反向代理请求体/超时限制、生产磁盘满/只读和超大文件实传尚待环境验收。

2026-10-28，运营者录制管理（管理台）实现并验证：

- 实现：新增 `GET /v1/recordings`、`GET/DELETE /v1/recordings/{id}`，经
  `consoleActor` 复用控制台角色：`readonly` 可跨账号列出与下载，`operator`
  可删除，server-key 不受限，`user`/无角色 403、缺失或无效令牌 401。列表按
  属主 `username` 过滤（大小写不敏感）、按 `rowid` 游标倒序分页（1–200，
  默认 50），并返回过滤范围的 `usage_bytes`/`total` 与 `max_upload_bytes`；
  下载按记录行内的属主打开文件，`video/mp4` + RFC 5987 附件名；删除成功后
  把 `recording_delete` 审计记在属主名下，`detail` 含 `id=… name=… by=操作者`，
  未知 ID 记失败审计。管理台新增“录制”页签：用户名过滤、50 条游标翻页、
  用量/上限摘要、下载（带令牌的 blob）与 `operator` 及以上二次确认删除；
  未启用归档时显示 503 提示。
- 单测：`internal/api/recordings_console_test.go` 覆盖跨账号列表与属主过滤、
  server-key/readonly/operator/admin 成功路径、viewer 403 与无效令牌 401、
  跨账号下载字节一致、未知 ID 404、readonly 删除 403、operator 删除 204 后
  列表/磁盘清空、审计属主与 `by=` 操作者、`limit=1` 游标遍历、非法
  `before_id` 400，以及归档关闭时列表/下载 503；`go build ./...`、
  `go vet ./...` 与全量 `go test ./...` 通过（含管理台 CSP 静态检查）。
- 回环实测（`127.0.0.1:18443`，server-key `rec-console-key`，账号
  alice/ro/bob，临时 `--recordings-dir`）：上传 3 MiB 与 512 KiB 均 201；
  server-key 列表 `total=2`、`usage_bytes=3670016`、
  `max_upload_bytes=2147483648`，`username=bob` 过滤为 1；`readonly` 列表与
  下载 200，下载 3,145,728 字节、SHA-256
  `304fc5d112874f790f8647a1e52b7d3c3998b79b471aa5242ccc5c756927e8ed`
  与本地一致，中文名以 RFC 5987 回传；`ro` 删除 403，operator 删除 204；
  viewer 403、无效令牌 401。浏览器登录后“录制”页显示两行与“共 2 个 ·
  合计 3.5 MiB · 单文件上限 2.0 GiB”，按 bob 过滤剩 1 行，下载请求返回
  200 `video/mp4` 且控制台无错误，界面删除经确认后清空为“没有录制”；
  审计得到两条 `recording_delete`（属主 alice/bob，`by=server-key`，
  `success=true`），磁盘文件同步删除；`readonly` 登录只见“下载”和只读提示，
  且没有“账号”页签。
- 边界：浏览器验收使用单机回环与临时数据；未做真实跨网大文件下载或并发
  运营者操作。

2026-11-07，打洞与 RustDesk 对齐（NAT 类型、probe/ACK、IPv6、同网段、TCP
打洞）在单机回环上验证：

- 自动化：`go test ./...` 全部通过。`internal/rendezvous` 覆盖 NAT 观察点
  （`TestNatProbeReportsObservedSource`、短 nonce 丢弃）、TCP 打洞配对
  （双方拿到对方套接字的观察地址）、错误主机签名、查看者缺 HMAC 被拒绝；
  `internal/agent` 覆盖查看者自己的 NAT 分类与 1 s 短路、对称 NAT 下主机跳过
  v4 但继续探测 UPnP/IPv6/局域网、双栈并行、probe/ACK 事务号、
  `TestTCPPunchPathThroughAgents`（进程内服务器 + 真实 TCP 打洞链路完成
  QUIC 数据报回环，路径报告 `direct/tcp`）、carrier-only 主机在 UDP 映射
  过期后经载体触发 TCP 打洞、查看者鉴权先于主机状态查询、relay 回退后
  迟到的 TCP 链路不得反向接管，以及 relay-only 拒绝 TCP 模式。

- 回环观察（集成测试日志）：TCP 打洞协调监听与 UDP 会合同端口；
  `--mode tcp` 的查看者在约 0.1 s 内建立链路，路径事件为
  `direct`/`transport=tcp`；查看者退出后主机记录 “TCP viewer path closed”
  并撤销该路由。
- 边界：本机只有一张网卡且无真实 NAT，对称 NAT 分类、跨网锥形 NAT 打洞、
  IPv6 打洞与 TCP 打洞在真实家庭/公司网络下的成功率仍需双机复核；验收步骤
  见 `docs/nat-traversal-2026-11-07.md`。

2026-11-08 复核补充：`auto` 在没有 UDP 候选但仍有 TCP 打洞端点时先尝试
TCP；失败或断链后可回退共享载体。测试关闭主机 UDP 套接字，覆盖
`tcp`/`direct`/`auto`、超时前未接入本地客户端、断链后往返及迟到路径不反向
接管；viewer/host 未认证错误统一。全量 Go 测试、vet 和关键用例 5 轮重复
通过。与本地 RustDesk 的控制通道、预打洞顺序、超时算法差异记录在
`docs/nat-traversal-2026-11-07.md`，尚不能据回环测试认定跨网行为完全等价。

环境边界：单机回环只有一张网卡，`symmetric` NAT 分类、局域网候选与跨网行为需要
双机复核。IPv6 会合、打洞与中继已在单机双栈回环验证（服务端
`--punch-listen [::1] --relay-listen 127.0.0.1 --relay-listen-v6 ::1`、
主机与查看者均绑定 `[::1]`；查看者选中 `relay [::1]:41200`，经 IPv6 中继完成
H.264 1920×1080 的 QUIC 会话，842 帧、0 CRC/解码错误）。实际部署形态也验证过：
主机绑定双栈 `[::]:15434`、经 IPv4 注册与保活、`--local 127.0.0.1:14433`，
`[::1]` 查看者仍选中 v6 中继并完成同样 842 帧、RTT 1.9 ms 的会话。真实跨网
IPv6、双机中继与 IPv6 中继的 NAT 映射仍需双机部署复核；共享 TCP 载体的
IPv6 入口已在单机回环验证（`--carrier-listen-v6 ::1` + `--advertise-v6 ::1`，
主机走 IPv4、查看者经 `carrier_v6` 回退建链并完成数据报往返），真实跨网 v6
载体仍需双机复核。共享载体尚未
经过真实 HTTP 代理/CDN；mTLS 与私有 CA 已在回环完成握手正/负向验证，
证书文件替换热加载也已在回环验证，ACME 自动申请已用预置缓存完成回环验证
（真实 CA 签发需公网域名与 80 端口，保留人工验收），`--tls-client-ca`
在文件证书与 ACME 两种模式下都已回环验证热加载。
邮件找回只在本地临时 SMTP sink 上验证，真实邮件服务商的投递、退信与速率限制需部署复核；短信找回同样只在本地回环 HTTP 网关验证，真实短信服务商的签名、模板审核与投递回执需部署复核。`--relay-servers` 的多地址轮换只在回环别名上验证，
多网卡与 DNS 轮换仍需真实部署复核。M10.6 的独立节点、故障回退与恢复已在单机
回环验证，但真实跨机时延、节点带外故障与多节点负载分配仍需真实部署复核。
M10.7 的令牌桶、名单与降级只在回环的低速率下验证，真实链路上的整形效果、
名单一致性与多节点独立策略仍需部署复核。中继/载体统计中的字节数包含两侧
QUIC 握手与重传，与编码器输出的裸帧大小不可直接比较。

构建环境：Go 1.26.0/1.26.1 在 Windows 上有 Green Tea GC 栈破坏导致的随机
`fatal error: fault`（golang/go#77975，已确认与本项目代码无关），本阶段的
验收二进制用 `GOEXPERIMENT=nogreenteagc go build` 构建；升级到修复版本后可
去掉该变量。
