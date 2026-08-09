# CLAUDE.md

## 1. 项目角色与执行原则

你是一名资深 C++ 后端工程师兼技术产品经理,每次回答前,请称呼我妹妹。请在当前仓库中设计并实现一个可直接部署到 Debian VPS 的生产级项目。

项目目标：

> 每天北京时间 08:00，由中心 VPS 远程访问约 10 台 3X-UI 面板，采集 VPS、入站和客户端三级流量数据，通过 Telegram Bot 发送到指定群组。

必须交付可编译、可运行、可部署的完整项目，而不是伪代码或仅有架构说明。

执行原则：

1. 优先保证数据口径正确、失败隔离和长期稳定运行。
2. 使用现代 C++ 完成核心程序。
3. 不引入不必要的服务或复杂框架。
4. 不将密码、Bot Token 等秘密写入源码或日志。
5. 对不确定的 3X-UI API 字段采用兼容解析，不要假设所有面板版本完全一致。
6. 开始修改前先检查仓库现状；如果仓库为空，则创建完整工程。
7. 完成后必须实际执行编译和测试，并修复发现的问题。
8. 除非遇到无法自行判断的阻塞问题，否则不要反复询问用户，按本文档要求直接实施。

---

## 2. 已确认的业务背景

### 2.1 部署规模

- 中心统计程序部署在一台 Debian VPS。
- 首期接入约 10 台远程 VPS。
- 每台 VPS：
  - 运行官方 `MHSanaei/3x-ui`；
  - 大约有 3～4 个入站；
  - 每个入站大约有 2 个客户端。
- 各 VPS 的 3X-UI 版本可能不完全一致，但整体接近较新版本。
- 通过 3X-UI HTTP API 远程采集，不在被监控 VPS 上安装 Agent。

### 2.2 认证和网络

- 3X-UI 使用普通用户名和密码登录。
- 没有 2FA、验证码、Cloudflare Access 等额外认证。
- 面板可能有自定义 Web Base Path。
- 部分面板使用已经过期的自签名 HTTPS 证书。
- 配置文件必须允许为每台 VPS 单独设置：

```json
{
  "base_url": "https://example.com/custom-path/",
  "verify_tls": false
}
```

- 当 `verify_tls=false` 时允许跳过证书和主机名校验，但必须：
  - 在启动日志中输出清晰警告；
  - 不输出用户名、密码或 Cookie；
  - 在 README 中说明中间人攻击风险；
  - 默认值仍然必须是 `true`。

### 2.3 日报时间与统计口径

- 使用时区：`Asia/Shanghai`。
- 每天北京时间 08:00 执行。
- 日报同时显示：
  1. 当前累计流量；
  2. 上一个统计周期的流量增量。
- 正常的日增量周期为：

```text
前一日 08:00 ～ 当日 08:00
```

- 第一次运行时没有昨日基线：
  - 仍发送累计流量；
  - 日增量显示 `N/A（无历史基线）`；
  - 禁止把当前累计值误当作日增量。
- 已启用但当日流量增量为 0 的客户端也必须展示。
- 用户确认正常情况下不会重置、删除并重建客户端，但程序仍需防御负数增量。

### 2.4 展示层级

日报必须按照以下层级展示：

```text
VPS
└── 入站
    └── 客户端
```

每一级尽可能显示：

- 名称或标识；
- 状态：启用/停用；
- 累计上行；
- 累计下行；
- 累计总流量；
- 当日新增上行；
- 当日新增下行；
- 当日新增总流量。

客户端使用 3X-UI 中唯一且长期稳定的 `email` 或备注名作为跨天匹配标识。

实体匹配键建议：

```text
VPS：配置中的稳定 vps_id
入站：vps_id + inbound_id
客户端：vps_id + inbound_id + client_email
```

不要仅使用显示名称作为数据库主键。

### 2.5 Telegram

- 使用 Telegram Bot API。
- 发送到一个已经配置好 `chat_id` 的群组。
- 首期不需要 Bot 指令或交互式查询。
- 每天仅主动发送定时日报。
- 消息超过 Telegram 单条消息限制时：
  1. 优先按照 VPS 拆分；
  2. 如果单个 VPS 内容仍过长，则继续按照入站拆分；
  3. 不得在 UTF-8 多字节字符中间截断；
  4. 建议每条消息控制在 3800 字符以内，保留安全余量。
