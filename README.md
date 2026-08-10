# xui-traffic-reporter

3X-UI 流量日报程序：每天北京时间 08:00，从中心 Debian VPS 远程访问约 10 台
3X-UI 面板，采集 VPS、入站、客户端三级累计流量，存入 SQLite，计算与前一日
08:00 快照的日增量，并经由 Telegram Bot 发送到指定群组。

> 项目完整规格见仓库根目录 `Claude.md`。本文档是面向部署运维的操作手册，所有
> 命令均基于 Debian 11/12 + systemd 验证设计；文中出现的 URL、用户名、密码、
> Bot Token、Chat ID 全部为虚构占位值，没有任何真实凭据。

---

## 目录

1. [项目功能](#1-项目功能)
2. [架构与数据流](#2-架构与数据流)
3. [支持的 Debian 环境](#3-支持的-debian-环境)
4. [依赖安装](#4-依赖安装)
5. [编译](#5-编译)
6. [配置文件说明](#6-配置文件说明)
7. [base_url 与自定义 Web Base Path](#7-base_url-与自定义-web-base-path)
8. [自签名 / 过期证书：配置与风险](#8-自签名--过期证书配置与风险)
9. [获取 Telegram Bot Token 与群组 Chat ID](#9-获取-telegram-bot-token-与群组-chat-id)
10. [命令行接口与退出码](#10-命令行接口与退出码)
11. [手动验证配置](#11-手动验证配置)
12. [执行 dry-run](#12-执行-dry-run)
13. [首次运行与“无历史基线”](#13-首次运行与无历史基线)
14. [手动发送一次日报](#14-手动发送一次日报)
15. [systemd 安装与启动](#15-systemd-安装与启动)
16. [查看 Timer 状态](#16-查看-timer-状态)
17. [查看日志](#17-查看日志)
18. [SQLite 数据位置与备份](#18-sqlite-数据位置与备份)
19. [VPS 采集失败后的行为](#19-vps-采集失败后的行为)
20. [Telegram 消息过长时的拆分规则](#20-telegram-消息过长时的拆分规则)
21. [发送状态为 sending 的处理（人工恢复）](#21-发送状态为-sending-的处理人工恢复)
22. [常见错误排查](#22-常见错误排查)
23. [升级](#23-升级)
24. [卸载](#24-卸载)
25. [安全说明](#25-安全说明)
26. [验证边界：哪些已经测过、哪些需要真机联调](#26-验证边界)

---

## 1. 项目功能

- 通过 3X-UI HTTP API（用户名/密码登录 + Cookie 会话）远程采集流量，不在被监控
  VPS 上安装任何 Agent。
- 每台 VPS 使用独立 Cookie 会话，互不复用；支持 HTTP/HTTPS、自定义 Base Path、
  每台独立的 TLS 校验开关、连接/请求超时、有限次重试。
- 兼容解析 3X-UI 多版本响应：`settings.clients` 与 `clientStats` 按 `email` 合并，
  没有统计记录的已配置客户端也按 0 展示。
- 每天 08:00 把快照写入 SQLite；同一 `report_date` 只有一个有效日报运行记录。
- 展示层级 VPS → 入站 → 客户端，每级展示累计与日增、启用状态。
- 日增量只取“前一日 08:00”连续基线；无基线、新增实体、计数器回退、昨日采集失败
  均显示对应 `N/A` 原因，绝不把累计值当增量。
- 发送到 Telegram 群组；消息超长时按 VPS → 入站 → 客户端安全拆分，绝不从 UTF-8
  多字节字符中间截断。
- 单台 VPS 失败不影响其他 VPS；失败 VPS 出现在日报失败摘要中。
- 重复执行 `--run` 幂等：已发送成功的分片不会重复发送；分片内容采用 SHA-256（64 位小写十六进制）绑定。

## 2. 架构与数据流

```text
systemd timer（每天 08:00 Asia/Shanghai）
    │
    ▼
systemd oneshot service（低权限用户 xui-reporter，ProtectSystem=strict）
    │
    ▼
/usr/local/bin/xui-traffic-reporter --config /etc/xui-traffic-reporter/config.json --run
    │
    ├─[1] 读取并校验配置（JSON）
    ├─[2] 逐台 VPS：libcurl 登录 → 采集 inbounds → 兼容解析
    │        （每台独立 Cookie 会话；401/403 时恰好重登一次）
    ├─[3] SQLite：开始当日运行 → 保存每台状态与快照（事务）
    ├─[4] 计算日增量（取前一日 08:00 连续基线）
    ├─[5] 渲染 VPS→入站→客户端日报，按需拆分
    └─[6] Telegram sendMessage（分片发送，写入 telegram_deliveries）
```

```text
HTTP Client (libcurl)
    ↓ Raw JSON 响应
3X-UI Response Adapter / Normalizer（兼容多版本）
    ↓ 统一领域模型
SQLite 快照 → 日增量计算 → 报表格式化 → Telegram 拆分与发送
```

日志走 stdout/stderr，由 journald 收集；程序不写自己的日志文件。

## 3. 支持的 Debian 环境

- Debian 11（bullseye）/ 12（bookworm），以及兼容 systemd ≥ 240 的 Ubuntu 版本。
- 定时器使用带时区的 `OnCalendar=... Asia/Shanghai`，该语法需要 **systemd ≥
  240**。不同 Debian 发行版的 systemd 版本并不完全由版本号保证（例如 Debian 9
  是 232），**不要假设**目标机满足条件，按[第 16 节](#16-查看-timer-状态)用
  `systemd --version` / `systemd-analyze calendar` 实际确认；不满足时用显式的
  兼容方案，绝不默默依赖主机时区。
- 需要 root 执行安装脚本；程序运行时使用独立低权限用户 `xui-reporter`。

## 4. 依赖安装

程序链接系统自带的 **共享** libcurl 与 libsqlite3（CMake 默认行为，非静态链接），
因此**运行时也需要这些共享库**，对应的 Debian 运行期包为：

```bash
sudo apt install libcurl4 libsqlite3-0 libssl3 libstdc++6
```

在同一台机器上编译并部署时，编译期依赖（下面的 `-dev` 包）会连带安装上述运行期
库，无需单独安装。**把别处编译好的二进制拷过来（`--binary`）时**，必须确保目标机
有与编译机兼容的共享库（同一发行版/相近版本）；安装脚本会用 `ldd` 检查缺失的
soname 并提示安装对应运行期包。

编译期依赖：

```bash
sudo apt install \
  build-essential \
  cmake \
  pkg-config \
  libcurl4-openssl-dev \
  libsqlite3-dev \
  nlohmann-json3-dev
```

安装脚本会检测上述依赖，缺失时可用 `--install-deps` 自动安装（见第 15 节）。

## 5. 编译

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel
ctest --test-dir build --output-on-failure   # 运行全部测试（314 个用例）
```

产物为 `build/xui_traffic_reporter`，安装到系统后命令名是
`xui-traffic-reporter`。CMake 对 `SQLite::SQLite3` 已做跨版本兼容：CMake ≥ 3.19
使用现代的 `SQLite3::SQLite3` 目标，更老版本回退到 `SQLite::SQLite3`，不会出现
deprecated 目标警告。

**共享库 ABI 说明**：二进制动态链接系统的 libcurl / libsqlite3（第 4 节）。
因此请在**目标 Debian 发行版上编译**（或在同版本/兼容 ABI 的机器上编译后
`--binary` 部署），否则 `ldd` 会报 `not found` 或出现运行期符号错误。静态链接
libcurl/SQLite 不在本工程范围内（CLAUDE.md 4.1 指定使用系统包）。

## 6. 配置文件说明

默认路径 `/etc/xui-traffic-reporter/config.json`（安装脚本会从示例复制）。完整
示例见 `config/config.example.json`。JSON 不支持注释，下面按字段逐项说明。

| 字段 | 类型 | 默认 | 说明 |
|---|---|---|---|
| `timezone` | string | `Asia/Shanghai` | 报表时区。程序只支持固定偏移时区：`Asia/Shanghai`（UTC+8）、`UTC` / `Etc/UTC`。其它值会导致初始化失败（退出码 4），绝不静默回退到主机时区 |
| `database_path` | string | `/var/lib/xui-traffic-reporter/traffic.db` | SQLite 数据库路径；所在目录必须已存在且可写。打包的 stock systemd 单元仅允许写 `/var/lib/xui-traffic-reporter`；自定义路径须按下文创建目录并添加 `ReadWritePaths` override |
| `log_level` | string | `info` | `trace` / `debug` / `info` / `warn` / `error` |
| `telegram.bot_token` | string | — | **必填**。Bot Token |
| `telegram.chat_id` | string | — | **必填**。目标群组 Chat ID，形如 `-1001234567890` |
| `telegram.parse_mode` | string | `HTML` | 置为 `"None"` 可关闭 HTML 解析 |
| `telegram.message_max_chars` | int | `3800` | 每个分片上限（UTF-16 单位），最小 `100`；建议保持默认，保留安全余量 |
| `telegram.connect_timeout_seconds` | int | `10` | 连接超时，必须 > 0 |
| `telegram.request_timeout_seconds` | int | `30` | 请求超时，必须 > 0 |
| `telegram.retry_count` | int | `3` | 429/5xx 额外重试次数，≥ 0 |
| `servers[]` | array | — | **至少一台**。`id` 唯一、稳定、非空 |
| `servers[].id` | string | — | VPS 稳定标识（主键之一），不得为空 |
| `servers[].name` | string | 同 `id` | 日报显示名称 |
| `servers[].base_url` | string | — | **必填**。`http(s)://host[:port][/base-path/]`，允许末尾 `/` |
| `servers[].username` | string | — | **必填**。3X-UI 登录用户名 |
| `servers[].password` | string | — | **必填**。登录密码（明文存在配置文件中） |
| `servers[].verify_tls` | bool | `true` | 该台是否校验 TLS。默认开启；单台关闭见第 8 节 |
| `servers[].enabled` | bool | `true` | `false` 时跳过该台（不采集、不出现在失败摘要） |
| `servers[].connect_timeout_seconds` | int | `10` | 该台连接超时，> 0 |
| `servers[].request_timeout_seconds` | int | `30` | 该台请求超时，> 0 |
| `servers[].api.login_path` | string | `login` | 登录相对路径，允许按服务器覆盖 |
| `servers[].api.inbounds_path` | string | `panel/api/inbounds/list` | 入站列表相对路径，允许按服务器覆盖 |

程序会把每台的密码注册为日志脱敏秘密：即使意外出现也会被替换为 `***`。

## 7. base_url 与自定义 Web Base Path

3X-UI 面板通过 Nginx 反代时常常挂在子路径下。`base_url` 写法：

```json
{
  "id": "vps-hk-01",
  "base_url": "https://panel.example.com/3xui/",
  "username": "reporter",
  "password": "CHANGE_ME",
  "verify_tls": true
}
```

程序会把 `base_url` 与 `api.login_path` / `api.inbounds_path` 用单个 `/` 拼接并
规范化首尾斜杠，因此以下写法等价：

- `https://host/3xui/` + `login` → `https://host/3xui/login`
- `https://host/3xui` + `panel/api/inbounds/list` → `https://host/3xui/panel/api/inbounds/list`

若某台面板 API 路径与默认不同，用 `api` 覆盖：

```json
{
  "id": "vps-us-02",
  "base_url": "https://vps-us-02.example.com/custom-path/",
  "username": "reporter",
  "password": "CHANGE_ME",
  "verify_tls": true,
  "api": {
    "login_path": "login",
    "inbounds_path": "panel/api/inbounds/list"
  }
}
```

## 8. 自签名 / 过期证书：配置与风险

TLS 校验**默认开启**（`verify_tls` 默认 `true`），不允许全局无条件关闭。只有个别
面板使用自签名或已过期证书时，才在该台单独关闭：

```json
{
  "id": "vps-us-02",
  "base_url": "https://10.0.0.5:54321/",
  "username": "reporter",
  "password": "CHANGE_ME",
  "verify_tls": false
}
```

行为与风险：

- 启动日志会输出 `event=tls_verification_disabled` 警告（只含关闭校验的服务器
  数量，不含服务器名与任何凭据）。
- **风险**：关闭校验后无法确认对端身份，存在中间人（MITM）攻击风险，可能把
  用户名/密码/流量数据泄露给伪造方。仅应在内网受信环境使用，并尽快更换为合法
  证书后改回 `true`。
- 更稳妥的替代方案：把自签名证书加入系统信任库（`update-ca-certificates`），
  或使用 `verify_tls` 保持开启。

## 9. 获取 Telegram Bot Token 与群组 Chat ID

1. 在 Telegram 中向 **@BotFather** 发送 `/newbot`，按提示取名，得到形如
   `1234567890:AAxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx` 的 Bot Token。
2. 把该 Bot 添加到目标群组，并给予发送消息的权限（群组管理员）。
3. 获取群组 Chat ID：在群组里发一条消息，然后在命令行执行：

   ```bash
   curl -s "https://api.telegram.org/bot<BOT_TOKEN>/getUpdates" | jq
   ```

   读取 `result[].message.chat.id`，群组 id 通常以 `-100` 开头，例如
   `-1001234567890`。也可直接给 Bot 发私聊取私聊 id（不带 `-100`）。
4. 把 token 与 chat_id 写入配置文件。

**注意**：token 属于敏感凭据，任何 curl 命令里的 token 都只在本机出现；程序日志
永不记录 token（含 token 的 Telegram API URL 不会进入任何日志）。

## 10. 命令行接口与退出码

```bash
xui-traffic-reporter --config /etc/xui-traffic-reporter/config.json --run
```

| 模式 | 说明 |
|---|---|
| `--validate-config` | 只校验配置：不访问 3X-UI、不发送 Telegram、不写数据库 |
| `--collect-only` | 采集所有启用的 VPS 并打印脱敏摘要；不写数据库、不发送 |
| `--dry-run` | 采集并渲染完整日报预览；不写数据库、不发送（用于部署验证） |
| `--run` | 正式日报：创建/恢复当日运行 → 采集 → 保存快照 → 计算增量 → 渲染 → 发送未发送分片 |
| `--help` / `--version` | 帮助 / 版本 |

退出码（稳定契约，勿更改）：

| 码 | 含义 |
|---|---|
| `0` | 成功。`--validate-config` 通过；`--help`/`--version`；`--collect-only`/`--dry-run` 完成且无失败；正式 `--run` 全部采集成功且全部分片送达 |
| `2` | 用法错误（参数非法、模式冲突、需要 `--config` 而缺失） |
| `3` | 配置错误（文件不可读、JSON 非法、语义校验失败） |
| `4` | 初始化错误（数据库无法打开/初始化，或时区不受支持） |
| `5` | 日报已完整发送，但至少一台 VPS 采集失败（含“全部失败但失败摘要已发送”） |
| `6` | 有一个或多个消息分片未能送达 |

`--collect-only` / `--dry-run` 在存在失败 VPS 时也返回 `5`。退出码 `5`/`6`
都是真实失败信号，`systemctl status` 会如实显示 `failed`；但由于发送幂等，
systemd 不会因此陷入重复发送（第 15 节）。

## 11. 手动验证配置

不访问任何面板、不发送消息、不写数据库：

```bash
sudo -u xui-reporter /usr/local/bin/xui-traffic-reporter \
  --config /etc/xui-traffic-reporter/config.json \
  --validate-config
```

输出示例：

```text
config OK: 3 server(s), timezone Asia/Shanghai
```

若有 `verify_tls=false`，同时会有 WARN 日志。校验失败时退出码为 `3`，错误信息
只指出字段与服务器 id，不含任何值。

## 12. 执行 dry-run

采集真实面板并渲染日报预览，但不发送、不写数据库：

```bash
sudo -u xui-reporter /usr/local/bin/xui-traffic-reporter \
  --config /etc/xui-traffic-reporter/config.json \
  --dry-run
```

stdout 依次打印每个分片（`----- part 1/2 (xxxx 单位) -----` + 分片文本），最后
一行给出分片统计。全部成功退出 `0`；有失败 VPS 时退出 `5`。

`--collect-only` 只打印 `collect-only: N ok, M failed`，适合先确认“能不能登录并
取到数据”。

## 13. 首次运行与“无历史基线”

第一次 `--run` 时没有任何前一日快照，日报会照常发送**累计流量**，但日增量显示：

```text
日增：N/A（无历史基线）
```

程序绝不会把当天的累计值当作日增量。第二次（次日）运行有了前一日 08:00 快照，
才会显示真实增量。其它 `N/A` 原因及触发条件：

| 显示 | 触发条件 |
|---|---|
| `N/A（无历史基线）` | 完全没有更早的运行记录（首次运行） |
| `N/A（非连续基线）` | 存在更早运行，但没有恰好前一天的运行（比如某天没跑） |
| `N/A（昨日采集失败或缺少连续基线）` | 前一天有运行，但该台 VPS 前一天采集失败 |
| `N/A（新增实体，无历史基线）` | 前一天基线存在，但该入站/客户端是新增的 |
| `N/A（计数器回退）` | 当前累计值小于昨日值（禁止无符号下溢） |

当天采集成功后会保存当天快照，供下一天恢复正常计算。

## 14. 手动发送一次日报

正式流程（采集 + 落库 + 计算 + 发送）：

```bash
sudo systemctl start xui-traffic-reporter
```

或直接运行二进制：

```bash
sudo -u xui-reporter /usr/local/bin/xui-traffic-reporter \
  --config /etc/xui-traffic-reporter/config.json \
  --run
```

同一天重复执行是幂等的：已记录为 `sent` 且内容哈希一致的分片会被跳过，绝不
重复发送。数据库是判断依据（`telegram_deliveries`），不依赖进程锁。

## 15. systemd 安装与启动

用安装脚本（推荐）：

```bash
cd xui-traffic-reporter
sudo ./scripts/install.sh            # 可选：--install-deps / --binary <path>
```

脚本行为：

- 校验 root 与 systemd；
- 检查编译依赖（缺失时报错，加 `--install-deps` 自动 `apt-get install`）；
- 从源码 Release 构建（`--skip-build` 则要求已存在 `build/xui_traffic_reporter`，
  否则直接报错，不会偷偷重新构建；`--binary <path>` 安装现成二进制，且必须是通过
  `ldd` 的动态可执行 ELF——非 ELF 或缺失共享库都会报错）并安装到
  `/usr/local/bin/xui-traffic-reporter`；
- 创建系统用户 `xui-reporter`（`useradd --system`，无登录 shell）；
- 创建目录并设权限：
  - `/etc/xui-traffic-reporter`：`0750`，`root:xui-reporter`
  - `/var/lib/xui-traffic-reporter`：`0750`，`xui-reporter:xui-reporter`
- 配置文件：若已存在**绝不覆盖**；不存在则从示例复制，权限 `0600`、属主
  `xui-reporter`；
- 安装加固后的 service 与 timer 单元、`systemctl daemon-reload`，并在
  `systemd-analyze` 可用时只读校验单元与带时区日历表达式（systemd < 240 会得到
  明确警告与回退指引，见第 16 节）。

**新复制的示例配置不会启用 timer，也绝不触发正式 `--run`**。若安装前已存在
配置，脚本会仅在它无占位符、属主为 `xui-reporter`、权限严格为 `0600`、运行用户可
读取且 `--validate-config` 成功时自动执行 `systemctl enable --now`；其余情况保持
既有 timer 状态。无论哪种情况，均可显式执行：

```bash
sudo ./scripts/install.sh --enable-timer
```

`--enable-timer` 会依次：确认配置文件存在 → 检查配置中不含占位标记（`REPLACE_ME`、
`REPLACE_WITH_REAL_BOT_TOKEN`、`REPLACE_WITH_REAL_CHAT_ID`、
`REPLACE_WITH_REAL_PASSWORD` 等任何 `REPLACE_WITH_REAL_*`、`CHANGE_ME`、
`example.com` / `example.org`）→ 检查配置属主为 `xui-reporter` 且权限**恰好为
`0600`**（任何组/其它位权限都拒绝）→ 以 `xui-reporter` 身份实际运行
`--validate-config`（同时验证运行用户能读到配置）→ 全部通过后才
`systemctl enable --now xui-traffic-reporter.timer`。任一检查失败都拒绝启用。
已有配置的自动启用采用同一套严格校验；`--enable-timer` 可用于在修复配置后显式
重新尝试。

`--purge-data` 只在配合 `--uninstall` 时有效，单独使用会被拒绝。

手动安装（不跑脚本时），按安全顺序执行，**配置未就绪前绝不启用 timer**：

```bash
# 1) 安装二进制与系统用户
sudo install -m 0755 build/xui_traffic_reporter /usr/local/bin/xui-traffic-reporter
sudo useradd --system --no-create-home --shell /usr/sbin/nologin xui-reporter

# 2) 创建目录
sudo install -d -o root -g xui-reporter -m 0750 /etc/xui-traffic-reporter
sudo install -d -o xui-reporter -g xui-reporter -m 0750 /var/lib/xui-traffic-reporter

# 3) 创建配置文件（首次从示例复制，然后编辑填入真实凭据）
sudo install -o xui-reporter -g xui-reporter -m 0600 \
  config/config.example.json /etc/xui-traffic-reporter/config.json
sudoedit /etc/xui-traffic-reporter/config.json      # 填写 bot_token / chat_id / 各台密码

# 4) 确认属主与权限
sudo chown xui-reporter:xui-reporter /etc/xui-traffic-reporter/config.json
sudo chmod 600 /etc/xui-traffic-reporter/config.json

# 5) 以运行用户身份校验配置（未通过则到此为止，不要启用 timer）
sudo -u xui-reporter /usr/local/bin/xui-traffic-reporter \
  --config /etc/xui-traffic-reporter/config.json --validate-config

# 6) 安装单元并 daemon-reload
sudo install -o root -g root -m 0644 packaging/systemd/xui-traffic-reporter.service /etc/systemd/system/
sudo install -o root -g root -m 0644 packaging/systemd/xui-traffic-reporter.timer    /etc/systemd/system/
sudo systemctl daemon-reload

# 7) 校验通过后再启用定时器
sudo systemctl enable --now xui-traffic-reporter.timer
```

单元文件见 `packaging/systemd/`：

- `xui-traffic-reporter.service`：`Type=oneshot`，`User=xui-reporter`，
  `NoNewPrivileges`、`ProtectSystem=strict`、`ProtectHome`、`PrivateTmp`、
  `ReadWritePaths=/var/lib/xui-traffic-reporter`；日志走 stdout/stderr →
  journald。不设 `Restart=`：失败重跑由数据库幂等保证，避免 systemd 反复触发。该
  stock 单元不允许任意 `database_path` 写入。
- `xui-traffic-reporter.timer`：
  `OnCalendar=*-*-* 08:00:00 Asia/Shanghai`，`Persistent=true`
  （08:00 关机则开机补跑），`RandomizedDelaySec=0`（避免随机抖动让统计时间
  偏离 08:00）。

## 16. 查看 Timer 状态

```bash
systemctl list-timers
systemctl status xui-traffic-reporter.timer
```

预期显示下一次触发时间为下一个 Asia/Shanghai 08:00。带时区的日历表达式需要
systemd ≥ 240，先在目标机确认：

```bash
systemd --version
systemd-analyze calendar '*-*-* 08:00:00 Asia/Shanghai'
```

如果 `systemd-analyze calendar` 报错或 timer 加载失败（说明 systemd < 240），
使用兼容方案——**显式**把主机时区设为 Asia/Shanghai，并把日历表达式改为不带时区
的写法：

```bash
sudo timedatectl set-timezone Asia/Shanghai
```

然后把 `packaging/systemd/xui-traffic-reporter.timer` 中的
`OnCalendar=*-*-* 08:00:00 Asia/Shanghai` 改为不带时区的
`OnCalendar=*-*-* 08:00:00`。可选地，在 service 单元中加
`Environment=TZ=Asia/Shanghai`，让服务进程的本地时间也显式为北京时间。之后：

```bash
sudo systemctl daemon-reload
sudo systemctl restart xui-traffic-reporter.timer
```

此时 08:00 本地时间即北京时间，**主机时区是显式设定**，不是默默依赖主机本地时区
（这是有意的兼容方案：老 systemd 无法解析时区化 `OnCalendar`）。

## 17. 查看日志

```bash
journalctl -u xui-traffic-reporter.service
journalctl -u xui-traffic-reporter.service --since today
journalctl -u xui-traffic-reporter.service -f      # 实时跟随
```

日志格式：`时间 级别 模块 事件`，例如：

```text
INFO  three_xui  server=vps-hk-01 event=login_started
INFO  three_xui  server=vps-hk-01 event=collection_succeeded inbounds=4 clients=8
WARN  three_xui  server=vps-us-02 event=tls_verification_disabled
ERROR three_xui  server=vps-us-02 event=login_failed http_status=401
INFO  orchestrator event=delivery_sent part=1/2 message_id=42
```

日志只含服务器 id、阶段、HTTP 状态、错误类别；密码、Bot Token、Cookie、含
token 的 URL、完整请求体都不会出现。

## 18. SQLite 数据位置与备份

数据库默认位于 `/var/lib/xui-traffic-reporter/traffic.db`（路径由配置
`database_path` 决定）。程序使用 WAL 模式，同目录还会有 `traffic.db-wal` 与
`traffic.db-shm`。CLI 支持自定义绝对路径；但因为 stock service 使用
`ProtectSystem=strict` 和 `ReadWritePaths=/var/lib/xui-traffic-reporter`，自定义路径
在 service 中须显式创建、授权并扩展 sandbox：

```bash
sudo install -d -o xui-reporter -g xui-reporter -m 0750 /srv/xui-traffic-db
sudo systemctl edit xui-traffic-reporter.service
# 在编辑器中写入：
# [Service]
# ReadWritePaths=/var/lib/xui-traffic-reporter /srv/xui-traffic-db
sudo systemctl daemon-reload
sudo -u xui-reporter /usr/local/bin/xui-traffic-reporter \
  --config /etc/xui-traffic-reporter/config.json --validate-config
```

然后将 `database_path` 改为 `/srv/xui-traffic-db/traffic.db`。未添加 override 时，该
自定义路径在 stock service 下会因 sandbox 拒绝写入。

表：

- `schema_version`：数据库结构版本（当前 `1`）。
- `report_runs`：每次日报运行（`report_date` 唯一，状态 `running`/`completed`/
  `failed`）。
- `server_run_status`：每台 VPS 的采集状态与脱敏错误。
- `traffic_snapshots`：每日 08:00 快照（`entity_type` 为 `inbound`/`client`；
  字节数以十进制 TEXT 存储，支持完整 uint64 范围）。
- `telegram_deliveries`：分片发送状态（`pending`/`sending`/`sent`/`failed`）。

迁移脚本 `migrations/001_initial.sql` 是程序内嵌 schema 的忠实副本，仅供查阅
与人工恢复，正常无需手动执行（程序首次打开数据库时自动建表）。

备份推荐用 SQLite 官方 `.backup` 命令（在线备份 API，WAL 模式下也是**一致性**
快照，无需停机）：

```bash
sudo mkdir -p /backup
sudo sqlite3 /var/lib/xui-traffic-reporter/traffic.db \
  ".backup '/backup/traffic-$(date +%F).db'"
```

离线备份（需要确保没有任何写入时）按以下顺序，**最后必须恢复 timer 状态**：

```bash
# 1) 记录 timer 是否已启用（最后要恢复原状）
IS_ENABLED=$(systemctl is-enabled xui-traffic-reporter.timer 2>/dev/null || echo disabled)

# 2) 暂停定时触发与服务，确认没有进程在写库
sudo systemctl stop xui-traffic-reporter.service
if [ "$IS_ENABLED" = "enabled" ]; then sudo systemctl disable --now xui-traffic-reporter.timer; fi
pgrep -af xui-traffic-reporter || echo "no xui-traffic-reporter process"

# 3) 复制数据库文件；-wal / -shm 若存在则分别复制（WAL 恢复时可能仍需要它们）
sudo mkdir -p /backup
sudo cp -a /var/lib/xui-traffic-reporter/traffic.db /backup/
[ -f /var/lib/xui-traffic-reporter/traffic.db-wal ] && \
  sudo cp -a /var/lib/xui-traffic-reporter/traffic.db-wal /backup/
[ -f /var/lib/xui-traffic-reporter/traffic.db-shm ] && \
  sudo cp -a /var/lib/xui-traffic-reporter/traffic.db-shm /backup/

# 4) 恢复 timer 状态：原来启用就重新启用并触发一次；原来禁用就保持禁用，
#    服务保持停止，由你决定何时按第 15 节恢复（不要擅自启动）。
if [ "$IS_ENABLED" = "enabled" ]; then
  sudo systemctl enable --now xui-traffic-reporter.timer
  sudo systemctl start xui-traffic-reporter.service   # 备份期间停掉了，补一次运行（幂等）
else
  echo "timer 备份前是禁用状态：保持禁用，服务保持停止。"
  echo "如需恢复请手动执行: sudo systemctl enable --now xui-traffic-reporter.timer"
fi
```

> `--shm` 文件仅在数据库**打开期间**存在；若它已不存在则不需要复制（上一步的
> `[ -f ]` 守卫会跳过）。在线 `.backup` 得到的是单一数据库文件，最容易管理。

恢复：停止服务，用备份文件替换数据库文件（离线方式备份时连同 `-wal` 一起放回），
再启动。恢复前先备份当前数据库。

## 19. VPS 采集失败后的行为

- 单台失败不影响其它 VPS：其余成功 VPS 正常采集、落库、发送。
- 失败的 VPS：不生成当天快照；数据库保留历史快照，不删除、不覆盖上次成功数据。
- 日报仍发送，失败 VPS 出现在失败摘要中，例如：

  ```text
  失败节点：
  - vps-us-02：登录失败（HTTP 401）
  ```

- 错误信息脱敏：不含 URL 中的凭据、密码、Cookie、Token。
- 当天失败不会污染前一天的成功基线；次日该 VPS 恢复正常后，日增量可能显示
  `N/A（昨日采集失败或缺少连续基线）`，直到重新形成连续基线。
- 全部 VPS 都失败时仍会尝试发送失败摘要；最终退出码由发送结果决定（发送成功
  但采集全败 → `5`；发送失败 → `6`）。

## 20. Telegram 消息过长时的拆分规则

- 每个分片上限 `telegram.message_max_chars`（默认 3800，UTF-16 单位）。
- 拆分优先级：先整台 VPS → 单台放不下再按入站拆 → 入站还放不下按客户端拆 →
  单个块仍放不下才做 UTF-8/HTML 实体安全截断。
- 分片绝不在 UTF-8 多字节字符中间截断，也绝不在 HTML 实体中间截断。
- 每个分片自带上下文行，例如：

  ```text
  📊 2026-08-10 08:00 · 香港-01 · 分片 1/2
  ```

- 单台 VPS 失败只影响该台自身内容，不会因拆分问题取消整份日报。

## 21. 发送状态为 sending 的处理（人工恢复）

`telegram_deliveries.status = 'sending'` 表示分片在**发送前**已落库，但进程在
Telegram 确认前后中断，远端是否已收到消息**未知**。程序对此持保守策略：重新运行
`--run` 时会检测到 `sending` 分片并拒绝自动重发（零发送、退出码 `6`），避免同一
消息发两次。此时需要人工核对并决定。

恢复步骤：

1. 查看日志，定位 run 与分片：

   ```bash
   journalctl -u xui-traffic-reporter.service -n 50
   ```

2. 列出所有 `sending` 分片：

   ```bash
   sudo sqlite3 /var/lib/xui-traffic-reporter/traffic.db \
     "SELECT run_id, part_index, part_count, substr(content_hash,1,8), status, attempt_count
      FROM telegram_deliveries WHERE status='sending';"
   ```

3. 去 Telegram 群核对：该分片内容是否已经存在？
   - **已在群中** → 标记为已发送（把真实 message_id 填入；若不知可先填占位
     整数，或只置 `sent` 保留原 message_id）：

     ```bash
     sudo sqlite3 /var/lib/xui-traffic-reporter/traffic.db \
       "UPDATE telegram_deliveries SET status='sent', telegram_message_id=<ID>
        WHERE run_id=<RUN> AND part_index=<PART>;"
     ```

   - **不在群中** → 重置为 `failed`（definite 拒绝语义，允许下次重发）：

     ```bash
     sudo sqlite3 /var/lib/xui-traffic-reporter/traffic.db \
       "UPDATE telegram_deliveries SET status='failed', last_error='operator reset after chat check'
        WHERE run_id=<RUN> AND part_index=<PART>;"
     ```

4. 重新触发发送：

   ```bash
   sudo systemctl start xui-traffic-reporter
   ```

**重要**：修改数据库前先备份（第 18 节）。只有当 `sending` 分片的内容哈希与
`--dry-run` 渲染出的当前内容一致时才可重置；若报告内容已变化（
`delivery_content_diverged` / `delivery_layout_diverged` 日志），说明已发送内容
与新内容不一致，此时不要盲目重置，先判断是否需要删除整批 delivery 记录（备份后
操作）以允许全新发送。这是有意的保守设计：宁可人工介入，也不自动产生重复或错位
的消息。

## 22. 常见错误排查

**登录失败（HTTP 401/403）**：用户名/密码错误、面板关闭远程登录、Base Path
不对。查看 `journalctl -u xui-traffic-reporter -n 50` 中
`event=login_failed http_status=401`。用 `--dry-run` 单独验证该台。

**API 404**：`inbounds_path` 与面板版本/路由不符。用浏览器 F12 或 curl 确认面板
实际 API 路径，用 `servers[].api` 覆盖；确认 `base_url` 的 Base Path 正确。

**自签名证书 / TLS 失败（tls_error）**：面板使用自签名或过期证书。优先把证书加入
系统信任库；确实需要时才对该台设 `verify_tls:false`（第 8 节，注意风险）。

**Telegram 群组权限**：Bot 未加入群、群设置拒绝 Bot 发消息。把 Bot 添加进群并
设为管理员或允许发消息。日志会出现 `event=send_rejected` 或 `telegram_error`。

**Chat ID 错误**：`send_rejected category=telegram_error`，或 Telegram 返回
`Bad Request: chat not found`。用 getUpdates 重新确认 chat.id。

**数据库权限错误**：`database: cannot open ...`，退出码 `4`。确认
`/var/lib/xui-traffic-reporter` 属主为 `xui-reporter`、权限 `0750`，且
`database_path` 指向该目录下可写文件。可执行：

```bash
sudo chown -R xui-reporter:xui-reporter /var/lib/xui-traffic-reporter
sudo chmod 0750 /var/lib/xui-traffic-reporter
```

**systemd 时区问题**：`systemctl status xui-traffic-reporter.timer` 加载失败，
先用 `systemd --version` / `systemd-analyze calendar '*-*-* 08:00:00 Asia/Shanghai'`
确认 systemd ≥ 240；不满足时按第 16 节的显式兼容方案（`timedatectl set-timezone`
+ 不带时区的 `OnCalendar`，可选 `Environment=TZ=Asia/Shanghai`）。

**退出码 6 且日志含 `delivery_ambiguous`**：见第 21 节人工恢复。

## 23. 升级

```bash
# 1) 拉取新版本并重新构建
cd xui-traffic-reporter
git pull
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel
ctest --test-dir build --output-on-failure
# 2) 重新安装（不会覆盖现有配置与数据）
sudo ./scripts/install.sh
# 3) 检查 timer 仍启用
systemctl list-timers xui-traffic-reporter.timer
```

退出码与 CLI 是稳定契约，跨版本不会变化；数据库 schema 有独立版本管理
（`schema_version`），升级后首次运行会自动处理不兼容结构（高于支持版本时会
明确报错而非破坏数据）。

## 24. 卸载

```bash
sudo ./scripts/install.sh --uninstall
```

- 停用并禁用 timer、删除两个 unit、`daemon-reload`、删除
  `/usr/local/bin/xui-traffic-reporter`。
- **保留** `/etc/xui-traffic-reporter/config.json` 与
  `/var/lib/xui-traffic-reporter/` 数据。
- 加 `--purge-data` 可再删除数据目录（会二次确认，仍保留配置文件与用户）。
- 如需彻底清理用户：

  ```bash
  sudo userdel xui-reporter   # 先备份/确认不再需要数据
  ```

## 25. 安全说明

- 配置文件含明文密码与 Bot Token，权限必须为 `0600`、属主 `xui-reporter`
  （安装脚本默认如此；`chmod 600 /etc/xui-traffic-reporter/config.json`）。
- 配置目录仅 root 与运行用户可访问（`0750 root:xui-reporter`）。
- 程序以独立低权限用户 `xui-reporter` 运行，配合 `NoNewPrivileges`、
  `ProtectSystem=strict`、`ProtectHome`、`PrivateTmp`，仅可写数据库目录。
- TLS 校验默认开启；只有单台明确配置才关闭（第 8 节）。
- 所有 SQL 使用 prepared statements，不拼接 SQL。
- 所有日志脱敏：密码、Token、Cookie、含 token 的 URL 永不出现；来自 3X-UI 的
  remark、email 等文本按不可信输入处理（HTML 转义）。
- HTTP 响应大小有限（默认上限 16 MiB），超时与重试次数全部有限。
- 不使用 `system()`/`popen()` 调用外部 curl。
- 示例配置、测试 fixture 中不含任何真实凭据/域名/Chat ID。

## 26. 验证边界

已通过自动化测试（CTest，新增 SHA-256、业务未授权重登与失败/待发送布局恢复场景）验证的部分，不需要真实环境：

- 配置解析与校验（默认值、重复 id、URL、超时、最小分片上限）；
- 3X-UI JSON 兼容解析（fixtures：标准/变体/畸形 `settings`、缺 `total`、
  `clientStats` 缺失、空入站、类型错误）；
- 增量计算（正常/0/无基线/新实体/回退/昨日失败/大整数）；
- SQLite（建库、幂等、事务回滚、失败不覆盖、发送幂等）；
- 报表格式与拆分（HTML 转义、UTF-8 安全、VPS/入站/客户端拆分、分片上限）；
- Telegram 响应解析与确定性分类（ok=false、缺 message_id、非 JSON 等）；
- 命令行与编排（各模式、退出码、dry-run/collect-only 无副作用、同日重跑幂等、
  `sending` 歧义零发送、内容/布局分歧拒绝发送）。
- 安装脚本纯函数自检（`bash scripts/install.sh --self-test`：占位标记识别含
  `REPLACE_WITH_REAL_PASSWORD`、从 `config.example.json` 枚举所有
  `REPLACE_`/`CHANGE_` 标记并逐一断言被模式覆盖、保留 TLD 拒绝、0600/属主权限
  谓词、干净配置不误报），可无 root 运行、不改主机。

需要部署者用真实凭据做最终联调的部分：

- 真实 3X-UI 登录与采集（`--validate-config` → `--collect-only` → `--dry-run`）；
- 真实 Telegram 发送（首次 `--run`，确认群内收到日报且只发一次）；
- 在目标 Debian 上确认 systemd ≥ 240（第 16 节），必要时执行显式时区兼容方案；
- `--binary` 部署时确认目标机共享库可用（安装脚本 `ldd` 检查，第 4 节）。

两者均在本地自动化测试中以 mock HTTP server / 注入 seam 覆盖，但真实网络、
真实面板版本差异、真实群组权限只能由你在目标 VPS 上验证。
