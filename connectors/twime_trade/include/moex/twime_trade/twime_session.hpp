#pragma once

#include "moex/twime_trade/twime_rate_limit_model.hpp"
#include "moex/twime_trade/twime_recovery_state.hpp"
#include "moex/twime_trade/twime_sequence_state.hpp"
#include "moex/twime_trade/twime_session_clock.hpp"
#include "moex/twime_trade/transport/itwime_byte_transport.hpp"
#include "moex/twime_sbe/twime_cert_log_formatter.hpp"
#include "moex/twime_sbe/twime_codec.hpp"
#include "moex/twime_sbe/twime_frame_assembler.hpp"

#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace moex::twime_trade {

enum class TwimeRecoveryMode {
    NormalSessionRecovery,
    FullRecoveryService,
};

enum class TwimeSessionState {
    Created,
    Connecting,
    Establishing,
    Active,
    Terminating,
    Terminated,
    Rejected,
    Faulted,
    Recovering,
};

enum class TwimeSessionCommandType {
    Connect,
    SendTerminate,
    SendHeartbeat,
    RequestRetransmit,
    PollTransport,
};

struct TwimeSessionCommand {
    TwimeSessionCommandType type{TwimeSessionCommandType::PollTransport};
    std::uint64_t from_seq_no{0};
    std::uint32_t count{0};
};

enum class TwimeSessionEventType {
    StateChanged,
    OutboundMessage,
    InboundMessage,
    HeartbeatSent,
    HeartbeatReceived,
    MessageCounterResetDetected,
    SequenceGapDetected,
    RetransmitRequested,
    RetransmissionReceived,
    RetransmissionProtocolViolation,
    FloodRejectReceived,
    SessionRejectReceived,
    BusinessRejectReceived,
    EstablishmentRejected,
    TerminateReceived,
    KeepaliveIntervalRejected,
    HeartbeatRateViolation,
    RetransmitLimitViolation,
    ReconnectTooFast,
    PeerClosed,
    PeerClosedCleanAfterTerminateResponse,
    PeerClosedUnexpectedWhileTerminating,
    Faulted,
    ApplicationSendRateLimited,
    InboundSilenceTimeout,
    // Messages are missing at EstablishmentAck, but a Moscow-night counter-reset window has passed since the
    // last session, so the missing range cannot be identified. The session faults; reconcile elsewhere.
    MessageCounterResetAmbiguous,
    // The saved recovery state cannot be read, or the current one cannot be saved. The session faults.
    RecoveryStateUnusable,
    // An operator RetransmitRequest was refused: another retransmission is running, the session is not
    // established, or messages are missing and the request does not start at the next missing one.
    RetransmitRequestRefused,
    // Messages are missing, or a requested range is outstanding, and none has arrived within
    // recovery_progress_timeout_ms although the exchange is still sending. The session faults; the next session
    // asks again from the saved position.
    RecoveryStalled,
};

struct TwimeSessionEvent {
    TwimeSessionEventType type{TwimeSessionEventType::StateChanged};
    TwimeSessionState state{TwimeSessionState::Created};
    std::uint16_t template_id{0};
    std::uint64_t sequence_number{0};
    std::uint64_t gap_from{0};
    std::uint64_t gap_to{0};
    std::int64_t reason_code{0};
    std::string message_name;
    std::string summary;
    std::string cert_log_line;
};