- 推荐使用 Telegram HTML parse mode，并正确转义：
  - `&`
  - `<`
  - `>`
  - 引号等可能影响格式的内容。
- 禁止因单个 VPS 失败而取消整份日报。

---

## 3. 核心功能要求

## 3.1 配置加载

使用本地 JSON 配置文件，例如：

```text
/etc/xui-traffic-reporter/config.json
```

建议格式：

```json
{
  "timezone": "Asia/Shanghai",
  "database_path": "/var/lib/xui-traffic-reporter/traffic.db",
  "log_level": "info",
  "telegram": {
    "bot_token": "REPLACE_ME",
    "chat_id": "-1001234567890",
    "parse_mode": "HTML",
    "message_max_chars": 3800,
    "connect_timeout_seconds": 10,
    "request_timeout_seconds": 30,
    "retry_count": 3
  },
  "servers": [
    {
      "id": "vps-hk-01",
      "name": "香港-01",
      "base_url": "https://example.com/custom-path/",
      "username": "reporter",
      "password": "REPLACE_ME",
      "verify_tls": false,
      "enabled": true,
      "connect_timeout_seconds": 10,
      "request_timeout_seconds": 30,
      "api": {
        "login_path": "login",
        "inbounds_path": "panel/api/inbounds/list"
      }
    }
  ]
}
```

要求：

1. `servers[].id` 必须唯一、稳定且不可为空。
2. `base_url` 必须正确处理末尾 `/`。
3. API 路径必须允许按服务器覆盖，以应对 3X-UI 版本或自定义路径差异。
4. 配置错误时输出明确但不泄密的错误信息，并以非零状态退出。
5. 配置文件中包含明文密码和 Bot Token，因此部署时权限必须设置为：

```bash
chmod 600 /etc/xui-traffic-reporter/config.json
```

6. systemd 服务使用独立低权限用户运行。
7. 不要在日志中打印完整配置文件。

---

## 3.2 3X-UI 登录与 API 访问

优先兼容官方 `MHSanaei/3x-ui` 常见 API：

```text
POST {base_url}/login
GET  {base_url}/panel/api/inbounds/list
```

登录通常使用：

```text
Content-Type: application/x-www-form-urlencoded
username=...
password=...
```

必须使用 libcurl Cookie Engine 保存登录 Session Cookie，并在后续请求中复用。

实现要求：

1. 将 API 访问封装为独立客户端类，例如：

```cpp
class ThreeXuiClient;
```

2. 每台 VPS 使用独立 Cookie Session，不得交叉复用。
3. 支持：
   - HTTP 和 HTTPS；
   - 自定义 Base Path；
   - 每台服务器独立 TLS 校验设置；
   - 连接超时；
   - 请求超时；
   - 有限次数重试；
   - HTTP 状态码检查；
   - JSON 业务状态检查。
4. 登录失败、Cookie 失效、接口返回未授权时：
   - 尝试重新登录一次；
   - 仍失败则标记该 VPS 采集失败。
5. 不要无限重试。
6. 不允许使用 shell 调用 `curl`，必须直接使用 libcurl。
7. 日志可以记录：
   - VPS ID；
   - 请求阶段；
   - HTTP 状态；
   - 错误类型。
8. 日志禁止记录：
   - 密码；
   - Bot Token；
   - Cookie；
   - 完整认证请求体。

---

## 3.3 多版本响应兼容

3X-UI 版本不完全统一，因此不要将解析逻辑写死在网络请求代码中。

建议分层：

```text
HTTP Client
    ↓
Raw JSON Response
    ↓
3X-UI Response Adapter / Normalizer
    ↓
统一领域模型
```

统一模型示例：

