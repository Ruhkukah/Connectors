#include "moex/twime_trade/twime_live_session_runner.hpp"

#include "twime_generated_messages.hpp"

#include "moex/twime_trade/transport/twime_credential_redaction.hpp"
#include "moex/twime_trade/transport/twime_endpoint_resolver.hpp"
#include "moex/twime_trade/transport/twime_test_network_gate.hpp"

#include <sstream>

namespace moex::twime_trade {

namespace {

std::string state_name(TwimeSessionState state) {
    switch (state) {
    case TwimeSessionState::Created:
        return "Created";
    case TwimeSessionState::Connecting:
        return "Connecting";
    case TwimeSessionState::Establishing:
        return "Establishing";
    case TwimeSessionState::Active:
        return "Active";
    case TwimeSessionState::Terminating:
        return "Terminating";
    case TwimeSessionState::Terminated:
        return "Terminated";
    case TwimeSessionState::Rejected:
        return "Rejected";
    case TwimeSessionState::Faulted:
        return "Faulted";
    case TwimeSessionState::Recovering:
        return "Recovering";
    }
    return "Unknown";
}

bool is_external_endpoint(const transport::TwimeTcpConfig& config) {
    return !transport::twime_is_explicit_loopback_host(config.endpoint.host);
}

} // namespace

TwimeLiveSessionRunner::TwimeLiveSessionRunner(TwimeLiveSessionConfig config,
                                               TwimeSessionPersistenceStore& persistence_store,
                                               TwimeSessionClock& session_clock)
    : config_(std::move(config)), persistence_store_(persistence_store), recovery_store_(persistence_store_),
      session_clock_(session_clock), transport_(config_.tcp),
      session_(config_.session, transport_, recovery_store_, session_clock_) {
    health_ = make_twime_session_health_snapshot(session_, false, transport_.metrics(), metrics_);
}

void TwimeLiveSessionRunner::set_time_source(TimeSource time_source) {
    time_source_ = std::move(time_source);
    transport_.set_time_source(time_source_);
}

void TwimeLiveSessionRunner::set_wall_clock_source(WallClockSource wall_clock_source) {
    wall_clock_source_ = std::move(wall_clock_source);
}

TwimeLiveSessionRunResult TwimeLiveSessionRunner::start() {
    if (started_) {
        return fail("live session runner already started");
    }

    if (const auto gate = validate_operator_arms(); !gate.ok) {
        return gate;
    }
    if (const auto creds = load_credentials(); !creds.ok) {
        return creds;
    }

    const auto snapshot = persistence_store_.load(config_.session.session_id);
    if (snapshot.has_value()) {
        append_operator_log("loaded persisted session snapshot");
    }

    external_session_path_ = is_external_endpoint(config_.tcp);
    append_operator_log(transport::format_twime_test_network_banner(config_.tcp.runtime_arm_state.test_network_armed));
    if (config_.tcp.runtime_arm_state.test_session_armed) {
        append_operator_log("[TEST-SESSION-ARMED]");
    }
    append_operator_log("endpoint=" + config_.tcp.endpoint.host + ":" + std::to_string(config_.tcp.endpoint.port));
    append_operator_log("credentials_source=" +
                        std::string(config_.credentials.source == transport::TwimeCredentialSource::Env    ? "env"
                                    : config_.credentials.source == transport::TwimeCredentialSource::File ? "file"
                                                                                                           : "none"));

    if (config_.policy.align_session_clock_to_wall_time) {
        const auto wall_ms = wall_clock_source_
                                 ? wall_clock_source_()
                                 : static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                                                  std::chrono::system_clock::now().time_since_epoch())
                                                                  .count());
        if (wall_ms > session_clock_.now_ms()) {
            session_clock_.advance(wall_ms - session_clock_.now_ms());
        }
    }

    ++metrics_.reconnect_attempts;
    started_ = true;
    session_.apply_command({.type = TwimeSessionCommandType::Connect});
    refresh_health();
    return {.ok = true, .message = "live session start requested"};
}