struct TwimeSessionConfig {
    // Also the key the recovery state is saved under. The default stays as it was so that saved state is found
    // after an upgrade; set it explicitly.
    std::string session_id{"twime_fake_session"};
    std::string credentials{"LOGIN"};
    // The client's own heartbeat interval, sent in Establish: the client must send something at least this
    // often. The exchange's interval comes back in EstablishmentAck and can differ.
    std::uint32_t keepalive_interval_ms{1000};
    std::size_t journal_capacity{64};
    std::size_t max_frame_size{4096};
    std::size_t max_pending_outbound_bytes{64 * 1024};
    // An established session faults when nothing at all has arrived for this many of the exchange's keepalive
    // intervals; the exchange sends a Sequence heartbeat every interval when it has nothing else to send.
    // Zero disables it.
    std::uint32_t inbound_silence_timeout_intervals{3};
    // The exchange resets its message counter between 01:00 and 05:00 Moscow time. When this is on, a gap at
    // EstablishmentAck after such a window has passed since the last session faults the session instead of
    // being recovered, because the missing range cannot be identified. It needs the session clock on
    // wall-clock time, which the live runner provides.
    bool detect_counter_reset_window{true};
    // A missed range larger than this faults the session instead of being requested chunk by chunk.
    std::uint64_t max_recovery_backlog_messages{10000};
    std::size_t max_deferred_live_messages{4096};
    // Certification-style text logging. When disabled the session formats nothing per message: cert_log_lines()
    // stays empty and the cert_log_line of events and journal entries is empty.
    bool cert_log_enabled{true};
    // Oldest lines are dropped once the log holds twice this many.
    std::size_t max_cert_log_lines{65536};
    // Optional: each line goes here (for example to a file) and is not kept in memory, so cert_log_lines() stays
    // empty. Use it for long sessions.
    std::function<void(std::string_view)> cert_log_sink;
    std::uint32_t rate_limit_window_ms{1000};
    std::uint32_t max_total_messages_per_window{1024};
    std::uint32_t max_trading_messages_per_window{1024};
    std::uint32_t max_heartbeats_per_second{3};
    // On a detected gap the missing range is always recorded and later live messages wait. When this is on the
    // session asks for the range itself; when off an operator asks, starting at the next missing message.
    bool auto_request_retransmit_on_gap{true};
    // How long a recovery may go without any progress (a request answered, a missing message received) before
    // the session faults. Zero disables it.
    std::uint32_t recovery_progress_timeout_ms{30000};
    std::uint64_t initial_recovery_epoch{1};
    TwimeRecoveryMode recovery_mode{TwimeRecoveryMode::NormalSessionRecovery};
};

enum class TwimeApplicationSendStatus {
    // Written to the transport, or queued behind earlier bytes. A queued message that never gets written is
    // reported later through on_twime_application_messages_not_sent.
    Sent,
    SessionNotActive,
    NotClientApplicationMessage,
    EncodeFailed,
    RateLimited,
    // The session failed while sending; no complete copy of this message reached the transport, so the
    // exchange cannot have received it.
    NotSentSessionFaulted,
};

struct TwimeApplicationSendResult {
    TwimeApplicationSendStatus status{TwimeApplicationSendStatus::SessionNotActive};
    std::uint64_t sequence_number{0};
    std::uint64_t retry_after_ms{0};
};

// Receives in-order inbound messages and session state changes. Callbacks run inside the session's poll or
// command call and must not call back into the session.
class TwimeApplicationListener {
  public:
    virtual ~TwimeApplicationListener() = default;

    virtual void on_twime_inbound_message(const moex::twime_sbe::DecodedTwimeMessage& message,
                                          std::uint64_t sequence_number, bool retransmitted) = 0;
    virtual void on_twime_session_state_changed(TwimeSessionState state) = 0;
    // Called when the session ends with application messages still queued: none of their bytes, or only part
    // of them, reached the transport, so the exchange cannot have received them. Identified by the outbound
    // sequence numbers send_application_message returned. Called before on_twime_session_state_changed.
    virtual void on_twime_application_messages_not_sent(std::span<const std::uint64_t> /*outbound_sequence_numbers*/) {}
};

class TwimeSession {
  public:
    TwimeSession(TwimeSessionConfig config, transport::ITwimeByteTransport& transport,
                 TwimeRecoveryStateStore& recovery_store, TwimeSessionClock& clock);