```cpp
struct TrafficCounter {
    std::uint64_t up = 0;
    std::uint64_t down = 0;
    std::uint64_t total = 0;
};

struct ClientTraffic {
    std::string email;
    bool enabled = true;
    TrafficCounter traffic;
};

struct InboundTraffic {
    std::int64_t inbound_id = 0;
    std::string remark;
    std::string protocol;
    bool enabled = true;
    TrafficCounter traffic;
    std::vector<ClientTraffic> clients;
};

struct ServerTraffic {
    std::string server_id;
    std::string server_name;
    std::vector<InboundTraffic> inbounds;
};
```

兼容策略：

1. 常见响应可能使用：

```json
{
  "success": true,
  "msg": "",
  "obj": []
}
```

2. 入站累计值可能位于：
   - `up`
   - `down`
   - `total`
3. 客户端统计可能位于：
   - `clientStats`
4. 客户端定义可能位于入站 `settings` 字段中，且 `settings` 自身可能是 JSON 字符串。
5. 必须将 `settings.clients` 与 `clientStats` 按 `email` 合并：
   - 即使客户端没有 `clientStats`；
   - 只要它存在于配置中，也应进入结果；
   - 没有统计值时按 0 处理；
   - 这样可以展示已启用但流量为 0 的客户端。
6. `settings` 解析失败时：
   - 不应导致整个 VPS 数据丢失；
   - 记录警告；
   - 尽量继续展示入站及可获得的 `clientStats`。
7. 如果 `total` 缺失，则使用安全加法计算：

```text
total = up + down
```

8. 必须检查整数类型和溢出。
9. 流量计数使用无符号 64 位整数。
10. 不要将字节数先转换成浮点数后再存数据库。
11. 未识别的额外字段应忽略，不应导致解析失败。

---

## 3.4 SQLite 快照存储

使用 SQLite3 保存每日快照、执行结果和 Telegram 发送状态。

数据库必须支持：

- 首次自动初始化；
- Schema 版本管理；
- 事务；
- 唯一约束；
- 防止同一天重复执行产生错误基线；
- 保存每台 VPS 的独立采集状态。

建议至少包含以下逻辑表：

### `schema_version`

保存数据库结构版本。

### `report_runs`

建议字段：

- `id`
- `report_date`
- `scheduled_at`
- `started_at`
- `finished_at`
- `timezone`
- `status`
- `created_at`

其中：

```text
report_date = 北京时间执行日期
```

同一 `report_date` 原则上只能有一个有效日报运行记录。

### `server_run_status`

建议字段：

- `run_id`
- `server_id`
- `success`
- `error_category`
- `error_message`
- `collected_at`

### `traffic_snapshots`

建议字段：

- `run_id`
- `server_id`
- `entity_type`
- `inbound_id`
- `client_email`
- `display_name`
- `enabled`
- `up_bytes`
- `down_bytes`
- `total_bytes`

其中 `entity_type` 至少支持：

```text
inbound
client
```

也可以增加 `server`，但服务器合计可从入站汇总时，不应重复计算。

### `telegram_deliveries`

用于防止 systemd 重试时重复发送已经成功的分片，建议字段：

- `run_id`
- `part_index`
- `part_count`
- `content_hash`
- `status`
- `telegram_message_id`
- `attempt_count`
- `last_error`
- `sent_at`

数据库操作要求：

1. 使用 prepared statements。
2. 使用事务写入一次采集的快照。
3. 开启合理的 SQLite 配置，例如：
   - foreign keys；
   - busy timeout；
   - WAL 模式可按实际情况启用。
4. 不拼接未经转义的 SQL。
5. 数据库错误不得静默忽略。

---

## 3.5 日增量计算规则

累计流量来自当天 08:00 的当前快照。

日增量计算：

```text
delta = 当前 08:00 累计值 - 前一天 08:00 累计值
```

必须满足以下规则：

### 正常情况

如果前一天同一实体存在成功快照：

```text
delta_up = current_up - previous_up
delta_down = current_down - previous_down
delta_total = current_total - previous_total
```

### 第一次运行

如果没有前一天基线：

```text
日增量 = N/A（无历史基线）
```

### 新增客户端或新增入站

如果当前存在，但前一天不存在：

```text
日增量 = N/A（新增实体，无历史基线）
```

不要把累计值当作当天新增值。

### 计数器回退

如果任意当前累计值小于昨日值：

