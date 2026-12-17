#pragma once
#include "moex/connector_host/connector_host.hpp"
#include "moex/connector_host/event_journal.hpp"
#include "moex/connector_host/order_manager.hpp"
#include "moex/connector_host/owner_poll_diagnostics.hpp"

#include <thread>
#include <iosfwd>
#include <unordered_map>

namespace moex::connector_host {
struct TradingHostConfig {
    bool async_dtc_persistence{};
    plaza2_trade::CgateSessionConfig session;
    OrderManagerConfig orders;
    std::vector<std::int32_t> isin_ids;
    std::filesystem::path journal_path;
    std::filesystem::path identity_state_path;
    std::optional<std::int64_t> clock_offset_us;
    bool measure_timings{};
    // Command-only measurement avoids per-poll tracing during latency runs.
    bool measure_command_latency{};
    std::function<std::int64_t()> utc_now;
    std::function<std::uintmax_t(const std::filesystem::path&)> storage_space_probe;
    std::string source_git_sha{"unknown"}, binary_sha256{"unknown"};
};
// Reject invalid options before opening owner files or probing CGate.
void validate_trading_host_config(const TradingHostConfig& config);
class CgateTradingHost {
  public:
    explicit CgateTradingHost(TradingHostConfig config);
    ~CgateTradingHost() noexcept;
    [[nodiscard]] plaza2::cgate::Plaza2Error start();
    [[nodiscard]] plaza2::cgate::Plaza2Error poll();
    [[nodiscard]] plaza2::cgate::Plaza2Error stop();
    [[nodiscard]] std::string place(OrderRequest request, std::int64_t socket_receipt_steady_ns = 0);
    [[nodiscard]] std::string cancel(std::string_view client_order_id);
    [[nodiscard]] std::string move(std::string_view client_order_id, std::string price, std::int32_t quantity,
                                   bool dtc_origin = false, std::int64_t until_utc_ms = 0);
    [[nodiscard]] DtcAddPreparation prepare_dtc_add(OrderRequest request);
    [[nodiscard]] std::string finish_dtc_add(std::int32_t ext_id, bool persisted);
    void fence_dtc_entry();
    void set_dtc_cancel_alert(std::string error);
    void set_dtc_identity_status(bool failed, std::size_t quarantined);
    [[nodiscard]] bool dtc_snapshot_ready() const;
    [[nodiscard]] bool dtc_fill_history_current() const;
    [[nodiscard]] std::optional<plaza2_trade::CgateFullOrderLogBalance> dtc_balance() const;
    [[nodiscard]] std::uint64_t dtc_snapshot_generation() const noexcept {
        return dtc_snapshot_generation_;
    }
    [[nodiscard]] std::uint64_t dtc_phase_generation() const noexcept {
        return dtc_phase_generation_;
    }
    [[nodiscard]] bool dtc_entry_ready(std::int32_t isin) const;
    [[nodiscard]] ConnectorHostMarketDataSnapshot dtc_market_data(std::int32_t isin) const;
    [[nodiscard]] const auto& dtc_orders() const noexcept {
        return orders_->orders();
    }
    [[nodiscard]] const auto& dtc_private_state() const noexcept {
        return session_.private_state();
    }
    [[nodiscard]] std::string cancel_all(std::int32_t isin_id);
    void request_shutdown_cancellation(std::int32_t isin_id);
    [[nodiscard]] bool shutdown_reconciliation_pending() const;
    void set_kill_switch(bool enabled);
    [[nodiscard]] std::string storage_ok();
    void record_shutdown_drain(std::string_view reason, bool timed_out);
    void record_operator_input(std::string_view line, std::string_view channel = "stdin");
    void record_local_refusal(std::string_view line, std::string_view error, std::string_view channel = "stdin");
    [[nodiscard]] std::string status() const;
    [[nodiscard]] bool identity_lock_held() const noexcept {
        return journal_.identity_lock_held();
    }
    [[nodiscard]] const plaza2_trade::CgatePollMetrics& last_poll_metrics() const noexcept {
        return session_.last_poll_metrics();
    }
    [[nodiscard]] bool has_pending_cancellations() const;
    [[nodiscard]] bool has_working_orders() const;
    void report_outstanding_orders(std::ostream& output) const;

  private:
    void assert_owner() const;
    void dispatch_commands();
    [[nodiscard]] bool cancellation_snapshot_ready() const;
    [[nodiscard]] bool cancellation_flat_snapshot(std::int32_t isin) const;
    void service_shutdown_cancellations();
    void storage_failure(std::string_view error, bool writer_failed = true);
    [[nodiscard]] std::string check_storage_space();
    plaza2_trade::CgateSessionConfig session_config();
    void log_event(std::string_view kind, std::string_view fields) noexcept;
    void log_listener_event(const plaza2::cgate::Plaza2ListenerEvent& event) noexcept;
    void observe_link(const plaza2_trade::Plaza2TransportHealth& health);
    void observe_exchange_messages();
    void flush_owner_poll_diagnostics();
    TradingHostConfig config_;
    std::thread::id owner_;
    EventJournal journal_;
    plaza2_trade::CgateSession session_;
    std::unique_ptr<OrderManager> orders_;
    bool rebuilding_{true};
    bool dtc_fill_history_gap_{}, dtc_continuous_{};
    std::uint64_t dtc_phase_generation_{};
    std::uint64_t dtc_snapshot_generation_{};
    std::optional<std::uint64_t> cancel_trade_life_;
    bool shutdown_cancellation_requested_{};
    std::vector<std::int32_t> shutdown_scopes_;
    bool reconcile_reload_{};
    bool stopped_{};
    bool link_was_active_{}, link_lost_{};
    plaza2::cgate::Plaza2Error stop_error_;
    std::string log_error_, dtc_cancel_alert_;
    bool dtc_identity_failed_{};
    std::size_t dtc_identity_quarantined_{};
    std::string identifier_reservation_;
    bool journal_failed_{};
    bool storage_recovery_requested_{};
    OrderManager::Clock::time_point next_space_check_{};
    std::uint64_t exchange_message_commit_{};
    std::unordered_map<std::int64_t, std::pair<std::uint64_t, std::int64_t>> exchange_message_revisions_;
    std::vector<plaza2::private_state::SystemMessageSnapshot> exchange_messages_;
    std::optional<std::pair<std::string, std::int64_t>> immediate_place_timing_;
    std::int64_t immediate_socket_receipt_ns_{};
    std::int64_t last_aggr_receipt_utc_ns_{};
    std::int64_t last_trade_server_time_{}, last_trade_heartbeat_revision_{};
    OrderManager::Clock::time_point next_trade_time_sample_{};
    OwnerPollDiagnostics owner_poll_diagnostics_;
    // Diagnostic receipt times only; these never participate in reconciliation.
    std::vector<std::int64_t> pending_trade_timing_ids_;
    std::unordered_map<std::int64_t, std::uint64_t> trade_commit_receipts_;
};
} // namespace moex::connector_host