    [[nodiscard]] TwimeSessionState state() const noexcept;
    [[nodiscard]] std::optional<std::int64_t> last_reject_code() const noexcept;
    [[nodiscard]] const TwimeSequenceState& sequence_state() const noexcept;
    [[nodiscard]] bool retransmission_pending() const noexcept {
        return pending_retransmission_.active;
    }
    [[nodiscard]] const TwimeRecoveryState& recovery_state() const noexcept;
    [[nodiscard]] const TwimeOutboundJournal& outbound_journal() const noexcept;
    [[nodiscard]] const TwimeInboundJournal& inbound_journal() const noexcept;
    [[nodiscard]] const std::vector<std::string>& cert_log_lines() const noexcept;
    // The exchange's keepalive interval from EstablishmentAck (the client's own until then).
    [[nodiscard]] std::uint32_t active_keepalive_interval_ms() const noexcept;
    // Whether this session has saved its recovery state at least once. Until then, nothing else may write the
    // saved state on its behalf.
    [[nodiscard]] bool recovery_state_saved() const noexcept;

    void set_application_listener(TwimeApplicationListener* listener) noexcept;
    // Sends one client-to-server application-layer message. Only allowed while Active; never faults the session
    // for a locally refused message (wrong state, wrong layer, encode failure, or trading rate limit).
    [[nodiscard]] TwimeApplicationSendResult
    send_application_message(const moex::twime_sbe::TwimeEncodeRequest& request);

    void apply_command(const TwimeSessionCommand& command);
    void force_fault(std::string summary);
    void on_timer_tick();
    void poll_transport();
    [[nodiscard]] std::vector<TwimeSessionEvent> drain_events();

  private:
    enum class OutboundResult {
        Sent,
        SoftRateLimited,
        // The session faulted; this message was not completely written.
        Failed,
    };

    void connect();
    void send_establish();
    void fault(TwimeSessionEvent event);
    void send_terminate();
    void send_heartbeat();
    [[nodiscard]] std::uint64_t heartbeat_send_interval_ms() const noexcept;
    void request_retransmit_by_command(std::uint64_t from_seq_no, std::uint32_t count);
    void send_retransmit_request(std::uint64_t from_seq_no, std::uint32_t count);

    void on_transport_opened(std::string summary);
    void process_inbound_frame(std::vector<std::byte> bytes);
    void process_inbound_message(const moex::twime_sbe::DecodedTwimeMessage& message);
    void handle_peer_close(std::string peer_summary);
    // Recovers every inbound message below target_next_seq, one RetransmitRequest of at most the per-request
    // limit at a time. The range is recorded before Recovering is announced with gap_event, so a listener that
    // asks for messages from inside that announcement is held to the range. Returns false if the session faulted.
    bool begin_recovery(std::uint64_t target_next_seq, TwimeSessionEvent gap_event);
    void request_next_recovery_chunk();
    void complete_retransmission_window();
    [[nodiscard]] bool validate_keepalive_interval(std::uint64_t value);
    [[nodiscard]] bool is_recoverable_message(const moex::twime_sbe::DecodedTwimeMessage& message) const noexcept;
    [[nodiscard]] bool consumes_inbound_sequence(const moex::twime_sbe::DecodedTwimeMessage& message) const noexcept;
    [[nodiscard]] std::uint32_t max_retransmit_request_count() const noexcept;
    [[nodiscard]] bool is_reconnect_too_fast() const noexcept;
    void mark_connect_attempt() noexcept;
    void start_pending_retransmission(std::uint64_t from_seq_no, std::uint32_t count, std::uint64_t timestamp_ns);
    void clear_pending_retransmission() noexcept;
    [[nodiscard]] bool validate_retransmission_window(std::uint64_t first_seq_no, std::uint32_t count,
                                                      std::optional<std::uint64_t> request_timestamp_ns,
                                                      const moex::twime_sbe::DecodedTwimeMessage& message);

    void transition_to(TwimeSessionState new_state, std::string summary);
    // Ends the connection's I/O when the session reaches Faulted, Rejected or Terminated. Returns the outbound
    // sequence numbers of application messages that were still queued and so never reached the exchange.
    std::vector<std::uint64_t> release_connection(TwimeSessionState new_state);
    void append_event(TwimeSessionEvent event);
    void append_cert_log(const std::string& direction, const std::string& formatted_message);
    // Saves the recovery state. confirmed_by_exchange moves the saved confirmation time to now; only pass true
    // when the exchange itself has just confirmed the position. Faults the session and returns false when the
    // store cannot save it.
    bool persist_recovery_state(bool confirmed_by_exchange);
    void note_recovery_progress() noexcept;

