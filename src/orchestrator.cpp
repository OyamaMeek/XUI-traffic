// Orchestrator: ties collection, database, delta, formatting and Telegram
// delivery together per CLI mode (CLAUDE.md 4.2 "main.cpp 只负责编排"). All
// real I/O enters through injectable seams so the whole run lifecycle is
// integration-testable without credentials or network.

#include "xui_reporter/orchestrator.hpp"

#include "xui_reporter/time_utils.hpp"

#include <algorithm>
#include <cstdint>
#include <exception>
#include <map>
#include <utility>

namespace xui {

namespace {

// ServerTraffic -> snapshot rows, in a stable order (each inbound row followed
// by its client rows) so load_snapshots can rebuild the identical traffic on a
// same-day re-run. The parser guarantees client emails are non-empty.
std::vector<SnapshotRecord> traffic_to_snapshots(const ServerTraffic& traffic) {
    std::vector<SnapshotRecord> out;
    for (const InboundTraffic& in : traffic.inbounds) {
        SnapshotRecord r;
        r.server_id = traffic.server_id;
        r.entity_type = "inbound";
        r.inbound_id = in.inbound_id;
        r.display_name = in.remark;
        r.enabled = in.enabled;
        r.up_bytes = in.traffic.up;
        r.down_bytes = in.traffic.down;
        r.total_bytes = in.traffic.total;
        out.push_back(std::move(r));
        for (const ClientTraffic& c : in.clients) {
            SnapshotRecord cr;
            cr.server_id = traffic.server_id;
            cr.entity_type = "client";
            cr.inbound_id = in.inbound_id;
            cr.client_email = c.email;
            cr.display_name = c.email;
            cr.enabled = c.enabled;
            cr.up_bytes = c.traffic.up;
            cr.down_bytes = c.traffic.down;
            cr.total_bytes = c.traffic.total;
            out.push_back(std::move(cr));
        }
    }
    return out;
}

// Rebuild ServerTraffic from stored snapshot rows (insertion order: each
// inbound followed by its clients). Used only to re-render a same-day report
// from an already-succeeded server; the result must equal the fresh collection
// so delivered content stays hash-stable.
//
// Stored rows are trusted data only after validation: a client row with no
// preceding inbound (orphan), a client whose inbound_id does not match its
// inbound, or an unknown entity_type indicates corrupted storage and must fail
// loudly (DatabaseError) rather than silently drop traffic and render a
// silently-wrong report.
ServerTraffic traffic_from_snapshots(const std::string& server_id,
                                     const std::string& server_name,
                                     const ServerSnapshot& snap) {
    ServerTraffic t;
    t.server_id = server_id;
    t.server_name = server_name;
    InboundTraffic* current = nullptr;
    for (const SnapshotRecord& r : snap.entities) {
        if (r.entity_type == "inbound") {
            InboundTraffic in;
            in.inbound_id = r.inbound_id;
            in.remark = r.display_name;
            in.enabled = r.enabled;
            in.traffic = {r.up_bytes, r.down_bytes, r.total_bytes};
            t.inbounds.push_back(std::move(in));
            current = &t.inbounds.back();
        } else if (r.entity_type == "client") {
            if (current == nullptr) {
                throw DatabaseError(
                    "orchestrator: orphan client snapshot row before any inbound");
            }
            if (r.inbound_id != current->inbound_id) {
                throw DatabaseError(
                    "orchestrator: client snapshot inbound_id does not match its inbound");
            }
            ClientTraffic c;
            c.email = r.client_email;
            c.enabled = r.enabled;
            c.traffic = {r.up_bytes, r.down_bytes, r.total_bytes};
            current->clients.push_back(std::move(c));
        } else {
            throw DatabaseError("orchestrator: unknown entity_type in stored snapshots");
        }
    }
    return t;
}

}  // namespace

std::time_t default_now() {
    return std::time(nullptr);
}

CollectResult default_collect(const ServerConfig& config, Logger& logger) {
    ThreeXuiClient client;
    return client.collect(config, logger);
}

Orchestrator::Orchestrator(AppConfig config, Logger& logger, CollectFn collect,
                           SendFn send, SendFactoryFn sender_factory, NowFn now,
                           std::ostream* out, std::string telegram_base_url)
    : config_(std::move(config)),
      logger_(logger),
      collect_(collect ? std::move(collect) : CollectFn(default_collect)),
      send_(std::move(send)),
      sender_factory_(std::move(sender_factory)),
      now_(now ? std::move(now) : NowFn(default_now)),
      out_(out),
      telegram_base_url_(std::move(telegram_base_url)) {
    if (!send_) {
        if (!sender_factory_) {
            // Production lazy sender: the real TelegramClient (which owns the
            // transport and registers the bot token as a logger secret) is
            // constructed only when a formal --run reaches delivery. Modes that
            // never deliver (validate-config, collect-only, dry-run) therefore
            // never initialize curl or register the token.
            sender_factory_ = [this]() {
                return SendFn([this](const std::string& text) {
                    if (!telegram_) {
                        telegram_ = std::make_unique<TelegramClient>(
                            config_.telegram, logger_, telegram_base_url_, 1);
                    }
                    return telegram_->send_message(text);
                });
            };
        }
    }
}

void Orchestrator::warn_tls_disabled() {
    int n = 0;
    for (const ServerConfig& s : config_.servers) {
        if (!s.verify_tls) {
            ++n;
        }
    }
    if (n > 0) {
        logger_.warn("orchestrator",
                     "event=tls_verification_disabled servers=" + std::to_string(n) +
                         " (man-in-the-middle risk, see README)");
    }
}

ExitCode Orchestrator::run_validate_config() {
    warn_tls_disabled();
    logger_.info("orchestrator", "event=config_valid servers=" +
                                     std::to_string(config_.servers.size()));
    if (out_ != nullptr) {
        *out_ << "config OK: " << config_.servers.size() << " server(s), timezone "
              << config_.timezone << "\n";
    }
    return kExitOk;
}

ExitCode Orchestrator::run_collect_only() {
    warn_tls_disabled();
    int success_count = 0;
    int failure_count = 0;
    for (const ServerConfig& server : config_.servers) {
        if (!server.enabled) {
            logger_.info("orchestrator", "server=" + server.id + " event=server_disabled");
            continue;
        }
        CollectResult result;
        try {
            result = collect_(server, logger_);
        } catch (const std::exception& e) {
            // A throwing collect_ must not crash collect-only either: the
            // server becomes a sanitized failure and the rest continue.
            ++failure_count;
            logger_.error("orchestrator",
                          "server=" + server.id + " event=collect_only_failed "
                          "category=unknown_error error=" + logger_.sanitize(e.what()));
            continue;
        } catch (...) {
            ++failure_count;
            logger_.error("orchestrator",
                          "server=" + server.id + " event=collect_only_failed "
                          "category=unknown_error");
            continue;
        }
        if (result.success) {
            ++success_count;
            std::size_t clients = 0;
            for (const InboundTraffic& in : result.traffic.inbounds) {
                clients += in.clients.size();
            }
            logger_.info("orchestrator",
                         "server=" + server.id + " event=collect_only_ok inbounds=" +
                             std::to_string(result.traffic.inbounds.size()) +
                             " clients=" + std::to_string(clients));
        } else {
            ++failure_count;
            logger_.error("orchestrator", "server=" + server.id +
                                              " event=collect_only_failed category=" +
                                              error_category_name(result.category));
        }
    }
    logger_.info("orchestrator",
                 "event=collect_only_summary ok=" + std::to_string(success_count) +
                     " failed=" + std::to_string(failure_count));
    if (out_ != nullptr) {
        *out_ << "collect-only: " << success_count << " ok, " << failure_count
              << " failed\n";
    }
    return failure_count > 0 ? kExitCollectPartial : kExitOk;
}

ExitCode Orchestrator::run_dry_run() {
    warn_tls_disabled();
    const auto offset = timezone_offset_minutes(config_.timezone);
    if (!offset.has_value()) {
        logger_.error("orchestrator",
                      "event=unsupported_timezone timezone=" + config_.timezone);
        return kExitInitError;
    }
    const std::string report_date = current_report_date(now_(), *offset);

    std::vector<ServerFailure> failures;
    int enabled_count = 0;
    int success_count = 0;
    int failure_count = 0;
    const std::vector<ServerReportInput> collected = collect_for_report(
        nullptr, 0, report_date, failures, enabled_count, success_count, failure_count);
    if (enabled_count == 0) {
        logger_.warn("orchestrator", "event=no_enabled_servers");
        return kExitOk;
    }

    const ReportData report = build_report(report_date, config_.timezone, collected, failures);
    std::vector<ReportPart> parts;
    try {
        parts = build_report_parts(report, config_.telegram.message_max_chars);
    } catch (const std::exception& e) {
        logger_.error("orchestrator",
                      "event=report_split_failed error=" + logger_.sanitize(e.what()));
        return kExitDeliveryFailed;
    }

    logger_.info("orchestrator",
                 "event=dry_run_ok parts=" + std::to_string(parts.size()) +
                     " success=" + std::to_string(success_count) +
                     " failed=" + std::to_string(failure_count));
    if (out_ != nullptr) {
        for (const ReportPart& p : parts) {
            *out_ << "----- part " << p.part_index << "/" << p.part_count << " ("
                  << utf16_length(p.text) << " units) -----\n"
                  << p.text << "\n";
        }
        *out_ << "dry-run: " << parts.size() << " part(s), each at most "
              << config_.telegram.message_max_chars
              << " UTF-16 units; NOT sent, no database writes.\n";
    }
    return failure_count > 0 ? kExitCollectPartial : kExitOk;
}

ExitCode Orchestrator::run_formal() {
    warn_tls_disabled();
    const auto offset = timezone_offset_minutes(config_.timezone);
    if (!offset.has_value()) {
        logger_.error("orchestrator",
                      "event=unsupported_timezone timezone=" + config_.timezone);
        return kExitInitError;
    }
    const std::string report_date = current_report_date(now_(), *offset);
    const std::string scheduled_at = iso8601_utc(scheduled_at_for(report_date, *offset));
    logger_.info("orchestrator", "event=run_started report_date=" + report_date +
                                     " timezone=" + config_.timezone);

    // DatabaseError (unopenable/unwritable path, schema problems) propagates
    // to run_application, which maps it to kExitInitError.
    Database db(config_.database_path);
    const std::int64_t run_id = db.begin_run(report_date, config_.timezone, scheduled_at);

    std::vector<ServerFailure> failures;
    int enabled_count = 0;
    int success_count = 0;
    int failure_count = 0;
    std::vector<ServerReportInput> collected;
    try {
        collected = collect_for_report(&db, run_id, report_date, failures, enabled_count,
                                       success_count, failure_count);
    } catch (const std::exception& e) {
        // Unrecoverable mid-collection failure (e.g. a persistence error the
        // per-server handlers could not contain): close the run as failed when
        // the database is usable, then surface the init error.
        logger_.error("orchestrator",
                      "event=collection_aborted error=" + logger_.sanitize(e.what()));
        mark_run_failed(db, run_id);
        return kExitInitError;
    } catch (...) {
        logger_.error("orchestrator", "event=collection_aborted");
        mark_run_failed(db, run_id);
        return kExitInitError;
    }

    if (enabled_count == 0) {
        logger_.warn("orchestrator", "event=no_enabled_servers");
        db.complete_run(run_id, "completed");
        return kExitOk;
    }

    const ReportData report = build_report(report_date, config_.timezone, collected, failures);

    std::vector<ReportPart> parts;
    try {
        parts = build_report_parts(report, config_.telegram.message_max_chars);
    } catch (const std::exception& e) {
        logger_.error("orchestrator",
                      "event=report_split_failed error=" + logger_.sanitize(e.what()));
        db.complete_run(run_id, "failed");
        return kExitDeliveryFailed;
    }

    bool all_delivered = false;
    try {
        all_delivered = deliver_parts(db, run_id, parts);
    } catch (const std::exception& e) {
        // Unrecoverable delivery failure (sender factory crash, persistence
        // error): close the run as failed, then surface the init error.
        logger_.error("orchestrator",
                      "event=delivery_aborted error=" + logger_.sanitize(e.what()));
        mark_run_failed(db, run_id);
        return kExitInitError;
    } catch (...) {
        logger_.error("orchestrator", "event=delivery_aborted");
        mark_run_failed(db, run_id);
        return kExitInitError;
    }

    db.complete_run(run_id, all_delivered ? "completed" : "failed");

    if (!all_delivered) {
        return kExitDeliveryFailed;
    }
    if (failure_count > 0) {
        return kExitCollectPartial;
    }
    return kExitOk;
}

void Orchestrator::mark_run_failed(Database& db, std::int64_t run_id) {
    try {
        db.complete_run(run_id, "failed");
    } catch (const std::exception& e) {
        logger_.error("orchestrator",
                      "event=complete_run_failed error=" + logger_.sanitize(e.what()));
    } catch (...) {
        logger_.error("orchestrator", "event=complete_run_failed");
    }
}

std::vector<ServerReportInput> Orchestrator::collect_for_report(
    Database* db, std::int64_t run_id, const std::string& report_date,
    std::vector<ServerFailure>& failures, int& enabled_count, int& success_count,
    int& failure_count) {
    std::vector<ServerReportInput> out;

    // Record a per-server collection failure (sanitized, secret-safe). Persists
    // the failed status when a database is present; a persistence failure here
    // propagates to the caller (infrastructure error, not per-server data).
    const auto record_failure = [&](const ServerConfig& server, ErrorCategory category,
                                    const std::string& message) {
        ++failure_count;
        const std::string safe = logger_.sanitize(message);
        if (db != nullptr) {
            ServerRunStatusRecord st;
            st.server_id = server.id;
            st.success = false;
            st.error_category = error_category_name(category);
            st.error_message = safe;
            st.collected_at = iso8601_utc(now_());
            db->save_server_status(run_id, st);
        }
        failures.push_back({server.id, server.name, category, safe, 0});
        logger_.error("orchestrator", "server=" + server.id + " event=collection_failed "
                                      "category=" + error_category_name(category));
    };

    for (const ServerConfig& server : config_.servers) {
        if (!server.enabled) {
            logger_.info("orchestrator", "server=" + server.id + " event=server_disabled");
            continue;
        }
        ++enabled_count;

        // Same-day recovery: a server that already collected successfully in
        // this run keeps its stored 08:00 snapshots. Re-collecting would
        // advance today's baseline and change already-delivered content.
        if (db != nullptr) {
            const std::optional<ServerRunStatusRecord> existing =
                db->get_server_status(run_id, server.id);
            if (existing.has_value() && existing->success) {
                ServerTraffic rebuilt;
                try {
                    const ServerSnapshot stored = db->load_snapshots(run_id, server.id);
                    rebuilt = traffic_from_snapshots(server.id, server.name, stored);
                } catch (const std::exception& e) {
                    // Stored snapshots are corrupt (orphan client / bad
                    // ordering / unknown entity). The stored SUCCESS status
                    // must not survive: a corrupted snapshot is stale data that
                    // must never be exposed as today's traffic or become
                    // tomorrow's baseline. Persist a sanitized database failure
                    // instead, so the next same-day re-run re-collects the
                    // server fresh (CLAUDE.md 3.5). The report still shows the
                    // server in the failure summary.
                    logger_.error("orchestrator",
                                  "server=" + server.id +
                                      " event=reconstruction_failed category=database_error");
                    record_failure(server, ErrorCategory::database_error, e.what());
                    continue;
                }
                ServerReportInput input;
                input.traffic = std::move(rebuilt);
                input.baseline = derive_baseline(*db, report_date, server.id);
                out.push_back(std::move(input));
                ++success_count;
                logger_.info("orchestrator",
                             "server=" + server.id + " event=reusing_stored_collection");
                continue;
            }
        }

        CollectResult result;
        try {
            result = collect_(server, logger_);
        } catch (const std::exception& e) {
            // A throwing collect_ seam must never abort the other servers.
            record_failure(server, ErrorCategory::unknown_error, e.what());
            continue;
        } catch (...) {
            record_failure(server, ErrorCategory::unknown_error,
                           "unknown exception during collection");
            continue;
        }

        for (const ParseWarning& w : result.warnings) {
            logger_.warn("orchestrator", "server=" + server.id +
                                             " event=data_warning message=" +
                                             logger_.sanitize(w.message));
        }
        if (result.success) {
            // The report's server display name is config-controlled (snapshots
            // do not store a server-level name, and the same-day re-run rebuild
            // path derives it from server.name). Pin it here so a fresh
            // collection and a stored-snapshot rebuild always render identical
            // content, keeping already-delivered part hashes stable.
            result.traffic.server_name = server.name;
            if (db != nullptr) {
                try {
                    db->save_successful_collection(run_id, server.id,
                                                   iso8601_utc(now_()),
                                                   traffic_to_snapshots(result.traffic));
                } catch (const std::exception& e) {
                    // A malformed snapshot (e.g. an empty client email) or a
                    // storage error: the atomic write rolled everything back, so
                    // no success status survives and a re-run will re-collect.
                    // A truly unusable database surfaces through the failure
                    // status write below instead of being hidden.
                    record_failure(server, ErrorCategory::database_error, e.what());
                    continue;
                }
            }
            ++success_count;
            ServerReportInput input;
            input.traffic = result.traffic;
            if (db != nullptr) {
                input.baseline = derive_baseline(*db, report_date, server.id);
            }
            out.push_back(std::move(input));
            logger_.info("orchestrator", "server=" + server.id + " event=collected");
        } else {
            record_failure(server, result.category, result.error_message);
        }
    }
    return out;
}

ServerBaseline Orchestrator::derive_baseline(Database& db, const std::string& report_date,
                                             const std::string& server_id) const {
    ServerBaseline b;
    std::optional<ServerSnapshot> snap = db.load_previous_baseline(report_date, server_id);
    if (snap.has_value()) {
        b.status = BaselineStatus::available;
        b.snapshot = std::move(snap);
        return b;
    }
    const std::string prev = previous_report_date(report_date);
    if (db.get_run_by_date(prev).has_value()) {
        b.status = BaselineStatus::previous_server_failed;
        return b;
    }
    b.status = db.has_run_before(prev) ? BaselineStatus::non_continuous
                                       : BaselineStatus::no_previous_run;
    return b;
}

bool Orchestrator::ensure_send() {
    if (send_) {
        return true;
    }
    if (!sender_factory_) {
        logger_.error("orchestrator", "event=delivery_init_failed no sender factory");
        return false;
    }
    SendFn built = sender_factory_();
    if (!built) {
        logger_.error("orchestrator", "event=delivery_init_failed empty sender");
        return false;
    }
    send_ = std::move(built);
    return true;
}

bool Orchestrator::deliver_parts(Database& db, std::int64_t run_id,
                                 const std::vector<ReportPart>& parts) {
    const std::int64_t new_count = static_cast<std::int64_t>(parts.size());
    std::map<std::int64_t, DeliveryRecord> stored;
    for (const DeliveryRecord& r : db.load_deliveries(run_id)) {
        stored[r.part_index] = r;
    }

    // A sent or sending row means remote acceptance is known or ambiguous.
    // Preserve the strict full-layout/hash preflight in that case. If every row
    // is only failed/pending, no remote part was accepted, so a recovered VPS
    // may safely produce a new layout; reconcile it transactionally below.
    bool layout_diverged = false;
    bool content_diverged = false;
    bool protected_history = false;
    for (const auto& kv : stored) {
        const DeliveryRecord& r = kv.second;
        protected_history = protected_history || r.status == "sent" || r.status == "sending";
        if (r.part_count != new_count || r.part_index < 1 || r.part_index > new_count) {
            layout_diverged = true;
        }
    }
    if (!layout_diverged) {
        for (const auto& kv : stored) {
            const DeliveryRecord& r = kv.second;
            const std::string current_hash = content_hash(parts[static_cast<std::size_t>(r.part_index - 1)].text);
            if (r.content_hash != current_hash) content_diverged = true;
        }
    }
    if (protected_history && (layout_diverged || content_diverged)) {
        logger_.error("orchestrator", "event=delivery_" +
                      std::string(layout_diverged ? "layout_diverged" : "content_diverged") +
                      " protected_history=true");
        return false;
    }
    if (protected_history) {
        for (const auto& kv : stored) {
            const DeliveryRecord& r = kv.second;
            if (r.status == "sending") {
                logger_.error("orchestrator", "event=delivery_ambiguous part=" +
                              std::to_string(r.part_index) + "/" + std::to_string(r.part_count) +
                              " attempt=" + std::to_string(r.attempt_count));
                return false;
            }
        }
    }
    if (!protected_history && (layout_diverged || content_diverged)) {
        std::vector<DeliveryRecord> replacement;
        replacement.reserve(parts.size());
        for (const ReportPart& part : parts) {
            DeliveryRecord r;
            r.part_index = static_cast<std::int64_t>(part.part_index);
            r.part_count = new_count;
            r.content_hash = content_hash(part.text);
            r.status = "pending";
            replacement.push_back(std::move(r));
        }
        db.reconcile_retryable_deliveries(run_id, replacement);
        stored.clear();
        for (const DeliveryRecord& r : db.load_deliveries(run_id)) stored[r.part_index] = r;
        logger_.info("orchestrator", "event=delivery_retryable_layout_reconciled parts=" +
                     std::to_string(new_count));
    }

    // The sender is materialized lazily here and only here: validate/collect-
    // only/dry-run never reach this point. A throwing factory propagates as an
    // unrecoverable delivery failure (run marked failed, init exit code).
    if (!ensure_send()) {
        logger_.error("orchestrator", "event=delivery_init_failed");
        return false;
    }

    bool all = true;
    for (const ReportPart& part : parts) {
        const std::string hash = content_hash(part.text);
        const auto it = stored.find(static_cast<std::int64_t>(part.part_index));
        if (it != stored.end()) {
            const DeliveryRecord& existing = it->second;
            if (existing.status == "sent" && existing.content_hash == hash) {
                logger_.info("orchestrator",
                             "event=delivery_skip_sent part=" +
                                 std::to_string(part.part_index) + "/" +
                                 std::to_string(part.part_count));
                continue;
            }
        }

        // Crash-window closure: persist 'sending' (with the exact hash/layout
        // and an incremented attempt) BEFORE the network call. If the process
        // dies after Telegram accepted the message, recovery sees 'sending'
        // and treats it as ambiguous rather than duplicating the send.
        DeliveryRecord sending;
        sending.part_index = static_cast<std::int64_t>(part.part_index);
        sending.part_count = new_count;
        sending.content_hash = hash;
        const int attempt = db.mark_delivery_sending(run_id, sending);

        DeliveryRecord rec;
        rec.part_index = static_cast<std::int64_t>(part.part_index);
        rec.part_count = new_count;
        rec.content_hash = hash;
        rec.attempt_count = attempt;

        SendResult res;
        try {
            res = send_(part.text);
        } catch (const std::exception& e) {
            // The send seam threw: remote acceptance is unknown, so the row
            // stays 'sending' (ambiguous) with the sanitized error recorded for
            // the operator. Recovery will refuse to auto-send. Stop delivering
            // the remaining parts too: once one part is ambiguous, the report's
            // delivery state is uncertain and further sends would only widen
            // the ambiguity.
            rec.status = "sending";
            rec.last_error = logger_.sanitize(e.what());
            db.upsert_delivery(run_id, rec);
            logger_.error("orchestrator",
                          "event=delivery_ambiguous part=" +
                              std::to_string(part.part_index) + "/" +
                              std::to_string(part.part_count) +
                              " error=" + logger_.sanitize(e.what()));
            all = false;
            break;
        } catch (...) {
            rec.status = "sending";
            rec.last_error = "unknown exception during delivery";
            db.upsert_delivery(run_id, rec);
            logger_.error("orchestrator",
                          "event=delivery_ambiguous part=" +
                              std::to_string(part.part_index) + "/" +
                              std::to_string(part.part_count));
            all = false;
            break;
        }

        if (res.success) {
            rec.status = "sent";
            rec.telegram_message_id = res.message_id;
            rec.sent_at = iso8601_utc(now_());
            logger_.info("orchestrator",
                         "event=delivery_sent part=" + std::to_string(part.part_index) + "/" +
                             std::to_string(part.part_count) +
                             " message_id=" + std::to_string(res.message_id.value_or(0)));
            db.upsert_delivery(run_id, rec);
        } else if (res.certainty == DeliveryCertainty::definite) {
            // A DEFINITE rejection (ok=false business refusal, local validation
            // error, terminal non-429 4xx): the remote certainly did not accept
            // the message. Safe to retry on a later run -> 'failed'.
            rec.status = "failed";
            rec.last_error = res.error_message;
            logger_.error("orchestrator",
                          "event=delivery_failed part=" + std::to_string(part.part_index) +
                              "/" + std::to_string(part.part_count) +
                              " category=" + error_category_name(res.category));
            all = false;
            db.upsert_delivery(run_id, rec);
        } else {
            // An AMBIGUOUS result (transport timeout/connect/DNS/TLS after the
            // request left, 429/5xx exhaustion, malformed response): acceptance
            // is unknown. Keep the row 'sending' with the sanitized error and
            // stop — recovery treats a matching 'sending' as ambiguous and
            // refuses to auto-send until an operator inspects Telegram and the
            // database.
            rec.status = "sending";
            rec.last_error = logger_.sanitize(
                res.error_message.empty() ? "delivery ambiguous (remote acceptance unknown)"
                                          : res.error_message);
            logger_.error("orchestrator",
                          "event=delivery_ambiguous part=" +
                              std::to_string(part.part_index) + "/" +
                              std::to_string(part.part_count) +
                              " category=" + error_category_name(res.category));
            all = false;
            db.upsert_delivery(run_id, rec);
            break;
        }
    }
    return all;
}

ExitCode run_application(const CliOptions& options, Logger& logger, std::ostream* out) {
    switch (options.mode) {
        case CliOptions::Mode::help:
            print_help(out != nullptr ? *out : std::cout);
            return kExitOk;
        case CliOptions::Mode::version:
            print_version(out != nullptr ? *out : std::cout);
            return kExitOk;
        default:
            break;
    }

    AppConfig config;
    try {
        config = load_config(options.config_path);
        validate_config(config);
    } catch (const ConfigError& e) {
        logger.error("config", e.what());
        return kExitConfigError;
    }
    logger.set_level(parse_log_level(config.log_level));

    // Production: no direct send seam and no injected factory, so the
    // Orchestrator installs its lazy TelegramClient factory (constructed only
    // when a formal run reaches delivery).
    Orchestrator orch(config, logger, default_collect, {}, {}, default_now, out);
    try {
        switch (options.mode) {
            case CliOptions::Mode::validate_config:
                return orch.run_validate_config();
            case CliOptions::Mode::collect_only:
                return orch.run_collect_only();
            case CliOptions::Mode::dry_run:
                return orch.run_dry_run();
            case CliOptions::Mode::run:
                return orch.run_formal();
            default:
                return kExitUsage;
        }
    } catch (const DatabaseError& e) {
        // Database open/init and mid-run persistence failures are all surfaced
        // as the documented init error; never an uncaught crash.
        logger.error("database", e.what());
        return kExitInitError;
    }
}

}  // namespace xui
