#pragma once

#include "moex/plaza2/cgate/plaza2_aggr20_md.hpp"
#include "moex/plaza2/cgate/plaza2_public_deals.hpp"
#include "moex/plaza2/cgate/plaza2_full_order_log_refdata.hpp"
#include "moex/plaza2/cgate/plaza2_credential_provider.hpp"
#include "moex/plaza2/cgate/plaza2_private_state.hpp"
#include "moex/plaza2/cgate/plaza2_runtime.hpp"
#include "moex/plaza2_trade/plaza2_trade_codec.hpp"

#include "moex/plaza2/cgate/plaza2_publisher_rate.hpp"
#include <functional>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace moex::connector_host {
class ConnectorHost;
}

namespace moex::plaza2_trade {

struct CgateStreamConfig {
    plaza2::generated::StreamCode stream_code{plaza2::cgate::kNoStreamCode};
    std::string settings;
    std::string open_settings;
};

// Borrowed committed public-book authority, evaluated on the CGate owner thread.
// Private account, session, risk and durable-ID proofs remain independent.
struct FullOrderLogTradingAuthority {
    std::int32_t session_id{};
    std::uint64_t epoch{}, revision{}, exchange_moment_ns{};
    std::int64_t best_bid{}, best_ask{}, best_bid_quantity{}, best_ask_quantity{};
    std::chrono::steady_clock::time_point committed_at{};
    bool valid{}, crossed{};
};

// POS.info selects user_deal/heartbeat replay. Completed USERORDERBOOK.info is a
// reconstruction barrier; orders_log replays the full current-life history.
struct Plaza2TradeReplayAnchor {
    std::int64_t trades_rev{0};
    std::int64_t trades_lifenum{0};
    std::int64_t server_time{0};
    std::int64_t orders_rev{0};
};

enum class CgateSessionMode : std::uint8_t {
    OfflineFake = 0,
    Live = 1,
};

enum class PublisherRateOwner : std::uint8_t { Session, External };

// One owner keeps the CGate environment and connection alive while each
// replication listener and publisher recovers independently.
struct CgateSessionConfig {
    CgateSessionMode mode{CgateSessionMode::OfflineFake};
    plaza2::cgate::Plaza2Settings runtime{};
    std::string connection_settings;
    std::string connection_open_settings;
    std::vector<CgateStreamConfig> private_streams;
    // The two current-day/session status streams are required alongside the
    // REFDATA-only read-side profile, and supplementary to the five trading
    // private replication streams above.
    std::vector<CgateStreamConfig> status_streams;
    CgateStreamConfig aggr20_stream;
    // Optional public anonymous trades, independent of private TRADE replay.
    // An empty URL preserves the existing four-listener read-only profile.
    // The selected ISIN is required; its session is resolved only from complete
    // committed current REFDATA/SESSIONSTATE, never from the AGGR bootstrap pin.
    CgateStreamConfig public_deals_stream;
    std::int64_t public_deals_target_isin_id{0};
    // An externally owned consumer runs on this session's CGate owner thread.
    CgateStreamConfig full_order_log_stream;
    plaza2::cgate::Plaza2ListenerEventHandler* full_order_log_handler{nullptr};
    // Optional FOL-only public OI consumer; null preserves the certified trading listener set.
    plaza2::cgate::Plaza2ListenerEventHandler* full_order_log_oi_handler{nullptr};
    // Required only for explicit TEST order entry alongside the composite feed.
    std::function<FullOrderLogTradingAuthority(std::int32_t)> full_order_log_authority;
    // Empty uses system_clock; injectable for offline future-clock tolerance tests.
    std::function<std::uint64_t()> full_order_log_utc_now_ns;
    // Immutable TEST recovery without market-data listeners; never Add/Move.
    bool full_order_log_cancel_only{false};
    std::function<void()> full_order_log_status_committed;
    // FOL uses one committed matching across public data and private recovery.
    bool full_order_log_partitioned{false};
    bool validate_order_message_layouts{false};
    bool full_order_log_advisory{false};
    // Explicit TEST writer policy for the pinned legacy REFDATA scheme.
    bool full_order_log_legacy_configuration_authority{false};
    std::string full_order_log_login, full_order_log_account;
    std::optional<std::int64_t> full_order_log_min_free_kopecks;
    bool full_order_log_check_prohibitions{};
    // Optional exact AGGR20 sys_events session identity. Zero accepts a
    // non-zero current session id and is suitable only before refdata
    // negotiation has supplied the target session.
    std::int32_t aggr20_target_session_id{0};
    std::vector<std::int64_t> market_data_isin_ids;
    std::string publisher_settings;
    std::string publisher_open_settings;
    std::string publisher_name{"PUB"};
    std::string p2mqreply_settings;
    std::string p2mqreply_open_settings;
    // ConnectorHost's live DTC runner uses the same CGate owner and
    // read-side replication, but deliberately does not create a publisher or
    // reply listener. This is a transport capability boundary, not a send
    // mode or an execution authorization.
    bool read_only_market_data{false};
    bool allow_orders{false};
    std::uint32_t reply_timeout_ms{60000};
    // When enabled, FORTS_TRADE_REPL is opened after the negotiated POS.info
    // anchor is available, using that exact trades_rev/lifenum anchor.
    bool trade_replay_from_pos_anchor{false};
    plaza2::cgate::Plaza2CredentialConfig credentials{};
    plaza2::cgate::Plaza2CredentialConfig software_key{};
    // The owner also serves operator commands; even explicitly larger waits
    // are capped at two milliseconds by the native pump.
    std::uint32_t process_timeout_ms{2};
    std::chrono::milliseconds recovery_retry_interval{1000};
    // Recoverable external outages are operator-cancellable and do not have
    // an automatic terminal deadline. This threshold only raises the
    // operator-visible waiting diagnostic.
    std::chrono::milliseconds recovery_alert_after{60000};
    std::function<std::chrono::steady_clock::time_point()> recovery_now;