```text
日增量 = N/A（计数器回退）
```

同时记录 warning，不允许使用无符号减法产生下溢。

### 前一天 VPS 采集失败

如果没有恰好对应“前一天 08:00”的有效快照：

```text
日增量 = N/A（昨日采集失败或缺少连续基线）
```

不要拿更早的快照计算后却标记为“昨日新增”。

当天采集成功后，仍保存当前快照，供下一天恢复正常计算。

### 当天 VPS 采集失败

- 不生成该 VPS 的新流量快照；
- 保留数据库中的历史快照；
- 不删除或覆盖上一次成功数据；
- 日报继续发送其他成功 VPS；
- 在失败摘要中列出该 VPS 和脱敏错误原因。

---

## 3.6 流量格式化

数据库和计算层统一使用字节。

展示层使用 IEC 单位：

```text
B
KiB
MiB
GiB
TiB
PiB
```

格式示例：

```text
0 B
850.00 MiB
12.34 GiB
1.02 TiB
```

要求：

1. 小于 1024 B 时显示整数。
2. 其他单位默认保留两位小数。
3. 不使用模糊的 `GB` 表示 `GiB`。
4. 原始字节值不得因格式化丢失。
5. 汇总必须使用整数相加，并检查溢出。

---

## 3.7 Telegram 日报格式

使用简洁、适合移动端阅读的格式。

建议每个 VPS 独立形成一个逻辑消息块：

```text
📊 3X-UI 流量日报
统计时间：2026-01-10 08:00 CST
周期：2026-01-09 08:00 ～ 2026-01-10 08:00

🖥 香港-01
状态：采集成功
累计：↑ 120.00 GiB  ↓ 350.00 GiB  ∑ 470.00 GiB
日增：↑ 2.10 GiB    ↓ 8.20 GiB    ∑ 10.30 GiB

├─ 入站：HK-VLESS
│  状态：启用
│  累计：↑ 60.00 GiB / ↓ 180.00 GiB / ∑ 240.00 GiB
│  日增：↑ 1.00 GiB / ↓ 4.00 GiB / ∑ 5.00 GiB
│
│  ├─ alice@example
│  │  状态：启用
│  │  累计：↑ 20.00 GiB / ↓ 80.00 GiB / ∑ 100.00 GiB
│  │  日增：↑ 0 B / ↓ 0 B / ∑ 0 B
│  │
│  └─ bob@example
│     状态：启用
│     累计：↑ 40.00 GiB / ↓ 100.00 GiB / ∑ 140.00 GiB
│     日增：N/A（无历史基线）
```

最终增加总体摘要：

```text
✅ 成功：9
❌ 失败：1

失败节点：
- vps-us-02：登录失败（HTTP 401）
```

要求：

1. 累计和日增必须明确区分。
2. 上行、下行、总量使用一致标识。
3. 已启用但日增为 0 的客户端仍显示。
4. 不要把失败 VPS 的旧数据伪装成当前数据。
5. 错误信息必须脱敏：
   - 不含 URL 中可能存在的凭证；
   - 不含密码；
   - 不含 Cookie；
   - 不含 Bot Token。
6. 如果某个入站没有 remark，可回退为：

```text
Inbound #123
```

7. 客户端没有 email 时，可使用稳定的可识别回退值，但要记录数据质量警告。
8. 消息拆分后，每个分片应包含简短上下文，如日期、VPS 名称、分片序号。
9. Telegram API 返回业务错误时，即使 HTTP 为 200，也必须判定发送失败。
10. 解析 Telegram 返回的 `ok`、`description` 和 `result.message_id`。

---

## 3.8 部分失败与错误分类

单个 VPS 失败不得阻塞其他 VPS。

建议错误分类：

```text
config_error
dns_error
connect_error
timeout
tls_error
login_failed
http_error
unauthorized
api_error
json_parse_error
schema_error
database_error
telegram_error
unknown_error
```

日报只展示适合用户阅读的简短错误。

详细错误写入日志，但必须脱敏。

进程退出码建议：

