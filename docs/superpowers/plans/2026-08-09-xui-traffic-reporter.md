# 3X-UI Traffic Reporter Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Build a production-ready C++20 daily 3X-UI traffic reporter for Debian that persists continuous snapshots and sends idempotent Telegram HTML reports.

**Architecture:** A single oneshot executable orchestrates focused modules for configuration, HTTP sessions, 3X-UI normalization, SQLite persistence, delta calculation, report rendering/splitting, and Telegram delivery. Each server is isolated, all counters remain uint64 bytes until presentation, and formal runs are made idempotent through database uniqueness and per-part delivery state.

**Tech Stack:** C++20, CMake, libcurl, SQLite3, nlohmann/json, CTest, systemd.

## Global Constraints

- Default TLS verification is enabled and can only be disabled per server with a startup warning.
- Secrets, cookies, authenticated request bodies, and Telegram token-bearing URLs never enter logs.
- Network requests have finite timeouts, retries, and response-size limits.
- Formal daily baselines use Asia/Shanghai report dates and only the immediately previous date.
- First-seen entities, missing continuous baselines, and counter rollback produce explicit N/A reasons.
- A failed server never removes or overwrites historical snapshots and never cancels successful servers.
- SQL uses prepared statements and snapshot writes use transactions.
- Telegram HTML is escaped and each UTF-8-safe part stays below the configured limit.
- `--validate-config`, `--collect-only`, and `--dry-run` do not write formal snapshots or send messages.
- No real credentials, hosts, chat IDs, or user data are committed.

---

## File Map

- `CMakeLists.txt`: dependencies, library/executable targets, warnings, CTest.
- `include/xui_reporter/models.hpp`: normalized traffic, delta, run and report structures.
- `include/xui_reporter/{config,logger,http_client,three_xui_client,three_xui_parser,database,delta_calculator,report_formatter,telegram_client,time_utils}.hpp`: focused public interfaces.
- `src/*.cpp`: one implementation per public module; `main.cpp` only parses CLI and orchestrates modes.
- `migrations/001_initial.sql`: schema documentation matching embedded migration.
- `tests/test_*.cpp`: lightweight test runner and focused config/parser/delta/report/database tests.
- `tests/fixtures/*.json`: synthetic 3X-UI response variants.
- `config/config.example.json`: deployable redacted example.
- `packaging/systemd/*`: hardened oneshot service and Asia/Shanghai timer.
- `scripts/install.sh`: root installation without overwriting an existing real config.
- `README.md`: complete build, configuration, operation, security, troubleshooting, upgrade and uninstall guide.

### Task 1: Foundation, models, config, and logging

**Interfaces:**
- Produce `AppConfig load_config(path)`, `validate_config(AppConfig)`, `join_url(base,path)`, `Logger`, redaction helpers, normalized model types, and CMake test targets.

- [ ] Create CMake project and directory structure.
- [ ] Write config tests for valid input, missing token, duplicate server IDs, invalid URLs/timeouts, defaults, and URL joining.
- [ ] Implement model types, strict-but-compatible JSON configuration loading, and secret-safe errors.
- [ ] Implement structured stdout/stderr logging and URL/error sanitization.
- [ ] Run focused config tests.

### Task 2: HTTP and 3X-UI collection adapter

**Interfaces:**
- Consume `ServerConfig` and `HttpResponse`.
- Produce `HttpClient::request`, `ThreeXuiClient::collect`, and `parse_inbounds_response(raw, server_id, server_name, warnings)`.

- [ ] Add fixtures and parser tests for standard/variant/malformed settings, missing totals, wrong numeric types, unknown fields, and empty lists.
- [ ] Implement overflow-checked unsigned parsing and settings/clientStats merge by stable email.
- [ ] Implement libcurl RAII, cookie engine isolation, TLS controls, timeout/retry/status checks, response cap, and error categorization.
- [ ] Implement login, one unauthorized relogin, and normalized collection.
- [ ] Run parser and HTTP-independent collection tests.

### Task 3: SQLite and continuous delta rules

**Interfaces:**
- Produce `Database` methods for schema initialization, run upsert/recovery, server status, transactional snapshot replacement, prior-day load, delivery state, and completion.
- Produce `calculate_delta(current, optional previous, baseline_status)`.

- [ ] Write delta tests for normal, zero, absent/new, rollback, failed/non-contiguous baseline, and integer boundaries.
- [ ] Implement checked aggregate arithmetic and explicit delta reasons.
- [ ] Write SQLite tests for auto-init, same-date idempotency, rollback, failed-server history preservation, snapshot uniqueness, and sent-part recovery.
- [ ] Implement schema version 1, pragmas, prepared statements, transactions, exact previous-date lookup, and delivery records.
- [ ] Run delta and database tests.

### Task 4: Report formatting, splitting, and Telegram

**Interfaces:**
- Produce `format_bytes`, `html_escape`, `build_report_parts`, and `TelegramClient::send_message`.

- [ ] Write tests for IEC units, HTML escaping, Chinese text, zero traffic, N/A reasons, VPS/inbound/client splitting, UTF-8 boundaries, and maximum lengths.
- [ ] Implement hierarchical HTML rendering with cumulative and daily values at all levels.
- [ ] Implement semantic block packing: VPS first, inbound second, client blocks last, with contextual headers and deterministic part numbering.
- [ ] Implement Telegram sendMessage with JSON business-status checks, retry limits, message ID parsing, and sanitized errors.
- [ ] Run formatter/split tests.

### Task 5: CLI orchestration and run idempotency

**Interfaces:**
- Consume all modules and expose `--config`, `--run`, `--validate-config`, `--collect-only`, `--dry-run`, `--version`, and `--help`.

- [ ] Implement deterministic CLI validation and exit codes.
- [ ] Implement dry collection modes without database mutation or Telegram delivery.
- [ ] Implement formal run recovery, per-server failure isolation, transactional snapshots, continuous-baseline deltas, report summary, content hashes, and skip-already-sent delivery.
- [ ] Ensure all-failed collection still attempts a failure summary and Telegram failure returns nonzero.
- [ ] Add orchestration-level tests where practical and run all CTest targets.

### Task 6: Deployment and operator documentation

- [ ] Add complete redacted example configuration.
- [ ] Add hardened systemd service and exact Asia/Shanghai persistent timer.
- [ ] Add idempotent root install script that creates user/directories/permissions and preserves existing config.
- [ ] Write README covering every item required by CLAUDE.md, including credential setup, TLS risk, commands, backup, troubleshooting, upgrade and uninstall.
- [ ] Add `.gitignore`, license, and migration SQL.

### Task 7: Final verification

- [ ] Configure Release build with `cmake -S . -B build -DCMAKE_BUILD_TYPE=Release`.
- [ ] Build with `cmake --build build --parallel`.
- [ ] Run `ctest --test-dir build --output-on-failure`.
- [ ] Exercise `--help`, `--version`, and `--validate-config` with a synthetic config.
- [ ] Scan tracked source/examples/logging paths for real secrets and prohibited shell curl/system usage.
- [ ] Fix every discovered build/test/security issue and repeat verification to green.
