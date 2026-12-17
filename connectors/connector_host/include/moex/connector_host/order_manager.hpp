#pragma once

#include "moex/plaza2/cgate/plaza2_private_state.hpp"
#include "moex/plaza2/cgate/plaza2_publisher_rate.hpp"
#include "moex/plaza2/cgate/plaza2_runtime.hpp"
#include "moex/plaza2_trade/plaza2_trade_codec.hpp"

#include <chrono>
#include <deque>
#include <functional>
#include <map>
#include <set>
#include <unordered_map>
#include <tuple>

namespace moex::connector_host {

enum class OrderState {
    PendingNew,
    Working,
    PartFilled,
    PendingCancel,
    PendingReplace,
    Filled,
    Cancelled,
    Rejected,
    Unknown
};
[[nodiscard]] std::string_view order_state_name(OrderState state) noexcept;
[[nodiscard]] bool terminal(OrderState state) noexcept;

struct OrderRequest {
    std::string client_order_id;
    std::int32_t isin_id{};
    plaza2_trade::Plaza2TradeSide side{plaza2_trade::Plaza2TradeSide::Buy};
    plaza2_trade::Plaza2TradeOrderType type{plaza2_trade::Plaza2TradeOrderType::Limit};
    std::string price, comment;
    std::int32_t quantity{};
    bool dtc_origin{}, automated{};
    std::int64_t until_utc_ms{};
};

struct ManagedOrder {
    OrderRequest request;
    OrderState state{OrderState::PendingNew};
    std::int32_t ext_id{}, sess_id{};
    std::int64_t order_id{}, remaining{}, executed{};
    // Early committed order rows can precede user_deal. Reserve their implied
    // executions without crediting a synthetic fill or POS change.
    std::int64_t replicated_execution_floor{};
    bool cancel_requested{}, absence_reply{};
    bool operator_action_required{}, confirmed_by_replication{};
    bool add_unconfirmed{}, transport_retry_warned{};
    bool snapshot_missing{};
    bool instance_owned{}, ext_id_conflict{};
    bool execution_baseline_known{true};
    std::int64_t sent_utc_seconds{};
    std::set<std::int64_t> order_ids;
    std::string last_error;
};

struct RiskLimits {
    std::int32_t max_quantity{100};
    // Price * quantity in quote units; this is a configured exposure cap, not a
    // margin estimate.
    std::int64_t max_notional_scaled{1000000000000LL};
    std::size_t max_open_orders{100};
    // Each cap uses that instrument's price-quote units * contracts, scaled by
    // 1e5. Different instruments' quote units must not be compared as roubles.
    std::map<std::int32_t, std::int64_t> max_notional_by_isin;
    std::map<std::int32_t, std::int64_t> max_position_by_isin;
    bool quantity_configured{}, open_orders_configured{};
    bool kill_switch{};
};

// RetryUncertain is the certified behaviour: an uncertain or refused cancel is
// posted again. SinglePost sends each cancel intent to the wire at most once;
// committed evidence can release the instrument freeze. An incident also
// blocks Adds, Moves and kill release for this writer's remaining lifetime.
// First protective cancellations remain available.
enum class CancelPolicy { RetryUncertain, SinglePost };
[[nodiscard]] std::string_view cancel_policy_name(CancelPolicy policy) noexcept;

struct UnresolvedCancelSnapshot {
    std::uint64_t intent_id{};
    std::string client_order_id, reason;
    std::int64_t target_order_id{}, since_utc_seconds{};
    std::int32_t isin_id{};
    bool bulk{};
};

struct OrderManagerConfig {
    std::string broker_code, client_code;
    // Explicit login and deployment-assigned inclusive range, never inferred
    // from credentials or hashed from the instance name.
    std::string login_from;
    std::int32_t ext_id_begin{1}, ext_id_end{INT32_MAX - 1};
    bool ext_id_range_configured{};
    // Instrument-wide DUO is permitted only for a declared sole instance.
    bool sole_instance{};
    std::uint32_t max_commands_per_second{30};
    bool command_rate_configured{};
    std::chrono::milliseconds reply_timeout{60000};
    std::chrono::seconds absence_margin{60};
    // Only definitive business rejections spend this budget.
    std::uint32_t max_cancel_attempts{3};
    std::chrono::milliseconds cancel_retry_base{1000}, cancel_retry_max{30000};
    CancelPolicy cancel_policy{CancelPolicy::RetryUncertain};
    std::int64_t entry_cutoff_ms{};
    RiskLimits risk;
    std::int32_t next_ext_id{1};
    std::uint32_t next_user_id{1};
    bool measure_add_path{};
    // Injectable only for offline assertions that disabled profiling never reads
    // a clock. An empty hook uses steady_clock.
    std::function<std::uint64_t()> stage_timing_now;
    std::function<bool(std::int32_t, std::uint32_t)> ids_reserved;
    std::function<bool()> dtc_connection_current;
};

struct DtcAddPreparation {
    std::string error;
    std::int32_t ext_id{};
};

struct AddPathTiming {
    std::uint64_t readiness_ns{}, session_terms_ns{}, risk_ns{}, encode_ns{}, reservation_ns{}, queue_ns{},
        dispatch_ns{}, manager_place_ns{};
};

// POS.info identifies the calendar snapshot, not the last processed fill.
// Catch-up requires this committed own POS row's exact last deal and counters.
struct PositionProof {
    std::uint64_t trade_lifenum{};
    std::int64_t calendar_revision{}, last_deal_id{}, bought{}, sold{}, day_open_bought{}, day_open_sold{};
    bool operator==(const PositionProof&) const = default;
};

// Read-only cached risk evidence. A status query does not reconcile new POS rows.
struct PendingFillReservationSnapshot {
    std::uint64_t buy_quantity{}, sell_quantity{};
    bool buy_overflow{}, sell_overflow{};
    bool proof_valid{true}, cached_proof_dirty{};
    std::optional<PositionProof> cached_position_proof;
};

// The owner loop calls every method on one thread. Commands remain queued across
// outages; Add is submitted at most once after an uncertain submission.
class OrderManager {
  public:
    using Clock = std::chrono::steady_clock;
    using Send = std::function<plaza2::cgate::Plaza2PublisherMessageResult(
        const plaza2_trade::Plaza2TradeEncodedCommand&, std::uint32_t)>;
    using Ready = std::function<bool(std::int32_t)>;
    using Terms = std::function<std::optional<plaza2::private_state::FutureSessionTerms>(std::int32_t)>;
    using Log = std::function<void(std::string_view, std::string_view)>;
    // nullopt means POS authority is unavailable; an authoritative absent row is
    // zero.
    using Position = std::function<std::optional<std::int64_t>(std::int32_t)>;
    using PositionAnchor = std::function<std::optional<PositionProof>(std::int32_t)>;

