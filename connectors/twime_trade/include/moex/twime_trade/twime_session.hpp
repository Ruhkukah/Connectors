#pragma once

#include "moex/twime_trade/twime_fake_transport.hpp"
#include "moex/twime_trade/twime_rate_limit_model.hpp"
#include "moex/twime_trade/twime_recovery_state.hpp"
#include "moex/twime_trade/twime_sequence_state.hpp"
#include "moex/twime_trade/transport/itwime_byte_transport.hpp"
#include "moex/twime_sbe/twime_cert_log_formatter.hpp"
#include "moex/twime_sbe/twime_codec.hpp"
#include "moex/twime_sbe/twime_frame_assembler.hpp"

#include <cstddef>
#include <cstdint>
#include <deque>
#include <optional>
#include <string>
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
    std::string session_id{"twime_fake_session"};
    std::string credentials{"LOGIN"};
    std::uint32_t keepalive_interval_ms{1000};
    std::size_t journal_capacity{64};
    std::size_t max_frame_size{4096};
    std::size_t max_pending_outbound_bytes{64 * 1024};
    // An established session faults when nothing at all has arrived for this many keepalive intervals; the
    // exchange sends a Sequence heartbeat every interval when it has nothing else to send. Zero disables it.
    std::uint32_t inbound_silence_timeout_intervals{3};
    // A missed range larger than this faults the session instead of being requested chunk by chunk.
    std::uint64_t max_recovery_backlog_messages{10000};
    std::size_t max_deferred_live_messages{4096};
    // Certification-style text logging. When disabled the session formats nothing per message: cert_log_lines()
    // stays empty and the cert_log_line of events and journal entries is empty.
    bool cert_log_enabled{true};
    // Oldest lines are dropped once the log holds twice this many.
    std::size_t max_cert_log_lines{65536};
    std::uint32_t rate_limit_window_ms{1000};
    std::uint32_t max_total_messages_per_window{1024};
    std::uint32_t max_trading_messages_per_window{1024};
    std::uint32_t max_heartbeats_per_second{3};
    bool auto_request_retransmit_on_gap{true};
    std::uint64_t initial_recovery_epoch{1};
    TwimeRecoveryMode recovery_mode{TwimeRecoveryMode::NormalSessionRecovery};
};

class TwimeFakeClock {
  public:
    explicit TwimeFakeClock(std::uint64_t now_ms = 0) noexcept : now_ms_(now_ms) {}

    [[nodiscard]] std::uint64_t now_ms() const noexcept {
        return now_ms_;
    }

    [[nodiscard]] std::uint64_t now_ns() const noexcept {
        return now_ms_ * 1'000'000ULL;
    }

    void advance(std::uint64_t milliseconds) noexcept {
        now_ms_ += milliseconds;
    }

  private:
    std::uint64_t now_ms_{0};
};

enum class TwimeApplicationSendStatus {
    Sent,
    SessionNotActive,
    NotClientApplicationMessage,
    EncodeFailed,
    RateLimited,
    TransportFailed,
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
};

class TwimeSession {
  public:
    TwimeSession(TwimeSessionConfig config, TwimeFakeTransport& transport, TwimeRecoveryStateStore& recovery_store,
                 TwimeFakeClock& clock);
    TwimeSession(TwimeSessionConfig config, transport::ITwimeByteTransport& transport,
                 TwimeRecoveryStateStore& recovery_store, TwimeFakeClock& clock);

    [[nodiscard]] TwimeSessionState state() const noexcept;
    [[nodiscard]] std::optional<std::int64_t> last_reject_code() const noexcept;
    [[nodiscard]] const TwimeSequenceState& sequence_state() const noexcept;
    [[nodiscard]] const TwimeRecoveryState& recovery_state() const noexcept;
    [[nodiscard]] const TwimeOutboundJournal& outbound_journal() const noexcept;
    [[nodiscard]] const TwimeInboundJournal& inbound_journal() const noexcept;
    [[nodiscard]] const std::vector<std::string>& cert_log_lines() const noexcept;
    [[nodiscard]] std::uint32_t active_keepalive_interval_ms() const noexcept;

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
    TwimeSession(TwimeSessionConfig config, TwimeFakeTransport* fake_transport,
                 transport::ITwimeByteTransport* byte_transport, TwimeRecoveryStateStore& recovery_store,
                 TwimeFakeClock& clock);

