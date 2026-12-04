#include "moex/twime_trade/twime_live_order_check.hpp"

#include <limits>
#include <utility>

namespace moex::twime_trade {

namespace {

constexpr std::int64_t kDecimal5Scale = 100'000;
// The order flow refuses prices beyond this mantissa.
constexpr std::int64_t kMaxPriceMantissa = 9'999'999'999'999'999;
constexpr std::size_t kAccountLength = 7;

std::string_view session_state_name(TwimeSessionState state) noexcept {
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

bool session_ended(TwimeSessionState state) noexcept {
    return state == TwimeSessionState::Terminated || state == TwimeSessionState::Rejected ||
           state == TwimeSessionState::Faulted;
}

std::string_view side_name(TwimeOrderSide side) noexcept {
    return side == TwimeOrderSide::Buy ? "Buy" : "Sell";
}

} // namespace

std::string_view twime_live_order_check_outcome_name(TwimeLiveOrderCheckOutcome outcome) noexcept {
    switch (outcome) {
    case TwimeLiveOrderCheckOutcome::Running:
        return "running";
    case TwimeLiveOrderCheckOutcome::PlacedAndCancelled:
        return "placed_and_cancelled";
    case TwimeLiveOrderCheckOutcome::OrderRejected:
        return "order_rejected";
    case TwimeLiveOrderCheckOutcome::OrderFilled:
        return "order_filled";
    case TwimeLiveOrderCheckOutcome::OrderClosedByExchange:
        return "order_closed_by_exchange";
    case TwimeLiveOrderCheckOutcome::CancelRejected:
        return "cancel_rejected";
    case TwimeLiveOrderCheckOutcome::OrderOutcomeUnknown:
        return "order_outcome_unknown";
    case TwimeLiveOrderCheckOutcome::CancelOutcomeUnknown:
        return "cancel_outcome_unknown";
    case TwimeLiveOrderCheckOutcome::CancelNotSent:
        return "cancel_not_sent";
    case TwimeLiveOrderCheckOutcome::OrderNotSent:
        return "order_not_sent";
    case TwimeLiveOrderCheckOutcome::SessionNotActive:
        return "session_not_active";
    case TwimeLiveOrderCheckOutcome::Refused:
        return "refused";
    }
    return "unknown";
}

std::string_view twime_order_submit_status_name(TwimeOrderSubmitStatus status) noexcept {
    switch (status) {
    case TwimeOrderSubmitStatus::Sent:
        return "Sent";
    case TwimeOrderSubmitStatus::SessionNotActive:
        return "SessionNotActive";
    case TwimeOrderSubmitStatus::InvalidParameters:
        return "InvalidParameters";
    case TwimeOrderSubmitStatus::OrderNotActive:
        return "OrderNotActive";
    case TwimeOrderSubmitStatus::OrderBusy:
        return "OrderBusy";
    case TwimeOrderSubmitStatus::TooManyPendingRequests:
        return "TooManyPendingRequests";
    case TwimeOrderSubmitStatus::FloodPenaltyActive:
        return "FloodPenaltyActive";
    case TwimeOrderSubmitStatus::UncertainOutcomeBlocksNewOrders:
        return "UncertainOutcomeBlocksNewOrders";
    case TwimeOrderSubmitStatus::ClOrdIdExhausted:
        return "ClOrdIdExhausted";
    case TwimeOrderSubmitStatus::ClOrdIdNotReserved:
        return "ClOrdIdNotReserved";
    case TwimeOrderSubmitStatus::RateLimited:
        return "RateLimited";
    case TwimeOrderSubmitStatus::EncodeFailed:
        return "EncodeFailed";
    case TwimeOrderSubmitStatus::NotSentSessionFaulted:
        return "NotSentSessionFaulted";
    }
    return "Unknown";
}

std::optional<std::int64_t> twime_parse_decimal5(std::string_view text) {
    std::size_t position = 0;
    const bool negative = !text.empty() && text.front() == '-';
    if (negative) {
        position = 1;
    }

    constexpr std::int64_t kMaxWhole = kMaxPriceMantissa / kDecimal5Scale;
    std::int64_t whole = 0;
    std::size_t whole_digits = 0;
    while (position < text.size() && text[position] >= '0' && text[position] <= '9') {
        whole = whole * 10 + (text[position] - '0');
        if (whole > kMaxWhole) {
            return std::nullopt;
        }
        ++whole_digits;
        ++position;
    }
    if (whole_digits == 0) {
        return std::nullopt;
    }

    std::int64_t fraction = 0;
    std::size_t fraction_digits = 0;
    if (position < text.size() && text[position] == '.') {
        ++position;
        while (position < text.size() && text[position] >= '0' && text[position] <= '9') {
            if (fraction_digits == 5) {
                return std::nullopt;
            }
            fraction = fraction * 10 + (text[position] - '0');
            ++fraction_digits;
            ++position;
        }
        if (fraction_digits == 0) {
            return std::nullopt;
        }
    }
    if (position != text.size()) {
        return std::nullopt;
    }
    for (; fraction_digits < 5; ++fraction_digits) {
        fraction *= 10;
    }

    const auto mantissa = whole * kDecimal5Scale + fraction;
    if (mantissa > kMaxPriceMantissa) {
        return std::nullopt;
    }
    return negative ? -mantissa : mantissa;
}

std::string twime_format_decimal5(std::int64_t mantissa) {
    const bool negative = mantissa < 0;
    // Through unsigned arithmetic, so that the most negative value does not overflow.
    const auto magnitude = negative ? ~static_cast<std::uint64_t>(mantissa) + 1U : static_cast<std::uint64_t>(mantissa);
    std::string out = negative ? "-" : "";
    out += std::to_string(magnitude / kDecimal5Scale);
    const auto fraction = magnitude % kDecimal5Scale;
    if (fraction != 0) {
        auto digits = std::to_string(fraction);
        digits.insert(0, 5 - digits.size(), '0');
        while (digits.back() == '0') {
            digits.pop_back();
        }
        out += '.';
        out += digits;
    }
    return out;
}

TwimeLiveOrderCheck::TwimeLiveOrderCheck(TwimeLiveOrderCheckConfig config, TwimeLiveSessionRunner& runner,
                                         TwimeSessionClock& clock)
    : config_(std::move(config)), runner_(runner), clock_(clock) {}

TwimeLiveOrderCheck::~TwimeLiveOrderCheck() = default;

std::optional<std::string> TwimeLiveOrderCheck::configuration_problem() const {
    const auto& order = config_.order;
    if (order.quantity != 1) {
        return "the check sends exactly one lot";
    }
    if (order.time_in_force != TwimeOrderTimeInForce::Day || order.expire_date_ns != 0) {
        return "the check sends a day order only";
    }
    if (order.security_id <= 0 || order.security_id == std::numeric_limits<std::int32_t>::min()) {
        return "a SecurityID is required";
    }
    if (order.account.size() != kAccountLength) {
        return "the account must be the 7-character client code";
    }
    if (order.price_mantissa < -kMaxPriceMantissa || order.price_mantissa > kMaxPriceMantissa) {
        return "the price is out of range";
    }
    if (config_.first_cl_ord_id == 0 || config_.first_cl_ord_id >= std::numeric_limits<std::uint64_t>::max() - 1) {
        return "a ClOrdID above every one this login has used is required";
    }
    if (config_.session_active_timeout_ms == 0 || config_.response_timeout_ms == 0 || config_.close_timeout_ms == 0) {
        return "timeouts must be above zero";
    }
    return std::nullopt;
}

bool TwimeLiveOrderCheck::start() {
    if (step_ != Step::NotStarted) {
        return false;
    }
    if (const auto problem = configuration_problem()) {
        refuse(TwimeLiveOrderCheckOutcome::Refused, *problem);
        return false;
    }
    auto* session = runner_.order_entry_session();
    if (session == nullptr) {
        refuse(TwimeLiveOrderCheckOutcome::Refused,
               "order sending is not armed for a TEST session (--armed-test-order-send)");
        return false;
    }

    TwimeOrderFlowConfig flow_config;
    flow_config.first_cl_ord_id = config_.first_cl_ord_id;
    flow_config.max_pending_requests = 1;
    flow_config.cl_ord_id_store = config_.cl_ord_id_store;
    flow_ = std::make_unique<TwimeOrderFlow>(std::move(flow_config), *session, clock_);

    const auto started = runner_.start();
    if (!started.ok) {
        refuse(TwimeLiveOrderCheckOutcome::SessionNotActive, "session did not start: " + started.message);
        return false;
    }
    // The runner moves the session clock to wall-clock time when it starts, so the deadline is taken after.
    step_ = Step::WaitingForSession;
    deadline_ms_ = clock_.now_ms() + config_.session_active_timeout_ms;
    const auto& order = config_.order;
    log("order check armed: one " + std::string(side_name(order.side)) + " day order, SecurityID " +
        std::to_string(order.security_id) + ", price " + twime_format_decimal5(order.price_mantissa) +
        ", quantity 1, ClOrdID " + std::to_string(config_.first_cl_ord_id));
    return true;
}

bool TwimeLiveOrderCheck::poll_once() {
    if (step_ == Step::NotStarted || step_ == Step::Finished) {
        return false;
    }
    const auto polled = runner_.poll_once();
    if (!polled.ok) {
        log("session: " + polled.message);
    }
    if (step_ == Step::Closing) {
        // Closes the connection once the exchange has answered Terminate, or the runner's own wait has run out.
        (void)runner_.stop_if_needed();
    }
    read_order_events();
    advance();
    return step_ != Step::Finished;
}

bool TwimeLiveOrderCheck::finished() const noexcept {
    return step_ == Step::Finished;
}

const TwimeLiveOrderCheckResult& TwimeLiveOrderCheck::result() const noexcept {
    return result_;
}

const std::vector<std::string>& TwimeLiveOrderCheck::log_lines() const noexcept {
    return log_lines_;
}

const TwimeOrderFlow* TwimeLiveOrderCheck::order_flow() const noexcept {
    return flow_.get();
}

void TwimeLiveOrderCheck::read_order_events() {
    if (!flow_) {
        return;
    }
    const auto now = clock_.now_ms();
    for (const auto& event : flow_->drain_events()) {
        const bool about_order = event.cl_ord_id != 0 && event.cl_ord_id == result_.order_cl_ord_id;
        const bool about_cancel = event.cl_ord_id != 0 && event.cl_ord_id == result_.cancel_cl_ord_id;
        const auto ids = "ClOrdID " + std::to_string(event.cl_ord_id) + ", OrderID " + std::to_string(event.order_id);
        switch (event.type) {
        case TwimeOrderFlowEventType::RequestSent:
            // Logged by send_order and send_cancel with their parameters.
            break;
        case TwimeOrderFlowEventType::OrderAccepted:
            if (about_order && result_.order_id == 0) {
                result_.order_id = event.order_id;
                result_.order_answered_ms = now;
                log("order accepted: " + ids + ", price " + twime_format_decimal5(event.price_mantissa) +
                    ", resting quantity " + std::to_string(event.leaves_qty) + ", trading session " +
                    std::to_string(event.trading_session_id));
            } else {
                log("acceptance not for this check's order: " + ids);
            }
            break;
        case TwimeOrderFlowEventType::RequestRejected:
            if (about_order) {
                order_rejected_ = true;
                result_.reject_code = event.reason_code;
                result_.order_answered_ms = now;
                log("order rejected: template " + std::to_string(event.template_id) + ", reason " +
                    std::to_string(event.reason_code));
            } else if (about_cancel) {
                cancel_rejected_ = true;
                result_.reject_code = event.reason_code;
                result_.cancel_answered_ms = now;
                log("cancel rejected: template " + std::to_string(event.template_id) + ", reason " +
                    std::to_string(event.reason_code));
            } else {
                log("reject not for this check's requests: " + ids + ", reason " + std::to_string(event.reason_code));
            }
            break;
        case TwimeOrderFlowEventType::RequestUncertain:
            if (about_order) {
                order_uncertain_ = true;
            } else if (about_cancel) {
                cancel_uncertain_ = true;
            }
            log("outcome unknown, the session ended before an answer: " + ids);
            break;
        case TwimeOrderFlowEventType::RequestNotSent:
            if (about_order) {
                order_not_sent_ = true;
            } else if (about_cancel) {
                cancel_not_sent_ = true;
            }
            log("queued but never sent, the session ended first: " + ids);
            break;
        case TwimeOrderFlowEventType::OrderExecution:
            log("fill: " + ids + ", quantity " + std::to_string(event.last_qty) + ", price " +
                twime_format_decimal5(event.price_mantissa) + ", left " + std::to_string(event.leaves_qty));
            break;
        case TwimeOrderFlowEventType::OrderCancelled:
            if (about_cancel) {
                cancel_confirmed_ = true;
                result_.cancelled_qty = event.last_qty;
                result_.cancel_answered_ms = now;
                log("cancel confirmed: " + ids + ", cancelled quantity " + std::to_string(event.last_qty));
            } else {
                log("order cancelled, not by this check's cancel: " + ids);
            }
            break;
        case TwimeOrderFlowEventType::OrderRemovedAtClearing:
            log("order removed at clearing: " + ids);
            break;
        case TwimeOrderFlowEventType::FloodPenaltyStarted:
            log("flood penalty from the exchange: " + std::to_string(event.reason_code) + " us");
            break;
        case TwimeOrderFlowEventType::UnsolicitedUpdate:
        case TwimeOrderFlowEventType::UnmatchedResponse:
            log("message not from this check's requests: template " + std::to_string(event.template_id) + ", " + ids);
            break;
        default:
            log("order flow event " + std::to_string(static_cast<int>(event.type)) + ": " + ids);
            break;
        }
    }
}

const TwimeTrackedOrder* TwimeLiveOrderCheck::tracked_order() const {
    if (!flow_ || result_.order_id == 0) {
        return nullptr;
    }
    return flow_->find_order(result_.order_id);
}

bool TwimeLiveOrderCheck::order_filled() const {
    const auto* order = tracked_order();
    return order != nullptr && order->state == TwimeTrackedOrderState::Filled;
}

bool TwimeLiveOrderCheck::order_closed_by_exchange() const {
    const auto* order = tracked_order();
    if (order == nullptr) {
        return false;
    }
    return (order->state == TwimeTrackedOrderState::Cancelled && !cancel_confirmed_) ||
           order->state == TwimeTrackedOrderState::RemovedAtClearing ||
           order->state == TwimeTrackedOrderState::Replaced;
}

void TwimeLiveOrderCheck::advance() {
    const auto now = clock_.now_ms();
    const auto state = runner_.session().state();
    const bool ended = session_ended(state);
    const auto timeout_text = [](std::uint32_t timeout_ms) { return std::to_string(timeout_ms) + " ms"; };

    switch (step_) {
    case Step::NotStarted:
    case Step::Finished:
        return;
    case Step::WaitingForSession:
        if (state == TwimeSessionState::Active) {
            send_order();
        } else if (ended) {
            close(TwimeLiveOrderCheckOutcome::SessionNotActive,
                  "the session ended (" + std::string(session_state_name(state)) + ") before it became Active");
        } else if (now >= deadline_ms_) {
            close(TwimeLiveOrderCheckOutcome::SessionNotActive,
                  "the session did not become Active within " + timeout_text(config_.session_active_timeout_ms));
        }
        return;
    case Step::WaitingForOrderAnswer:
        if (order_rejected_) {
            close(TwimeLiveOrderCheckOutcome::OrderRejected,
                  "the exchange rejected the order, reason " + std::to_string(result_.reject_code));
        } else if (order_not_sent_) {
            close(TwimeLiveOrderCheckOutcome::OrderNotSent, "the session ended before the order left");
        } else if (order_filled()) {
            close(TwimeLiveOrderCheckOutcome::OrderFilled, "the order filled before it could be cancelled");
        } else if (order_closed_by_exchange()) {
            close(TwimeLiveOrderCheckOutcome::OrderClosedByExchange,
                  "the exchange removed the order before it could be cancelled");
        } else if (result_.order_id != 0) {
            send_cancel();
        } else if (order_uncertain_ || ended) {
            close(TwimeLiveOrderCheckOutcome::OrderOutcomeUnknown,
                  "the session ended before the order was answered; it may rest until the trading day ends");
        } else if (now >= deadline_ms_) {
            close(TwimeLiveOrderCheckOutcome::OrderOutcomeUnknown,
                  "no answer to the order within " + timeout_text(config_.response_timeout_ms) +
                      "; not repeated, and it may rest until the trading day ends");
        }
        return;
    case Step::WaitingForCancelAnswer: {
        const bool cancel_settled = cancel_confirmed_ || cancel_rejected_ || cancel_uncertain_ || cancel_not_sent_ ||
                                    ended || now >= deadline_ms_;
        if (cancel_confirmed_) {
            close(TwimeLiveOrderCheckOutcome::PlacedAndCancelled, "the exchange accepted the order and cancelled it");
        } else if (order_filled()) {
            // A cancel that raced a complete fill is refused by the exchange; wait for that answer to settle it.
            if (cancel_settled) {
                close(TwimeLiveOrderCheckOutcome::OrderFilled, "the order filled before the cancel took effect");
            }
        } else if (order_closed_by_exchange()) {
            close(TwimeLiveOrderCheckOutcome::OrderClosedByExchange,
                  "the exchange removed the order before the cancel took effect");
        } else if (cancel_rejected_) {
            close(TwimeLiveOrderCheckOutcome::CancelRejected, "the exchange refused the cancel, reason " +
                                                                  std::to_string(result_.reject_code) +
                                                                  "; the order may still rest");
        } else if (cancel_not_sent_) {
            close(TwimeLiveOrderCheckOutcome::CancelNotSent,
                  "the session ended before the cancel left; the order rests until the trading day ends");
        } else if (cancel_uncertain_ || ended) {
            close(TwimeLiveOrderCheckOutcome::CancelOutcomeUnknown,
                  "the session ended before the cancel was answered; the order may still rest");
        } else if (now >= deadline_ms_) {
            close(TwimeLiveOrderCheckOutcome::CancelOutcomeUnknown, "no answer to the cancel within " +
                                                                        timeout_text(config_.response_timeout_ms) +
                                                                        "; not repeated, and the order may still rest");
        }
        return;
    }
    case Step::Closing:
        if (ended) {
            result_.session_closed_cleanly = state == TwimeSessionState::Terminated;
            step_ = Step::Finished;
            log("session closed: " + std::string(session_state_name(state)));
        } else if (now >= deadline_ms_) {
            // A second stop request while Terminating closes the connection without waiting any longer.
            (void)runner_.request_stop();
            step_ = Step::Finished;
            log("no answer to Terminate within " + timeout_text(config_.close_timeout_ms) +
                "; the connection was closed");
        }
        return;
    }
}

void TwimeLiveOrderCheck::send_order() {
    const auto submitted = flow_->submit_new_order(config_.order);
    if (!submitted.sent()) {
        result_.refused_submit_status = submitted.status;
        close(TwimeLiveOrderCheckOutcome::OrderNotSent,
              "the order flow did not send the order: " +
                  std::string(twime_order_submit_status_name(submitted.status)));
        return;
    }
    result_.order_cl_ord_id = submitted.cl_ord_id;
    result_.order_sent_ms = clock_.now_ms();
    deadline_ms_ = result_.order_sent_ms + config_.response_timeout_ms;
    step_ = Step::WaitingForOrderAnswer;
    log("NewOrderSingle sent: ClOrdID " + std::to_string(submitted.cl_ord_id) + ", outbound sequence " +
        std::to_string(submitted.sequence_number));
}

void TwimeLiveOrderCheck::send_cancel() {
    const auto submitted = flow_->submit_cancel({
        .order_id = result_.order_id,
        .security_id = config_.order.security_id,
        .account = config_.order.account,
    });
    if (!submitted.sent()) {
        result_.refused_submit_status = submitted.status;
        close(
            TwimeLiveOrderCheckOutcome::CancelNotSent,
            "the order flow did not send the cancel: " + std::string(twime_order_submit_status_name(submitted.status)) +
                "; the order rests until the trading day ends");
        return;
    }
    result_.cancel_cl_ord_id = submitted.cl_ord_id;
    result_.cancel_sent_ms = clock_.now_ms();
    deadline_ms_ = result_.cancel_sent_ms + config_.response_timeout_ms;
    step_ = Step::WaitingForCancelAnswer;
    log("OrderCancelRequest sent: ClOrdID " + std::to_string(submitted.cl_ord_id) + ", OrderID " +
        std::to_string(result_.order_id) + ", outbound sequence " + std::to_string(submitted.sequence_number));
}

void TwimeLiveOrderCheck::record_outcome(TwimeLiveOrderCheckOutcome outcome, std::string detail) {
    if (result_.outcome != TwimeLiveOrderCheckOutcome::Running) {
        return;
    }
    result_.outcome = outcome;
    result_.detail = std::move(detail);
    if (const auto* order = tracked_order()) {
        result_.filled_qty = order->filled_qty;
    }
    log("outcome " + std::string(twime_live_order_check_outcome_name(outcome)) + ": " + result_.detail);
}

void TwimeLiveOrderCheck::close(TwimeLiveOrderCheckOutcome outcome, std::string detail) {
    record_outcome(outcome, std::move(detail));
    const auto state = runner_.session().state();
    // In these states the runner ends the session with Terminate; in any other it only closes the connection.
    const bool sends_terminate = state == TwimeSessionState::Active || state == TwimeSessionState::Recovering ||
                                 state == TwimeSessionState::Establishing;
    (void)runner_.request_stop();
    if (!sends_terminate) {
        result_.session_closed_cleanly = state == TwimeSessionState::Terminated;
        step_ = Step::Finished;
        log("session closed: " + std::string(session_state_name(state)));
        return;
    }
    step_ = Step::Closing;
    deadline_ms_ = clock_.now_ms() + config_.close_timeout_ms;
}

void TwimeLiveOrderCheck::refuse(TwimeLiveOrderCheckOutcome outcome, std::string detail) {
    record_outcome(outcome, std::move(detail));
    step_ = Step::Finished;
}

void TwimeLiveOrderCheck::log(std::string line) {
    // Bounded: an all-day run must not grow without limit. The oldest half goes once the cap is reached.
    constexpr std::size_t kMaxLogLines = 20000;
    if (log_lines_.size() >= kMaxLogLines) {
        const auto dropped = log_lines_.size() / 2;
        log_lines_.erase(log_lines_.begin(), log_lines_.begin() + static_cast<std::ptrdiff_t>(dropped));
        log_lines_.push_back("order-check: (" + std::to_string(dropped) + " earlier lines dropped)");
    }
    log_lines_.push_back("order-check: " + std::move(line));
}

} // namespace moex::twime_trade