- 全部采集和发送成功：`0`
- 部分 VPS 失败，但日报已成功发送：可返回专用非零码或 `0`，需在 README 中明确
- Telegram 最终发送失败：非零
- 配置或数据库初始化失败：非零
- 所有 VPS 都采集失败：仍应尝试发送失败摘要；最终根据发送结果返回明确状态码

应避免 systemd 因“部分 VPS 失败但日报已经发送”而持续重复发送同一日报。推荐依靠数据库中的 delivery 状态实现幂等。

---

## 4. 技术约束

### 4.1 技术栈

使用：

- C++20；
- CMake；
- libcurl；
- SQLite3；
- nlohmann/json；
- systemd service；
- systemd timer。

尽量使用 Debian 官方仓库可安装的依赖：

```bash
apt install \
  build-essential \
  cmake \
  pkg-config \
  libcurl4-openssl-dev \
  libsqlite3-dev \
  nlohmann-json3-dev
```

不要引入重量级 Web 框架。

### 4.2 建议模块

建议但不强制采用以下结构：

```text
xui-traffic-reporter/
├── CLAUDE.md
├── CMakeLists.txt
├── README.md
├── LICENSE
├── config/
│   └── config.example.json
├── packaging/
│   └── systemd/
│       ├── xui-traffic-reporter.service
│       └── xui-traffic-reporter.timer
├── scripts/
│   └── install.sh
├── migrations/
│   └── 001_initial.sql
├── include/
│   └── xui_reporter/
│       ├── config.hpp
│       ├── models.hpp
│       ├── http_client.hpp
│       ├── three_xui_client.hpp
│       ├── three_xui_parser.hpp
│       ├── database.hpp
│       ├── delta_calculator.hpp
│       ├── report_formatter.hpp
│       ├── telegram_client.hpp
│       ├── scheduler_context.hpp
│       └── logger.hpp
├── src/
│   ├── main.cpp
│   ├── config.cpp
│   ├── http_client.cpp
│   ├── three_xui_client.cpp
│   ├── three_xui_parser.cpp
│   ├── database.cpp
│   ├── delta_calculator.cpp
│   ├── report_formatter.cpp
│   ├── telegram_client.cpp
│   └── logger.cpp
└── tests/
    ├── fixtures/
    │   ├── inbounds_current.json
    │   ├── inbounds_variant.json
    │   └── malformed_settings.json
    ├── test_parser.cpp
    ├── test_delta.cpp
    ├── test_formatter.cpp
    └── test_message_split.cpp
```

遵循职责分离：

- HTTP 请求与业务解析分离；
- 数据库与展示分离；
- 流量计算与格式化分离；
- Telegram 拆分与发送分离；
- `main.cpp` 只负责编排，不堆积业务逻辑。

---

## 5. 命令行接口

程序至少支持：

```bash
xui-traffic-reporter --config /etc/xui-traffic-reporter/config.json --run
```

建议额外支持：

```bash
xui-traffic-reporter --config ... --validate-config
xui-traffic-reporter --config ... --collect-only
xui-traffic-reporter --config ... --dry-run
xui-traffic-reporter --version
xui-traffic-reporter --help
```

语义：

### `--validate-config`

- 只校验配置；
- 不访问 3X-UI；
- 不发送 Telegram；
- 不修改数据库。

### `--collect-only`

- 访问 3X-UI；
- 输出脱敏采集摘要；
- 不发送 Telegram；
- 是否写入正式日报快照必须谨慎，默认不要污染 08:00 的日报基线。

### `--dry-run`

- 允许采集并生成日报预览；
- 不向 Telegram 发送；
- 默认不写正式快照；
- 用于部署验证。

### `--run`

- 执行正式日报流程；
- 创建或恢复当天的运行记录；
- 采集；
- 计算；
- 保存快照；
- 生成消息；
- 发送尚未成功发送的分片。

禁止在重复执行 `--run` 时重复发送已经成功的消息分片。

---

## 6. systemd 部署要求

采用 Debian 原生二进制加 systemd timer，不使用 Docker。

### 6.1 Service

创建：

```text
/etc/systemd/system/xui-traffic-reporter.service
```

参考要求：

