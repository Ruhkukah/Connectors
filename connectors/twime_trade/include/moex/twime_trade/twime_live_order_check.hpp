#pragma once

#include "moex/twime_trade/twime_live_session_runner.hpp"
#include "moex/twime_trade/twime_order_flow.hpp"

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace moex::twime_trade {

// A one-order check on a TEST session. Once the session is Active it sends one day order for one lot, cancels it
// as soon as the exchange accepts it, and then ends the session with Terminate.
//
// It is deliberately narrow. It sends at most one new order and at most one cancel. It never repeats a request
// whose outcome is unknown, and never sends a mass cancel, which could touch other orders on the same account. An
// order whose outcome is unknown is reported, not chased: a day order ends with the trading day.
struct TwimeLiveOrderCheckConfig {
    // Quantity must be 1 and time in force Day.
    TwimeNewOrderParams order{};
    // ClOrdID of the order; the cancel takes the next one. Must be above every ClOrdID this login has used: the
    // exchange refuses a repeated one.
    std::uint64_t first_cl_ord_id{0};
    // From start until the session is Active.
    std::uint32_t session_active_timeout_ms{10000};
    // For the exchange's answer to the order, and again to the cancel.
    std::uint32_t response_timeout_ms{5000};
    // From the Terminate request until the check gives up on a clean close.
    std::uint32_t close_timeout_ms{5000};
    // Optional, not owned: keeps the login's ClOrdIDs durable across runs (see TwimeOrderFlowConfig).
    TwimeClOrdIdStore* cl_ord_id_store{nullptr};
};

enum class TwimeLiveOrderCheckOutcome {
    Running,
    // The exchange accepted the order and confirmed the cancel.
    PlacedAndCancelled,
    // The exchange rejected the order. Nothing rests.
    OrderRejected,
    // The order filled completely before the cancel took effect. Nothing rests.
    OrderFilled,
    // The exchange removed the order before the cancel took effect (cancelled it on its own or at a clearing).
    OrderClosedByExchange,
    // The exchange refused the cancel and the order did not fill: it may still rest.
    CancelRejected,
    // No answer to the order in time, or the session ended first: the order may or may not rest.
    OrderOutcomeUnknown,
    // The order was accepted, but the cancel got no answer in time or the session ended first: it may still rest.
    CancelOutcomeUnknown,
    // The order was accepted, but the cancel could not be sent: the order rests.
    CancelNotSent,
    // The order was refused before sending. Nothing reached the exchange.
    OrderNotSent,
    // The session did not become Active, so no order was sent.
    SessionNotActive,
    // The check refused to start (configuration or arms). Nothing was sent.
    Refused,
};

[[nodiscard]] std::string_view twime_live_order_check_outcome_name(TwimeLiveOrderCheckOutcome outcome) noexcept;
[[nodiscard]] std::string_view twime_order_submit_status_name(TwimeOrderSubmitStatus status) noexcept;

// Decimal5 price text such as "101.5" or "-0.25" (at most 5 decimals) to its mantissa, and back.
[[nodiscard]] std::optional<std::int64_t> twime_parse_decimal5(std::string_view text);
[[nodiscard]] std::string twime_format_decimal5(std::int64_t mantissa);

struct TwimeLiveOrderCheckResult {
    TwimeLiveOrderCheckOutcome outcome{TwimeLiveOrderCheckOutcome::Running};
    std::string detail;
    std::uint64_t order_cl_ord_id{0};
    std::int64_t order_id{0};
    std::uint64_t cancel_cl_ord_id{0};
    // Reason the exchange gave for rejecting the order or the cancel.
    std::int64_t reject_code{0};
    std::uint64_t filled_qty{0};
    std::uint32_t cancelled_qty{0};
    // Why the order flow refused to send, when it did.
    std::optional<TwimeOrderSubmitStatus> refused_submit_status;
    // Session clock (milliseconds since the Unix epoch) at each step; zero if the step was not reached.
    std::uint64_t order_sent_ms{0};
    std::uint64_t order_answered_ms{0};
    std::uint64_t cancel_sent_ms{0};
    std::uint64_t cancel_answered_ms{0};
    // The session ended cleanly (Terminate answered) after the check.
    bool session_closed_cleanly{false};
};

class TwimeLiveOrderCheck {
  public:
    // The runner must have order sending armed for TEST and must not be started yet; the check starts it.
    TwimeLiveOrderCheck(TwimeLiveOrderCheckConfig config, TwimeLiveSessionRunner& runner, TwimeSessionClock& clock);
    ~TwimeLiveOrderCheck();

    TwimeLiveOrderCheck(const TwimeLiveOrderCheck&) = delete;
    TwimeLiveOrderCheck& operator=(const TwimeLiveOrderCheck&) = delete;

    // Checks the configuration and the arms, then starts the session. False if nothing will be sent.
    bool start();
    // One step: polls the session, reads the order events and sends what comes next. False once finished.
    bool poll_once();

    [[nodiscard]] bool finished() const noexcept;
    [[nodiscard]] const TwimeLiveOrderCheckResult& result() const noexcept;
    [[nodiscard]] const std::vector<std::string>& log_lines() const noexcept;
    // Null until start() has attached it.
    [[nodiscard]] const TwimeOrderFlow* order_flow() const noexcept;

  private:
    enum class Step {
        NotStarted,
        WaitingForSession,
        WaitingForOrderAnswer,
        WaitingForCancelAnswer,
        Closing,
        Finished,
    };

    [[nodiscard]] std::optional<std::string> configuration_problem() const;
    void read_order_events();
    void advance();
    void send_order();
    void send_cancel();
    [[nodiscard]] const TwimeTrackedOrder* tracked_order() const;
    [[nodiscard]] bool order_filled() const;
    [[nodiscard]] bool order_closed_by_exchange() const;
    // Records the outcome (the first one recorded stands) and ends the session: Terminate while it is open,
    // otherwise only the connection is closed. The check finishes once the session has ended.
    void close(TwimeLiveOrderCheckOutcome outcome, std::string detail);
    // Records an outcome for a check that never started its session.
    void refuse(TwimeLiveOrderCheckOutcome outcome, std::string detail);
    void record_outcome(TwimeLiveOrderCheckOutcome outcome, std::string detail);
    void log(std::string line);

    TwimeLiveOrderCheckConfig config_;
    // Must outlive the check: the order flow is attached to its session.
    TwimeLiveSessionRunner& runner_;
    TwimeSessionClock& clock_;
    std::unique_ptr<TwimeOrderFlow> flow_;
    Step step_{Step::NotStarted};
    std::uint64_t deadline_ms_{0};
    bool order_rejected_{false};
    bool order_uncertain_{false};
    bool order_not_sent_{false};
    bool cancel_confirmed_{false};
    bool cancel_rejected_{false};
    bool cancel_uncertain_{false};
    bool cancel_not_sent_{false};
    TwimeLiveOrderCheckResult result_{};
    std::vector<std::string> log_lines_;
};

} // namespace moex::twime_trade