    OrderManager(OrderManagerConfig config, Send send, Ready ready, Terms terms, Log log = {}, Position position = {},
                 PositionAnchor position_anchor = {});
    [[nodiscard]] std::string place(OrderRequest request);
    [[nodiscard]] DtcAddPreparation prepare_dtc_add(OrderRequest request);
    [[nodiscard]] std::string finish_dtc_add(std::int32_t ext_id, bool persisted);
    [[nodiscard]] std::string cancel(std::string_view client_order_id);
    [[nodiscard]] std::string move(std::string_view client_order_id, std::string price, std::int32_t quantity,
                                   bool dtc_origin = false, std::int64_t until_utc_ms = 0);
    [[nodiscard]] std::string cancel_all(std::int32_t isin_id);
    // A shutdown may protect uncovered orders, but must never renew an outstanding scope.
    [[nodiscard]] std::string shutdown_cancel(std::int32_t isin_id);
    void cancel_history_gap();
    [[nodiscard]] bool cancel_incident() const noexcept {
        return cancel_incident_;
    }
    [[nodiscard]] bool restart_safe() const noexcept;
    void set_kill_switch(bool enabled);
    void fence_dtc_entry(std::string_view reason = "DTC disconnected before venue dispatch");
    [[nodiscard]] bool kill_switch() const noexcept {
        return config_.risk.kill_switch;
    }
    void poll(Clock::time_point now, std::int64_t utc_seconds);
    void on_reply(std::uint32_t user_id, const plaza2_trade::Plaza2TradeDecodedReply& reply, Clock::time_point now,
                  std::uint64_t trade_commit_sequence = 0);
    void on_timeout(std::uint32_t user_id, Clock::time_point now);
    // USERORDERBOOK is used only while rebuilding, never as a live Add gate.
    void observe_orders(std::span<const plaza2::private_state::OwnOrderSnapshot> rows, bool rebuilding = false);
    void reconcile_snapshot(std::span<const plaza2::private_state::OwnOrderSnapshot> rows,
                            std::int64_t trade_server_time);
    void invalidate_execution_baselines();
    void observe_trades(std::span<const plaza2::private_state::OwnTradeSnapshot> rows);
    // Call after applying TRADE deltas, including commits with no changed orders.
    void observe_trade_commit(std::uint64_t sequence);
    void prove_absence(std::int64_t trade_server_time, bool trade_online);
    [[nodiscard]] const std::map<std::string, ManagedOrder>& orders() const noexcept {
        return orders_;
    }
    [[nodiscard]] std::size_t queued() const noexcept {
        return cancels_.size() + adds_.size();
    }
    [[nodiscard]] bool operator_action_required() const noexcept;
    [[nodiscard]] bool uncredited_executions_pending(std::int32_t isin = 0) const noexcept;
    [[nodiscard]] bool cancellations_pending(std::int32_t isin = 0) const noexcept;
    // Only the host's current complete native empty-order/flat-position proof
    // may invoke this. A code-3 refusal is never an exchange acknowledgement.
    [[nodiscard]] bool retire_closed_session_refusal(std::int32_t isin);
    [[nodiscard]] PendingFillReservationSnapshot pending_fill_reservations(std::int32_t isin) const noexcept;
    [[nodiscard]] const AddPathTiming* active_add_path_timing() const noexcept {
        return active_add_path_;
    }
    [[nodiscard]] CancelPolicy cancel_policy() const noexcept {
        return config_.cancel_policy;
    }
    [[nodiscard]] bool cancel_frozen(std::int32_t isin) const noexcept {
        return cancel_frozen_.contains(isin);
    }
    [[nodiscard]] std::vector<UnresolvedCancelSnapshot> unresolved_cancels(std::int32_t isin = 0) const;