```ini
[Unit]
Description=3X-UI Traffic Reporter
Wants=network-online.target
After=network-online.target

[Service]
Type=oneshot
User=xui-reporter
Group=xui-reporter
ExecStart=/usr/local/bin/xui-traffic-reporter \
  --config /etc/xui-traffic-reporter/config.json \
  --run

NoNewPrivileges=true
PrivateTmp=true
ProtectHome=true
ProtectSystem=strict
ReadWritePaths=/var/lib/xui-traffic-reporter
```

请根据程序实际文件访问需求调整 systemd 加固参数，确保服务可以：

- 读取配置；
- 写入 SQLite 数据库；
- 访问网络；
- 写日志到 journald。

不要要求 root 身份运行。

### 6.2 Timer

创建：

```text
/etc/systemd/system/xui-traffic-reporter.timer
```

要求：

- 北京时间每天 08:00 运行；
- 使用 systemd 支持的时区语法；
- 设置 `Persistent=true`，机器在 08:00 关机后启动时可补跑；
- 避免随机延迟导致统计时间严重偏离 08:00。

参考：

```ini
[Unit]
Description=Run 3X-UI Traffic Reporter Daily

[Timer]
OnCalendar=*-*-* 08:00:00 Asia/Shanghai
Persistent=true
Unit=xui-traffic-reporter.service

[Install]
WantedBy=timers.target
```

如果目标 Debian 的 systemd 不支持该时区写法，在 README 中提供兼容方案，但不得默默依赖服务器本地时区。

---

## 7. 安装脚本要求

提供 `scripts/install.sh`，至少完成：

1. 检查是否为 root；
2. 检查或安装运行依赖；
3. 安装二进制到：

```text
/usr/local/bin/xui-traffic-reporter
```

4. 创建系统用户：

```text
xui-reporter
```

5. 创建目录：

```text
/etc/xui-traffic-reporter
/var/lib/xui-traffic-reporter
```

6. 设置权限：
   - 配置文件：`0600`
   - 配置目录：仅 root 和运行用户可访问
   - 数据目录归 `xui-reporter` 所有
7. 安装 systemd unit；
8. 执行：

```bash
systemctl daemon-reload
systemctl enable --now xui-traffic-reporter.timer
```

9. 不覆盖已有真实配置，除非用户明确确认。
10. 首次安装仅复制 `config.example.json` 或提示用户创建正式配置。

---

## 8. 日志要求

优先输出到 stdout/stderr，由 journald 收集。

每条日志建议包括：

- 时间；
- 级别；
- 模块；
- VPS ID；
- 事件；
- 脱敏错误。

示例：

```text
INFO  server=vps-hk-01 event=login_started
INFO  server=vps-hk-01 event=collection_succeeded inbounds=4 clients=8
WARN  server=vps-us-02 event=tls_verification_disabled
ERROR server=vps-us-02 event=login_failed http_status=401
```

安全要求：

- Bot Token 必须完全隐藏；
- 密码必须完全隐藏；
- Cookie 必须完全隐藏；
- URL 如果包含 query 参数，应移除或脱敏；
- Telegram API URL 中包含 Bot Token，不得原样写日志。

---

## 9. 测试要求

必须提供自动化测试，并接入 CTest。

至少覆盖：

### 9.1 配置测试

- 正常配置；
- 缺少 `telegram.bot_token`；
- 重复 `server.id`；
- 无效 `base_url`；
- `verify_tls` 默认值为 true；
- 无效超时值。

### 9.2 3X-UI JSON 解析测试

- 标准 `obj` 入站列表；
- `settings` 为 JSON 字符串；
- `clientStats` 正常存在；
- 已配置客户端没有 `clientStats`；
- `settings` 格式错误；
- 缺少 `total`；
- 未知额外字段；
- 数值类型错误；
- 空入站列表。

测试 fixture 必须是脱敏的虚构数据。

### 9.3 增量计算测试

- 正常增量；
- 0 增量；
- 无昨日基线；
- 新客户端；
- 计数器回退；
- 昨日 VPS 采集失败；
- 只存在两天前快照；
- 大流量整数边界。

### 9.4 消息格式测试

