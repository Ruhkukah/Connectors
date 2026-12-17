#pragma once

#include "moex/twime_trade/twime_live_session_runner.hpp"
#include "moex/twime_trade/twime_order_flow.hpp"

#include <cstdint>
#include <deque>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace moex::twime_trade {

// A scripted order check on a TEST session: a short list of order requests on one instrument and one account,
// sent one at a time, each with the result the operator expects. It covers what the one-order check does not:
// replace, mass cancel, rejections and trades.
//
// Rules:
// - One request at a time; the next is sent only once the previous one is settled.
// - A request whose outcome is unknown is never repeated, and the script stops there.
// - The script stops at the first result that differs from the expected one.
// - On cleanup, send a first cancel only for resting orders that no earlier cancel covered.
//   A refusal or missing answer leaves that order for reconciliation.

enum class TwimeScriptAction {
    New,
    Cancel,
    Replace,
    MassCancel,
    // OrderMassCancelByBFLimitRequest for the script's account (the clearing centre's collateral check).
    MassCancelByLimit,
    // Cancel an order by its exchange OrderID, such as one an earlier run left resting.
    CancelId,
    // Close the TCP connection at once, with no Terminate and no clean-up, as a lost link would. Last step only.
    Disconnect,
    // Keep the session open and send nothing for a while, so resting orders can be seen in the market data.
    Wait,
};

enum class TwimeScriptExpect {
    // New: accepted and resting, nothing filled.
    Accepted,
    // Any request: the exchange refused it.
    Rejected,
    // New: the whole quantity traded.
    Filled,
    // New (IOC/FOK): accepted, nothing traded, nothing left resting.
    NotFilled,
    // Cancel: the exchange confirmed the cancel.
    Cancelled,
    // Replace: the exchange confirmed the replacement.
    Replaced,
    // MassCancel: accepted, with the given number of orders cancelled (when stated).
    MassCancelled,
};

struct TwimeScriptStep {
    TwimeScriptAction action{TwimeScriptAction::New};
    // New: the name later steps use for the order. Cancel / Replace: the order they act on.
    std::string label;
    TwimeOrderSide side{TwimeOrderSide::Buy};
    std::int64_t price_mantissa{0};
    std::uint32_t quantity{1};
    TwimeOrderTimeInForce time_in_force{TwimeOrderTimeInForce::Day};
    // New only: another account, to check that the exchange refuses it. Empty: the script's account.
    std::string account;
    // New with GTD: the expiry date as UTC nanoseconds at 00:00 UTC of that date.
    std::uint64_t expire_date_ns{0};
    // CancelId: the exchange OrderID.
    std::int64_t order_id{0};
    // New, Cancel, CancelId, Replace: ClientFlags bits (kTwimeClientFlag*).
    std::uint8_t client_flags{0};
    // New: non-zero makes it an iceberg order showing this much at a time. CancelId: non-zero says the order is
    // an iceberg order.
    std::uint32_t display_qty{0};
    std::uint32_t display_variance_qty{0};
    // New iceberg: send NewOrderIcebergX instead of NewOrderIceberg.
    bool iceberg_extended{false};
    // Replace: non-zero also changes the quantity to this (Mode ChangeOrderQty).
    std::uint32_t replace_quantity{0};
    // MassCancel: zero covers the script's instrument only; otherwise every instrument of these types
    // (kTwimeSecurityType* bits) on the script's account.
    std::uint8_t mass_all_types{0};
    // Wait: how long to send nothing, in milliseconds.
    std::uint32_t wait_ms{0};
    TwimeScriptExpect expect{TwimeScriptExpect::Accepted};
    // MassCancel: the number of orders the exchange must report as cancelled; negative: not checked.
    std::int32_t expect_affected{-1};
    // The script line, for the logs.
    std::string text;
};

struct TwimeOrderScriptParseResult {
    std::vector<TwimeScriptStep> steps;
    std::string error; // empty when the whole script parsed
};