    bool prepare_outbound(std::size_t size);
    void queue_outbound(std::span<const std::byte> bytes, std::uint64_t application_sequence_number);
    bool flush_pending_outbound_bytes();
    bool send_message(const moex::twime_sbe::TwimeEncodeRequest& request, TwimeSessionEventType event_type,
                      std::string summary);
    OutboundResult send_encoded(std::vector<std::byte> bytes, const moex::twime_sbe::TwimeMessageMetadata& metadata,
                                TwimeSessionEventType event_type, std::string summary,
                                TwimeRateLimitDecision* soft_trading_rate_limit, std::uint64_t* out_sequence_number);
    [[nodiscard]] std::string cert_line(const moex::twime_sbe::DecodedTwimeMessage& message) const;
    [[nodiscard]] std::uint64_t next_heartbeat_due_ms() const noexcept;

    TwimeSessionConfig config_;
    transport::ITwimeByteTransport& transport_;
    TwimeRecoveryStateStore& recovery_store_;
    TwimeSessionClock& clock_;
    moex::twime_sbe::TwimeCodec codec_;
    moex::twime_sbe::TwimeCertLogFormatter formatter_;
    moex::twime_sbe::TwimeFrameAssembler frame_assembler_;
    TwimeSequenceState sequence_state_{};
    TwimeRecoveryState recovery_state_{};
    TwimeOutboundJournal outbound_journal_;
    TwimeInboundJournal inbound_journal_;
    TwimeRateLimitModel rate_limit_model_;
    TwimeSessionState state_{TwimeSessionState::Created};
    TwimeApplicationListener* application_listener_{nullptr};

    struct TwimePendingRetransmissionWindow {
        bool active{false};
        bool metadata_received{false};
        std::uint64_t requested_from_seq{0};
        std::uint32_t requested_count{0};
        std::uint64_t request_timestamp_ns{0};
        std::uint32_t received_retransmit_count{0};
        std::uint64_t expected_next_seq{0};
    };

    struct QueuedApplicationMessage {
        // Position just past the message's last byte, counted over all bytes ever queued.
        std::uint64_t end_position{0};
        std::uint64_t sequence_number{0};
    };

    std::uint32_t peer_keepalive_interval_ms_{1000};
    std::uint64_t heartbeat_due_ms_{0};
    bool inbound_seen_{false};
    std::uint64_t last_inbound_ms_{0};
    std::uint64_t last_connect_attempt_ms_{0};
    // last_activity_ms of the snapshot loaded at connect; zero when unknown.
    std::uint64_t previous_activity_ms_{0};
    bool recovering_from_dirty_snapshot_{false};
    bool had_recovery_snapshot_{false};
    // The exchange has confirmed the position on this connection (EstablishmentAck accepted). Until then nothing
    // is numbered, no range is requested, and saves keep the saved confirmation time unchanged.
    bool position_verified_{false};
    bool recovery_state_saved_{false};
    std::uint64_t recovery_progress_due_ms_{0};
    // First sequence number that is not part of the range being recovered; zero when no recovery is running.
    std::uint64_t recovery_target_next_seq_{0};
    // Live messages that arrived while older ones were still being recovered.
    std::deque<std::vector<std::byte>> deferred_live_frames_;
    bool replaying_deferred_frames_{false};
    bool terminate_response_received_{false};
    std::optional<std::int64_t> last_reject_code_;
    TwimePendingRetransmissionWindow pending_retransmission_{};
    std::vector<TwimeSessionEvent> pending_events_;
    std::vector<std::string> cert_log_lines_;
    std::vector<std::byte> transport_read_buffer_;
    std::vector<std::byte> pending_outbound_bytes_;
    std::size_t pending_outbound_offset_{0};
    std::uint64_t queued_position_{0};
    std::uint64_t flushed_position_{0};
    std::deque<QueuedApplicationMessage> queued_application_messages_;
    // Outbound sequence number of the application message being sent right now; its result is reported by
    // the send call itself, not by on_twime_application_messages_not_sent.
    std::uint64_t sending_sequence_number_{0};
};

} // namespace moex::twime_trade
