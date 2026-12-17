#include "moex/twime_trade/twime_session.hpp"

#include "moex/twime_trade/transport/twime_credential_redaction.hpp"
#include "moex/twime_sbe/twime_schema.hpp"
#include "twime_generated_messages.hpp"

#include <algorithm>
#include <limits>
#include <utility>

namespace moex::twime_trade {

namespace {

using moex::twime_sbe::DecodedTwimeField;
using moex::twime_sbe::DecodedTwimeMessage;
using moex::twime_sbe::kTwimeTimestampNull;
using moex::twime_sbe::TwimeDecodeError;
using moex::twime_sbe::TwimeDirection;
using moex::twime_sbe::TwimeEncodeRequest;
using moex::twime_sbe::TwimeFieldInput;
using moex::twime_sbe::TwimeFieldKind;
using moex::twime_sbe::TwimeFieldValue;
using moex::twime_sbe::TwimeLayer;
using moex::twime_sbe::TwimeTemplateId;

const DecodedTwimeField* find_field(const DecodedTwimeMessage& message, std::string_view name) {
    for (const auto& field : message.fields) {
        if (field.metadata != nullptr && field.metadata->name == name) {
            return &field;
        }
    }
    return nullptr;
}

std::optional<std::uint64_t> field_unsigned(const DecodedTwimeMessage& message, std::string_view name) {
    const auto* field = find_field(message, name);
    if (field == nullptr) {
        return std::nullopt;
    }

    const auto& type = *field->metadata->type;
    if (type.kind == TwimeFieldKind::TimeStamp && field->value.unsigned_value == kTwimeTimestampNull) {
        return std::nullopt;
    }

    if (field->metadata->nullable && field->metadata->has_null_value &&
        field->value.unsigned_value == field->metadata->null_value) {
        return std::nullopt;
    }
    return field->value.unsigned_value;
}

std::optional<std::int64_t> field_signed(const DecodedTwimeMessage& message, std::string_view name) {
    const auto* field = find_field(message, name);
    if (field == nullptr) {
        return std::nullopt;
    }

    const auto& type = *field->metadata->type;
    if (type.kind == TwimeFieldKind::Primitive && (type.primitive_type == moex::twime_sbe::TwimePrimitiveType::Int8 ||
                                                   type.primitive_type == moex::twime_sbe::TwimePrimitiveType::Int16 ||
                                                   type.primitive_type == moex::twime_sbe::TwimePrimitiveType::Int32 ||
                                                   type.primitive_type == moex::twime_sbe::TwimePrimitiveType::Int64)) {
        return field->value.signed_value;
    }
    return static_cast<std::int64_t>(field->value.unsigned_value);
}

TwimeEncodeRequest build_request(TwimeTemplateId template_id, std::initializer_list<TwimeFieldInput> fields = {}) {
    TwimeEncodeRequest request;
    request.template_id = static_cast<std::uint16_t>(template_id);
    if (const auto* metadata = moex::twime_sbe::TwimeSchemaView::find_message_by_template_id(request.template_id)) {
        request.message_name = std::string(metadata->name);
    }
    request.fields.assign(fields.begin(), fields.end());
    return request;
}

constexpr std::int64_t kHourMs = 60LL * 60 * 1000;
constexpr std::int64_t kDayMs = 24 * kHourMs;
constexpr std::uint64_t kTerminationSequenceReset = 11;

std::int64_t floor_div(std::int64_t value, std::int64_t divisor) {
    const auto quotient = value / divisor;
    return (value % divisor != 0 && (value < 0) != (divisor < 0)) ? quotient - 1 : quotient;
}

// The exchange resets its message counter some time between 01:00 and 05:00 Moscow time (UTC+3, no daylight
// saving), that is between 22:00 and 02:00 UTC. Window k runs from k days minus 2 hours to k days plus 2 hours
// after the Unix epoch. Returns whether any window overlaps (from_ms, to_ms]; an unknown start (zero) counts
// as overlapping.
bool counter_reset_window_between(std::uint64_t from_ms, std::uint64_t to_ms) {
    if (from_ms == 0) {
        return true;
    }
    if (to_ms <= from_ms) {
        return false;
    }
    const auto from = static_cast<std::int64_t>(from_ms);
    const auto first_window = floor_div(from - 2 * kHourMs, kDayMs) + 1;
    const auto first_window_start = first_window * kDayMs - 2 * kHourMs;
    return first_window_start <= static_cast<std::int64_t>(to_ms);
}

bool is_closed_state(TwimeSessionState state) noexcept {
    return state == TwimeSessionState::Faulted || state == TwimeSessionState::Rejected ||
           state == TwimeSessionState::Terminated;
}

bool try_add_u64(std::uint64_t left, std::uint64_t right, std::uint64_t& out) {
    if (left > std::numeric_limits<std::uint64_t>::max() - right) {
        return false;
    }
    out = left + right;
    return true;
}

} // namespace

TwimeSession::TwimeSession(TwimeSessionConfig config, transport::ITwimeByteTransport& transport,
                           TwimeRecoveryStateStore& recovery_store, TwimeSessionClock& clock)
    : config_(std::move(config)), transport_(transport), recovery_store_(recovery_store), clock_(clock),
      frame_assembler_(config_.max_frame_size), outbound_journal_(config_.journal_capacity),
      inbound_journal_(config_.journal_capacity),
      rate_limit_model_(config_.max_total_messages_per_window, config_.max_trading_messages_per_window,
                        config_.max_heartbeats_per_second, config_.rate_limit_window_ms),
      transport_read_buffer_(std::max<std::size_t>(config_.max_frame_size, moex::twime_sbe::kTwimeMessageHeaderSize)) {
    recovery_state_.recovery_epoch = config_.initial_recovery_epoch;
    peer_keepalive_interval_ms_ = config_.keepalive_interval_ms;
}

TwimeSessionState TwimeSession::state() const noexcept {
    return state_;
}

std::optional<std::int64_t> TwimeSession::last_reject_code() const noexcept {
    return last_reject_code_;
}

const TwimeSequenceState& TwimeSession::sequence_state() const noexcept {
    return sequence_state_;
}

const TwimeRecoveryState& TwimeSession::recovery_state() const noexcept {
    return recovery_state_;
}

const TwimeOutboundJournal& TwimeSession::outbound_journal() const noexcept {
    return outbound_journal_;
}

const TwimeInboundJournal& TwimeSession::inbound_journal() const noexcept {
    return inbound_journal_;
}

const std::vector<std::string>& TwimeSession::cert_log_lines() const noexcept {
    return cert_log_lines_;
}

std::uint32_t TwimeSession::active_keepalive_interval_ms() const noexcept {
    return peer_keepalive_interval_ms_;
}

void TwimeSession::set_application_listener(TwimeApplicationListener* listener) noexcept {
    application_listener_ = listener;
}

TwimeApplicationSendResult TwimeSession::send_application_message(const TwimeEncodeRequest& request) {
    TwimeApplicationSendResult result;
    if (state_ != TwimeSessionState::Active) {
        result.status = TwimeApplicationSendStatus::SessionNotActive;
        return result;
    }

    const auto* metadata = moex::twime_sbe::TwimeSchemaView::find_message_by_name(request.message_name);
    if (metadata == nullptr || metadata->template_id != request.template_id ||
        metadata->layer != TwimeLayer::Application || metadata->direction != TwimeDirection::ClientToServer) {
        result.status = TwimeApplicationSendStatus::NotClientApplicationMessage;
        return result;
    }

    std::vector<std::byte> bytes;
    if (codec_.encode_message(request, bytes) != TwimeDecodeError::Ok) {
        result.status = TwimeApplicationSendStatus::EncodeFailed;
        return result;
    }

    TwimeRateLimitDecision rate_limit{};
    switch (send_encoded(std::move(bytes), *metadata, TwimeSessionEventType::OutboundMessage,
                         std::string(metadata->name) + " sent", &rate_limit, &result.sequence_number)) {
    case OutboundResult::Sent:
        result.status = TwimeApplicationSendStatus::Sent;
        break;
    case OutboundResult::SoftRateLimited:
        result.status = TwimeApplicationSendStatus::RateLimited;
        result.retry_after_ms = rate_limit.retry_after_ms;
        result.sequence_number = 0;
        break;
    case OutboundResult::Failed:
        result.status = TwimeApplicationSendStatus::NotSentSessionFaulted;
        break;
    }
    return result;
}

void TwimeSession::apply_command(const TwimeSessionCommand& command) {
    switch (command.type) {
    case TwimeSessionCommandType::Connect:
        connect();
        break;
    case TwimeSessionCommandType::SendTerminate:
        send_terminate();
        break;
    case TwimeSessionCommandType::SendHeartbeat:
        send_heartbeat();
        break;
    case TwimeSessionCommandType::RequestRetransmit:
        request_retransmit_by_command(command.from_seq_no, command.count);
        break;
    case TwimeSessionCommandType::PollTransport:
        poll_transport();
        break;
    }
}

void TwimeSession::fault(TwimeSessionEvent event) {
    // One shape for every fault: the event records the state the session was in, then the state changes.
    event.state = state_;
    auto summary = event.summary;
    append_event(std::move(event));
    transition_to(TwimeSessionState::Faulted, std::move(summary));
}

void TwimeSession::force_fault(std::string summary) {
    fault(TwimeSessionEvent{.type = TwimeSessionEventType::Faulted, .summary = std::move(summary)});
}

void TwimeSession::on_timer_tick() {
    // Recovery can take many request rounds; the session must keep its heartbeat up meanwhile.
    if (state_ != TwimeSessionState::Active && !(state_ == TwimeSessionState::Recovering && heartbeat_due_ms_ != 0)) {
        return;
    }

    if (config_.recovery_progress_timeout_ms != 0 &&
        (recovery_target_next_seq_ != 0 || pending_retransmission_.active) &&
        clock_.now_ms() > recovery_progress_due_ms_) {
        // Heartbeats keep arriving, but the missing messages do not. Waiting longer would keep orders blocked (or,
        // for an operator re-request, the request slot taken) without an end; the next session asks again from
        // the saved position. The range reported is what is still outstanding: the missing messages, or else
        // the rest of an operator's re-request of messages already processed.
        const bool messages_missing = recovery_target_next_seq_ != 0;
        fault(TwimeSessionEvent{
            .type = TwimeSessionEventType::RecoveryStalled,
            .gap_from = messages_missing ? sequence_state_.next_expected_inbound_seq()
                                         : pending_retransmission_.expected_next_seq,
            .gap_to = messages_missing
                          ? recovery_target_next_seq_ - 1
                          : pending_retransmission_.requested_from_seq + pending_retransmission_.requested_count - 1,
            .summary = "no progress on missing messages within recovery_progress_timeout_ms",
        });
        return;
    }

    const auto silence_limit_ms =
        static_cast<std::uint64_t>(config_.inbound_silence_timeout_intervals) * peer_keepalive_interval_ms_;
    if (silence_limit_ms != 0 && inbound_seen_ && clock_.now_ms() > last_inbound_ms_ + silence_limit_ms) {
        // The peer is gone or the path is dead. Requests in flight have an unknown outcome from here on.
        fault(TwimeSessionEvent{
            .type = TwimeSessionEventType::InboundSilenceTimeout,
            .reason_code = static_cast<std::int64_t>(clock_.now_ms() - last_inbound_ms_),
            .summary = "no inbound message within the silence timeout",
        });
        return;
    }
    if (clock_.now_ms() < heartbeat_due_ms_) {
        return;
    }
    send_heartbeat();
}

void TwimeSession::poll_transport() {
    // A failed or rejected session has released its connection; nothing more is written or read. After the
    // exchange's Terminate the session still reads, only to see the peer close the connection.
    if (state_ == TwimeSessionState::Created || state_ == TwimeSessionState::Faulted ||
        state_ == TwimeSessionState::Rejected) {
        return;
    }
    if (state_ != TwimeSessionState::Terminated && transport_.state() == transport::TwimeTransportState::Open &&
        !flush_pending_outbound_bytes()) {
        return;
    }

    while (true) {
        const auto result = transport_.poll_read(transport_read_buffer_);
        switch (result.status) {
        case transport::TwimeTransportStatus::WouldBlock:
            if (result.event == transport::TwimeTransportEvent::ReconnectSuppressed) {
                append_event(TwimeSessionEvent{
                    .type = TwimeSessionEventType::ReconnectTooFast,
                    .state = state_,
                    .summary = "transport suppressed reconnect attempt before 1000ms",
                });
            }
            return;
        case transport::TwimeTransportStatus::RemoteClosed:
            handle_peer_close("transport remote close");
            return;
        case transport::TwimeTransportStatus::Ok:
            if (result.event == transport::TwimeTransportEvent::OpenSucceeded && result.bytes_transferred == 0) {
                on_transport_opened("transport connected");
                if (state_ == TwimeSessionState::Faulted || !flush_pending_outbound_bytes()) {
                    return;
                }
                continue;
            }
            if (result.bytes_transferred == 0) {
                fault(TwimeSessionEvent{
                    .type = TwimeSessionEventType::Faulted,
                    .summary = "transport returned zero-byte successful read",
                });
                frame_assembler_.reset();
                return;
            }
            break;
        case transport::TwimeTransportStatus::Closed:
            return;
        case transport::TwimeTransportStatus::Fault:
        case transport::TwimeTransportStatus::InvalidState:
        case transport::TwimeTransportStatus::BufferTooSmall:
            fault(TwimeSessionEvent{
                .type = TwimeSessionEventType::Faulted,
                .summary = "transport read fault",
            });
            frame_assembler_.reset();
            return;
        }

        const auto feed_result =
            frame_assembler_.feed(std::span<const std::byte>(transport_read_buffer_.data(), result.bytes_transferred));
        if (feed_result.error != TwimeDecodeError::Ok && feed_result.error != TwimeDecodeError::NeedMoreData) {
            fault(TwimeSessionEvent{
                .type = TwimeSessionEventType::Faulted,
                .summary = "TWIME frame assembler rejected inbound byte stream",
            });
            frame_assembler_.reset();
            return;
        }

        while (frame_assembler_.has_frame()) {
            auto frame = frame_assembler_.pop_frame();
            if (state_ == TwimeSessionState::Terminated) {
                // The stream ended with Terminate; anything after it is not processed or numbered.
                continue;
            }
            process_inbound_frame(std::move(frame.bytes));
            if (state_ == TwimeSessionState::Faulted || state_ == TwimeSessionState::Rejected) {
                frame_assembler_.reset();
                return;
            }
        }
    }
}

void TwimeSession::on_transport_opened(std::string summary) {
    transition_to(TwimeSessionState::Connecting, std::move(summary));
    transition_to(TwimeSessionState::Establishing, "emitting Establish");
    send_establish();
}

std::vector<TwimeSessionEvent> TwimeSession::drain_events() {
    return std::exchange(pending_events_, {});
}

void TwimeSession::connect() {
    if (is_reconnect_too_fast()) {
        append_event(TwimeSessionEvent{
            .type = TwimeSessionEventType::ReconnectTooFast,
            .state = state_,
            .summary = "Connect attempted less than 1000ms after previous Establish attempt",
        });
        return;
    }

    // Faulted is a valid starting point: the caller decides when a reconnect is appropriate, and the recovery
    // snapshot left by the fault is dirty, so the new session reconciles sequence numbers on EstablishmentAck.
    if (state_ != TwimeSessionState::Created && state_ != TwimeSessionState::Terminated &&
        state_ != TwimeSessionState::Rejected && state_ != TwimeSessionState::Faulted) {
        return;
    }

    const auto snapshot = recovery_store_.load(config_.session_id);
    constexpr auto kSequenceNull = std::numeric_limits<std::uint64_t>::max();
    if (snapshot.has_value() &&
        (snapshot->next_expected_inbound_seq == 0 || snapshot->next_expected_inbound_seq == kSequenceNull ||
         snapshot->next_outbound_seq == 0 || snapshot->next_outbound_seq == kSequenceNull)) {
        fault(TwimeSessionEvent{
            .type = TwimeSessionEventType::RecoveryStateUnusable,
            .summary = "saved recovery state holds an impossible position; reconcile and remove it before connecting",
        });
        return;
    }
    if (snapshot.has_value() && snapshot->reconciliation_required) {
        // An earlier session stopped on a gap that may span a counter reset. Retrying must not ask for that range
        // now: the stop holds until a person has reconciled the orders and removed or replaced the saved state.
        fault(TwimeSessionEvent{
            .type = TwimeSessionEventType::MessageCounterResetAmbiguous,
            .summary = "reconciliation required since an earlier session; remove the saved state once reconciled",
        });
        return;
    }
    if (snapshot.has_value() && snapshot->untrusted) {
        // The session ran before, but which messages it processed is unknown. Guessing could skip or repeat
        // order events, so a person has to reconcile through another source and remove the saved state.
        fault(TwimeSessionEvent{
            .type = TwimeSessionEventType::RecoveryStateUnusable,
            .summary = "saved recovery state cannot be read; reconcile and remove it before connecting",
        });
        return;
    }

    mark_connect_attempt();
    clear_pending_retransmission();
    position_verified_ = false;
    recovery_target_next_seq_ = 0;
    deferred_live_frames_.clear();
    inbound_seen_ = false;
    last_inbound_ms_ = 0;
    // Nothing from the previous connection may leak into the new one: a stale partial frame ahead of Establish
    // would corrupt the stream in either direction.
    pending_outbound_bytes_.clear();
    pending_outbound_offset_ = 0;
    queued_position_ = flushed_position_;
    queued_application_messages_.clear();
    frame_assembler_.reset();
    if (transport_.state() == transport::TwimeTransportState::Open ||
        transport_.state() == transport::TwimeTransportState::Opening ||
        transport_.state() == transport::TwimeTransportState::Faulted) {
        (void)transport_.close();
    }

    had_recovery_snapshot_ = snapshot.has_value();
    previous_activity_ms_ = snapshot.has_value() ? snapshot->last_activity_ms : 0;
    if (snapshot.has_value()) {
        recovery_state_ = *snapshot;
        sequence_state_.reset(recovery_state_.next_outbound_seq, recovery_state_.next_expected_inbound_seq);
        recovering_from_dirty_snapshot_ = !recovery_state_.last_clean_shutdown;
        if (recovering_from_dirty_snapshot_) {
            ++recovery_state_.recovery_epoch;
            transition_to(TwimeSessionState::Recovering, "dirty shutdown snapshot loaded");
        }
    } else {
        recovery_state_ = TwimeRecoveryState{
            .next_outbound_seq = 1,
            .next_expected_inbound_seq = 1,
            .last_establishment_id = 0,
            .recovery_epoch = config_.initial_recovery_epoch,
            .last_clean_shutdown = true,
        };
        sequence_state_.reset();
        recovering_from_dirty_snapshot_ = false;
    }

    const auto open_result = transport_.open();
    if (open_result.status == transport::TwimeTransportStatus::Fault ||
        open_result.status == transport::TwimeTransportStatus::InvalidState ||
        open_result.status == transport::TwimeTransportStatus::BufferTooSmall ||
        open_result.status == transport::TwimeTransportStatus::Closed ||
        open_result.status == transport::TwimeTransportStatus::RemoteClosed) {
        fault(TwimeSessionEvent{
            .type = TwimeSessionEventType::Faulted,
            .summary = "transport open failed",
        });
        return;
    }
    if (open_result.event == transport::TwimeTransportEvent::ReconnectSuppressed) {
        append_event(TwimeSessionEvent{
            .type = TwimeSessionEventType::ReconnectTooFast,
            .state = state_,
            .summary = "transport suppressed reconnect attempt before 1000ms",
        });
        return;
    }
    transition_to(TwimeSessionState::Connecting, "transport opening");

    peer_keepalive_interval_ms_ = config_.keepalive_interval_ms;
    recovery_state_.last_clean_shutdown = false;
    recovery_state_.last_establishment_id = clock_.now_ns();
    terminate_response_received_ = false;
    if (!persist_recovery_state(false)) {
        return;
    }

    if (transport_.state() == transport::TwimeTransportState::Open) {
        on_transport_opened("transport connected");
    }
}

void TwimeSession::send_establish() {
    send_message(
        build_request(TwimeTemplateId::Establish,
                      {
                          {"Timestamp", TwimeFieldValue::timestamp(recovery_state_.last_establishment_id)},
                          {"KeepaliveInterval", TwimeFieldValue::delta_millisecs(config_.keepalive_interval_ms)},
                          {"Credentials", TwimeFieldValue::string(config_.credentials)},
                      }),
        TwimeSessionEventType::OutboundMessage, "Establish sent");
}

void TwimeSession::send_terminate() {
    if (state_ != TwimeSessionState::Active && state_ != TwimeSessionState::Recovering &&
        state_ != TwimeSessionState::Establishing) {
        return;
    }
    if (!send_message(
            build_request(TwimeTemplateId::Terminate, {{"TerminationCode", TwimeFieldValue::enum_name("Finished")}}),
            TwimeSessionEventType::OutboundMessage, "Terminate sent")) {
        return;
    }
    terminate_response_received_ = false;
    transition_to(TwimeSessionState::Terminating, "awaiting inbound Terminate(Finished)");
}

std::uint64_t TwimeSession::heartbeat_send_interval_ms() const noexcept {
    // Half the promised interval: a heartbeat sent a full interval after the last one reaches the exchange late
    // by every network or scheduling delay, and the exchange then ends the session with MissedHeartbeat. At the
    // shortest interval allowed (1000 ms) this is two heartbeats a second, inside the limit of three.
    return std::max<std::uint64_t>(config_.keepalive_interval_ms / 2, 1);
}

void TwimeSession::send_heartbeat() {
    if (state_ != TwimeSessionState::Active && state_ != TwimeSessionState::Recovering) {
        return;
    }
    if (!send_message(build_request(TwimeTemplateId::Sequence), TwimeSessionEventType::HeartbeatSent,
                      "Sequence heartbeat sent")) {
        return;
    }
    // The client keeps its own promise from Establish; the exchange's interval only governs what it sends.
    heartbeat_due_ms_ = clock_.now_ms() + heartbeat_send_interval_ms();
}

void TwimeSession::request_retransmit_by_command(std::uint64_t from_seq_no, std::uint32_t count) {
    // One request at a time: a second one would overwrite the window the first reply is checked against. While
    // messages are missing, only the next part of the missing range may be asked for, so that every message
    // that arrives is numbered as what it is. Before EstablishmentAck (a dirty restart is Recovering from the
    // start) the position is not confirmed yet, so nothing may be asked for.
    const auto cursor = sequence_state_.next_expected_inbound_seq();
    const bool outside_missing_range = recovery_target_next_seq_ != 0 && (from_seq_no != cursor || count == 0 ||
                                                                          count > recovery_target_next_seq_ - cursor);
    if ((state_ != TwimeSessionState::Active && state_ != TwimeSessionState::Recovering) || !position_verified_ ||
        pending_retransmission_.active || outside_missing_range) {
        append_event(TwimeSessionEvent{
            .type = TwimeSessionEventType::RetransmitRequestRefused,
            .state = state_,
            .gap_from = from_seq_no,
            .summary = "retransmission in progress, outside the missing range, or session not established",
        });
        return;
    }
    send_retransmit_request(from_seq_no, count);
}

void TwimeSession::send_retransmit_request(std::uint64_t from_seq_no, std::uint32_t count) {
    if (count == 0) {
        return;
    }

    std::uint64_t gap_to = 0;
    if (!try_add_u64(from_seq_no, static_cast<std::uint64_t>(count - 1), gap_to)) {
        fault(TwimeSessionEvent{
            .type = TwimeSessionEventType::RetransmitLimitViolation,
            .gap_from = from_seq_no,
            .summary = "RetransmitRequest range overflows uint64",
        });
        return;
    }

    if (count > max_retransmit_request_count()) {
        fault(TwimeSessionEvent{
            .type = TwimeSessionEventType::RetransmitLimitViolation,
            .gap_from = from_seq_no,
            .gap_to = gap_to,
            .summary = "RetransmitRequest exceeds the per-request limit",
        });
        return;
    }

    const auto timestamp_ns = clock_.now_ns();
    if (send_message(build_request(TwimeTemplateId::RetransmitRequest,
                                   {
                                       {"Timestamp", TwimeFieldValue::timestamp(timestamp_ns)},
                                       {"FromSeqNo", TwimeFieldValue::unsigned_integer(from_seq_no)},
                                       {"Count", TwimeFieldValue::unsigned_integer(count)},
                                   }),
                     TwimeSessionEventType::RetransmitRequested, "RetransmitRequest sent")) {
        start_pending_retransmission(from_seq_no, count, timestamp_ns);
        note_recovery_progress();
    }
}

void TwimeSession::handle_peer_close(std::string peer_summary) {
    if (state_ == TwimeSessionState::Terminated && terminate_response_received_) {
        append_event(TwimeSessionEvent{
            .type = TwimeSessionEventType::PeerClosedCleanAfterTerminateResponse,
            .state = state_,
            .summary = peer_summary + " after inbound Terminate(Finished)",
        });
    } else if (state_ == TwimeSessionState::Terminating) {
        fault(TwimeSessionEvent{
            .type = TwimeSessionEventType::PeerClosedUnexpectedWhileTerminating,
            .summary = peer_summary + " before inbound Terminate(Finished)",
        });
    } else {
        fault(TwimeSessionEvent{
            .type = TwimeSessionEventType::PeerClosed,
            .summary = std::move(peer_summary),
        });
    }
}

void TwimeSession::process_inbound_frame(std::vector<std::byte> bytes) {
    if (bytes.size() > config_.max_frame_size) {
        fault(TwimeSessionEvent{
            .type = TwimeSessionEventType::Faulted,
            .summary = "inbound frame exceeds max_frame_size",
        });
        return;
    }

    DecodedTwimeMessage decoded;
    const auto error = codec_.decode_message(bytes, decoded);
    if (error != TwimeDecodeError::Ok) {
        fault(TwimeSessionEvent{
            .type = TwimeSessionEventType::Faulted,
            .summary = "decode error",
        });
        return;
    }

    const bool inbound_consumes_sequence = consumes_inbound_sequence(decoded);
    if (inbound_consumes_sequence && !position_verified_) {
        // The exchange answers Establish before it sends anything numbered. Until EstablishmentAck has said where
        // this numbering period stands, a numbered message cannot be given a number, so nothing about it is
        // numbered, handed on or saved, and the saved position and its confirmation time stay as they were.
        fault(TwimeSessionEvent{
            .type = TwimeSessionEventType::Faulted,
            .template_id = decoded.header.template_id,
            .message_name = std::string(decoded.metadata->name),
            .summary = "application message before EstablishmentAck",
            .cert_log_line = cert_line(decoded),
        });
        return;
    }

    inbound_seen_ = true;
    last_inbound_ms_ = clock_.now_ms();

    bool retransmitted = false;
    bool in_order = true;
    bool window_complete = false;
    std::uint64_t inbound_sequence_number = 0;
    if (inbound_consumes_sequence) {
        // The wire carries no sequence numbers, so each application message is numbered here. Exactly the
        // Count messages after a Retransmission belong to the requested range; anything else is live.
        retransmitted = pending_retransmission_.active && pending_retransmission_.metadata_received;
        if (retransmitted) {
            inbound_sequence_number = pending_retransmission_.expected_next_seq;
        } else if (recovery_target_next_seq_ != 0) {
            // Live traffic while older messages are still being recovered: hold it back so that everything
            // is processed, and the recovery cursor persisted, strictly in exchange order.
            if (deferred_live_frames_.size() >= config_.max_deferred_live_messages) {
                fault(TwimeSessionEvent{
                    .type = TwimeSessionEventType::Faulted,
                    .template_id = decoded.header.template_id,
                    .message_name = std::string(decoded.metadata->name),
                    .summary = "too many live messages arrived during recovery",
                });
                return;
            }
            deferred_live_frames_.push_back(std::move(bytes));
            return;
        } else {
            inbound_sequence_number = sequence_state_.next_expected_inbound_seq();
        }

        // A message from an operator re-request of an already processed range is a duplicate here: it is
        // journaled but not dispatched again, and the cursor does not move.
        const auto observation = sequence_state_.observe_inbound(inbound_sequence_number, true);
        in_order = observation.accepted;
        if (retransmitted) {
            note_recovery_progress();
            ++pending_retransmission_.received_retransmit_count;
            ++pending_retransmission_.expected_next_seq;
            window_complete =
                pending_retransmission_.received_retransmit_count == pending_retransmission_.requested_count;
        }
    }

    auto formatted = cert_line(decoded);
    append_cert_log("IN", formatted);
    inbound_journal_.append(TwimeJournalEntry{
        .sequence_number = inbound_sequence_number,
        .consumes_sequence = inbound_consumes_sequence,
        .recoverable = is_recoverable_message(decoded),
        .template_id = decoded.header.template_id,
        .message_name = std::string(decoded.metadata->name),
        .bytes = std::move(bytes),
        .cert_log_line = formatted.empty() ? std::string() : "IN " + formatted,
    });
    append_event(TwimeSessionEvent{
        .type = TwimeSessionEventType::InboundMessage,
        .state = state_,
        .template_id = decoded.header.template_id,
        .sequence_number = inbound_sequence_number,
        .message_name = std::string(decoded.metadata->name),
        .summary = "inbound message received",
        .cert_log_line = std::move(formatted),
    });

    process_inbound_message(decoded);

    if (application_listener_ != nullptr && in_order && !is_closed_state(state_)) {
        application_listener_->on_twime_inbound_message(decoded, inbound_sequence_number,
                                                        retransmitted && inbound_consumes_sequence);
    }

    // The position is saved only after the message has been handed on, so a failure before this point makes
    // the next session ask for the message again instead of skipping it.
    if (inbound_consumes_sequence && !persist_recovery_state(true)) {
        return;
    }
    if (window_complete) {
        complete_retransmission_window();
        if (is_closed_state(state_)) {
            return;
        }
    }

    if (replaying_deferred_frames_) {
        return;
    }
    // Recovery finished during this message: release the live messages held back meanwhile, in arrival order.
    if (recovery_target_next_seq_ == 0 && !deferred_live_frames_.empty()) {
        replaying_deferred_frames_ = true;
        while (!deferred_live_frames_.empty() && !is_closed_state(state_) && recovery_target_next_seq_ == 0) {
            auto deferred = std::move(deferred_live_frames_.front());
            deferred_live_frames_.pop_front();
            process_inbound_frame(std::move(deferred));
        }
        replaying_deferred_frames_ = false;
    }
    // Only now is everything the exchange sent so far handed on, so a listener that starts sending when it sees
    // Active does not act ahead of messages still held back.
    // (Before EstablishmentAck a dirty restart is also Recovering; only the acknowledgement ends that.)
    if (position_verified_ && state_ == TwimeSessionState::Recovering && recovery_target_next_seq_ == 0 &&
        !pending_retransmission_.active && deferred_live_frames_.empty()) {
        transition_to(TwimeSessionState::Active, "expected retransmitted application messages processed");
    }
}

void TwimeSession::note_recovery_progress() noexcept {
    recovery_progress_due_ms_ = clock_.now_ms() + config_.recovery_progress_timeout_ms;
}

bool TwimeSession::recovery_state_saved() const noexcept {
    return recovery_state_saved_;
}

bool TwimeSession::begin_recovery(std::uint64_t target_next_seq, TwimeSessionEvent gap_event) {
    const auto cursor = sequence_state_.next_expected_inbound_seq();
    if (target_next_seq <= cursor) {
        return true;
    }
    if (target_next_seq - cursor > config_.max_recovery_backlog_messages) {
        fault(TwimeSessionEvent{
            .type = TwimeSessionEventType::RetransmitLimitViolation,
            .gap_from = cursor,
            .gap_to = target_next_seq - 1,
            .summary = "missed message range exceeds max_recovery_backlog_messages",
        });
        return false;
    }
    // The range and its deadline are in place before the listener hears of Recovering: a request it makes from
    // that call is checked against the range, and the automatic request below sees it and is not sent twice.
    recovery_target_next_seq_ = std::max(recovery_target_next_seq_, target_next_seq);
    note_recovery_progress();
    transition_to(TwimeSessionState::Recovering, gap_event.summary);
    gap_event.state = state_;
    append_event(std::move(gap_event));
    if (state_ != TwimeSessionState::Recovering) {
        // The listener ended the session from the state change.
        return false;
    }
    if (!pending_retransmission_.active && config_.auto_request_retransmit_on_gap) {
        request_next_recovery_chunk();
    }
    return state_ != TwimeSessionState::Faulted;
}

void TwimeSession::request_next_recovery_chunk() {
    const auto cursor = sequence_state_.next_expected_inbound_seq();
    const auto remaining = recovery_target_next_seq_ - cursor;
    const auto count = static_cast<std::uint32_t>(std::min<std::uint64_t>(remaining, max_retransmit_request_count()));
    send_retransmit_request(cursor, count);
}

void TwimeSession::complete_retransmission_window() {
    clear_pending_retransmission();
    if (recovery_target_next_seq_ != 0) {
        if (sequence_state_.next_expected_inbound_seq() < recovery_target_next_seq_) {
            // The exchange limits one request; keep asking until the whole missed range is in. In manual mode
            // the operator asks for the next part.
            if (config_.auto_request_retransmit_on_gap) {
                request_next_recovery_chunk();
            }
            return;
        }
        recovery_target_next_seq_ = 0;
    }
    // The change to Active waits in process_inbound_frame until held-back live messages have been handed on.
}

void TwimeSession::process_inbound_message(const DecodedTwimeMessage& message) {
    switch (static_cast<TwimeTemplateId>(message.header.template_id)) {
    case TwimeTemplateId::EstablishmentAck: {
        const auto keepalive = field_unsigned(message, "KeepaliveInterval").value_or(0);
        if (!validate_keepalive_interval(keepalive)) {
            fault(TwimeSessionEvent{
                .type = TwimeSessionEventType::KeepaliveIntervalRejected,
                .template_id = message.header.template_id,
                .reason_code = static_cast<std::int64_t>(keepalive),
                .message_name = std::string(message.metadata->name),
                .summary = "EstablishmentAck KeepaliveInterval out of range",
                .cert_log_line = cert_line(message),
            });
            return;
        }

        peer_keepalive_interval_ms_ = static_cast<std::uint32_t>(keepalive);
        heartbeat_due_ms_ = clock_.now_ms() + heartbeat_send_interval_ms();

        const auto expected_before = sequence_state_.next_expected_inbound_seq();
        const auto ack_next_seq = field_unsigned(message, "NextSeqNo").value_or(expected_before);
        bool waiting_for_retransmission = false;

        // Every branch below except the ambiguous one establishes where this numbering period stands.
        position_verified_ = true;
        if (recovery_state_.counter_reset_pending) {
            // The exchange said it reset the counter (Terminate with SequenceReset); the specification says to
            // start counting from the new NextSeqNo.
            sequence_state_.restore_expected_inbound_next(ack_next_seq);
            recovery_state_.counter_reset_pending = false;
            if (!persist_recovery_state(true)) {
                return;
            }
            append_event(TwimeSessionEvent{
                .type = TwimeSessionEventType::MessageCounterResetDetected,
                .state = state_,
                .template_id = message.header.template_id,
                .gap_from = expected_before,
                .gap_to = ack_next_seq,
                .message_name = std::string(message.metadata->name),
                .summary = "exchange announced a message counter reset; counting restarts at NextSeqNo",
                .cert_log_line = cert_line(message),
            });
        } else if (ack_next_seq < expected_before) {
            sequence_state_.restore_expected_inbound_next(ack_next_seq);
            if (!persist_recovery_state(true)) {
                return;
            }
            append_event(TwimeSessionEvent{
                .type = TwimeSessionEventType::MessageCounterResetDetected,
                .state = state_,
                .template_id = message.header.template_id,
                .gap_from = expected_before,
                .gap_to = ack_next_seq,
                .message_name = std::string(message.metadata->name),
                .summary = "EstablishmentAck NextSeqNo indicates message counter reset",
                .cert_log_line = cert_line(message),
            });
        } else if (had_recovery_snapshot_ && ack_next_seq > expected_before) {
            if (config_.detect_counter_reset_window &&
                counter_reset_window_between(previous_activity_ms_, clock_.now_ms())) {
                // Either messages were missed before a counter reset, or the new numbering has already passed the
                // saved position. The two cannot be told apart, and asking for the range could skip or repeat
                // order events. The stop is saved, so a retry or a restart does not ask for the range either; the
                // saved position and its confirmation time stay as they were.
                position_verified_ = false;
                recovery_state_.reconciliation_required = true;
                if (!persist_recovery_state(false)) {
                    return;
                }
                fault(TwimeSessionEvent{
                    .type = TwimeSessionEventType::MessageCounterResetAmbiguous,
                    .template_id = message.header.template_id,
                    .gap_from = expected_before,
                    .gap_to = ack_next_seq - 1,
                    .message_name = std::string(message.metadata->name),
                    .summary = "messages are missing but a counter-reset window has passed since the last session",
                    .cert_log_line = cert_line(message),
                });
                return;
            }
            // Messages were sent to this login while it was away. This holds after a clean shutdown as well:
            // resting orders keep trading while the session is down. The session stays out of Active until
            // the range is in, whatever begin_recovery reports.
            if (!persist_recovery_state(true)) {
                return;
            }
            waiting_for_retransmission = true;
            begin_recovery(ack_next_seq, TwimeSessionEvent{
                                             .type = TwimeSessionEventType::SequenceGapDetected,
                                             .template_id = message.header.template_id,
                                             .gap_from = expected_before,
                                             .gap_to = ack_next_seq - 1,
                                             .message_name = std::string(message.metadata->name),
                                             .summary = "EstablishmentAck NextSeqNo indicates missing inbound messages",
                                             .cert_log_line = cert_line(message),
                                         });
        } else {
            sequence_state_.restore_expected_inbound_next(ack_next_seq);
            if (!persist_recovery_state(true)) {
                return;
            }
        }

        recovering_from_dirty_snapshot_ = false;
        if (state_ != TwimeSessionState::Faulted && !waiting_for_retransmission) {
            transition_to(TwimeSessionState::Active, "EstablishmentAck received");
        }
        break;
    }
    case TwimeTemplateId::EstablishmentReject: {
        last_reject_code_ = field_unsigned(message, "EstablishmentRejectCode").value_or(0);
        append_event(TwimeSessionEvent{
            .type = TwimeSessionEventType::EstablishmentRejected,
            .state = TwimeSessionState::Rejected,
            .template_id = message.header.template_id,
            .reason_code = *last_reject_code_,
            .message_name = std::string(message.metadata->name),
            .summary = "EstablishmentReject received",
            .cert_log_line = cert_line(message),
        });
        transition_to(TwimeSessionState::Rejected, "EstablishmentReject received");
        break;
    }
    case TwimeTemplateId::Terminate: {
        const auto termination_code = field_unsigned(message, "TerminationCode").value_or(255);
        append_event(TwimeSessionEvent{
            .type = TwimeSessionEventType::TerminateReceived,
            .state = state_,
            .template_id = message.header.template_id,
            .reason_code = static_cast<std::int64_t>(termination_code),
            .message_name = std::string(message.metadata->name),
            .summary = "Terminate received",
            .cert_log_line = cert_line(message),
        });
        if (termination_code == 0) {
            terminate_response_received_ = true;
            recovery_state_.last_clean_shutdown = true;
            if (!persist_recovery_state(true)) {
                return;
            }
            transition_to(TwimeSessionState::Terminated, "inbound Terminate(Finished) received");
        } else if (termination_code == kTerminationSequenceReset) {
            // The nightly counter reset. The next session starts a new numbering period at its NextSeqNo.
            terminate_response_received_ = true;
            recovery_state_.last_clean_shutdown = true;
            recovery_state_.counter_reset_pending = true;
            if (!persist_recovery_state(true)) {
                return;
            }
            transition_to(TwimeSessionState::Terminated, "exchange reset the message counter");
        } else {
            transition_to(TwimeSessionState::Faulted, "inbound Terminate has non-Finished code");
        }
        break;
    }
    case TwimeTemplateId::Sequence: {
        append_event(TwimeSessionEvent{
            .type = TwimeSessionEventType::HeartbeatReceived,
            .state = state_,
            .template_id = message.header.template_id,
            .message_name = std::string(message.metadata->name),
            .summary = "Sequence heartbeat received",
            .cert_log_line = cert_line(message),
        });

        // Only an Active session compares the peer's NextSeqNo with its cursor. Before EstablishmentAck the
        // position is not confirmed; during a recovery the NextSeqNo is ahead by design, and the check resumes
        // once the backlog and the held-back live messages are in; after the client's Terminate the next session
        // asks for whatever is missing.
        if (const auto next_seq = field_unsigned(message, "NextSeqNo");
            next_seq.has_value() && state_ == TwimeSessionState::Active) {
            if (const auto gap = sequence_state_.observe_peer_next_seq(*next_seq)) {
                // The missing range is recorded in both modes, so later live messages wait and the session stays
                // Recovering until the range is in; in manual mode an operator asks for it.
                begin_recovery(gap->to_seq_no + 1, TwimeSessionEvent{
                                                       .type = TwimeSessionEventType::SequenceGapDetected,
                                                       .template_id = message.header.template_id,
                                                       .gap_from = gap->from_seq_no,
                                                       .gap_to = gap->to_seq_no,
                                                       .message_name = std::string(message.metadata->name),
                                                       .summary = "peer NextSeqNo indicates a gap",
                                                       .cert_log_line = cert_line(message),
                                                   });
            }
        }
        break;
    }
    case TwimeTemplateId::Retransmission: {
        append_event(TwimeSessionEvent{
            .type = TwimeSessionEventType::RetransmissionReceived,
            .state = state_,
            .template_id = message.header.template_id,
            .message_name = std::string(message.metadata->name),
            .summary = "Retransmission metadata received",
            .cert_log_line = cert_line(message),
        });
        // NextSeqNo is the number of the first retransmitted message (specification 3.1.6), and
        // RequestTimestamp echoes the request's Timestamp.
        const auto first_seq = field_unsigned(message, "NextSeqNo");
        const auto count = field_unsigned(message, "Count");
        if (!first_seq.has_value() || !count.has_value() ||
            *count > static_cast<std::uint64_t>(std::numeric_limits<std::uint32_t>::max()) ||
            !validate_retransmission_window(*first_seq, static_cast<std::uint32_t>(*count),
                                            field_unsigned(message, "RequestTimestamp"), message)) {
            return;
        }
        pending_retransmission_.metadata_received = true;
        note_recovery_progress();
        break;
    }
    case TwimeTemplateId::FloodReject: {
        append_event(TwimeSessionEvent{
            .type = TwimeSessionEventType::FloodRejectReceived,
            .state = state_,
            .template_id = message.header.template_id,
            .message_name = std::string(message.metadata->name),
            .summary = "FloodReject received",
            .cert_log_line = cert_line(message),
        });
        break;
    }
    case TwimeTemplateId::SessionReject: {
        last_reject_code_ = field_unsigned(message, "SessionRejectReason").value_or(0);
        append_event(TwimeSessionEvent{
            .type = TwimeSessionEventType::SessionRejectReceived,
            .state = state_,
            .template_id = message.header.template_id,
            .reason_code = *last_reject_code_,
            .message_name = std::string(message.metadata->name),
            .summary = "SessionReject received",
            .cert_log_line = cert_line(message),
        });
        break;
    }
    case TwimeTemplateId::BusinessMessageReject: {
        last_reject_code_ = field_signed(message, "OrdRejReason").value_or(0);
        append_event(TwimeSessionEvent{
            .type = TwimeSessionEventType::BusinessRejectReceived,
            .state = state_,
            .template_id = message.header.template_id,
            .reason_code = *last_reject_code_,
            .message_name = std::string(message.metadata->name),
            .summary = "BusinessMessageReject received",
            .cert_log_line = cert_line(message),
        });
        break;
    }
    default:
        break;
    }
}

bool TwimeSession::validate_keepalive_interval(std::uint64_t value) {
    return value >= 1000 && value <= 60000;
}

bool TwimeSession::is_recoverable_message(const DecodedTwimeMessage& message) const noexcept {
    return message.metadata != nullptr && message.metadata->layer == TwimeLayer::Application &&
           static_cast<TwimeTemplateId>(message.header.template_id) != TwimeTemplateId::BusinessMessageReject;
}

bool TwimeSession::consumes_inbound_sequence(const DecodedTwimeMessage& message) const noexcept {
    return message.metadata != nullptr && message.metadata->layer == TwimeLayer::Application &&
           message.metadata->direction != TwimeDirection::ClientToServer;
}

std::uint32_t TwimeSession::max_retransmit_request_count() const noexcept {
    switch (config_.recovery_mode) {
    case TwimeRecoveryMode::NormalSessionRecovery:
        return 10;
    case TwimeRecoveryMode::FullRecoveryService:
        return 1000;
    }
    return 10;
}

bool TwimeSession::is_reconnect_too_fast() const noexcept {
    return last_connect_attempt_ms_ != 0 && clock_.now_ms() < last_connect_attempt_ms_ + 1000;
}

void TwimeSession::mark_connect_attempt() noexcept {
    last_connect_attempt_ms_ = clock_.now_ms();
}

void TwimeSession::start_pending_retransmission(std::uint64_t from_seq_no, std::uint32_t count,
                                                std::uint64_t timestamp_ns) {
    pending_retransmission_ = TwimePendingRetransmissionWindow{
        .active = true,
        .metadata_received = false,
        .requested_from_seq = from_seq_no,
        .requested_count = count,
        .request_timestamp_ns = timestamp_ns,
        .received_retransmit_count = 0,
        .expected_next_seq = from_seq_no,
    };
}

void TwimeSession::clear_pending_retransmission() noexcept {
    pending_retransmission_ = TwimePendingRetransmissionWindow{};
}

bool TwimeSession::validate_retransmission_window(std::uint64_t first_seq_no, std::uint32_t count,
                                                  std::optional<std::uint64_t> request_timestamp_ns,
                                                  const DecodedTwimeMessage& message) {
    if (!pending_retransmission_.active) {
        fault(TwimeSessionEvent{
            .type = TwimeSessionEventType::RetransmissionProtocolViolation,
            .template_id = message.header.template_id,
            .message_name = std::string(message.metadata->name),
            .summary = "Retransmission metadata received without a pending request",
            .cert_log_line = cert_line(message),
        });
        return false;
    }

    if (pending_retransmission_.metadata_received) {
        // One request has one Retransmission. A second one is not progress: accepting it would renew the
        // recovery deadline while no missing message arrives.
        fault(TwimeSessionEvent{
            .type = TwimeSessionEventType::RetransmissionProtocolViolation,
            .template_id = message.header.template_id,
            .gap_from = pending_retransmission_.requested_from_seq,
            .gap_to = pending_retransmission_.requested_from_seq + pending_retransmission_.requested_count - 1,
            .message_name = std::string(message.metadata->name),
            .summary = "second Retransmission for the same request",
            .cert_log_line = cert_line(message),
        });
        return false;
    }

    if (count != pending_retransmission_.requested_count ||
        first_seq_no != pending_retransmission_.requested_from_seq ||
        request_timestamp_ns != pending_retransmission_.request_timestamp_ns) {
        fault(TwimeSessionEvent{
            .type = TwimeSessionEventType::RetransmissionProtocolViolation,
            .template_id = message.header.template_id,
            .gap_from = pending_retransmission_.requested_from_seq,
            .gap_to = pending_retransmission_.requested_from_seq + pending_retransmission_.requested_count - 1,
            .message_name = std::string(message.metadata->name),
            .summary = "Retransmission metadata does not match pending request",
            .cert_log_line = cert_line(message),
        });
        return false;
    }

    return true;
}

void TwimeSession::transition_to(TwimeSessionState new_state, std::string summary) {
    const bool changed = state_ != new_state;
    state_ = new_state;
    std::vector<std::uint64_t> not_sent;
    if (changed && is_closed_state(new_state)) {
        not_sent = release_connection(new_state);
    }
    append_event(TwimeSessionEvent{
        .type = TwimeSessionEventType::StateChanged,
        .state = new_state,
        .summary = std::move(summary),
    });
    if (changed && application_listener_ != nullptr) {
        if (!not_sent.empty()) {
            application_listener_->on_twime_application_messages_not_sent(not_sent);
        }
        application_listener_->on_twime_session_state_changed(new_state);
    }
}

std::vector<std::uint64_t> TwimeSession::release_connection(TwimeSessionState new_state) {
    // Queued bytes are dropped, never written later: once the session is over, a request someone may already
    // have written off must not reach the exchange. Every queued message is incomplete on the wire (a message
    // is dequeued once its last byte is written) and the connection is closed, so none can be processed.
    std::vector<std::uint64_t> not_sent;
    for (const auto& queued : queued_application_messages_) {
        if (queued.sequence_number != sending_sequence_number_) {
            not_sent.push_back(queued.sequence_number);
        }
    }
    queued_application_messages_.clear();
    pending_outbound_bytes_.clear();
    pending_outbound_offset_ = 0;
    // The dropped bytes were never written: the queue shrinks back to what was, and the written count stays
    // the true one, so a send in progress sees that its message did not leave.
    queued_position_ = flushed_position_;
    deferred_live_frames_.clear();
    clear_pending_retransmission();
    recovery_target_next_seq_ = 0;
    if (new_state != TwimeSessionState::Terminated) {
        // After the exchange's Terminate the connection stays open until the exchange closes it.
        frame_assembler_.reset();
        if (transport_.state() == transport::TwimeTransportState::Open ||
            transport_.state() == transport::TwimeTransportState::Opening ||
            transport_.state() == transport::TwimeTransportState::Faulted) {
            (void)transport_.close();
        }
    }
    return not_sent;
}

void TwimeSession::append_event(TwimeSessionEvent event) {
    if (event.state == TwimeSessionState::Created) {
        event.state = state_;
    }
    pending_events_.push_back(std::move(event));
}

void TwimeSession::append_cert_log(const std::string& direction, const std::string& formatted_message) {
    if (!config_.cert_log_enabled) {
        return;
    }
    if (config_.cert_log_sink) {
        std::string line;
        line.reserve(direction.size() + 1 + formatted_message.size());
        line.append(direction).append(1, ' ').append(formatted_message);
        config_.cert_log_sink(line);
        return;
    }
    if (config_.max_cert_log_lines != 0 && cert_log_lines_.size() >= config_.max_cert_log_lines * 2) {
        cert_log_lines_.erase(cert_log_lines_.begin(),
                              cert_log_lines_.begin() + static_cast<std::ptrdiff_t>(config_.max_cert_log_lines));
    }
    cert_log_lines_.push_back(direction + " " + formatted_message);
}

bool TwimeSession::persist_recovery_state(bool confirmed_by_exchange) {
    recovery_state_.next_outbound_seq = sequence_state_.next_outbound_seq();
    recovery_state_.next_expected_inbound_seq = sequence_state_.next_expected_inbound_seq();
    if (confirmed_by_exchange) {
        // Only something the exchange sent proves which numbering period this position belongs to. Local sends
        // and connection attempts leave the time alone, so they cannot make an old gap look recent.
        recovery_state_.last_activity_ms = clock_.now_ms();
    }
    if (recovery_store_.save(config_.session_id, recovery_state_)) {
        recovery_state_saved_ = true;
        return true;
    }
    // Carrying on would leave a saved position that a restart trusts but that does not match what happened.
    fault(TwimeSessionEvent{
        .type = TwimeSessionEventType::RecoveryStateUnusable,
        .summary = "recovery state could not be saved",
    });
    return false;
}

bool TwimeSession::prepare_outbound(std::size_t size) {
    // Give the transport a chance to take what is already queued before judging the backlog.
    if (pending_outbound_offset_ < pending_outbound_bytes_.size() && !flush_pending_outbound_bytes()) {
        return false;
    }
    const auto backlog = pending_outbound_bytes_.size() - pending_outbound_offset_;
    if (backlog + size > config_.max_pending_outbound_bytes) {
        // The peer is not reading. Queueing more would report success for messages that may never leave.
        fault(TwimeSessionEvent{
            .type = TwimeSessionEventType::Faulted,
            .summary = "outbound backlog exceeds max_pending_outbound_bytes",
        });
        return false;
    }
    if (pending_outbound_offset_ > 0) {
        // Drop the written prefix, so that repeated partial writes cannot grow the buffer.
        pending_outbound_bytes_.erase(pending_outbound_bytes_.begin(),
                                      pending_outbound_bytes_.begin() +
                                          static_cast<std::ptrdiff_t>(pending_outbound_offset_));
        pending_outbound_offset_ = 0;
    }
    return true;
}

void TwimeSession::queue_outbound(std::span<const std::byte> bytes, std::uint64_t application_sequence_number) {
    pending_outbound_bytes_.insert(pending_outbound_bytes_.end(), bytes.begin(), bytes.end());
    queued_position_ += bytes.size();
    if (application_sequence_number != 0) {
        queued_application_messages_.push_back(QueuedApplicationMessage{
            .end_position = queued_position_,
            .sequence_number = application_sequence_number,
        });
    }
}

bool TwimeSession::flush_pending_outbound_bytes() {
    while (pending_outbound_offset_ < pending_outbound_bytes_.size()) {
        const auto result = transport_.write(std::span<const std::byte>(
            pending_outbound_bytes_.data() + static_cast<std::ptrdiff_t>(pending_outbound_offset_),
            pending_outbound_bytes_.size() - pending_outbound_offset_));
        switch (result.status) {
        case transport::TwimeTransportStatus::Ok:
            if (result.bytes_transferred == 0) {
                fault(TwimeSessionEvent{
                    .type = TwimeSessionEventType::Faulted,
                    .summary = "transport returned zero-byte successful write",
                });
                return false;
            }
            pending_outbound_offset_ += result.bytes_transferred;
            flushed_position_ += result.bytes_transferred;
            while (!queued_application_messages_.empty() &&
                   queued_application_messages_.front().end_position <= flushed_position_) {
                queued_application_messages_.pop_front();
            }
            break;
        case transport::TwimeTransportStatus::WouldBlock:
            return true;
        case transport::TwimeTransportStatus::RemoteClosed:
            handle_peer_close("transport remote close during write");
            return false;
        case transport::TwimeTransportStatus::Closed:
        case transport::TwimeTransportStatus::Fault:
        case transport::TwimeTransportStatus::InvalidState:
        case transport::TwimeTransportStatus::BufferTooSmall:
            fault(TwimeSessionEvent{
                .type = TwimeSessionEventType::Faulted,
                .summary = "transport write fault",
            });
            return false;
        }
    }

    pending_outbound_bytes_.clear();
    pending_outbound_offset_ = 0;
    return true;
}

bool TwimeSession::send_message(const TwimeEncodeRequest& request, TwimeSessionEventType event_type,
                                std::string summary) {
    const auto* metadata = moex::twime_sbe::TwimeSchemaView::find_message_by_template_id(request.template_id);
    std::vector<std::byte> bytes;
    if (metadata == nullptr || codec_.encode_message(request, bytes) != TwimeDecodeError::Ok) {
        fault(
            TwimeSessionEvent{.type = TwimeSessionEventType::Faulted, .summary = "failed to encode outbound message"});
        return false;
    }
    return send_encoded(std::move(bytes), *metadata, event_type, std::move(summary), nullptr, nullptr) ==
           OutboundResult::Sent;
}

TwimeSession::OutboundResult TwimeSession::send_encoded(std::vector<std::byte> bytes,
                                                        const moex::twime_sbe::TwimeMessageMetadata& metadata,
                                                        TwimeSessionEventType event_type, std::string summary,
                                                        TwimeRateLimitDecision* soft_trading_rate_limit,
                                                        std::uint64_t* out_sequence_number) {
    // The text form exists only for the certification log; decoding our own bytes back is skipped without it.
    std::string formatted;
    if (config_.cert_log_enabled) {
        DecodedTwimeMessage decoded;
        if (codec_.decode_message(bytes, decoded) != TwimeDecodeError::Ok) {
            fault(TwimeSessionEvent{.type = TwimeSessionEventType::Faulted,
                                    .summary = "failed to decode outbound message"});
            return OutboundResult::Failed;
        }
        if (static_cast<TwimeTemplateId>(metadata.template_id) == TwimeTemplateId::Establish) {
            // The login must not reach logs or certification output.
            for (auto& field : decoded.fields) {
                if (field.metadata != nullptr && field.metadata->name == "Credentials") {
                    field.value =
                        TwimeFieldValue::string(transport::redact_twime_credentials(field.value.string_view()));
                }
            }
        }
        formatted = formatter_.format(decoded);
    }

    const auto classification = classify_outbound_message(metadata);
    const auto rate_limit_decision = rate_limit_model_.observe_send(clock_.now_ms(), classification);
    if (!rate_limit_decision.allowed) {
        if (soft_trading_rate_limit != nullptr && !rate_limit_decision.heartbeat_rate_violation) {
            *soft_trading_rate_limit = rate_limit_decision;
            append_event(TwimeSessionEvent{
                .type = TwimeSessionEventType::ApplicationSendRateLimited,
                .state = state_,
                .template_id = metadata.template_id,
                .message_name = std::string(metadata.name),
                .summary = "local rate-limit model refused application message; nothing was sent",
            });
            return OutboundResult::SoftRateLimited;
        }
        const bool heartbeat = rate_limit_decision.heartbeat_rate_violation;
        fault(TwimeSessionEvent{
            .type = heartbeat ? TwimeSessionEventType::HeartbeatRateViolation : TwimeSessionEventType::Faulted,
            .template_id = metadata.template_id,
            .message_name = std::string(metadata.name),
            .summary = heartbeat ? "more than three heartbeat messages per second"
                                 : "rate-limit model rejected outbound message",
            .cert_log_line = formatted,
        });
        return OutboundResult::Failed;
    }

    // Room is made before a sequence number is taken, so a refusal here leaves nothing behind.
    if (!prepare_outbound(bytes.size())) {
        return OutboundResult::Failed;
    }

    const bool consumes_sequence =
        metadata.layer == TwimeLayer::Application && metadata.direction == TwimeDirection::ClientToServer;
    const auto transport_sequence = consumes_sequence ? sequence_state_.reserve_outbound_sequence(true) : 0;
    if (out_sequence_number != nullptr) {
        *out_sequence_number = transport_sequence;
    }
    if (consumes_sequence && !persist_recovery_state(false)) {
        return OutboundResult::Failed;
    }

    const auto end_position = queued_position_ + bytes.size();
    sending_sequence_number_ = transport_sequence;
    queue_outbound(bytes, transport_sequence);
    const bool flushed = flush_pending_outbound_bytes();
    sending_sequence_number_ = 0;
    if (!flushed && flushed_position_ < end_position) {
        return OutboundResult::Failed;
    }

    append_cert_log("OUT", formatted);
    outbound_journal_.append(TwimeJournalEntry{
        .sequence_number = transport_sequence,
        .consumes_sequence = consumes_sequence,
        .recoverable = false,
        .template_id = metadata.template_id,
        .message_name = std::string(metadata.name),
        .bytes = std::move(bytes),
        .cert_log_line = formatted.empty() ? std::string() : "OUT " + formatted,
    });
    append_event(TwimeSessionEvent{
        .type = event_type,
        .state = state_,
        .template_id = metadata.template_id,
        .sequence_number = consumes_sequence ? transport_sequence : 0,
        .message_name = std::string(metadata.name),
        .summary = std::move(summary),
        .cert_log_line = std::move(formatted),
    });
    return OutboundResult::Sent;
}

std::string TwimeSession::cert_line(const DecodedTwimeMessage& message) const {
    return config_.cert_log_enabled ? formatter_.format(message) : std::string();
}

std::uint64_t TwimeSession::next_heartbeat_due_ms() const noexcept {
    return heartbeat_due_ms_;
}

} // namespace moex::twime_trade