// One step per line, '#' starts a comment. Prices are decimal (at most 5 decimals).
//   new <label> buy|sell <price> day|ioc|fok|boc|gtd:YYYY-MM-DD [qty=N] [account=XXXXXXX] [flags=F]
//       [display=N [variance=N] [iceberg=x]]   expect=accepted|rejected|filled|not-filled
//       display= makes it an iceberg order (day or gtd; iceberg=x sends NewOrderIcebergX, any time in force)
//   cancel <label> [flags=F] expect=cancelled|rejected
//   cancel-id <OrderID> [flags=F] [iceberg=yes] expect=cancelled|rejected
//   disconnect                      (last step only; leaves the script's orders as they are)
//   wait <seconds>                  (1 to 120; sends nothing, so resting orders show in the market data)
//   replace <label> <price> [qty=N] [flags=F] expect=replaced|rejected
//   mass-cancel [all-futures|all-options|all-multilegs] expect=mass-cancelled[:N]|rejected
//       with a value: every instrument of that type on the account, including orders of other runs
//   mass-cancel-by-limit expect=mass-cancelled[:N]|rejected
// F is nocheck (do not check limits), ncc (clearing-centre request) or nocheck+ncc.
[[nodiscard]] TwimeOrderScriptParseResult twime_parse_order_script(std::string_view text);
[[nodiscard]] std::string_view twime_script_expect_name(TwimeScriptExpect expect) noexcept;

struct TwimeLiveOrderScriptConfig {
    std::int32_t security_id{0};
    // The 7-character client code every request uses (a New step may name another one to test a refusal).
    std::string account;
    std::vector<TwimeScriptStep> steps;
    // ClOrdID of the first request; each later request takes the next one. Must be above every ClOrdID this
    // login has used.
    std::uint64_t first_cl_ord_id{0};
    // Largest quantity a New step may ask for.
    std::uint32_t max_quantity{1};
    std::size_t max_steps{30};
    std::uint32_t session_active_timeout_ms{10000};
    // For each request's answer.
    std::uint32_t response_timeout_ms{5000};
    // How long an accepted IOC/FOK order, or the orders hit by a mass cancel, may take to report their end.
    std::uint32_t settle_timeout_ms{2000};
    std::uint32_t close_timeout_ms{5000};
    // Optional, not owned: keeps the login's ClOrdIDs durable across runs (see TwimeOrderFlowConfig).
    TwimeClOrdIdStore* cl_ord_id_store{nullptr};
};

enum class TwimeScriptStepOutcome {
    NotRun,
    AsExpected,
    Unexpected,
    // No answer in time, or the session ended first; never repeated.
    Unknown,
    // The order flow refused to send it; nothing reached the exchange.
    NotSent,
};

[[nodiscard]] std::string_view twime_script_step_outcome_name(TwimeScriptStepOutcome outcome) noexcept;

struct TwimeScriptStepResult {
    std::string text;
    TwimeScriptStepOutcome outcome{TwimeScriptStepOutcome::NotRun};
    // What the exchange did, in words.
    std::string observed;
    std::uint64_t cl_ord_id{0};
    std::int64_t order_id{0};
    std::int64_t reject_code{0};
    std::uint64_t filled_qty{0};
    std::uint64_t answer_ms{0};
};

struct TwimeLiveOrderScriptResult {
    // Every step ran with the expected result, and the clean-up left nothing resting.
    bool passed{false};
    std::string detail;
    std::vector<TwimeScriptStepResult> steps;
    // Cancels sent by the clean-up, and how many were confirmed.
    std::size_t cleanup_cancels_sent{0};
    std::size_t cleanup_cancels_confirmed{0};
    // Orders of this script that may still rest (outcome unknown, or the clean-up could not cancel them).
    std::vector<std::int64_t> orders_possibly_resting;
    bool outcome_unknown{false};
    // The script ended with a disconnect step: its orders were left as they were, on purpose.
    bool disconnected{false};
    // Quantity bought less quantity sold across the script's trades.
    std::int64_t net_position{0};
    std::uint64_t bought_qty{0};
    std::uint64_t sold_qty{0};
    bool session_closed_cleanly{false};
};