    // Local conservative cap; configure from the provisioned login limit, not a claimed exchange default.
    std::uint32_t publisher_messages_per_second{30};
    PublisherRateOwner publisher_rate_owner{PublisherRateOwner::Session};
    std::function<void(const plaza2::cgate::FullOrderLogNativeRow&, std::uint64_t)> full_order_log_committed_refdata;
    std::function<void(std::string_view, std::string_view)> event_log;
    std::function<void(const plaza2::cgate::Plaza2ListenerEvent&)> listener_event_log;
    std::function<std::uint64_t()> publisher_now_ms; // Empty uses steady_clock; injectable for offline boundary tests.
    // Owner-side diagnostics only; collecting metrics does not emit journal rows.
    bool collect_poll_metrics{false};
    bool collect_post_metrics{false};
};

struct CgatePollEventMetrics {
    plaza2::generated::StreamCode stream_code{plaza2::cgate::kNoStreamCode};
    plaza2::generated::TableCode table_code{plaza2::cgate::kNoTableCode};
    plaza2::cgate::Plaza2ListenerEventKind kind{};
    std::uint64_t count{0}, last_receipt_utc_ns{0};
    plaza2::generated::FieldCode timestamp_field{plaza2::cgate::kNoFieldCode};
    std::uint64_t exchange_timestamp_ns{0};
};

struct CgatePollCallbackMetrics {
    plaza2::generated::StreamCode stream_code{plaza2::cgate::kNoStreamCode};
    plaza2::generated::TableCode table_code{plaza2::cgate::kNoTableCode};
    std::uint32_t native_message_type{};
    std::uint64_t count{}, total_ns{}, max_ns{};
};

struct CgatePollMetrics {
    std::uint64_t sequence{0}, started_utc_ns{0}, finished_utc_ns{0};
    std::uint64_t total_ns{0}, process_ns{0}, blocking_process_ns{0}, observer_ns{0}, process_calls{0};
    std::uint64_t unattributed_events{0};
    std::uint64_t callback_ns{}, unattributed_callback_ns{}, unattributed_callbacks{};
    // At most 128 stream/table/kind groups; storage is reused between polls.
    std::vector<CgatePollEventMetrics> events;
    // Callback time includes adapter decoding, observers and projection. The
    // remainder of process_ns includes vendor work and timing aggregation.
    std::vector<CgatePollCallbackMetrics> callbacks;
};

struct Plaza2TransportHealth {
    std::uint32_t connection{0}, publisher{0}, reply{0}, aggr{0}, public_deals{0}, full_order_log{0};
    std::array<std::uint32_t, 8> private_states{};
    std::array<plaza2::generated::StreamCode, 8> private_streams{};
    std::size_t private_count{0};
    bool valid{false};
    bool private_active{false};
    [[nodiscard]] bool all_active() const noexcept {
        return valid && connection == 3 && publisher == 3 && reply == 3 && aggr == 3 && private_active;
    }
};

enum class Plaza2SessionOperation { Stopped, Starting, Running, Recovering, Failed };

enum class Plaza2RecoveryWaitState : std::uint8_t {
    None,
    WaitingForRouter,
    WaitingForPlaza,
    WaitingForService,
    RecoveringBootstrap,
};

[[nodiscard]] std::string_view plaza2_recovery_wait_state_name(Plaza2RecoveryWaitState state) noexcept;

struct Plaza2RecoveryStatus {
    Plaza2SessionOperation operation{Plaza2SessionOperation::Stopped};
    std::uint64_t generation{0}, attempts{0}, transitions{0};
    std::uint64_t error_time_ns{0};
    std::uint64_t wait_start_time_ns{0};
    std::uint64_t wait_duration_ms{0};
    bool alert_active{false};
    // cg_conn_open reported failed user-key verification; cleared on ACTIVE.
    bool key_check_failed{false};
    Plaza2RecoveryWaitState wait_state{Plaza2RecoveryWaitState::None};
    std::string involved_service;
    plaza2::cgate::Plaza2Error cause;
    Plaza2TransportHealth health;
};

struct CgateFullOrderLogBalance {
    std::int64_t free_kopecks{}, blocked_kopecks{}, total_kopecks{};
};

class CgateSession final {
  public:
    explicit CgateSession(CgateSessionConfig config);
    ~CgateSession();