    void connect();
    void send_establish();
    void fault(TwimeSessionEvent event);
    void send_terminate();
    void send_heartbeat();
    void send_retransmit_request(std::uint64_t from_seq_no, std::uint32_t count);

    void poll_fake_transport();
    void poll_byte_transport();
    void on_byte_transport_opened(std::string summary);
    void process_transport_event(const TwimeFakeTransportEvent& event);
    void process_inbound_frame(const TwimeFakeTransportFrame& frame);
    void process_inbound_message(const moex::twime_sbe::DecodedTwimeMessage& message,
                                 const TwimeFakeTransportFrame& frame);
    void handle_peer_close(std::string peer_summary);
    // Recovers every inbound message below target_next_seq, one RetransmitRequest of at most the per-request
    // limit at a time. Returns false if the session faulted.
    bool begin_recovery(std::uint64_t target_next_seq);
    void request_next_recovery_chunk();
    void complete_retransmission_window();
    [[nodiscard]] bool validate_keepalive_interval(std::uint64_t value);
    [[nodiscard]] bool is_recoverable_message(const moex::twime_sbe::DecodedTwimeMessage& message) const noexcept;
    [[nodiscard]] bool consumes_inbound_sequence(const moex::twime_sbe::DecodedTwimeMessage& message) const noexcept;
    [[nodiscard]] std::uint32_t max_retransmit_request_count() const noexcept;
    [[nodiscard]] bool is_reconnect_too_fast() const noexcept;
    void mark_connect_attempt() noexcept;
    void start_pending_retransmission(std::uint64_t from_seq_no, std::uint32_t count);
    void clear_pending_retransmission() noexcept;
    [[nodiscard]] bool validate_retransmission_window(std::uint64_t next_seq_no, std::uint32_t count,
                                                      const moex::twime_sbe::DecodedTwimeMessage& message,
                                                      const TwimeFakeTransportFrame& frame);

    void transition_to(TwimeSessionState new_state, std::string summary);
    void append_event(TwimeSessionEvent event);
    void append_cert_log(const std::string& direction, const std::string& formatted_message);
    void persist_recovery_state();

    bool write_outbound_bytes(std::span<const std::byte> bytes);
    bool flush_pending_outbound_bytes();
    bool send_message(const moex::twime_sbe::TwimeEncodeRequest& request, TwimeSessionEventType event_type,
                      std::string summary);
    bool send_encoded(std::vector<std::byte> bytes, const moex::twime_sbe::TwimeMessageMetadata& metadata,
                      TwimeSessionEventType event_type, std::string summary,
                      TwimeRateLimitDecision* soft_trading_rate_limit, std::uint64_t* out_sequence_number);
    [[nodiscard]] std::string cert_line(const moex::twime_sbe::DecodedTwimeMessage& message) const;
    [[nodiscard]] std::uint64_t next_heartbeat_due_ms() const noexcept;

    TwimeSessionConfig config_;
    TwimeFakeTransport* fake_transport_{nullptr};
    transport::ITwimeByteTransport* byte_transport_{nullptr};
    TwimeRecoveryStateStore& recovery_store_;
    TwimeFakeClock& clock_;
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
        std::uint32_t received_retransmit_count{0};
        std::uint64_t expected_next_seq{0};
        std::uint64_t expected_final_next_seq{0};
    };

    std::uint32_t active_keepalive_interval_ms_{1000};
    std::uint64_t heartbeat_due_ms_{0};
    std::uint64_t last_inbound_ms_{0};
    std::uint64_t last_connect_attempt_ms_{0};
    bool recovering_from_dirty_snapshot_{false};
    bool had_recovery_snapshot_{false};
    // First sequence number that is not part of the range being recovered; zero when no recovery is running.
    std::uint64_t recovery_target_next_seq_{0};
    // Byte-stream only: live messages that arrived while older ones were still being recovered.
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
};

} // namespace moex::twime_trade