class TwimeLiveOrderScript {
  public:
    // The runner must have order sending armed for TEST and must not be started yet; the script starts it.
    TwimeLiveOrderScript(TwimeLiveOrderScriptConfig config, TwimeLiveSessionRunner& runner, TwimeSessionClock& clock);
    ~TwimeLiveOrderScript();

    TwimeLiveOrderScript(const TwimeLiveOrderScript&) = delete;
    TwimeLiveOrderScript& operator=(const TwimeLiveOrderScript&) = delete;

    // Checks the configuration and the arms, then starts the session. False if nothing will be sent.
    bool start();
    // One step: polls the session, reads the order events and sends what comes next. False once finished.
    bool poll_once();

    [[nodiscard]] bool finished() const noexcept;
    [[nodiscard]] const TwimeLiveOrderScriptResult& result() const noexcept;
    [[nodiscard]] const std::vector<std::string>& log_lines() const noexcept;
    // Null until start() has attached it.
    [[nodiscard]] const TwimeOrderFlow* order_flow() const noexcept;

  private:
    enum class Phase {
        NotStarted,
        WaitingForSession,
        RunningStep,
        Cleanup,
        Closing,
        Finished,
    };

    [[nodiscard]] std::optional<std::string> configuration_problem() const;
    void read_order_events();
    void advance();
    void start_step();
    void check_step();
    void finish_step(TwimeScriptStepOutcome outcome, std::string observed);
    void begin_cleanup(std::string reason);
    void advance_cleanup();
    void close();
    void summarize();
    // A request the order flow held back for flood control was never sent; it is sent again once allowed.
    [[nodiscard]] bool held_back(const TwimeOrderSubmitResult& submitted);
    void stop_without_session(std::string detail);
    [[nodiscard]] const TwimeTrackedOrder* order_of(std::int64_t order_id) const;
    [[nodiscard]] bool is_iceberg(std::int64_t order_id) const;
    [[nodiscard]] static bool resting(const TwimeTrackedOrder& order) noexcept;
    void log(std::string line);

    TwimeLiveOrderScriptConfig config_;
    TwimeLiveSessionRunner& runner_;
    TwimeSessionClock& clock_;
    std::unique_ptr<TwimeOrderFlow> flow_;
    Phase phase_{Phase::NotStarted};
    std::uint64_t deadline_ms_{0};
    std::size_t step_index_{0};
    // The current request and what has been seen of it.
    std::uint64_t pending_cl_ord_id_{0};
    std::uint64_t sent_ms_{0};
    bool answered_{false};
    bool rejected_{false};
    bool uncertain_{false};
    bool not_sent_{false};
    std::int64_t answer_order_id_{0};
    std::int32_t affected_orders_{0};
    std::uint64_t settle_deadline_ms_{0};
    // Wait step: when it ends.
    std::uint64_t wait_until_ms_{0};
    // label -> current OrderID (a replace moves the label to the new order).
    std::unordered_map<std::string, std::int64_t> labels_;
    // OrderIDs of this script's iceberg orders: they are cancelled and replaced with their own messages.
    std::vector<std::int64_t> iceberg_orders_;
    // Every OrderID this script created, in order.
    std::vector<std::int64_t> own_orders_;
    std::unordered_set<std::int64_t> cancel_targets_;
    // Clean-up: the cancel in flight and the orders still to go.
    std::deque<std::int64_t> cleanup_queue_;
    std::int64_t cleanup_order_id_{0};
    bool stopped_early_{false};
    // Waiting to send the current request (or clean-up cancel) again after a flood-control hold.
    std::uint64_t resend_at_ms_{0};
    std::uint64_t resend_give_up_ms_{0};
    std::string stop_reason_;
    TwimeLiveOrderScriptResult result_{};
    std::vector<std::string> log_lines_;
};

} // namespace moex::twime_trade