    CgateSession(const CgateSession&) = delete;
    CgateSession& operator=(const CgateSession&) = delete;
    CgateSession(CgateSession&&) noexcept;
    CgateSession& operator=(CgateSession&&) noexcept;

    [[nodiscard]] plaza2::cgate::Plaza2Error start();
    // Queued owner commands skip the native idle wait; outage recovery remains paced.
    [[nodiscard]] plaza2::cgate::Plaza2Error poll(bool wait_for_data = true);
    [[nodiscard]] const CgatePollMetrics& last_poll_metrics() const noexcept;
    [[nodiscard]] plaza2::cgate::Plaza2Error stop();
    [[nodiscard]] bool started() const noexcept;
    [[nodiscard]] bool recovering() const noexcept;
    [[nodiscard]] const Plaza2RecoveryStatus& recovery_status() const noexcept;
    [[nodiscard]] Plaza2TransportHealth runtime_health() const;
    [[nodiscard]] const plaza2::cgate::Plaza2Error& listener_error(plaza2::generated::StreamCode stream) const noexcept;

    [[nodiscard]] const plaza2::cgate::Plaza2RuntimeProbeReport& probe_report() const noexcept;
    [[nodiscard]] const plaza2::private_state::Plaza2PrivateStateProjector& private_state() const noexcept;
    [[nodiscard]] const plaza2::cgate::Plaza2Aggr20BookProjector& aggr20_projector() const noexcept;
    [[nodiscard]] plaza2::cgate::Plaza2PublicDealsSnapshot
    public_deals_snapshot(std::uint64_t after_sequence = 0) const;
    [[nodiscard]] std::optional<std::int8_t> full_order_log_matching_id() const noexcept;
    [[nodiscard]] plaza2::cgate::FullOrderLogNativeRowPtr
    full_order_log_native_row(std::int64_t isin, std::int32_t sess_id,
                              const plaza2::private_state::SourceRowProvenance& source) const;
    [[nodiscard]] bool full_order_log_definition_layout_known() const noexcept;
    [[nodiscard]] std::uint64_t market_data_metadata_revision() const noexcept;
    [[nodiscard]] std::string full_order_log_auxiliary_status() const;
    [[nodiscard]] std::optional<CgateFullOrderLogBalance> full_order_log_balance() const noexcept;
    // Freshness follows successful FOL stream callbacks (30s), not quiet-ISIN age.
    // Exchange timestamps may lead UTC by at most one second.
    [[nodiscard]] bool full_order_log_entry_ready(std::int64_t isin_id) const noexcept;
    [[nodiscard]] bool aggr_online() const noexcept;
    [[nodiscard]] bool aggr_snapshot_complete() const noexcept;
    [[nodiscard]] bool aggr_session_data_ready() const noexcept;
    [[nodiscard]] bool aggr_valid() const noexcept;
    [[nodiscard]] plaza2::cgate::Plaza2Aggr20Status aggr_status() const;
    [[nodiscard]] bool p2mqreply_open() const noexcept;
    [[nodiscard]] bool publisher_open() const noexcept;
    [[nodiscard]] bool publisher_prepared() const noexcept;
    // Sanitized connection instance identity used for operator/certification
    // evidence.  This is the CGate app_name value, never a credential.
    [[nodiscard]] const std::string& connection_app_name() const noexcept;
    [[nodiscard]] plaza2::cgate::Plaza2PublisherCallCounts publisher_call_counts() const noexcept;
    [[nodiscard]] plaza2::cgate::Plaza2PublisherRateMetrics publisher_rate_metrics() const noexcept;
    [[nodiscard]] CgateSessionMode mode() const noexcept;
    [[nodiscard]] bool trade_replay_anchor_ready() const noexcept;
    [[nodiscard]] std::optional<Plaza2TradeReplayAnchor> trade_replay_anchor_used() const noexcept;
    // Called only while the trading owner reconciles a fresh snapshot.
    [[nodiscard]] plaza2::cgate::Plaza2Error synchronize_order_book();
    [[nodiscard]] bool order_book_snapshot_ready() const noexcept;

    struct ReplyEvent {
        std::uint32_t user_id{0};
        std::int32_t message_id{0};
        Plaza2TradeCommandKind command_kind{Plaza2TradeCommandKind::AddOrder};
        bool timed_out{false};
        std::vector<std::byte> raw_payload;
        // Monotonic receipt, collected only when poll diagnostics are enabled.
        std::uint64_t callback_receipt_steady_ns{};
    };

    [[nodiscard]] std::vector<ReplyEvent> take_reply_events();
    [[nodiscard]] plaza2::private_state::PrivateRowChanges take_private_row_changes();
    [[nodiscard]] plaza2::cgate::Plaza2PublisherMessageResult post_command(const Plaza2TradeEncodedCommand& command,
                                                                           std::uint32_t user_id);
    [[nodiscard]] const std::string& last_callback_error() const noexcept;

  private:
    [[nodiscard]] plaza2::cgate::Plaza2PublisherMessageResult post_validated(std::string_view message_name,
                                                                             std::span<const std::byte> payload,
                                                                             std::uint32_t user_id, bool need_reply,
                                                                             std::uint64_t admission_started = 0);
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace moex::plaza2_trade
