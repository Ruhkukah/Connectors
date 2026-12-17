#include "moex/connector_host/trading_host.hpp"
#include "moex/plaza2/cgate/plaza2_field_read_audit.hpp"
#include "moex/plaza2/cgate/plaza2_fixed_point.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <stdexcept>
#include <ostream>
#include <iostream>

namespace moex::connector_host {
namespace {
namespace cg = plaza2::cgate;
namespace tr = plaza2_trade;
namespace gen = plaza2::generated;
std::string_view stream_name(gen::StreamCode code) {
    // The descriptor is a depth template; this product opens AGGR20.
    if (code == gen::StreamCode::kFortsAggrRepl)
        return "FORTS_AGGR20_REPL";
    if (code == cg::kFullOrderLogStreamCode)
        return "FORTS_ORDLOG_REPL";
    const auto* descriptor = gen::FindStreamByCode(code);
    return descriptor ? descriptor->stream_name : code == cg::kNoStreamCode ? "p2mqreply" : "unknown";
}
std::string masked_settings(std::string_view settings) {
    // CGate URLs use semicolon-separated settings. Preserve operational
    // parameters explicitly; credentials and unrecognized values stay masked.
    constexpr std::array public_keys{"app_name", "timeout",       "name",           "category", "ref",
                                     "scheme",   "mode",          "lifenum",        "log",      "ini",
                                     "snapshot", "online.scheme", "snapshot.scheme"};
    std::string result;
    while (!settings.empty()) {
        const auto end = settings.find(';');
        const auto part = settings.substr(0, end);
        if (!result.empty())
            result += ';';
        const auto equals = part.find('=');
        const auto protocol = part.find("://");
        if (protocol != std::string_view::npos) {
            const auto scheme = part.substr(0, protocol);
            if (scheme == "p2tcp" || scheme == "p2repl" || scheme == "p2mq" || scheme == "p2mqreply" ||
                scheme == "p2ordbook") {
                const auto authority = part.substr(protocol + 3);
                const auto at = authority.find('@');
                result += part.substr(0, protocol + 3);
                if (at != std::string_view::npos)
                    result += "[REDACTED]@";
                const auto endpoint = authority.substr(at == std::string_view::npos ? 0 : at + 1);
                result += endpoint.substr(0, endpoint.find('?'));
            } else
                result += "[REDACTED_URL]";
        } else if (equals != std::string_view::npos) {
            const auto key = part.substr(0, equals);
            result += key;
            result += '=';
            const bool public_value =
                std::find(public_keys.begin(), public_keys.end(), key) != public_keys.end() || key.starts_with("rev.");
            result += public_value ? part.substr(equals + 1) : "[REDACTED]";
        } else if (!part.empty())
            result += "[REDACTED]";
        if (end == std::string_view::npos)
            break;
        settings.remove_prefix(end + 1);
    }
    return result;
}
std::string named_transport_fields(std::string_view fields) {
    std::string result(fields);
    constexpr std::string_view key = "\"stream_code\":";
    const auto offset = fields.find(key);
    if (offset != std::string_view::npos && !fields.empty() && fields.back() == '}') {
        std::uint32_t code{};
        const auto value = fields.substr(offset + key.size());
        const auto parsed = std::from_chars(value.data(), value.data() + value.size(), code);
        if (parsed.ec == std::errc{} && code != 0)
            result.insert(result.size() - 1,
                          ",\"stream\":" + json_string(stream_name(static_cast<gen::StreamCode>(code))));
    }
    return result;
}
std::int64_t utc_seconds() {
    return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch())
        .count();
}
std::filesystem::path identity_path(const TradingHostConfig& config) {
    if (!config.identity_state_path.empty())
        return config.identity_state_path;
    const auto& instance = config.session.publisher_name;
    if (instance.empty() ||
        instance.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_.-") !=
            std::string::npos)
        throw std::invalid_argument("identity state requires a valid instance name");
    return config.journal_path.parent_path() / (instance + ".state");
}
std::string event_kind(cg::Plaza2ListenerEventKind kind) {
    switch (kind) {
    case cg::Plaza2ListenerEventKind::Open:
        return "listener_open";
    case cg::Plaza2ListenerEventKind::Close:
        return "listener_close";
    case cg::Plaza2ListenerEventKind::TransactionBegin:
        return "transaction_begin";
    case cg::Plaza2ListenerEventKind::TransactionCommit:
        return "transaction_commit";
    case cg::Plaza2ListenerEventKind::StreamData:
        return "stream_row";
    case cg::Plaza2ListenerEventKind::Online:
        return "listener_online";
    case cg::Plaza2ListenerEventKind::LifeNum:
        return "lifenum";
    case cg::Plaza2ListenerEventKind::ClearDeleted:
        return "clear_deleted";
    case cg::Plaza2ListenerEventKind::ReplState:
        return "replstate";
    case cg::Plaza2ListenerEventKind::Timeout:
        return "reply_timeout";
    }
    return "listener_event";
}
std::string exchange_message_fields(const plaza2::private_state::SystemMessageSnapshot& message) {
    return "{\"repl_id\":" + std::to_string(message.repl_id) + ",\"repl_rev\":" + std::to_string(message.repl_rev) +
           ",\"lifenum\":" + std::to_string(message.source.lifenum) + ",\"msg_id\":" + std::to_string(message.msg_id) +
           ",\"lang_code\":" + json_string(message.lang_code) + ",\"type_id\":" + std::to_string(message.type_id) +
           ",\"moment\":" + std::to_string(message.moment) + ",\"urgency\":" + std::to_string(message.urgency) +
           ",\"status\":" + std::to_string(message.status) + ",\"text\":" + json_string(message.text) +
           ",\"message_body\":" + json_string(message.message_body) + "}";
}
std::string state_fields(std::uint32_t state) {
    constexpr std::array names{"CLOSED", "ERROR", "OPENING", "ACTIVE"};
    return "{\"state\":" + std::to_string(state) +
           ",\"name\":" + json_string(state < names.size() ? names[state] : "UNKNOWN") + "}";
}
std::string_view operation_name(tr::Plaza2SessionOperation operation) {
    switch (operation) {
    case tr::Plaza2SessionOperation::Stopped:
        return "Stopped";
    case tr::Plaza2SessionOperation::Starting:
        return "Starting";
    case tr::Plaza2SessionOperation::Running:
        return "Running";
    case tr::Plaza2SessionOperation::Recovering:
        return "Recovering";
    case tr::Plaza2SessionOperation::Failed:
        return "Failed";
    }
    return "Unknown";
}
std::string error_fields(const cg::Plaza2Error& error) {
    return "{\"code\":" + std::to_string(static_cast<unsigned>(error.code)) +
           ",\"incompatible_scheme\":" + (error.code == cg::Plaza2ErrorCode::IncompatibleScheme ? "true" : "false") +
           ",\"runtime_code\":" + std::to_string(error.runtime_code) + ",\"message\":" + json_string(error.message) +
           "}";
}
tr::FullOrderLogTradingAuthority full_order_log_authority(const tr::CgateSessionConfig& config,
                                                          std::int32_t isin) noexcept {
    try {
        if (config.full_order_log_authority)
            return config.full_order_log_authority(isin);
    } catch (...) {
    }
    return {};
}
std::string transport_fields(const tr::CgateSession& session, const tr::CgateSessionConfig& config) {
    const auto health = session.runtime_health();
    const auto& recovery = session.recovery_status();
    const auto streams = session.private_state().stream_health();
    std::string result = "{\"valid\":" + std::string(health.valid ? "true" : "false") +
                         ",\"connection\":" + state_fields(health.connection) +
                         ",\"publisher\":" + state_fields(health.publisher) + ",\"listeners\":[";
    bool first = true;
    const auto listener = [&](gen::StreamCode code, std::uint32_t state) {
        if (!first)
            result += ',';
        first = false;
        const auto projected =
            std::find_if(streams.begin(), streams.end(), [&](const auto& row) { return row.stream_code == code; });
        const bool aggr = code == gen::StreamCode::kFortsAggrRepl;
        const bool reply = code == cg::kNoStreamCode;
        const bool full = code == cg::kFullOrderLogStreamCode;
        const bool full_complete = full && !config.market_data_isin_ids.empty() &&
                                   full_order_log_authority(config, config.market_data_isin_ids.front()).valid;
        const bool online = aggr    ? session.aggr_online()
                            : reply ? state == 3
                            : full  ? full_complete
                                    : projected != streams.end() && projected->online;
        const bool complete = aggr    ? session.aggr_snapshot_complete()
                              : reply ? state == 3
                              : full  ? full_complete
                                      : projected != streams.end() && projected->snapshot_complete;
        result += "{\"stream\":" + json_string(stream_name(code)) + ",\"native\":" + state_fields(state) +
                  ",\"online\":" + (online ? "true" : "false") +
                  ",\"snapshot_complete\":" + (complete ? "true" : "false") +
                  ",\"error\":" + error_fields(session.listener_error(code)) + "}";
    };
    const auto private_listener = [&](const auto& stream) {
        const auto found = std::find(health.private_streams.begin(),
                                     health.private_streams.begin() + health.private_count, stream.stream_code);
        listener(stream.stream_code, found == health.private_streams.begin() + health.private_count
                                         ? 0
                                         : health.private_states[found - health.private_streams.begin()]);
    };
    for (const auto& stream : config.private_streams)
        private_listener(stream);
    for (const auto& stream : config.status_streams)
        private_listener(stream);
    if (!config.p2mqreply_settings.empty())
        listener(cg::kNoStreamCode, health.reply);
    if (!config.aggr20_stream.settings.empty())
        listener(config.aggr20_stream.stream_code, health.aggr);
    if (!config.full_order_log_stream.settings.empty())
        listener(config.full_order_log_stream.stream_code, health.full_order_log);
    if (!config.public_deals_stream.settings.empty())
        listener(config.public_deals_stream.stream_code, health.public_deals);
    return result + "],\"recovery\":{\"operation\":" + json_string(operation_name(recovery.operation)) +
           ",\"wait_state\":" + json_string(tr::plaza2_recovery_wait_state_name(recovery.wait_state)) +
           ",\"service\":" + json_string(recovery.involved_service) +
           ",\"generation\":" + std::to_string(recovery.generation) +
           ",\"attempts\":" + std::to_string(recovery.attempts) +
           ",\"transitions\":" + std::to_string(recovery.transitions) +
           ",\"wait_duration_ms\":" + std::to_string(recovery.wait_duration_ms) +
           ",\"alert_active\":" + (recovery.alert_active ? "true" : "false") +
           ",\"cause\":" + error_fields(recovery.cause) + "}}";
}
bool journal_replication_row(const cg::Plaza2ListenerEvent& event, const TradingHostConfig& config) {
    using enum gen::FieldCode;
    using enum gen::TableCode;
    const auto field = [&](gen::FieldCode code) -> const cg::Plaza2DecodedFieldValue* {
#ifdef MOEX_CGATE_FIELD_READ_AUDIT
        gen::AuditFieldRead(code);
#endif
        const auto found = std::find_if(event.fields.begin(), event.fields.end(),
                                        [code](const auto& value) { return value.field_code == code; });
        return found == event.fields.end() ? nullptr : &*found;
    };
    const auto deleted = [&](gen::FieldCode code) {
        const auto* value = field(code);
        return value && value->signed_value != 0;
    };
    const auto own = [&](gen::FieldCode code, gen::FieldCode repl_act) {
        const auto* value = field(code);
        // Native tombstones may omit ownership columns. Keep that rare
        // deletion evidence without an additional order-history index.
        return (value && value->text_value == config.orders.broker_code + config.orders.client_code) ||
               ((!value || value->text_value.empty()) && deleted(repl_act));
    };
    const auto target = [&](gen::FieldCode code, gen::FieldCode repl_act) {
        const auto* value = field(code);
        return (value && std::find(config.isin_ids.begin(), config.isin_ids.end(), value->signed_value) !=
                             config.isin_ids.end()) ||
               ((!value || value->kind == cg::Plaza2DecodedValueKind::None) && deleted(repl_act));
    };
    switch (event.table_code) {
    case kFortsTradeReplOrdersLog:
        return own(kFortsTradeReplOrdersLogClientCode, kFortsTradeReplOrdersLogReplAct);
    case kFortsUserorderbookReplOrders:
        return own(kFortsUserorderbookReplOrdersClientCode, kFortsUserorderbookReplOrdersReplAct);
    case kFortsTradeReplUserDeal:
        return own(kFortsTradeReplUserDealCodeBuy, kFortsTradeReplUserDealReplAct) ||
               own(kFortsTradeReplUserDealCodeSell, kFortsTradeReplUserDealReplAct);
    case kFortsPosReplPosition: {
        const auto* type = field(kFortsPosReplPositionAccountType);
        return own(kFortsPosReplPositionClientCode, kFortsPosReplPositionReplAct) &&
               target(kFortsPosReplPositionIsinId, kFortsPosReplPositionReplAct) &&
               ((type && type->signed_value == (config.orders.client_code.empty() ? 1 : 2)) ||
                deleted(kFortsPosReplPositionReplAct));
    }
    case kFortsInstrumentstateReplInstrumentState:
        return target(kFortsInstrumentstateReplInstrumentStateIsinId, kFortsInstrumentstateReplInstrumentStateReplAct);
    case kFortsRefdataReplFutSessContents:
        return target(kFortsRefdataReplFutSessContentsIsinId, kFortsRefdataReplFutSessContentsReplAct);
    case kFortsRefdataReplFutInstruments:
        return target(kFortsRefdataReplFutInstrumentsIsinId, kFortsRefdataReplFutInstrumentsReplAct);
    case kFortsPosReplInfo:
    case kFortsUserorderbookReplInfo:
    case kFortsRefdataReplSession:
    case kFortsSessionstateReplSessionState:
    case kFortsTradeReplSysEvents:
    case kFortsDealsReplSysEvents:
    case kFortsPartReplSysEvents:
    case kFortsAggrReplSysEvents:
    case kFortsInstrumentstateReplSysEvents:
    case kFortsRefdataReplSysMessages:
        return true;
    default:
        return false;
    }
}
std::string configured_risk_fields(const TradingHostConfig& config) {
    const auto& risk = config.orders.risk;
    std::string result = "{\"max_quantity\":" + std::to_string(risk.max_quantity) +
                         ",\"max_open_orders\":" + std::to_string(risk.max_open_orders) +
                         ",\"max_notional_scaled\":" + std::to_string(risk.max_notional_scaled) + ",\"instruments\":[";
    bool first = true;
    for (const auto isin : config.isin_ids) {
        if (!first)
            result += ',';
        first = false;
        const auto notional = risk.max_notional_by_isin.find(isin), position = risk.max_position_by_isin.find(isin);
        result += "{\"isin_id\":" + std::to_string(isin) + ",\"max_quote_notional_scaled\":" +
                  (notional == risk.max_notional_by_isin.end() ? "null" : std::to_string(notional->second)) +
                  ",\"max_position\":" +
                  (position == risk.max_position_by_isin.end() ? "null" : std::to_string(position->second)) + "}";
    }
    return result + "]}";
}
TradingHostConfig checked_config(TradingHostConfig config) {
    validate_trading_host_config(config);
    return config;
}
} // namespace
void validate_trading_host_config(const TradingHostConfig& config) {
    if (config.session.full_order_log_cancel_only &&
        (config.session.runtime.environment != cg::Plaza2Environment::Test || !config.session.allow_orders ||
         config.session.read_only_market_data || !config.session.full_order_log_stream.settings.empty() ||
         config.session.full_order_log_handler || config.session.full_order_log_authority ||
         !config.session.aggr20_stream.settings.empty() || !config.session.public_deals_stream.settings.empty()))
        throw std::invalid_argument("FullOrderLog cancel-only recovery requires TEST orders and no market-data source");
    if (!config.session.full_order_log_stream.settings.empty() && !config.session.read_only_market_data &&
        (!config.session.allow_orders || config.session.runtime.environment != cg::Plaza2Environment::Test ||
         !config.session.full_order_log_authority))
        throw std::invalid_argument("writable FullOrderLog requires TEST, allow_orders and committed book authority");
    if (config.isin_ids.empty() ||
        std::any_of(config.isin_ids.begin(), config.isin_ids.end(), [](auto id) { return id <= 0; }))
        throw std::invalid_argument("at least one positive trading instrument is required");
    const auto& orders = config.orders;
    const auto& risk = orders.risk;
    if (!orders.max_commands_per_second || orders.max_commands_per_second > 3000 || orders.reply_timeout.count() <= 0 ||
        orders.absence_margin.count() < 0 || risk.max_quantity <= 0 || risk.max_notional_scaled <= 0 ||
        !risk.max_open_orders || orders.next_ext_id <= 0 || !orders.next_user_id || orders.ext_id_begin <= 0 ||
        orders.ext_id_end < orders.ext_id_begin || orders.ext_id_end >= INT32_MAX || !orders.max_cancel_attempts ||
        orders.cancel_retry_base.count() <= 0 || orders.cancel_retry_max < orders.cancel_retry_base)
        throw std::invalid_argument("invalid trading configuration bounds");
    for (const auto& [isin, cap] : risk.max_notional_by_isin)
        if (isin <= 0 || cap <= 0)
            throw std::invalid_argument("positive per-ISIN quote-notional limits required");
    for (const auto& [isin, cap] : risk.max_position_by_isin)
        if (isin <= 0 || cap <= 0)
            throw std::invalid_argument("positive per-ISIN position limits required");
    if (!config.session.allow_orders)
        return;
    if (!orders.command_rate_configured)
        throw std::invalid_argument("--allow-orders requires explicit --max-commands-per-second");
    if (orders.login_from.empty() || !orders.ext_id_range_configured)
        throw std::invalid_argument("--allow-orders requires explicit --login-env and --ext-id-range");
    if (!risk.quantity_configured || !risk.open_orders_configured)
        throw std::invalid_argument("--allow-orders requires explicit --max-quantity and --max-open-orders");
    for (const auto isin : config.isin_ids)
        if (!risk.max_notional_by_isin.contains(isin) || !risk.max_position_by_isin.contains(isin))
            throw std::invalid_argument("--allow-orders requires --max-notional ISIN=QUOTE_VALUE and "
                                        "--max-position ISIN=N for every target instrument");
}
CgateTradingHost::CgateTradingHost(TradingHostConfig config)
    : config_(checked_config(std::move(config))), owner_(std::this_thread::get_id()),
      journal_(config_.journal_path, identity_path(config_), EventJournal::default_queue_bytes,
               config_.async_dtc_persistence,
               config_.session.allow_orders && config_.orders.cancel_policy == CancelPolicy::SinglePost),
      session_(session_config()) {
    auto orders = config_.orders;
    orders.measure_add_path = config_.measure_timings;
    if (config_.async_dtc_persistence)
        orders.ids_reserved = [this](auto ext, auto user) { return journal_.ids_reserved(ext, user); };
    const auto reservations = journal_.reservations();
    orders.next_ext_id = std::max({orders.next_ext_id, orders.ext_id_begin, reservations.next_ext_id});
    orders.next_user_id = std::max(orders.next_user_id, reservations.next_user_id);
    if (config_.session.allow_orders) {
        if (orders.next_ext_id == INT32_MAX || orders.next_user_id == UINT32_MAX)
            throw std::invalid_argument("command ID namespace exhausted before startup");
        // Warm the configured namespace before CGate login. The manager keeps
        // its current IDs; +1 also covers an ID exactly at an exclusive ceiling.
        journal_.append("reservation", "{\"next_ext_id\":" + std::to_string(orders.next_ext_id + 1) +
                                           ",\"next_user_id\":" + std::to_string(orders.next_user_id + 1) + "}");
    }
    orders_ = std::make_unique<OrderManager>(
        std::move(orders),
        [this](const auto& command, auto id) {
            if (!journal_failed_)
                try {
                    journal_.flush_if_due();
                } catch (const std::exception& error) {
                    storage_failure(error.what());
                }
            const bool cancel = command.command_kind == tr::Plaza2TradeCommandKind::DelOrder ||
                                command.command_kind == tr::Plaza2TradeCommandKind::DelUserOrders;
            if (!journal_.user_id_reserved(id) || (!log_error_.empty() && !cancel))
                return cg::Plaza2PublisherMessageResult{
                    .certainty = cg::Plaza2SubmissionCertainty::DefinitelyNotSent,
                    .validation_error = {.code = cg::Plaza2ErrorCode::RuntimeCallFailed,
                                         .message = "storage failure or command ID not durably reserved"}};
            const auto result = session_.post_command(command, id);
            if ((config_.measure_timings || config_.measure_command_latency) && result.post_invoked) {
                std::string fields = "{\"user_id\":" + std::to_string(id) +
                                     ",\"command\":" + json_string(command.command_name) +
                                     ",\"post_started_utc_ns\":" + std::to_string(result.post_started_utc_ns) +
                                     ",\"post_finished_utc_ns\":" + std::to_string(result.post_finished_utc_ns) +
                                     ",\"cg_pub_post_ns\":" + std::to_string(result.post_duration_ns);
                if (immediate_place_timing_ && command.command_kind == tr::Plaza2TradeCommandKind::AddOrder) {
                    fields += ",\"client_order_id\":" + json_string(immediate_place_timing_->first) +
                              ",\"immediate_place_to_post_ns\":" +
                              std::to_string(result.post_started_steady_ns - immediate_place_timing_->second);
                    if (config_.measure_timings) {
                        fields +=
                            ",\"session_admission_ns\":" + std::to_string(result.session_admission_ns) +
                            ",\"session_instrument_proof_ns\":" + std::to_string(result.session_instrument_proof_ns) +
                            ",\"publisher_prepare_ns\":" + std::to_string(result.publisher_prepare_ns);
                        if (const auto* path = orders_->active_add_path_timing()) {
                            fields += ",\"add_path\":{\"readiness_ns\":" + std::to_string(path->readiness_ns) +
                                      ",\"session_terms_ns\":" + std::to_string(path->session_terms_ns) +
                                      ",\"risk_ns\":" + std::to_string(path->risk_ns) +
                                      ",\"encode_ns\":" + std::to_string(path->encode_ns) +
                                      ",\"reservation_ns\":" + std::to_string(path->reservation_ns) +
                                      ",\"queue_ns\":" + std::to_string(path->queue_ns) +
                                      ",\"dispatch_ns\":" + std::to_string(path->dispatch_ns) +
                                      ",\"manager_place_ns\":" + std::to_string(path->manager_place_ns) + "}";
                        }
                    }
                    if (immediate_socket_receipt_ns_ > 0 &&
                        immediate_socket_receipt_ns_ <= immediate_place_timing_->second)
                        fields += ",\"socket_receipt_to_place_ns\":" +
                                  std::to_string(immediate_place_timing_->second - immediate_socket_receipt_ns_) +
                                  ",\"socket_receipt_to_post_ns\":" +
                                  std::to_string(result.post_started_steady_ns - immediate_socket_receipt_ns_);
                }
                log_event("command_timing", fields + "}");
            }
            return result;
        },
        [this](auto isin) {
            // Clearing-rejected cancels share this exchange readiness check.
            // Storage protection blocks entry through the kill/send guards.
            return !rebuilding_ &&
                   std::find(config_.isin_ids.begin(), config_.isin_ids.end(), isin) != config_.isin_ids.end() &&
                   moex::connector_host::order_entry_ready(session_, isin, 0, true);
        },
        [this](auto isin) -> std::optional<plaza2::private_state::FutureSessionTerms> {
            const auto& data = session_.private_state();
            const auto life = data.refdata_lifenum();
            const auto sess = current_session_id(data);
            return life && sess ? data.find_future_session_terms(isin, sess, *life) : std::nullopt;
        },
        [this](auto kind, auto fields) noexcept { log_event(kind, fields); },
        [this](auto isin) -> std::optional<std::int64_t> {
            const auto& data = session_.private_state();
            const auto pos =
                std::find_if(data.stream_health().begin(), data.stream_health().end(),
                             [](const auto& row) { return row.stream_code == gen::StreamCode::kFortsPosRepl; });
            if (pos == data.stream_health().end() || !pos->online || !pos->snapshot_complete)
                return std::nullopt;
            const auto* row = data.find_position(config_.orders.broker_code + config_.orders.client_code, isin,
                                                 config_.orders.client_code.empty() ? 1 : 2);
            return row ? row->xpos : 0;
        },
        [this](auto isin) -> std::optional<PositionProof> {
            const auto& data = session_.private_state();
            const auto streams = data.stream_health();
            const auto pos = std::find_if(streams.begin(), streams.end(), [](const auto& row) {
                return row.stream_code == gen::StreamCode::kFortsPosRepl;
            });
            const auto life = data.stream_lifenum(gen::StreamCode::kFortsTradeRepl);
            if (pos == streams.end() || !pos->online || !pos->snapshot_complete || !life ||
                pos->last_trades_lifenum <= 0 || pos->last_trades_rev < 0 ||
                static_cast<std::uint64_t>(pos->last_trades_lifenum) != *life)
                return std::nullopt;
            const auto* row = data.find_position(config_.orders.broker_code + config_.orders.client_code, isin,
                                                 config_.orders.client_code.empty() ? 1 : 2);
            return PositionProof{.trade_lifenum = *life,
                                 .calendar_revision = pos->last_trades_rev,
                                 .last_deal_id = row ? row->last_deal_id : 0,
                                 .bought = row ? row->xbuys_qty : 0,
                                 .sold = row ? row->xsells_qty : 0,
                                 .day_open_bought = row ? row->xday_open_buys_qty : 0,
                                 .day_open_sold = row ? row->xday_open_sells_qty : 0};
        });
}
CgateTradingHost::~CgateTradingHost() noexcept {
    // Stop while callbacks can still use log_error_ and journal_. Member
    // destruction would otherwise tear down log_error_ before session_.
    try {
        const auto error = stop();
        (void)error;
    } catch (...) {
        // Explicit stop() reports errors; destruction must remain noexcept.
    }
}
void CgateTradingHost::assert_owner() const {
    if (std::this_thread::get_id() != owner_)
        throw std::logic_error("CGate objects must be used on the owning thread");
}
tr::CgateSessionConfig CgateTradingHost::session_config() {
    auto result = config_.session;
    result.collect_poll_metrics = config_.measure_timings || config_.session.collect_poll_metrics;
    result.collect_post_metrics = config_.measure_timings || config_.measure_command_latency;
    result.publisher_rate_owner = tr::PublisherRateOwner::External;
    if (config_.async_dtc_persistence && result.full_order_log_handler) {
        result.full_order_log_status_committed = [this] {
            // Observe each committed phase, including two transitions inside a
            // single cg_conn_process call before the order queue drains.
            const auto& data = session_.private_state();
            const auto* instrument =
                config_.isin_ids.size() == 1 ? data.find_instrument(config_.isin_ids.front()) : nullptr;
            const auto* session = instrument ? data.find_session(instrument->sess_id) : nullptr;
            const bool continuous = session && session->has_current_status && session->current_status == 1 &&
                                    instrument->has_current_status && instrument->current_status == 1;
            if (!continuous || !dtc_continuous_) {
                dtc_continuous_ = continuous;
                ++dtc_phase_generation_;
                if (!continuous)
                    orders_->fence_dtc_entry("exchange trading phase changed before DTC dispatch");
            }
        };
    }
    result.event_log = [this](auto kind, auto fields) { log_event(kind, fields); };
    result.listener_event_log = [this](const auto& event) {
        log_listener_event(event);
        // Only the separate FOL writer supplies this observer (capture's
        // REFDATA tap). Preserve the certified AGGR callback behavior.
        if (config_.session.full_order_log_handler && config_.session.listener_event_log)
            config_.session.listener_event_log(event);
    };
    return result;
}
void CgateTradingHost::log_event(std::string_view kind, std::string_view fields) noexcept {
    try {
        if (config_.measure_timings && !journal_failed_ && kind == "trade") {
            // This event is emitted exactly when the manager credits an own
            // execution, including a deal deferred until its reply arrives.
            const auto marker = fields.find("\"deal_id\":");
            std::int64_t deal{};
            if (marker != std::string_view::npos) {
                const auto begin = fields.data() + marker + std::string_view("\"deal_id\":").size();
                const auto parsed = std::from_chars(begin, fields.data() + fields.size(), deal);
                const auto found = trade_commit_receipts_.find(deal);
                if (parsed.ec == std::errc{} && found != trade_commit_receipts_.end()) {
                    const auto credited = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                              std::chrono::steady_clock::now().time_since_epoch())
                                              .count();
                    journal_.append("trade_timing",
                                    "{\"deal_id\":" + std::to_string(deal) +
                                        ",\"commit_to_credit_ns\":" + std::to_string(credited - found->second) +
                                        ",\"reconstructing\":" + (rebuilding_ ? "true" : "false") + "}");
                    trade_commit_receipts_.erase(found);
                }
            }
        }
        // Preserve only the latest ID cursor while a failed writer cannot log.
        if (kind == "reservation")
            identifier_reservation_ = fields;
        const auto named = kind == "cgate_state" || kind == "cgate_operation" || kind == "listener_recovery"
                               ? named_transport_fields(fields)
                               : std::string(fields);
        if (kind == "cgate_state" || kind == "recovery" || kind == "listener_recovery")
            std::cerr << kind << ": " << named << '\n';
        if (journal_failed_)
            return; // Never buffer ordinary traffic after a failed writer.
        journal_.append(kind, named);
        if (kind == "cgate_state" && !stopped_)
            observe_link(session_.runtime_health());
    } catch (const std::exception& error) {
        storage_failure(error.what());
    }
}
void CgateTradingHost::observe_link(const tr::Plaza2TransportHealth& health) {
    if (journal_failed_)
        return;
    const bool active = health.valid && health.connection == 3 && health.publisher == 3 && health.reply == 3;
    if (link_was_active_ && !active && !link_lost_) {
        link_lost_ = true;
        journal_.append("link_lost", "{\"connection_state\":" + std::to_string(health.connection) +
                                         ",\"publisher_state\":" + std::to_string(health.publisher) +
                                         ",\"reply_state\":" + std::to_string(health.reply) + "}");
    } else if (active) {
        if (link_lost_) {
            link_lost_ = false;
            journal_.append("link_restored", "{\"connection_state\":3,\"publisher_state\":3,\"reply_state\":3}");
        }
        link_was_active_ = true;
    }
}
void CgateTradingHost::log_listener_event(const cg::Plaza2ListenerEvent& event) noexcept {
    try {
        if (event.stream_code == cg::kFullOrderLogStreamCode && config_.session.full_order_log_handler &&
            !config_.session.full_order_log_handler->should_log_listener_event(event))
            return;
        if (config_.measure_timings && event.stream_code == gen::StreamCode::kFortsTradeRepl) {
            if (event.kind == cg::Plaza2ListenerEventKind::TransactionBegin ||
                event.kind == cg::Plaza2ListenerEventKind::Open || event.kind == cg::Plaza2ListenerEventKind::Close ||
                event.kind == cg::Plaza2ListenerEventKind::LifeNum) {
                pending_trade_timing_ids_.clear();
                if (event.kind != cg::Plaza2ListenerEventKind::TransactionBegin)
                    trade_commit_receipts_.clear();
            } else if (event.kind == cg::Plaza2ListenerEventKind::StreamData &&
                       event.table_code == gen::TableCode::kFortsTradeReplUserDeal) {
                const auto account = config_.orders.broker_code + config_.orders.client_code;
                const bool own = std::any_of(event.fields.begin(), event.fields.end(), [&](const auto& field) {
                    return (field.field_code == gen::FieldCode::kFortsTradeReplUserDealCodeBuy ||
                            field.field_code == gen::FieldCode::kFortsTradeReplUserDealCodeSell) &&
                           field.text_value == account;
                });
                if (own)
                    for (const auto& field : event.fields)
                        if (field.field_code == gen::FieldCode::kFortsTradeReplUserDealIdDeal &&
                            field.signed_value > 0 && pending_trade_timing_ids_.size() < 512)
                            pending_trade_timing_ids_.push_back(field.signed_value);
            } else if (event.kind == cg::Plaza2ListenerEventKind::TransactionCommit) {
                const auto receipt = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                         std::chrono::steady_clock::now().time_since_epoch())
                                         .count();
                for (const auto id : pending_trade_timing_ids_)
                    if (trade_commit_receipts_.size() < 512)
                        trade_commit_receipts_.try_emplace(id, receipt);
                pending_trade_timing_ids_.clear();
            }
        }
        if (config_.measure_timings && event.stream_code == gen::StreamCode::kFortsAggrRepl &&
            event.kind == cg::Plaza2ListenerEventKind::StreamData)
            last_aggr_receipt_utc_ns_ = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                            std::chrono::system_clock::now().time_since_epoch())
                                            .count();
        if (event.stream_code == gen::StreamCode::kFortsRefdataRepl) {
            // The callback precedes projection. Drain the preceding committed
            // message updates before another transaction or listener reset.
            if (event.kind != cg::Plaza2ListenerEventKind::StreamData)
                observe_exchange_messages();
            if (event.kind == cg::Plaza2ListenerEventKind::LifeNum)
                exchange_message_commit_ = UINT64_MAX;
            if (event.kind == cg::Plaza2ListenerEventKind::Open && !event.text_value.empty()) {
                std::cerr << "moexctl: " << event.text_value << '\n';
                log_event("exchange_messages_unavailable", "{\"warning\":" + json_string(event.text_value) + "}");
            }
        }
        if (journal_failed_)
            return;
        if (event.stream_code == gen::StreamCode::kFortsTradeRepl) {
            const bool heartbeat = event.kind == cg::Plaza2ListenerEventKind::StreamData &&
                                   event.table_code == gen::TableCode::kFortsTradeReplHeartbeat;
            const auto sample_time = [&](std::string_view reason) {
                if (last_trade_server_time_ > 0)
                    journal_.append(
                        "trade_server_time",
                        "{\"stream\":\"FORTS_TRADE_REPL\",\"server_time\":" + std::to_string(last_trade_server_time_) +
                            ",\"repl_rev\":" + std::to_string(last_trade_heartbeat_revision_) +
                            ",\"reason\":" + json_string(reason) + "}");
            };
            if (heartbeat) {
                // Projection/replay still receives every row. Only this
                // interaction-log observer samples by receipt time, so a
                // historical replay cannot fill the journal minute by minute.
                for (const auto& value : event.fields)
                    if (value.field_code == gen::FieldCode::kFortsTradeReplHeartbeatServerTime)
                        last_trade_server_time_ = static_cast<std::int64_t>(value.unsigned_value);
                last_trade_heartbeat_revision_ = event.signed_value;
                const auto now =
                    config_.session.recovery_now ? config_.session.recovery_now() : OrderManager::Clock::now();
                if (now >= next_trade_time_sample_ && last_trade_server_time_ > 0) {
                    sample_time("minute");
                    next_trade_time_sample_ = now + std::chrono::minutes(1);
                }
                return;
            }
            if (event.kind == cg::Plaza2ListenerEventKind::Open || event.kind == cg::Plaza2ListenerEventKind::Close ||
                event.kind == cg::Plaza2ListenerEventKind::Online ||
                event.kind == cg::Plaza2ListenerEventKind::LifeNum ||
                event.kind == cg::Plaza2ListenerEventKind::ClearDeleted ||
                (event.kind == cg::Plaza2ListenerEventKind::StreamData &&
                 event.table_code == gen::TableCode::kFortsTradeReplSysEvents))
                sample_time(event_kind(event.kind));
            if (event.kind == cg::Plaza2ListenerEventKind::Open || event.kind == cg::Plaza2ListenerEventKind::Close ||
                event.kind == cg::Plaza2ListenerEventKind::LifeNum) {
                last_trade_server_time_ = last_trade_heartbeat_revision_ = 0;
                next_trade_time_sample_ = {};
            }
        }
        const bool replication = event.stream_code != cg::kNoStreamCode;
        if (replication && event.kind == cg::Plaza2ListenerEventKind::StreamData &&
            event.stream_code != cg::kFullOrderLogStreamCode && !journal_replication_row(event, config_))
            return;
        if (event.stream_code == plaza2::generated::StreamCode::kFortsAggrRepl) {
            // Book traffic and its transaction/replay boundaries are not order
            // interaction evidence. Keep lifecycle changes and the rare session
            // announcements required by the certification interaction log.
            const bool lifecycle = event.kind == cg::Plaza2ListenerEventKind::Open ||
                                   event.kind == cg::Plaza2ListenerEventKind::Close ||
                                   event.kind == cg::Plaza2ListenerEventKind::Online ||
                                   event.kind == cg::Plaza2ListenerEventKind::LifeNum ||
                                   event.kind == cg::Plaza2ListenerEventKind::ClearDeleted;
            const bool announcement = event.kind == cg::Plaza2ListenerEventKind::StreamData &&
                                      event.table_code == plaza2::generated::TableCode::kFortsAggrReplSysEvents;
            if (!lifecycle && !announcement)
                return;
        }
        const auto* table = gen::FindTableByCode(event.table_code);
        std::string fields =
            "{\"stream\":" + json_string(stream_name(event.stream_code)) + ",\"table\":" +
            json_string(event.raw_table ? event.raw_table->name
                        : table         ? table->table_name
                                        : std::string_view{}) +
            ",\"stream_code\":" + std::to_string(static_cast<std::uint32_t>(event.stream_code)) +
            ",\"table_code\":" + std::to_string(static_cast<std::uint32_t>(event.table_code)) +
            ",\"name\":" + json_string(event.message_name) + ",\"message_id\":" + std::to_string(event.message_id) +
            ",\"user_id\":" + std::to_string(event.user_id) + ",\"value\":" + std::to_string(event.unsigned_value) +
            ",\"signed_value\":" + std::to_string(event.signed_value) +
            ",\"table_index\":" + std::to_string(event.table_index) +
            ",\"clear_deleted_flags\":" + std::to_string(event.clear_deleted_flags) +
            ",\"text\":" + json_string(event.text_value);
        if (event.kind == cg::Plaza2ListenerEventKind::Close)
            fields += ",\"close_reason\":" + std::to_string(event.close_reason);
        if (event.kind == cg::Plaza2ListenerEventKind::Close && event.stream_code == cg::kFullOrderLogStreamCode &&
            event.close_reason == 0xA006)
            fields += ",\"close_reason_hex\":\"0xA006\",\"close_reason_name\":\"REPL:CHANNEL_DISCONNECT_ON_TIMEOUT\"";
        if (!replication)
            fields += ",\"payload_hex\":" + json_string(tr::bytes_to_hex(event.raw_payload));
        fields += ",\"fields\":[";
        bool first = true;
        for (const auto& field : event.fields) {
            if (!first)
                fields += ',';
            first = false;
            const auto* descriptor = gen::FindFieldByCode(field.field_code);
            fields += "{\"name\":" + json_string(descriptor ? descriptor->field_name : std::string_view{}) +
                      ",\"id\":" + std::to_string(static_cast<std::uint32_t>(field.field_code)) +
                      ",\"kind\":" + std::to_string(static_cast<int>(field.kind)) +
                      ",\"signed\":" + std::to_string(field.signed_value) +
                      ",\"unsigned\":" + std::to_string(field.unsigned_value) +
                      ",\"timestamp_ns\":" + std::to_string(field.timestamp_ns) +
                      ",\"text\":" + json_string(field.text_value) + "}";
        }
        fields += "]}";
        journal_.append(event_kind(event.kind), fields);
    } catch (const std::exception& error) {
        storage_failure(error.what());
    }
}
void CgateTradingHost::observe_exchange_messages() {
    const auto& data = session_.private_state();
    const auto health = data.stream_health();
    const auto ref = std::find_if(health.begin(), health.end(),
                                  [](const auto& row) { return row.stream_name == "FORTS_REFDATA_REPL"; });
    if (ref == health.end() || !ref->online || !ref->snapshot_complete ||
        ref->last_commit_sequence == exchange_message_commit_)
        return;
    exchange_message_commit_ = ref->last_commit_sequence;
    decltype(exchange_message_revisions_) current;
    for (const auto& message : data.system_messages()) {
        const auto revision = std::pair{message.source.lifenum, message.repl_rev};
        const auto previous = exchange_message_revisions_.find(message.repl_id);
        if (previous == exchange_message_revisions_.end() || previous->second != revision) {
            const auto fields = exchange_message_fields(message);
            log_event("exchange_message", fields);
            std::cerr << "exchange_message: " << fields << '\n';
            if (exchange_messages_.size() == 20)
                exchange_messages_.erase(exchange_messages_.begin());
            exchange_messages_.push_back(message);
        }
        current.emplace(message.repl_id, revision);
    }
    exchange_message_revisions_ = std::move(current);
}
void CgateTradingHost::storage_failure(std::string_view error, bool writer_failed) {
    if (journal_failed_ || (!log_error_.empty() && !writer_failed))
        return;
    journal_failed_ = writer_failed;
    log_error_ = error;
    if (orders_)
        orders_->set_kill_switch(true);
    std::cerr << "moexctl: storage protection; cancel-only mode with durably reserved command IDs; " << log_error_
              << '\n';
    if (!journal_failed_)
        log_event("storage_guard", "{\"error\":" + json_string(log_error_) + "}");
}
std::string CgateTradingHost::check_storage_space() {
    const auto now = config_.session.recovery_now ? config_.session.recovery_now() : OrderManager::Clock::now();
    next_space_check_ = now + std::chrono::minutes(1);
    std::uintmax_t available = UINTMAX_MAX;
    for (const auto& file : {config_.journal_path, identity_path(config_)}) {
        std::error_code error;
        const auto space = std::filesystem::space(file.parent_path().empty() ? "." : file.parent_path(), error);
        if (error)
            return "cannot check journal/identity storage capacity: " + error.message();
        available =
            std::min(available, config_.storage_space_probe ? config_.storage_space_probe(file) : space.available);
    }
    constexpr std::uintmax_t minimum = 64 * 1024 * 1024;
    if (available < minimum)
        return "journal/identity storage has less than the required 64 MiB free";
    log_event("storage_capacity", "{\"available_bytes\":" + std::to_string(available) +
                                      ",\"minimum_bytes\":" + std::to_string(minimum) + "}");
    return {};
}
cg::Plaza2Error CgateTradingHost::start() {
    assert_owner();
    if (stopped_)
        return {.code = cg::Plaza2ErrorCode::InvalidConfiguration,
                .message = "trading host has stopped; create a fresh host to restart"};
    if (const auto error = check_storage_space(); !error.empty()) {
        storage_failure(error, false);
        return {.code = cg::Plaza2ErrorCode::InvalidConfiguration, .message = error};
    }
    if (config_.session.mode != tr::CgateSessionMode::OfflineFake)
        validate_cgate_logging(config_.session.runtime.env_open_settings, config_.session.runtime.config_dir);
    const auto& session = config_.session;
    std::string urls;
    const auto add_url = [&](std::string_view name, std::string_view settings, std::string_view open_settings) {
        if (settings.empty())
            return;
        if (!urls.empty())
            urls += ',';
        urls += "{\"name\":" + json_string(name) + ",\"url\":" + json_string(masked_settings(settings)) +
                ",\"open_settings\":" + json_string(masked_settings(open_settings)) + "}";
    };
    add_url("connection", session.connection_settings, session.connection_open_settings);
    for (const auto& stream : session.private_streams)
        add_url(stream_name(stream.stream_code), stream.settings, stream.open_settings);
    for (const auto& stream : session.status_streams)
        add_url(stream_name(stream.stream_code), stream.settings, stream.open_settings);
    add_url(stream_name(session.aggr20_stream.stream_code), session.aggr20_stream.settings,
            session.aggr20_stream.open_settings);
    add_url(stream_name(session.public_deals_stream.stream_code), session.public_deals_stream.settings,
            session.public_deals_stream.open_settings);
    add_url(stream_name(session.full_order_log_stream.stream_code), session.full_order_log_stream.settings,
            session.full_order_log_stream.open_settings);
    add_url("publisher", session.publisher_settings, session.publisher_open_settings);
    add_url("p2mqreply", session.p2mqreply_settings, session.p2mqreply_open_settings);
    auto router = masked_settings(session.connection_settings.substr(0, session.connection_settings.find(';')));
    if (router.starts_with("p2tcp://"))
        router.erase(0, 8);
    auto risk = configured_risk_fields(config_);
    risk.insert(risk.size() - 1, ",\"kill_switch\":" + std::string(config_.orders.risk.kill_switch ? "true" : "false"));
    log_event(
        "startup",
        "{\"product\":\"MoexConnector\",\"version\":\"1.0.0\",\"instance_id\":" + json_string(session.publisher_name) +
            ",\"source_git_sha\":" + json_string(config_.source_git_sha) +
            ",\"cancel_policy\":" + json_string(cancel_policy_name(config_.orders.cancel_policy)) +
            (config_.orders.cancel_policy == CancelPolicy::SinglePost
                 ? ",\"reply_timeout_ms\":" + std::to_string(config_.orders.reply_timeout.count()) +
                       ",\"fol_revision\":\"fixed9\",\"entry_cutoff_ms\":" +
                       std::to_string(config_.orders.entry_cutoff_ms)
                 : "") +
            ",\"binary_sha256\":" + json_string(config_.binary_sha256) + ",\"router\":" + json_string(router) +
            ",\"ext_id_begin\":" + std::to_string(config_.orders.ext_id_begin) +
            ",\"ext_id_end\":" + std::to_string(config_.orders.ext_id_end) + ",\"login_from\":\"[REDACTED]\"" +
            ",\"sole_instance\":" + (config_.orders.sole_instance ? "true" : "false") +
            ",\"rate\":" + std::to_string(config_.orders.max_commands_per_second) +
            ",\"allow_orders\":" + (session.allow_orders ? "true" : "false") + ",\"risk\":" + risk + ",\"urls\":[" +
            urls + "],\"env_settings\":" + json_string(masked_settings(session.runtime.env_open_settings)) +
            ",\"clock_offset_us\":" + (config_.clock_offset_us ? std::to_string(*config_.clock_offset_us) : "null") +
            ",\"clock_offset_source\":" +
            json_string(config_.clock_offset_us ? "operator measurement" : "unavailable") + "}");
    return session_.start();
}
cg::Plaza2Error CgateTradingHost::poll() {
    assert_owner();
    const auto stamp = [&] {
        return config_.measure_timings ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    };
    const auto started = stamp();
    const auto now = config_.session.recovery_now ? config_.session.recovery_now() : OrderManager::Clock::now();
    if (!journal_failed_)
        try {
            journal_.flush_if_due();
        } catch (const std::exception& storage_error) {
            storage_failure(storage_error.what());
        }
    if (log_error_.empty() && now >= next_space_check_)
        if (const auto error = check_storage_space(); !error.empty())
            storage_failure(error, false);
    dispatch_commands();
    const auto before_session = stamp();
    const auto error = session_.poll(orders_->queued() == 0);
    const auto after_session = stamp();
    observe_exchange_messages();
    try {
        observe_link(session_.runtime_health());
    } catch (const std::exception& log_error) {
        storage_failure(log_error.what());
    }
    const auto& data = session_.private_state();
    bool trade_online{}, user_book_online{};
    std::int64_t server_time{};
    std::uint64_t trade_commit_sequence{};
    for (const auto& stream : data.stream_health())
        if (stream.stream_name == "FORTS_TRADE_REPL") {
            trade_online = stream.online && stream.snapshot_complete;
            server_time = stream.last_server_time;
            trade_commit_sequence = stream.last_commit_sequence;
        } else if (stream.stream_name == "FORTS_USERORDERBOOK_REPL")
            user_book_online = stream.online && stream.snapshot_complete;
    const auto changes = session_.take_private_row_changes();
    if (orders_->cancel_policy() == CancelPolicy::SinglePost) {
        const auto life = data.stream_lifenum(gen::StreamCode::kFortsTradeRepl);
        if (!trade_online || !user_book_online || changes.resync_required || changes.regular_trade_history_truncated ||
            changes.regular_trade_history_reloaded || (cancel_trade_life_ && life != cancel_trade_life_))
            orders_->cancel_history_gap();
        cancel_trade_life_ = life;
    }
    reconcile_reload_ |= changes.regular_trade_history_reloaded;
    dtc_fill_history_gap_ |= dtc_snapshot_generation_ != 0 && changes.regular_trade_history_truncated;
    if (changes.regular_trade_history_truncated)
        orders_->invalidate_execution_baselines();
    for (const auto& event : session_.take_reply_events()) {
        if (event.timed_out) {
            orders_->on_timeout(event.user_id, now);
            continue;
        }
        plaza2_trade::Plaza2TradeValidationResult validation;
        const auto reply =
            plaza2_trade::Plaza2TradeCodec{}.decode_reply(event.message_id, event.raw_payload, validation);
        if (validation.ok()) {
            orders_->on_reply(event.user_id, reply, now, trade_commit_sequence);
            if (config_.measure_timings && event.callback_receipt_steady_ns) {
                const auto applied = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                         std::chrono::steady_clock::now().time_since_epoch())
                                         .count();
                log_event("reply_timing", "{\"user_id\":" + std::to_string(event.user_id) + ",\"message_id\":" +
                                              std::to_string(event.message_id) + ",\"callback_to_on_reply_ns\":" +
                                              std::to_string(applied - event.callback_receipt_steady_ns) + "}");
            }
        } else {
            log_event("malformed_reply", "{\"user_id\":" + std::to_string(event.user_id) +
                                             ",\"error\":" + json_string(validation.message) + "}");
            orders_->on_timeout(event.user_id, now);
        }
    }
    // Use the startup snapshot barrier again after a lost delta batch or either
    // private order stream disconnects. Keep logical orders and correlations;
    // the current committed snapshots reconcile their identities and exposure.
    if (!rebuilding_ &&
        (changes.resync_required || changes.regular_trade_history_truncated || !trade_online || !user_book_online)) {
        rebuilding_ = true;
        log_event(
            "private_history_gap",
            "{\"recovering\":true,\"resync_required\":" + std::string(changes.resync_required ? "true" : "false") +
                ",\"trade_history_truncated\":" + (changes.regular_trade_history_truncated ? "true" : "false") +
                ",\"trade_offline\":" + (!trade_online ? "true" : "false") +
                ",\"userorderbook_offline\":" + (!user_book_online ? "true" : "false") + "}");
    }
    if (rebuilding_) {
        // The bootstrap barrier reconciles full committed snapshots. Delta
        // accumulation while waiting for USERORDERBOOK serves no consumer.
        if (const auto sync_error = session_.synchronize_order_book(); sync_error)
            return sync_error;
        if (trade_online && user_book_online && session_.order_book_snapshot_ready()) {
            orders_->observe_orders(data.own_orders(), true);
            orders_->observe_trades(data.own_trades());
            if (reconcile_reload_) {
                orders_->reconcile_snapshot(data.own_orders(), server_time);
                reconcile_reload_ = false;
            }
            rebuilding_ = false;
            ++dtc_snapshot_generation_;
        }
    } else {
        orders_->observe_orders(changes.orders);
        orders_->observe_trades(changes.trades);
    }
    // Deliver every commit sequence; an empty/unrelated commit alone is not
    // scoped post-186 evidence and must not release cancellation fallbacks.
    // Apply their rows first so individual fallbacks see only surviving orders.
    if (!rebuilding_ || orders_->cancel_policy() != CancelPolicy::SinglePost)
        orders_->observe_trade_commit(trade_commit_sequence);
    if (!rebuilding_)
        orders_->prove_absence(server_time, trade_online);
    // ID blocks are already durable. Ordinary I/O is writer-owned; this only
    // observes its failure state without waiting for a write or disk sync.
    if (config_.orders.sole_instance)
        for (const auto isin : config_.isin_ids)
            if (cancellation_flat_snapshot(isin))
                (void)orders_->retire_closed_session_refusal(isin);
    service_shutdown_cancellations();
    const auto before_flush = stamp();
    if (!journal_failed_) {
        try {
            journal_.flush_if_due();
        } catch (const std::exception& storage_error) {
            storage_failure(storage_error.what());
        }
    }
    const auto after_flush = stamp();
    dispatch_commands();
    if (config_.measure_timings) {
        const auto finished = stamp();
        const auto ns = [](auto begin, auto end) {
            return std::chrono::duration_cast<std::chrono::nanoseconds>(end - begin).count();
        };
        const auto& metrics = session_.last_poll_metrics();
        if (owner_poll_diagnostics_.due(now))
            flush_owner_poll_diagnostics();
        // A blocking native call can also process rows; its duration is not a
        // pure idle-wait estimate. Keep slow eventful turns or slow owner work.
        const auto owner_work = ns(started, before_session) + ns(after_session, finished);
        if (ns(started, finished) >= 1000000 && (!metrics.events.empty() || owner_work >= 1000000) &&
            owner_poll_diagnostics_.observe(now, metrics.sequence, ns(started, finished))) {
            std::string fields =
                "{\"sequence\":" + std::to_string(metrics.sequence) +
                ",\"online\":" + (rebuilding_ ? "false" : "true") +
                ",\"total_ns\":" + std::to_string(ns(started, finished)) +
                ",\"before_session_ns\":" + std::to_string(ns(started, before_session)) +
                ",\"session_ns\":" + std::to_string(ns(before_session, after_session)) +
                ",\"process_ns\":" + std::to_string(metrics.process_ns) +
                ",\"blocking_process_ns\":" + std::to_string(metrics.blocking_process_ns) +
                ",\"callback_ns\":" + std::to_string(metrics.callback_ns) + ",\"outside_callbacks_ns\":" +
                std::to_string(metrics.process_ns >= metrics.callback_ns ? metrics.process_ns - metrics.callback_ns
                                                                         : 0) +
                ",\"unattributed_callback_ns\":" + std::to_string(metrics.unattributed_callback_ns) +
                ",\"unattributed_callbacks\":" + std::to_string(metrics.unattributed_callbacks) +
                ",\"observer_ns\":" + std::to_string(metrics.observer_ns) +
                ",\"order_state_ns\":" + std::to_string(ns(after_session, before_flush)) +
                ",\"journal_flush_ns\":" + std::to_string(ns(before_flush, after_flush)) +
                ",\"dispatch_ns\":" + std::to_string(ns(after_flush, finished)) +
                ",\"unattributed_events\":" + std::to_string(metrics.unattributed_events) + ",\"events\":[";
            bool first = true;
            for (const auto& event : metrics.events) {
                if (!first)
                    fields += ',';
                first = false;
                const auto* table = gen::FindTableByCode(event.table_code);
                fields += "{\"stream\":" + json_string(stream_name(event.stream_code)) +
                          ",\"table\":" + json_string(table ? table->table_name : std::string_view{}) +
                          ",\"kind\":" + json_string(event_kind(event.kind)) +
                          ",\"count\":" + std::to_string(event.count) + "}";
            }
            fields += "],\"callbacks\":[";
            first = true;
            for (const auto& callback : metrics.callbacks) {
                if (!first)
                    fields += ',';
                first = false;
                const auto* table = gen::FindTableByCode(callback.table_code);
                fields += "{\"stream\":" + json_string(stream_name(callback.stream_code)) +
                          ",\"table\":" + json_string(table ? table->table_name : std::string_view{}) +
                          ",\"native_message_type\":" + std::to_string(callback.native_message_type) +
                          ",\"count\":" + std::to_string(callback.count) +
                          ",\"total_ns\":" + std::to_string(callback.total_ns) +
                          ",\"max_ns\":" + std::to_string(callback.max_ns) + "}";
            }
            owner_poll_diagnostics_.capture(fields + "]}");
        }
    }
    return error;
}
void CgateTradingHost::flush_owner_poll_diagnostics() {
    if (const auto fields = owner_poll_diagnostics_.take(); !fields.empty())
        log_event("slow_owner_poll", fields);
}
cg::Plaza2Error CgateTradingHost::stop() {
    assert_owner();
    if (stopped_)
        return stop_error_;
    stopped_ = true;
    flush_owner_poll_diagnostics();
    orders_->set_kill_switch(true);
    log_event("shutdown", "{\"pending_cancellations\":" + std::string(has_pending_cancellations() ? "true" : "false") +
                              ",\"working_orders\":" + (has_working_orders() ? "true" : "false") + "}");
    // Storage failures must never leave gateway handles open. Close first,
    // then attempt to flush the shutdown and close records together.
    const bool release_marker = config_.session.allow_orders && orders_->cancel_policy() == CancelPolicy::SinglePost &&
                                orders_->restart_safe() && shutdown_scopes_.empty() && cancellation_snapshot_ready() &&
                                !journal_failed_ && log_error_.empty();
    const auto session_error = session_.stop();
    try {
        journal_.flush();
        if (release_marker && !session_error && !journal_failed_ && log_error_.empty())
            journal_.complete_single_writer();
    } catch (const std::exception& error) {
        storage_failure(error.what());
    }
    stop_error_ = log_error_.empty()
                      ? session_error
                      : cg::Plaza2Error{.code = cg::Plaza2ErrorCode::RuntimeCallFailed,
                                        .message = "journal storage failure during shutdown: " + log_error_};
    return stop_error_;
}
std::string CgateTradingHost::place(OrderRequest request, std::int64_t socket_receipt_steady_ns) {
    assert_owner();
    if (config_.session.full_order_log_cancel_only)
        return "FullOrderLog cancel-only recovery refuses Add";
    immediate_socket_receipt_ns_ = socket_receipt_steady_ns;
    if ((config_.measure_timings || config_.measure_command_latency) && orders_->queued() == 0)
        immediate_place_timing_ = {{request.client_order_id, std::chrono::duration_cast<std::chrono::nanoseconds>(
                                                                 std::chrono::steady_clock::now().time_since_epoch())
                                                                 .count()}};
    if (!log_error_.empty()) {
        immediate_place_timing_.reset();
        return "storage failure; cancel-only mode blocks Add";
    }
    std::string error;
    if (!session_.full_order_log_entry_ready(request.isin_id))
        error = "FullOrderLog Add requires a live stream and valid committed two-sided current-session book";
    else if (request.type == tr::Plaza2TradeOrderType::Ioc && !order_entry_ready(session_, request.isin_id))
        error = "IOC requires continuous trading; opening-auction IOC is prohibited";
    else
        error = orders_->place(std::move(request));
    if (error.empty())
        dispatch_commands();
    immediate_place_timing_.reset();
    return error;
}
std::string CgateTradingHost::cancel(std::string_view key) {
    assert_owner();
    auto error = orders_->cancel(key);
    if (error.empty())
        dispatch_commands();
    return error;
}
std::string CgateTradingHost::move(std::string_view key, std::string price, std::int32_t quantity, bool dtc_origin,
                                   std::int64_t until_utc_ms) {
    assert_owner();
    if (config_.session.full_order_log_cancel_only)
        return "FullOrderLog cancel-only recovery refuses Move";
    if (!log_error_.empty())
        return "storage failure; cancel-only mode blocks Move";
    const auto order = orders_->orders().find(std::string(key));
    if (order != orders_->orders().end() && !session_.full_order_log_entry_ready(order->second.request.isin_id))
        return "FullOrderLog Move requires a live stream and valid committed two-sided current-session book";
    if (order != orders_->orders().end() && !order_entry_ready(session_, order->second.request.isin_id))
        return "Move requires continuous trading; opening-auction Move is prohibited";
    auto error = orders_->move(key, std::move(price), quantity, dtc_origin, until_utc_ms);
    if (error.empty())
        dispatch_commands();
    return error;
}
std::string CgateTradingHost::cancel_all(std::int32_t isin) {
    assert_owner();
    // A completed, current private reconstruction proves an empty scope.
    // In particular, shutdown after clearing must not create a mass-cancel
    // retry that the closed session cannot acknowledge. Unknown history,
    // pending commands and any nonterminal order still take the normal path.
    if (isin > 0 && config_.orders.sole_instance && cancellation_snapshot_ready() &&
        !orders_->cancellations_pending(isin) &&
        std::none_of(orders_->orders().begin(), orders_->orders().end(), [&](const auto& entry) {
            return entry.second.request.isin_id == isin && !terminal(entry.second.state);
        })) {
        log_event("cancel_all_empty", "{\"isin_id\":" + std::to_string(isin) + ",\"snapshot_confirmed\":true}");
        return {};
    }
    auto error = orders_->cancel_all(isin);
    // A partial refusal still queues the safe instance-owned cancellations.
    if (isin > 0)
        dispatch_commands();
    return error;
}
DtcAddPreparation CgateTradingHost::prepare_dtc_add(OrderRequest request) {
    assert_owner();
    if (!config_.async_dtc_persistence || !dtc_entry_ready(request.isin_id))
        return {.error = "DTC entry is fenced"};
    return orders_->prepare_dtc_add(std::move(request));
}
std::string CgateTradingHost::finish_dtc_add(std::int32_t ext_id, bool persisted) {
    assert_owner();
    if (persisted && (config_.isin_ids.size() != 1 || !dtc_entry_ready(config_.isin_ids.front()))) {
        orders_->fence_dtc_entry();
        return "DTC entry was fenced during persistence";
    }
    auto error = orders_->finish_dtc_add(ext_id, persisted);
    if (error.empty())
        dispatch_commands();
    return error;
}
void CgateTradingHost::fence_dtc_entry() {
    assert_owner();
    orders_->fence_dtc_entry();
}
void CgateTradingHost::set_dtc_cancel_alert(std::string error) {
    assert_owner();
    dtc_cancel_alert_ = std::move(error);
}
void CgateTradingHost::set_dtc_identity_status(bool failed, std::size_t quarantined) {
    assert_owner();
    if (failed && !dtc_identity_failed_)
        orders_->fence_dtc_entry();
    dtc_identity_failed_ |= failed;
    dtc_identity_quarantined_ = quarantined;
}
bool CgateTradingHost::dtc_snapshot_ready() const {
    assert_owner();
    const auto& data = session_.private_state();
    const auto health = session_.runtime_health();
    return cancellation_snapshot_ready() && session_.trade_replay_anchor_ready() && health.private_active &&
           !data.connector_health().transaction_open && log_error_.empty();
}
bool CgateTradingHost::dtc_fill_history_current() const {
    return !dtc_fill_history_gap_ && dtc_snapshot_ready();
}
std::optional<plaza2_trade::CgateFullOrderLogBalance> CgateTradingHost::dtc_balance() const {
    assert_owner();
    return session_.full_order_log_balance();
}
ConnectorHostMarketDataSnapshot CgateTradingHost::dtc_market_data(std::int32_t isin) const {
    assert_owner();
    return project_connector_market_data(session_, isin, true, utc_seconds(), !log_error_.empty());
}
bool CgateTradingHost::dtc_entry_ready(std::int32_t isin) const {
    assert_owner();
    return dtc_snapshot_ready() && !dtc_identity_failed_ && !shutdown_cancellation_requested_ &&
           session_.full_order_log_entry_ready(isin) && order_entry_ready(session_, isin) &&
           std::none_of(orders_->orders().begin(), orders_->orders().end(), [&](const auto& entry) {
               const auto& order = entry.second;
               return order.request.isin_id == isin &&
                      (order.state == OrderState::Unknown || order.operator_action_required || order.add_unconfirmed);
           });
}
bool CgateTradingHost::cancellation_snapshot_ready() const {
    const auto streams = session_.private_state().stream_health();
    const auto online = [&](auto code) {
        const auto row =
            std::find_if(streams.begin(), streams.end(), [&](const auto& s) { return s.stream_code == code; });
        return row != streams.end() && row->online && row->snapshot_complete;
    };
    return !rebuilding_ && session_.runtime_health().connection == 3 && online(gen::StreamCode::kFortsTradeRepl) &&
           online(gen::StreamCode::kFortsUserorderbookRepl);
}
bool CgateTradingHost::cancellation_flat_snapshot(std::int32_t isin) const {
    if (!cancellation_snapshot_ready() || orders_->uncredited_executions_pending(isin))
        return false;
    const auto& data = session_.private_state();
    const auto transport = session_.runtime_health();
    const auto streams = data.stream_health();
    const auto pos = std::find_if(streams.begin(), streams.end(),
                                  [](const auto& s) { return s.stream_code == gen::StreamCode::kFortsPosRepl; });
    const auto life = data.stream_lifenum(gen::StreamCode::kFortsTradeRepl);
    if (data.connector_health().transaction_open || !transport.valid || !transport.private_active ||
        transport.publisher != 3 || transport.reply != 3 || pos == streams.end() || !pos->online ||
        !pos->snapshot_complete || !life || pos->last_trades_lifenum <= 0 ||
        static_cast<std::uint64_t>(pos->last_trades_lifenum) != *life || pos->last_trades_rev < 0)
        return false;
    const auto account = config_.orders.broker_code + config_.orders.client_code;
    if (std::any_of(data.own_orders().begin(), data.own_orders().end(), [&](const auto& row) {
            return row.isin_id == isin && row.client_code == account &&
                   (row.private_amount_rest > 0 || row.public_amount_rest > 0 || row.identity_conflict);
        }))
        return false;
    const auto* position = data.find_position(account, isin, config_.orders.client_code.empty() ? 1 : 2);
    const auto fills = orders_->pending_fill_reservations(isin);
    return (!position || position->xpos == 0) && fills.proof_valid && !fills.buy_overflow && !fills.sell_overflow &&
           fills.buy_quantity == 0 && fills.sell_quantity == 0;
}
void CgateTradingHost::request_shutdown_cancellation(std::int32_t isin) {
    assert_owner();
    shutdown_cancellation_requested_ = true;
    shutdown_scopes_.push_back(isin);
    service_shutdown_cancellations();
}
void CgateTradingHost::service_shutdown_cancellations() {
    // Cached absence during reconnect is not proof. Known exposure still takes
    // the existing risk-reducing cancellation path immediately.
    auto scopes = std::move(shutdown_scopes_);
    shutdown_scopes_.clear();
    for (const auto isin : scopes) {
        const bool known_working =
            std::any_of(orders_->orders().begin(), orders_->orders().end(), [&](const auto& entry) {
                return entry.second.request.isin_id == isin && !terminal(entry.second.state) &&
                       (config_.orders.sole_instance || entry.second.instance_owned);
            });
        if (!cancellation_snapshot_ready() && !known_working) {
            shutdown_scopes_.push_back(isin);
            continue;
        }
        const auto line = "cancel-all " + std::to_string(isin);
        record_operator_input(line, "signal");
        if (orders_->cancel_policy() == CancelPolicy::SinglePost && orders_->cancellations_pending(isin)) {
            if (const auto error = orders_->shutdown_cancel(isin); !error.empty())
                record_local_refusal(line, error, "signal");
            dispatch_commands();
        } else if (const auto error = cancel_all(isin); !error.empty())
            record_local_refusal(line, error, "signal");
    }
}
bool CgateTradingHost::shutdown_reconciliation_pending() const {
    assert_owner();
    return shutdown_cancellation_requested_ &&
           (!shutdown_scopes_.empty() || !cancellation_snapshot_ready() || orders_->uncredited_executions_pending() ||
            (orders_->cancel_policy() == CancelPolicy::SinglePost && !orders_->restart_safe()));
}
void CgateTradingHost::dispatch_commands() {
    const auto now = config_.session.recovery_now ? config_.session.recovery_now() : OrderManager::Clock::now();
    if (!log_error_.empty())
        orders_->set_kill_switch(true);
    orders_->poll(now, config_.utc_now ? config_.utc_now() : utc_seconds());
}
void CgateTradingHost::set_kill_switch(bool enabled) {
    assert_owner();
    if (!enabled && !log_error_.empty())
        throw std::invalid_argument("storage failure; cancel-only mode keeps the kill switch on");
    orders_->set_kill_switch(enabled);
}
std::string CgateTradingHost::storage_ok() {
    assert_owner();
    if (stopped_)
        return "trading host has stopped";
    if (const auto error = check_storage_space(); !error.empty()) {
        storage_failure(error, false);
        return error;
    }
    if (log_error_.empty())
        return {};
    try {
        if (journal_failed_) {
            if (!storage_recovery_requested_) {
                journal_.request_recovery();
                storage_recovery_requested_ = true;
                return "journal recovery pending; repeat storage ok after writer drain";
            }
            if (journal_.recovery_pending())
                return "journal recovery pending; repeat storage ok after writer drain";
        }
        journal_.flush_if_due();
        if (!identifier_reservation_.empty())
            journal_.append("reservation", identifier_reservation_);
        journal_.append("storage_recovered", "{\"kill_switch\":true}");
    } catch (const std::exception& error) {
        storage_recovery_requested_ = false;
        storage_failure(error.what());
        return error.what();
    }
    journal_failed_ = false;
    storage_recovery_requested_ = false;
    log_error_.clear();
    orders_->set_kill_switch(true);
    return {};
}
void CgateTradingHost::record_shutdown_drain(std::string_view reason, bool timed_out) {
    assert_owner();
    log_event(
        "cancel_drain",
        "{\"reason\":" + json_string(reason) + ",\"outcome\":" +
            json_string(timed_out ? "timed_out"
                        : (has_pending_cancellations() || has_working_orders() || shutdown_reconciliation_pending())
                            ? "incomplete"
                            : "completed") +
            ",\"pending_cancellations\":" + (has_pending_cancellations() ? "true" : "false") +
            ",\"reconciliation_pending\":" + (shutdown_reconciliation_pending() ? "true" : "false") +
            ",\"working_orders\":" + (has_working_orders() ? "true" : "false") + "}");
}
void CgateTradingHost::record_operator_input(std::string_view line, std::string_view channel) {
    assert_owner();
    log_event("operator_input", "{\"channel\":" + json_string(channel) + ",\"line\":" + json_string(line) + "}");
}
void CgateTradingHost::record_local_refusal(std::string_view line, std::string_view error, std::string_view channel) {
    assert_owner();
    log_event("local_refusal", "{\"channel\":" + json_string(channel) + ",\"line\":" + json_string(line) +
                                   ",\"error\":" + json_string(error) + "}");
}
bool CgateTradingHost::has_pending_cancellations() const {
    assert_owner();
    return orders_->cancellations_pending();
}
bool CgateTradingHost::has_working_orders() const {
    assert_owner();
    return std::any_of(orders_->orders().begin(), orders_->orders().end(), [&](const auto& entry) {
        return !terminal(entry.second.state) && (config_.orders.sole_instance || entry.second.instance_owned);
    });
}
void CgateTradingHost::report_outstanding_orders(std::ostream& output) const {
    assert_owner();
    bool warned{};
    for (const auto& [key, order] : orders_->orders()) {
        if (terminal(order.state) || (!config_.orders.sole_instance && !order.instance_owned))
            continue;
        if (!warned) {
            output << "moexctl: trading driver is stopping. Working orders may remain on the exchange; "
                      "a disconnect does not cancel them. Confirm venue state through the broker/exchange emergency "
                      "channel.\n";
            warned = true;
        }
        output << "outstanding order client_order_id=" << json_string(key) << " order_id=" << order.order_id
               << " ext_id=" << order.ext_id << " isin_id=" << order.request.isin_id << " sess_id=" << order.sess_id
               << " state=" << order_state_name(order.state) << " remaining=" << order.remaining << '\n';
    }
    output << std::flush;
}
std::string CgateTradingHost::status() const {
    assert_owner();
    const auto& data = session_.private_state();
    const auto sess = current_session_id(data);
    const auto boolean = [](bool value) { return value ? "true" : "false"; };
    const auto decimal = [](const auto& value) { return value ? std::to_string(value->units) : "null"; };
    const auto proof_fields = [](const PositionProof& proof) {
        return "{\"trade_lifenum\":" + std::to_string(proof.trade_lifenum) +
               ",\"calendar_revision\":" + std::to_string(proof.calendar_revision) +
               ",\"last_deal_id\":" + std::to_string(proof.last_deal_id) + ",\"buys\":" + std::to_string(proof.bought) +
               ",\"sells\":" + std::to_string(proof.sold) +
               ",\"day_open_buys\":" + std::to_string(proof.day_open_bought) +
               ",\"day_open_sells\":" + std::to_string(proof.day_open_sold) + "}";
    };
    const auto level_fields = [](const auto& level) {
        return level ? "{\"price_scaled\":" + std::to_string(level->price_scaled) +
                           ",\"quantity\":" + std::to_string(level->volume) + "}"
                     : "null";
    };
    std::string result = "{\"version\":\"1.0.0\",\"queued\":" + std::to_string(orders_->queued()) +
                         ",\"reconstructing\":" + boolean(rebuilding_) +
                         ",\"cgate_key_check_failed\":" + boolean(session_.recovery_status().key_check_failed) +
                         ",\"sess_id\":" + std::to_string(sess) + ",\"log_error\":" + json_string(log_error_) +
                         ",\"journal_failed\":" + boolean(journal_failed_) +
                         ",\"cancel_only\":" + boolean(!log_error_.empty()) + ",\"operator_action_required\":" +
                         boolean(orders_->operator_action_required() || !dtc_cancel_alert_.empty() ||
                                 dtc_identity_failed_ || dtc_identity_quarantined_ != 0) +
                         ",\"kill_switch\":" + boolean(orders_->kill_switch()) +
                         ",\"entry_cutoff_ms\":" + std::to_string(config_.orders.entry_cutoff_ms) +
                         ",\"cancel_incident\":" + boolean(orders_->cancel_incident()) +
                         ",\"transport\":" + transport_fields(session_, config_.session) +
                         ",\"configuration\":{\"allow_orders\":" + boolean(config_.session.allow_orders) +
                         ",\"sole_instance\":" + boolean(config_.orders.sole_instance) +
                         ",\"cancel_policy\":" + json_string(cancel_policy_name(config_.orders.cancel_policy)) +
                         ",\"login_configured\":" + boolean(!config_.orders.login_from.empty()) +
                         ",\"ext_id_begin\":" + std::to_string(config_.orders.ext_id_begin) +
                         ",\"ext_id_end\":" + std::to_string(config_.orders.ext_id_end) +
                         ",\"rate\":" + std::to_string(config_.orders.max_commands_per_second) +
                         ",\"measure_timings\":" + boolean(config_.measure_timings) +
                         ",\"risk\":" + configured_risk_fields(config_) + "}";
    if (!config_.session.full_order_log_stream.settings.empty())
        result += ",\"market_data_source\":\"full_order_log\"";
    if (config_.session.full_order_log_advisory)
        result += ",\"fol_auxiliary\":" + session_.full_order_log_auxiliary_status();
    if (config_.async_dtc_persistence)
        result += ",\"dtc_cancel_alert\":" + json_string(dtc_cancel_alert_) +
                  ",\"dtc_identity_failed\":" + boolean(dtc_identity_failed_) +
                  ",\"dtc_identity_quarantined_records\":" + std::to_string(dtc_identity_quarantined_);
    if (config_.session.full_order_log_cancel_only)
        result += ",\"execution_mode\":\"full_order_log_cancel_only\"";
    const auto anchor = session_.trade_replay_anchor_used();
    const auto life = data.stream_lifenum(gen::StreamCode::kFortsTradeRepl);
    result += ",\"trade_replay\":{\"anchor_ready\":" + std::string(boolean(session_.trade_replay_anchor_ready())) +
              ",\"accepted_lifenum\":" + (life ? std::to_string(*life) : "null") +
              ",\"order_book_startup_barrier_ready\":" + boolean(session_.order_book_snapshot_ready()) +
              ",\"used_anchor\":" +
              (anchor ? "{\"trades_rev\":" + std::to_string(anchor->trades_rev) +
                            ",\"trades_lifenum\":" + std::to_string(anchor->trades_lifenum) +
                            ",\"server_time\":" + std::to_string(anchor->server_time) +
                            ",\"orders_rev\":" + std::to_string(anchor->orders_rev) + "}"
                      : "null") +
              "},\"pos_anchor\":";
    const auto pos = std::find_if(data.stream_health().begin(), data.stream_health().end(),
                                  [](const auto& row) { return row.stream_code == gen::StreamCode::kFortsPosRepl; });
    result += pos == data.stream_health().end()
                  ? "null"
                  : "{\"online\":" + std::string(boolean(pos->online)) +
                        ",\"snapshot_complete\":" + boolean(pos->snapshot_complete) +
                        ",\"trades_rev\":" + std::to_string(pos->last_trades_rev) +
                        ",\"trades_lifenum\":" + std::to_string(pos->last_trades_lifenum) +
                        ",\"server_time\":" + std::to_string(pos->last_server_time) + "}";
    const auto unresolved_json = [&](std::int32_t isin) {
        std::string list = "[";
        for (const auto& item : orders_->unresolved_cancels(isin)) {
            if (list.size() > 1)
                list += ',';
            list += "{\"intent_id\":" + std::to_string(item.intent_id) +
                    ",\"client_order_id\":" + json_string(item.client_order_id) +
                    ",\"target_order_id\":" + std::to_string(item.target_order_id) + ",\"bulk\":" + boolean(item.bulk) +
                    ",\"reason\":" + json_string(item.reason) +
                    ",\"since_utc\":" + std::to_string(item.since_utc_seconds) + "}";
        }
        return list + "]";
    };
    result += ",\"instruments\":[";
    bool first = true;
    for (const auto isin : config_.isin_ids) {
        if (!first)
            result += ',';
        first = false;
        const auto* instrument = data.find_instrument(isin);
        const auto ref_life = data.refdata_lifenum();
        const auto terms = ref_life && sess ? data.find_future_session_terms(isin, sess, *ref_life) : std::nullopt;
        std::string lot_volume_fields;
        if (terms && !config_.session.full_order_log_stream.settings.empty()) {
            // This is the exact d16.8 lot volume used by FOL entry readiness.
            lot_volume_fields = ",\"lot_volume_units\":" +
                                (terms->lot_volume_units ? std::to_string(*terms->lot_volume_units) : "null") +
                                ",\"lot_volume_scale\":" + std::to_string(cg::kPlaza2LotVolumeScale);
        }
        const auto fills = orders_->pending_fill_reservations(isin);
        result +=
            "{\"isin_id\":" + std::to_string(isin) +
            ",\"symbol\":" + (instrument ? json_string(instrument->isin) : "null") + ",\"order_entry_ready\":" +
            boolean(!rebuilding_ && log_error_.empty() && order_entry_ready(session_, isin) &&
                    session_.full_order_log_entry_ready(isin)) +
            ",\"session_terms\":" +
            (terms ? "{\"sess_id\":" + std::to_string(terms->sess_id) +
                         ",\"refdata_lifenum\":" + std::to_string(terms->source.lifenum) +
                         ",\"reference_price_scaled\":" + decimal(terms->settlement_price) + ",\"min_step_scaled\":" +
                         decimal(terms->min_step) + ",\"lower_price_scaled\":" + decimal(terms->bounds.lower) +
                         ",\"upper_price_scaled\":" + decimal(terms->bounds.upper) +
                         ",\"interval_valid\":" + boolean(terms->bounds.interval_valid) + lot_volume_fields + "}"
                   : "null") +
            ",\"pending_fill_reservations\":{\"buy_quantity\":" + std::to_string(fills.buy_quantity) +
            ",\"sell_quantity\":" + std::to_string(fills.sell_quantity) +
            ",\"buy_overflow\":" + boolean(fills.buy_overflow) + ",\"sell_overflow\":" + boolean(fills.sell_overflow) +
            ",\"proof_valid\":" + boolean(fills.proof_valid) +
            ",\"cached_proof_dirty\":" + boolean(fills.cached_proof_dirty) + ",\"cached_position_proof\":" +
            (fills.cached_position_proof ? proof_fields(*fills.cached_position_proof) : "null") +
            "},\"cancel_frozen\":" + boolean(orders_->cancel_frozen(isin)) +
            ",\"cancellations_pending\":" + boolean(orders_->cancellations_pending(isin)) +
            ",\"unresolved_cancels\":" + unresolved_json(isin) + ",\"book\":{";
        if (!config_.session.full_order_log_stream.settings.empty()) {
            const auto authority = full_order_log_authority(config_.session, isin);
            const bool ready = session_.full_order_log_entry_ready(isin);
            const auto level = [&](auto price, auto quantity) {
                return ready ? "{\"price_scaled\":" + std::to_string(price) +
                                   ",\"quantity\":" + std::to_string(quantity) + "}"
                             : "null";
            };
            result += "\"source\":\"full_order_log\",\"valid\":" + std::string(boolean(ready)) +
                      ",\"source_session_id\":" + std::to_string(authority.session_id) +
                      ",\"stream_epoch\":" + std::to_string(authority.epoch) +
                      ",\"source_snapshot_version\":" + std::to_string(authority.revision) +
                      ",\"crossed\":" + boolean(authority.crossed) +
                      ",\"best_bid\":" + level(authority.best_bid, authority.best_bid_quantity) +
                      ",\"best_ask\":" + level(authority.best_ask, authority.best_ask_quantity) +
                      ",\"book_commit_monotonic_ns\":" +
                      std::to_string(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                         authority.committed_at.time_since_epoch())
                                         .count()) +
                      ",\"exchange_moment_ns\":" + std::to_string(authority.exchange_moment_ns);
        } else {
            const auto book = session_.aggr20_projector().snapshot_for_isin(isin);
            const bool book_valid =
                session_.aggr_status().valid && book && instrument && instrument->current_session_member;
            result += "\"valid\":" + std::string(boolean(book_valid)) +
                      ",\"stream_last_callback_utc_ns\":" + std::to_string(last_aggr_receipt_utc_ns_) +
                      ",\"best_bid\":" + (book_valid ? level_fields(book->top_bid) : "null") +
                      ",\"best_ask\":" + (book_valid ? level_fields(book->top_ask) : "null");
            if (book_valid)
                result +=
                    ",\"source_snapshot_version\":" + std::to_string(book->source_snapshot_version) +
                    ",\"last_repl_rev\":" + std::to_string(book->last_repl_rev) + ",\"book_commit_monotonic_ns\":" +
                    std::to_string(
                        std::chrono::duration_cast<std::chrono::nanoseconds>(book->committed_at.time_since_epoch())
                            .count()) +
                    ",\"exchange_moment_ns\":" + std::to_string(book->exchange_moment_ns);
        }
        result += "}}";
    }
    result += "],\"positions\":[";
    first = true;
    for (const auto& position : data.positions()) {
        if (position.account_code != config_.orders.broker_code + config_.orders.client_code)
            continue;
        if (!first)
            result += ',';
        first = false;
        result += "{\"isin_id\":" + std::to_string(position.isin_id) + ",\"xpos\":" + std::to_string(position.xpos) +
                  ",\"account_type\":" + std::to_string(position.account_type) +
                  ",\"last_deal_id\":" + std::to_string(position.last_deal_id) +
                  ",\"buys\":" + std::to_string(position.xbuys_qty) +
                  ",\"sells\":" + std::to_string(position.xsells_qty) +
                  ",\"day_open_buys\":" + std::to_string(position.xday_open_buys_qty) +
                  ",\"day_open_sells\":" + std::to_string(position.xday_open_sells_qty) + "}";
    }
    result += "],\"exchange_messages\":[";
    first = true;
    for (const auto& message : exchange_messages_) {
        if (!first)
            result += ',';
        first = false;
        result += exchange_message_fields(message);
    }
    result += "],\"orders\":[";
    first = true;
    for (const auto& [key, order] : orders_->orders()) {
        if (!first)
            result += ',';
        first = false;
        result +=
            "{\"client_order_id\":" + json_string(key) + ",\"order_id\":" + std::to_string(order.order_id) +
            ",\"instance_owned\":" + boolean(order.instance_owned) + ",\"ext_id\":" + std::to_string(order.ext_id) +
            ",\"sess_id\":" + std::to_string(order.sess_id) + ",\"isin_id\":" + std::to_string(order.request.isin_id) +
            ",\"side\":" + json_string(order.request.side == tr::Plaza2TradeSide::Buy ? "buy" : "sell") +
            ",\"price\":" + json_string(order.request.price) +
            ",\"quantity\":" + std::to_string(order.request.quantity) +
            ",\"state\":" + json_string(order_state_name(order.state)) +
            ",\"remaining\":" + std::to_string(order.remaining) + ",\"executed\":" + std::to_string(order.executed) +
            ",\"execution_baseline_known\":" + boolean(order.execution_baseline_known) +
            ",\"operator_action_required\":" + boolean(order.operator_action_required) +
            ",\"last_error\":" + json_string(order.last_error) + "}";
    }
    return result + "]}";
}

} // namespace moex::connector_host