TwimeLiveSessionRunResult TwimeLiveSessionRunner::poll_once() {
    if (!started_) {
        return fail("live session runner not started");
    }

    sync_session_clock();
    maybe_attempt_reconnect();
    session_.poll_transport();
    session_.on_timer_tick();

    auto events = session_.drain_events();
    update_twime_session_metrics(metrics_, events, session_clock_.now_ms());
    handle_session_events(events);
    refresh_health();
    persist_snapshot();

    if (session_.state() == TwimeSessionState::Establishing && establish_sent_seen_ &&
        session_clock_.now_ms() > establish_started_ms_ + config_.policy.establish_deadline_ms) {
        append_operator_log("establish deadline exceeded");
        transport_.close();
        session_.force_fault("Establish deadline exceeded");
        refresh_health();
        persist_snapshot();
        maybe_schedule_reconnect();
        return {.ok = false, .message = "Establish deadline exceeded"};
    }

    if (session_.state() == TwimeSessionState::Faulted) {
        maybe_schedule_reconnect();
    }

    return {.ok = true, .message = "poll completed"};
}

TwimeLiveSessionRunResult TwimeLiveSessionRunner::request_retransmit(std::uint64_t from_seq_no, std::uint32_t count) {
    if (session_.state() != TwimeSessionState::Active) {
        return fail("RetransmitRequest needs an Active session");
    }
    const auto next = session_.sequence_state().next_expected_inbound_seq();
    if (from_seq_no == 0 || count == 0 || from_seq_no >= next || count > next - from_seq_no ||
        session_.retransmission_pending()) {
        return fail("RetransmitRequest needs a completed range and no outstanding request");
    }
    session_.apply_command(
        {.type = TwimeSessionCommandType::RequestRetransmit, .from_seq_no = from_seq_no, .count = count});
    if (!session_.retransmission_pending()) {
        return fail("RetransmitRequest was not sent");
    }
    append_operator_log("operator RetransmitRequest FromSeqNo=" + std::to_string(from_seq_no) +
                        " Count=" + std::to_string(count));
    return {.ok = true, .message = "retransmit requested"};
}

TwimeLiveSessionRunResult TwimeLiveSessionRunner::request_stop() {
    stop_requested_ = true;
    if (session_.state() == TwimeSessionState::Active || session_.state() == TwimeSessionState::Recovering ||
        session_.state() == TwimeSessionState::Establishing) {
        session_.apply_command({.type = TwimeSessionCommandType::SendTerminate});
        terminate_started_ms_ = session_clock_.now_ms();
        append_operator_log("operator requested graceful terminate");
    } else {
        transport_.close();
    }
    refresh_health();
    return {.ok = true, .message = "stop requested"};
}

TwimeLiveSessionRunResult TwimeLiveSessionRunner::abort_connection() {
    stop_requested_ = true;
    transport_.close();
    append_operator_log("connection closed without Terminate on operator request");
    refresh_health();
    persist_snapshot();
    return {.ok = true, .message = "connection closed without Terminate"};
}

TwimeLiveSessionRunResult TwimeLiveSessionRunner::stop_if_needed() {
    if (!stop_requested_) {
        return {.ok = true, .message = "no stop requested"};
    }
    if (session_.state() == TwimeSessionState::Terminated || session_.state() == TwimeSessionState::Rejected ||
        session_.state() == TwimeSessionState::Faulted) {
        transport_.close();
        refresh_health();
        persist_snapshot();
        return {.ok = true, .message = "runner stopped"};
    }
    if (session_.state() == TwimeSessionState::Terminating &&
        session_clock_.now_ms() > terminate_started_ms_ + config_.policy.graceful_terminate_timeout_ms) {
        transport_.close();
        append_operator_log("graceful terminate timeout elapsed");
        refresh_health();
        persist_snapshot();
        return {.ok = true, .message = "terminate timeout reached"};
    }
    return {.ok = true, .message = "stop still in progress"};
}

bool TwimeLiveSessionRunner::reconnect_due() const noexcept {
    return reconnect_scheduled_ && session_clock_.now_ms() >= reconnect_due_ms_;
}

const TwimeSessionHealthSnapshot& TwimeLiveSessionRunner::health_snapshot() const noexcept {
    return health_;
}

const TwimeSessionMetrics& TwimeLiveSessionRunner::session_metrics() const noexcept {
    return metrics_;
}

const transport::TwimeTcpTransport& TwimeLiveSessionRunner::transport() const noexcept {
    return transport_;
}

const std::vector<std::string>& TwimeLiveSessionRunner::operator_log_lines() const noexcept {
    return operator_log_lines_;
}

const std::vector<std::string>& TwimeLiveSessionRunner::cert_log_lines() const noexcept {
    return session_.cert_log_lines();
}

const TwimeSession& TwimeLiveSessionRunner::session() const noexcept {
    return session_;
}

bool TwimeLiveSessionRunner::ready_for_application_order_flow() const {
    return session_.state() == TwimeSessionState::Active &&
           TwimeManualOperatorGate::validate_test_order_send(config_.tcp, config_.tcp.runtime_arm_state).allowed;
}