  private:
    struct Command {
        plaza2_trade::Plaza2TradeEncodedCommand encoded;
        std::string key;
        std::string replacement_price;
        std::int32_t replacement_quantity{};
        Clock::time_point deadline{}, not_before{};
        std::uint32_t user_id{};
        std::int64_t target_order_id{};
        std::int64_t sent_utc_seconds{};
        bool acknowledged{}, transport_retry_warned{}, wait_for_trading{}, dtc_origin{};
        // A cancel intent keeps its ID across reposts; posted records a wire post.
        std::uint64_t intent_id{};
        bool posted{}, history_lost{};
        std::uint64_t submitted_trade_sequence{};
        std::int32_t cancel_ext_id{};
        std::string outcome;
        std::uint32_t business_failures{}, uncertain_outcomes{};
        std::int32_t submitted_session{};
        AddPathTiming add_path;
    };
    struct PendingDtcAdd {
        OrderRequest request;
        Command command;
        std::int32_t ext_id{}, session{};
    };
    struct BulkCancellation {
        std::uint64_t after_commit_sequence{};
        // Local committed TRADE observations after186 permit per-ID risk reduction,
        // not a causal claim that the broad request completed or entry may resume.
        std::set<std::pair<std::int32_t, std::int64_t>> post_reply_orders;
        bool awaiting_reply{true}, uncertain_exhausted{}, refused_session_closed{}, fallbacks_enabled{};
    };
    // Diagnostic correlation only: replication may retire a posted cancel
    // before its reply. Never restore pending intent or alter risk from this.
    struct CompletedCancel {
        plaza2_trade::Plaza2TradeCommandKind kind;
        std::int64_t target_order_id{};
        std::int32_t isin_id{}, submitted_session{};
        Clock::time_point expires{};
        bool reply_seen{};
    };
    [[nodiscard]] static bool is_bulk_cancel(const Command& command) {
        return command.key.empty() &&
               command.encoded.command_kind == plaza2_trade::Plaza2TradeCommandKind::DelUserOrders &&
               command.encoded.isin_id.has_value();
    }
    struct Exposure {
        std::uint64_t notional{};
        std::uint64_t quantity{};
        std::int32_t isin_id{};
        plaza2_trade::Plaza2TradeSide side{};
        bool active{}, invalid_price{}, unknown{}, operator_action{};
        std::int32_t terminal_session{};
    };
    struct ExposureSum {
        std::uint64_t low{}, high{};
        void add(std::uint64_t value) {
            const auto previous = low;
            low += value;
            high += low < previous;
        }
        void subtract(std::uint64_t value) {
            high -= low < value;
            low -= value;
        }
        [[nodiscard]] bool exceeds(std::uint64_t cap, std::uint64_t proposed = 0) const {
            return high || low > cap || proposed > cap - low;
        }
    };
    struct InstrumentExposure {
        ExposureSum notional, buys, sells;
        ExposureSum filled_buys, filled_sells;
        std::optional<PositionProof> position_proof;
        std::optional<std::int64_t> position_last_revision;
        bool fills_dirty{}, fill_proof_valid{true};
    };
    using DealKey = std::tuple<std::int64_t, std::int32_t, bool>; // deal ID, session, buy
    struct DealRecord {
        std::int32_t isin_id{};
        std::uint64_t trade_lifenum{};
        std::int64_t repl_rev{}, amount{};
        bool credited{}, conflicted{};
    };
    using PositionFillKey = std::tuple<std::int32_t, std::uint64_t, std::int64_t, DealKey>;
    struct PositionFill {
        std::int64_t amount{};
        bool covered{}, conflicted{}, unproven{};
    };
    struct MoveReservation {
        std::uint64_t price_units{};
        std::int32_t quantity{};
    };
    // Retain terminal identities for day relists and outstanding Add replies.
    struct TerminalLink {
        std::string key, price;
        std::int32_t isin_id{}, sess_id{}, ext_id{}, quantity{};
        plaza2_trade::Plaza2TradeSide side{};
        std::int64_t order_id{}, remaining{}, executed{}, sent_utc_seconds{};
        OrderState state{};
        std::vector<std::int64_t> order_ids;
        bool cancel_requested{}, execution_baseline_known{}, transport_retry_warned{}, instance_owned{};
    };
    [[nodiscard]] std::string check_risk(const OrderRequest& request, std::size_t extra_orders,
                                         std::string_view exclude_key = {}, AddPathTiming* timing = nullptr);
    [[nodiscard]] std::uint64_t stage_now(const AddPathTiming* timing) const;
    [[nodiscard]] bool ready(std::int32_t isin, AddPathTiming* timing);
    [[nodiscard]] std::optional<plaza2::private_state::FutureSessionTerms> terms(std::int32_t isin,
                                                                                 AddPathTiming* timing);
    void reserve_position_fill(const DealKey& key, DealRecord& record,
                               const plaza2::private_state::OwnTradeSnapshot& row, bool first);
    [[nodiscard]] bool reconcile_position_fills(std::int32_t isin, const PositionProof& proof);
    [[nodiscard]] Command encode(plaza2_trade::Plaza2TradeCommandRequest request, std::string key,
                                 AddPathTiming* timing = nullptr);
    [[nodiscard]] std::uint32_t reserve_user_id();
    [[nodiscard]] std::string place_impl(OrderRequest request, std::int32_t* prepared_ext);
    void queue_add(OrderRequest request, Command command, std::int32_t ext, std::int32_t session);
    [[nodiscard]] bool has_outstanding_command(std::string_view key, plaza2_trade::Plaza2TradeCommandKind kind) const;
    void recovery_cancel(ManagedOrder& order, bool explicit_retry = false);
    void discard_recovery_cancel(ManagedOrder& order);
    [[nodiscard]] bool bulk_fallback_allowed(const ManagedOrder& order, std::int64_t target_id,
                                             std::int32_t target_session) const;
    void enqueue_cancel(ManagedOrder& order, bool explicit_retry = false);
    void complete_timeout(Command command, Clock::time_point now);
    void retry_cancel(Command command, Clock::time_point now, bool business_rejection = false);
    void replay_deferred_trades();
    [[nodiscard]] bool single_post() const noexcept {
        return config_.cancel_policy == CancelPolicy::SinglePost;
    }
    [[nodiscard]] bool covered_by_unresolved(const std::string& key, std::int32_t isin) const;
    [[nodiscard]] bool cancel_outstanding(const std::string& key) const;
    [[nodiscard]] bool covers(const Command& command, const ManagedOrder& order) const;
    void confirm_cancel(const ManagedOrder& order, std::int64_t target, std::int32_t session, std::uint64_t sequence);
    void resolve_cancel(std::uint64_t intent);
    [[nodiscard]] bool correlate_unresolved(std::uint32_t id, const plaza2_trade::Plaza2TradeDecodedReply& reply,
                                            std::uint64_t sequence);
    void latch_cancel_incident();
    void unresolve_cancel(Command command, std::string reason);
    void resolve_unresolved_cancels();
    void emit(std::string_view kind, std::string_view fields) noexcept;
    void changed(const std::string& key);
    void remember_completed_cancel(const Command& command);
    void prune_completed_cancels(Clock::time_point now);
    void refresh_exposure(const std::string& key);
    void erase_exposure(const std::string& key);
    [[nodiscard]] Exposure exposure(const std::string& key, const ManagedOrder& order) const;
    void advance_session(std::int32_t session);
    void prune_terminal();
    void add_charge(const Exposure& charge);
    void subtract_charge(const Exposure& charge);
    enum class RecoveredAdoption { NotFound, Adopted, Conflict };
    [[nodiscard]] RecoveredAdoption adopt_recovered_order(const std::string& key, std::int64_t official_id,
                                                          std::int32_t submitted_session);
    [[nodiscard]] bool has_uncertain_submission(std::int32_t session, std::int32_t isin,
                                                plaza2_trade::Plaza2TradeSide side) const;
    [[nodiscard]] bool matches_lost_add(const plaza2::private_state::OwnOrderSnapshot& row,
                                        const ManagedOrder& order) const;
    OrderManagerConfig config_;
    Send send_;
    Ready ready_;
    Terms terms_;
    Log log_;
    Position position_;
    PositionAnchor position_anchor_;
    plaza2::cgate::Plaza2PublisherRateGate rate_;
    std::map<std::string, ManagedOrder> orders_;
    std::unordered_map<std::string, Exposure> exposures_;
    std::unordered_map<std::string, MoveReservation> move_reservations_;
    std::set<std::string> unknown_orders_, operator_orders_, used_client_ids_;
    std::map<std::int32_t, std::set<std::string>> terminal_orders_;
    std::unordered_map<std::int64_t, TerminalLink> terminal_links_;
    std::size_t active_orders_{}, invalid_prices_{};
    // Each order contributes at most cap+1; a two-word sum supports subtraction
    // even when reconstructed exposure is well above the configured cap.
    ExposureSum notional_;
    std::unordered_map<std::int32_t, InstrumentExposure> instrument_exposure_;
    std::int32_t current_session_{}, previous_session_{};
    std::unordered_map<std::int64_t, std::string> order_index_;
    std::unordered_map<std::int32_t, std::string> ext_index_;
    std::map<DealKey, DealRecord> deals_;
    std::map<PositionFillKey, PositionFill> position_fills_;
    std::unordered_map<std::int64_t, std::int64_t> filled_by_id_;
    std::map<std::pair<std::int32_t, std::int64_t>, plaza2::private_state::OwnOrderSnapshot> deferred_orders_;
    std::map<std::pair<std::int32_t, std::int64_t>, plaza2::private_state::OwnTradeSnapshot> deferred_trades_;
    std::map<std::int32_t, BulkCancellation> bulk_cancellations_;
    std::uint64_t trade_commit_sequence_{};
    std::optional<PendingDtcAdd> pending_dtc_add_;
    std::deque<Command> cancels_, adds_;
    std::unordered_map<std::uint32_t, Command> pending_;
    std::unordered_map<std::uint32_t, CompletedCancel> completed_cancels_;
    std::deque<std::uint32_t> completed_cancel_ids_;
    struct UnresolvedCancel {
        Command command;
        std::int32_t isin_id{};
        std::string reason;
        std::int64_t since_utc_seconds{};
        std::uint64_t after_commit_sequence{};
    };
    std::map<std::uint64_t, UnresolvedCancel> unresolved_cancels_;
    std::set<std::int32_t> cancel_frozen_;
    bool cancel_incident_{};
    // A new local name cannot confer permission to post to the same exchange target again.
    std::set<std::tuple<std::int32_t, std::int32_t, std::int64_t>> sent_order_cancels_;
    std::set<std::pair<std::int32_t, std::int32_t>> sent_recovery_cancels_;
    std::int64_t utc_now_{};
    Clock::time_point now_{};
    bool throttled_{}, logging_failed_{};
    const AddPathTiming* active_add_path_{};
};

} // namespace moex::connector_host