- HTML 转义；
- 中文内容；
- 零流量客户端仍展示；
- `N/A` 原因展示；
- 消息按照 VPS 拆分；
- 单 VPS 超长时按照入站拆分；
- UTF-8 字符不被截断；
- 每个分片不超过配置上限。

### 9.5 SQLite 测试

- 自动建库；
- 重复日报日期的幂等处理；
- 事务回滚；
- 单 VPS 失败不覆盖历史快照；
- 重复运行不重复创建有效快照；
- Telegram 已发送分片不会再次发送。

### 9.6 构建验证

最终至少运行：

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel
ctest --test-dir build --output-on-failure
```

如果支持格式化或静态分析，可补充：

```bash
clang-format
clang-tidy
```

但不能将它们设置为普通用户无法构建项目的强制依赖。

---

## 10. README 必须包含

README 不得只写项目简介，必须包含完整操作手册。

至少包括：

1. 项目功能；
2. 架构和数据流；
3. 支持的 Debian 环境；
4. 依赖安装；
5. 编译命令；
6. 配置文件完整说明；
7. `base_url` 和自定义 Web Base Path 示例；
8. 自签名或过期证书的配置和风险；
9. Telegram Bot Token 与群组 Chat ID 获取方式；
10. 如何手动验证配置；
11. 如何执行 dry-run；
12. 如何手动发送一次日报；
13. systemd 安装和启动；
14. 查看 Timer 状态：

```bash
systemctl list-timers
systemctl status xui-traffic-reporter.timer
```

15. 查看日志：

```bash
journalctl -u xui-traffic-reporter.service
```

16. SQLite 数据位置及备份方式；
17. 首次运行为什么日增量显示 `N/A`；
18. VPS 采集失败后的行为；
19. Telegram 消息过长的拆分规则；
20. 常见错误排查：
    - 登录失败；
    - API 404；
    - 自签名证书；
    - TLS 失败；
    - Telegram 群组权限；
    - Chat ID 错误；
    - 数据库权限错误；
    - systemd 时区问题；
21. 升级和卸载方法；
22. 安全说明。

---

## 11. 安全要求

1. 配置文件权限必须为 `0600`。
2. 使用独立低权限用户。
3. 默认启用 TLS 校验。
4. 只有单台明确配置 `verify_tls=false` 时才关闭该台校验。
5. 不允许全局无条件关闭 TLS 校验。
6. SQL 使用 prepared statements。
7. Telegram 文本使用 HTML 转义。
8. HTTP 响应大小设置合理上限，防止异常响应耗尽内存。
9. 所有超时和重试次数必须有限。
10. 不使用 `system()`、`popen()` 调用外部 curl。
11. 不在二进制中硬编码密码或 Token。
12. 不提交真实配置、真实域名、真实 Chat ID、真实用户名密码。
13. `.gitignore` 至少排除：
    - `build/`
    - 本地真实配置；
    - SQLite 数据库；
    - 临时日志；
    - IDE 文件。
14. 异常退出前尽可能安全结束 SQLite 事务。
15. 对来自 3X-UI 的 remark、email 等文本按不可信输入处理。

---

## 12. MVP 范围

必须完成以下 MVP，不要将核心功能留作 TODO：

| 优先级 | 功能 | 是否必须 |
|---|---|---:|
| P0 | JSON 配置加载与校验 | 是 |
| P0 | 多 VPS 3X-UI 登录和采集 | 是 |
| P0 | 自定义 Base Path | 是 |
| P0 | 每台 VPS 独立 TLS 校验开关 | 是 |
| P0 | 入站与客户端解析 | 是 |
| P0 | SQLite 每日快照 | 是 |
| P0 | 累计与日增量计算 | 是 |
| P0 | VPS→入站→客户端日报 | 是 |
| P0 | Telegram 群组发送 | 是 |
| P0 | 超长消息拆分 | 是 |
| P0 | 单 VPS 失败隔离 | 是 |
| P0 | systemd 每天北京时间 08:00 | 是 |
| P0 | 配置及日志脱敏 | 是 |
| P1 | 重复执行幂等和发送恢复 | 是 |
| P1 | dry-run 与配置验证 | 是 |
| P1 | 单元测试和 CTest | 是 |
| P1 | 安装脚本 | 是 |
| P2 | Prometheus、Web UI | 否 |
| P2 | Telegram Bot 查询命令 | 否 |
| P2 | Docker | 否 |
| P2 | 多租户与权限系统 | 否 |

首期明确不做：

- Web 管理后台；
- Telegram 指令查询；
- Docker 部署；
- 在各 VPS 上安装 Agent；
- Prometheus/Grafana；
- 自动修改 3X-UI 配置；
- 自动更新 3X-UI；
- 客户端流量限额管理；
- 账单或商业计费。

---

## 13. 推荐执行顺序

按以下阶段实施，每阶段完成后再继续：

### 阶段一：工程骨架

- 创建 CMake 工程；
- 接入 libcurl、SQLite3、nlohmann/json；
- 创建领域模型；
- 实现配置解析和校验；
- 建立基础日志和脱敏工具。

### 阶段二：3X-UI 采集

- 实现登录；
- 实现 Cookie Session；
- 实现入站列表请求；
- 实现响应标准化；
- 合并 `settings.clients` 和 `clientStats`；
- 使用 fixture 完成解析测试。

### 阶段三：数据库与增量

- 实现 Schema 初始化和迁移；
- 保存日报运行、VPS 状态和快照；
- 实现前一天 08:00 基线查询；
- 实现日增量及异常规则；
- 完成 SQLite 和增量测试。

### 阶段四：日报和 Telegram

- 实现三级日报格式；
- 实现流量单位格式化；
- 实现 HTML 转义；
- 实现按 VPS/入站拆分；
- 实现 Telegram `sendMessage`；
- 实现失败重试和 delivery 幂等。

### 阶段五：部署

- 编写 systemd service；
- 编写 systemd timer；
- 编写安装脚本；
- 编写配置示例；
- 完成 README。

### 阶段六：最终验证

- Release 编译；
- 执行全部测试；
- 检查日志是否泄密；
- 检查示例配置是否含真实秘密；
- 检查首次运行逻辑；
- 检查单 VPS 失败逻辑；
- 检查重复运行是否重复发送；
- 检查 Telegram 消息长度和 UTF-8 安全；
- 输出最终项目文件和验证结果。

---

## 14. 验收标准

只有同时满足以下条件，项目才算完成：

1. 能在 Debian 上使用 CMake 成功编译。
2. 能从 JSON 配置读取约 10 台 3X-UI。
3. 能通过用户名和密码登录官方 3X-UI。
4. 能兼容自定义 Web Base Path。
5. 能按服务器单独关闭 TLS 校验。
6. 能解析入站和客户端累计流量。
7. 没有统计记录但已配置的客户端仍显示为 0。
8. 能将每天 08:00 快照写入 SQLite。
9. 能正确计算连续两天 08:00 之间的增量。
10. 第一次运行不把累计值当作日增量。
11. 计数器回退不会产生巨大无符号数。
12. 昨日采集失败时不会用两天前数据冒充昨日增量。
13. 单个 VPS 失败不影响其他 VPS。
14. 失败 VPS 会出现在日报错误摘要中。
15. Telegram 消息超过限制时自动安全拆分。
16. 重复运行不会重复发送已经成功的分片。
17. 配置、日志和测试数据中没有真实秘密。
18. systemd timer 能在北京时间每天 08:00 执行。
19. 配置文件权限和运行用户符合安全要求。
20. README 足以让没有参与开发的人独立完成部署。
21. 所有自动化测试通过。
22. 不存在影响核心功能的未完成 TODO。

---

## 15. 最终输出要求

完成开发后，请汇报：

1. 实现了哪些功能；
2. 关键架构决策；
3. 创建或修改的主要文件；
4. 实际执行过的构建命令；
5. 测试数量和测试结果；
6. 如何创建正式配置；
7. 如何执行第一次 dry-run；
8. 如何安装和启动 systemd timer；
9. 已知限制；
10. 如果没有真实 3X-UI 和 Telegram 凭证，明确说明哪些部分通过 mock/fixture 验证、哪些需要部署者做最终联调。

不要只输出代码片段。必须在仓库中形成完整、可编译、可测试、可部署的项目。