TwimeSession* TwimeLiveSessionRunner::order_entry_session() {
    if (!TwimeManualOperatorGate::validate_test_order_send(config_.tcp, config_.tcp.runtime_arm_state).allowed) {
        return nullptr;
    }
    return &session_;
}

bool TwimeLiveSessionRunner::establish_deadline_expired() const noexcept {
    return session_.state() == TwimeSessionState::Establishing && establish_sent_seen_ &&
           session_clock_.now_ms() > establish_started_ms_ + config_.policy.establish_deadline_ms;
}

TwimeLiveSessionRunner::TimePoint TwimeLiveSessionRunner::now() const {
    return time_source_ ? time_source_() : std::chrono::steady_clock::now();
}

void TwimeLiveSessionRunner::sync_session_clock() {
    const auto current = now();
    if (!has_last_time_point_) {
        last_time_point_ = current;
        has_last_time_point_ = true;
        return;
    }
    const auto delta = std::chrono::duration_cast<std::chrono::milliseconds>(current - last_time_point_);
    if (delta.count() > 0) {
        session_clock_.advance(static_cast<std::uint64_t>(delta.count()));
        // Move by exactly what was counted, keeping the sub-millisecond rest for the next call. Setting it to
        // `current` dropped that rest on every poll. With the order script's ~1 ms polls the session clock ran
        // about 10% slow on TEST (a 60 s wait took 65.8 s). Heartbeat holds poll every 10 ms and were not
        // measurably affected (about 505 ms between heartbeats before and after); the 9 Dec MissedHeartbeat
        // was fixed separately by sending heartbeats at half the keepalive interval.
        last_time_point_ += delta;
    }
}

void TwimeLiveSessionRunner::refresh_health() {
    const bool transport_open = transport_.state() == transport::TwimeTransportState::Open ||
                                transport_.state() == transport::TwimeTransportState::Opening;
    health_ = make_twime_session_health_snapshot(session_, transport_open, transport_.metrics(), metrics_);
}

void TwimeLiveSessionRunner::append_operator_log(std::string line) {
    // A long-running session logs a line per heartbeat; keep the most recent lines only.
    constexpr std::size_t kMaxOperatorLogLines = 16384;
    if (operator_log_lines_.size() >= kMaxOperatorLogLines * 2) {
        operator_log_lines_.erase(operator_log_lines_.begin(),
                                  operator_log_lines_.begin() + static_cast<std::ptrdiff_t>(kMaxOperatorLogLines));
    }
    operator_log_lines_.push_back(std::move(line));
}

void TwimeLiveSessionRunner::persist_snapshot() {
    // Only the session writes recovery positions; the runner adds its health figures to what the session saved.
    // Until this runner's session has saved under its own ownership, the runner writes nothing: no position of
    // its own, no health figures over an earlier run's, and no claim on the folder's writer lock.
    if (!session_.recovery_state_saved()) {
        return;
    }
    // Most polls change none of the figures the runner adds; skip the load, copies and comparison then.
    const auto current = make_twime_session_persistence_snapshot(health_, {});
    if (last_persisted_health_.has_value() && last_persisted_health_->reject_seen == current.reject_seen &&
        last_persisted_health_->last_reject_code == current.last_reject_code &&
        last_persisted_health_->active_keepalive_interval_ms == current.active_keepalive_interval_ms &&
        last_persisted_health_->reconnect_attempt_count == current.reconnect_attempt_count &&
        last_persisted_health_->last_transition_time_ms == current.last_transition_time_ms) {
        return;
    }
    auto snapshot = persistence_store_.load(config_.session.session_id);
    if (!snapshot.has_value() || snapshot->recovery_state.untrusted) {
        return;
    }
    const auto health = make_twime_session_persistence_snapshot(health_, snapshot->recovery_state);
    snapshot->reject_seen = health.reject_seen;
    snapshot->last_reject_code = health.last_reject_code;
    snapshot->active_keepalive_interval_ms = health.active_keepalive_interval_ms;
    snapshot->reconnect_attempt_count = health.reconnect_attempt_count;
    snapshot->last_transition_time_ms = health.last_transition_time_ms;
    if (!persistence_store_.save(config_.session.session_id, *snapshot)) {
        append_operator_log("session snapshot could not be saved");
        return;
    }
    last_persisted_health_ = current;
}

