-- 001_initial.sql
-- xui-traffic-reporter schema, version 1.
--
-- This file is a faithful copy of the SQL the binary embeds and applies
-- automatically on first open (src/database.cpp, kMigrationV1). It is shipped
-- for inspection, auditing, and manual recovery only; you normally never run
-- it yourself. The binary:
--   1. creates the `schema_version` table itself (separately from this file);
--   2. inside a single transaction runs the statements below when the stored
--      version is older than 1;
--   3. inserts `version = 1` into schema_version in the same transaction.
-- Applying this file manually to a live database can corrupt that version
-- bookkeeping, so do NOT do that unless you follow the recovery steps in the
-- README (section "数据库备份与恢复").
--
-- Design notes (see CLAUDE.md 3.4):
--   * Byte counters (up_bytes / down_bytes / total_bytes) are stored as
--     decimal TEXT so the full unsigned 64-bit range survives SQLite's signed
--     64-bit INTEGER (a uint64 above INT64_MAX would otherwise corrupt on
--     store/load). The application parses them back with overflow checks.
--   * traffic_snapshots.entity_type is 'inbound' or 'client'.
--   * report_runs.status values: 'running' | 'completed' | 'failed'.
--   * telegram_deliveries.status values:
--       'pending'  - not yet attempted in this run;
--       'sending'  - written BEFORE the network call; if the process dies
--                    after Telegram accepted the message, recovery sees
--                    'sending' and treats the part as AMBIGUOUS (never
--                    auto-resends, see README "发送状态为 sending 的处理");
--       'sent'     - Telegram confirmed ok=true with an integer message_id;
--       'failed'   - a DEFINITE rejection (Telegram ok=false, terminal
--                    non-429 4xx, local validation) that is safe to retry.
--   * report_runs.report_date is UNIQUE: one valid daily run per Asia/Shanghai
--     report date, so a repeated `--run` never creates a second baseline.

PRAGMA foreign_keys = ON;

CREATE TABLE IF NOT EXISTS report_runs (
    id INTEGER PRIMARY KEY AUTOINCREMENT,
    report_date TEXT NOT NULL UNIQUE,
    scheduled_at TEXT NOT NULL DEFAULT '',
    started_at TEXT NOT NULL,
    finished_at TEXT NOT NULL DEFAULT '',
    timezone TEXT NOT NULL,
    status TEXT NOT NULL,
    created_at TEXT NOT NULL
);

CREATE TABLE IF NOT EXISTS server_run_status (
    run_id INTEGER NOT NULL REFERENCES report_runs(id) ON DELETE CASCADE,
    server_id TEXT NOT NULL,
    success INTEGER NOT NULL,
    error_category TEXT NOT NULL DEFAULT '',
    error_message TEXT NOT NULL DEFAULT '',
    collected_at TEXT NOT NULL DEFAULT '',
    PRIMARY KEY (run_id, server_id)
);

CREATE TABLE IF NOT EXISTS traffic_snapshots (
    run_id INTEGER NOT NULL REFERENCES report_runs(id) ON DELETE CASCADE,
    server_id TEXT NOT NULL,
    entity_type TEXT NOT NULL,
    inbound_id INTEGER NOT NULL DEFAULT 0,
    client_email TEXT NOT NULL DEFAULT '',
    display_name TEXT NOT NULL DEFAULT '',
    enabled INTEGER NOT NULL DEFAULT 1,
    up_bytes TEXT NOT NULL,
    down_bytes TEXT NOT NULL,
    total_bytes TEXT NOT NULL,
    PRIMARY KEY (run_id, server_id, entity_type, inbound_id, client_email)
);

CREATE INDEX IF NOT EXISTS idx_snapshots_baseline
    ON traffic_snapshots(run_id, server_id);

CREATE TABLE IF NOT EXISTS telegram_deliveries (
    run_id INTEGER NOT NULL REFERENCES report_runs(id) ON DELETE CASCADE,
    part_index INTEGER NOT NULL,
    part_count INTEGER NOT NULL,
    content_hash TEXT NOT NULL,
    status TEXT NOT NULL,
    telegram_message_id INTEGER,
    attempt_count INTEGER NOT NULL DEFAULT 0,
    last_error TEXT NOT NULL DEFAULT '',
    sent_at TEXT NOT NULL DEFAULT '',
    PRIMARY KEY (run_id, part_index)
);