TwimeLiveSessionRunResult TwimeLiveSessionRunner::fail(std::string message) {
    append_operator_log("FAULT " + message);
    refresh_health();
    persist_snapshot();
    return {.ok = false, .message = std::move(message)};
}

void TwimeLiveSessionRunner::handle_session_events(std::span<const TwimeSessionEvent> events) {
    for (const auto& event : events) {
        switch (event.type) {
        case TwimeSessionEventType::OutboundMessage:
            append_operator_log("outbound " + event.message_name);
            if (event.template_id == static_cast<std::uint16_t>(moex::twime_sbe::TwimeTemplateId::Establish)) {
                establish_sent_seen_ = true;
                establish_started_ms_ = session_clock_.now_ms();
            }
            break;
        case TwimeSessionEventType::InboundMessage:
            if (event.template_id == static_cast<std::uint16_t>(moex::twime_sbe::TwimeTemplateId::EstablishmentAck)) {
                transport_open_seen_ = true;
                append_operator_log("EstablishmentAck received");
            } else if (event.template_id ==
                       static_cast<std::uint16_t>(moex::twime_sbe::TwimeTemplateId::EstablishmentReject)) {
                append_operator_log("EstablishmentReject received");
            }
            break;
        case TwimeSessionEventType::HeartbeatSent:
            append_operator_log("Sequence sent");
            break;
        case TwimeSessionEventType::HeartbeatReceived:
            append_operator_log("Sequence received");
            break;
        case TwimeSessionEventType::TerminateReceived:
            append_operator_log("Terminate received");
            break;
        case TwimeSessionEventType::EstablishmentRejected:
            append_operator_log("session rejected code=" + std::to_string(event.reason_code));
            break;
        case TwimeSessionEventType::Faulted:
            append_operator_log("session faulted: " + event.summary);
            break;
        case TwimeSessionEventType::InboundSilenceTimeout:
            append_operator_log("inbound silence timeout after " + std::to_string(event.reason_code) + "ms");
            break;
        case TwimeSessionEventType::PeerClosed:
        case TwimeSessionEventType::PeerClosedCleanAfterTerminateResponse:
        case TwimeSessionEventType::PeerClosedUnexpectedWhileTerminating:
            append_operator_log("peer close: " + event.summary);
            break;
        case TwimeSessionEventType::StateChanged:
            append_operator_log("state=" + state_name(event.state) + " " + event.summary);
            break;
        default:
            break;
        }
    }
}

bool TwimeLiveSessionRunner::should_schedule_reconnect() const noexcept {
    return config_.policy.reconnect_enabled && !stop_requested_ &&
           metrics_.reconnect_attempts < config_.policy.max_reconnect_attempts &&
           session_.state() == TwimeSessionState::Faulted;
}

void TwimeLiveSessionRunner::maybe_schedule_reconnect() {
    if (!should_schedule_reconnect() || reconnect_scheduled_) {
        return;
    }
    reconnect_scheduled_ = true;
    reconnect_due_ms_ = session_clock_.now_ms() + 1000;
    append_operator_log("Reconnect scheduled");
}

void TwimeLiveSessionRunner::maybe_attempt_reconnect() {
    if (!reconnect_due()) {
        return;
    }
    reconnect_scheduled_ = false;
    append_operator_log("Attempting reconnect");
    ++metrics_.reconnect_attempts;
    session_.apply_command({.type = TwimeSessionCommandType::Connect});
}

TwimeLiveSessionRunResult TwimeLiveSessionRunner::validate_operator_arms() const {
    if (const auto connect_gate =
            TwimeManualOperatorGate::validate_transport_connect(config_.tcp, config_.tcp.runtime_arm_state);
        !connect_gate.allowed) {
        return {.ok = false, .message = connect_gate.reason};
    }
    if (const auto session_gate =
            TwimeManualOperatorGate::validate_session_start(config_.tcp, config_.tcp.runtime_arm_state);
        !session_gate.allowed) {
        return {.ok = false, .message = session_gate.reason};
    }
    return {.ok = true, .message = "operator gate passed"};
}

TwimeLiveSessionRunResult TwimeLiveSessionRunner::load_credentials() {
    const auto maybe_credentials = transport::load_twime_credentials(config_.credentials);
    if (!maybe_credentials.has_value()) {
        return {.ok = false, .message = "missing TWIME credentials from configured local source"};
    }
    config_.session.credentials = maybe_credentials->credentials;
    append_operator_log("credentials=" + transport::redact_twime_credentials(config_.session.credentials));
    return {.ok = true, .message = "credentials loaded"};
}

} // namespace moex::twime_trade
