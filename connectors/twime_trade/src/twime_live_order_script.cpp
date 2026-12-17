#include "moex/twime_trade/twime_live_order_script.hpp"

#include "moex/twime_trade/twime_live_order_check.hpp"

#include <algorithm>
#include <charconv>
#include <limits>
#include <utility>

namespace moex::twime_trade {

namespace {

constexpr std::size_t kAccountLength = 7;
constexpr std::int64_t kMaxPriceMantissa = 9'999'999'999'999'999;
// How long an accepted day order is watched for an immediate trade before the next step.
constexpr std::uint64_t kDaySettleMs = 300;
// OrdRejReason MOEX gives a FOK order it cannot fill completely.
constexpr std::int64_t kTwimeRejectFokNotFullyMatched = 4103;

bool session_ended(TwimeSessionState state) noexcept {
    return state == TwimeSessionState::Terminated || state == TwimeSessionState::Rejected ||
           state == TwimeSessionState::Faulted;
}

std::vector<std::string_view> split_words(std::string_view line) {
    std::vector<std::string_view> words;
    std::size_t position = 0;
    while (position < line.size()) {
        while (position < line.size() && (line[position] == ' ' || line[position] == '\t')) {
            ++position;
        }
        const auto begin = position;
        while (position < line.size() && line[position] != ' ' && line[position] != '\t') {
            ++position;
        }
        if (position > begin) {
            words.push_back(line.substr(begin, position - begin));
        }
    }
    return words;
}

bool alphanumeric(std::string_view text) {
    return std::all_of(text.begin(), text.end(), [](char c) {
        return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
    });
}

std::optional<std::uint32_t> parse_count(std::string_view text) {
    std::uint32_t value = 0;
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (error != std::errc{} || end != text.data() + text.size()) {
        return std::nullopt;
    }
    return value;
}

std::optional<TwimeScriptExpect> parse_expect(std::string_view text, std::int32_t& affected) {
    if (text == "accepted") {
        return TwimeScriptExpect::Accepted;
    }
    if (text == "rejected") {
        return TwimeScriptExpect::Rejected;
    }
    if (text == "filled") {
        return TwimeScriptExpect::Filled;
    }
    if (text == "not-filled") {
        return TwimeScriptExpect::NotFilled;
    }
    if (text == "cancelled") {
        return TwimeScriptExpect::Cancelled;
    }
    if (text == "replaced") {
        return TwimeScriptExpect::Replaced;
    }
    constexpr std::string_view kMass = "mass-cancelled";
    if (text.substr(0, kMass.size()) == kMass) {
        if (text.size() == kMass.size()) {
            return TwimeScriptExpect::MassCancelled;
        }
        if (text[kMass.size()] != ':') {
            return std::nullopt;
        }
        const auto count = parse_count(text.substr(kMass.size() + 1));
        if (!count.has_value() || *count > 1000) {
            return std::nullopt;
        }
        affected = static_cast<std::int32_t>(*count);
        return TwimeScriptExpect::MassCancelled;
    }
    return std::nullopt;
}

// Day and GTD orders may rest in the book; IOC and FOK never do.
// BOC (book or cancel) rests like a day order unless it would trade at once, when it is cancelled instead.
bool can_rest(TwimeOrderTimeInForce tif) noexcept {
    return tif == TwimeOrderTimeInForce::Day || tif == TwimeOrderTimeInForce::GTD || tif == TwimeOrderTimeInForce::BOC;
}

bool expect_fits(TwimeScriptAction action, TwimeScriptExpect expect, TwimeOrderTimeInForce tif) {
    if (expect == TwimeScriptExpect::Rejected) {
        return true;
    }
    switch (action) {
    case TwimeScriptAction::New:
        if (expect == TwimeScriptExpect::Accepted) {
            return can_rest(tif);
        }
        if (expect == TwimeScriptExpect::NotFilled) {
            return !can_rest(tif) || tif == TwimeOrderTimeInForce::BOC;
        }
        return expect == TwimeScriptExpect::Filled;
    case TwimeScriptAction::Cancel:
        return expect == TwimeScriptExpect::Cancelled;
    case TwimeScriptAction::Replace:
        return expect == TwimeScriptExpect::Replaced;
    case TwimeScriptAction::MassCancel:
    case TwimeScriptAction::MassCancelByLimit:
        return expect == TwimeScriptExpect::MassCancelled;
    case TwimeScriptAction::CancelId:
        return expect == TwimeScriptExpect::Cancelled;
    case TwimeScriptAction::Disconnect:
    case TwimeScriptAction::Wait:
        return false;
    }
    return false;
}

// "YYYY-MM-DD" to nanoseconds since the Unix epoch at 00:00 UTC (days-from-civil, proleptic Gregorian).
std::optional<std::uint64_t> parse_date_ns(std::string_view text) {
    if (text.size() != 10 || text[4] != '-' || text[7] != '-') {
        return std::nullopt;
    }
    const auto number = [&](std::size_t from, std::size_t length) -> std::optional<int> {
        int value = 0;
        const auto [end, error] = std::from_chars(text.data() + from, text.data() + from + length, value);
        if (error != std::errc{} || end != text.data() + from + length) {
            return std::nullopt;
        }
        return value;
    };
    const auto year = number(0, 4);
    const auto month = number(5, 2);
    const auto day = number(8, 2);
    if (!year || !month || !day || *year < 2000 || *year > 2100 || *month < 1 || *month > 12 || *day < 1 || *day > 31) {
        return std::nullopt;
    }
    constexpr int kDaysInMonth[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    const bool leap = (*year % 4 == 0 && *year % 100 != 0) || *year % 400 == 0;
    if (*day > kDaysInMonth[*month - 1] + (*month == 2 && leap ? 1 : 0)) {
        return std::nullopt;
    }
    const int y = *year - (*month <= 2 ? 1 : 0);
    const int era = y / 400;
    const int yoe = y - era * 400;
    const int mp = (*month + 9) % 12;
    const int doy = (153 * mp + 2) / 5 + *day - 1;
    const int doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    const std::int64_t days = static_cast<std::int64_t>(era) * 146097 + doe - 719468;
    return static_cast<std::uint64_t>(days) * 86'400ULL * 1'000'000'000ULL;
}

std::string side_text(TwimeOrderSide side) {
    return side == TwimeOrderSide::Buy ? "buy" : "sell";
}

} // namespace

std::string_view twime_script_expect_name(TwimeScriptExpect expect) noexcept {
    switch (expect) {
    case TwimeScriptExpect::Accepted:
        return "accepted";
    case TwimeScriptExpect::Rejected:
        return "rejected";
    case TwimeScriptExpect::Filled:
        return "filled";
    case TwimeScriptExpect::NotFilled:
        return "not-filled";
    case TwimeScriptExpect::Cancelled:
        return "cancelled";
    case TwimeScriptExpect::Replaced:
        return "replaced";
    case TwimeScriptExpect::MassCancelled:
        return "mass-cancelled";
    }
    return "unknown";
}

std::string_view twime_script_step_outcome_name(TwimeScriptStepOutcome outcome) noexcept {
    switch (outcome) {
    case TwimeScriptStepOutcome::NotRun:
        return "not_run";
    case TwimeScriptStepOutcome::AsExpected:
        return "as_expected";
    case TwimeScriptStepOutcome::Unexpected:
        return "unexpected";
    case TwimeScriptStepOutcome::Unknown:
        return "unknown";
    case TwimeScriptStepOutcome::NotSent:
        return "not_sent";
    }
    return "unknown";
}

TwimeOrderScriptParseResult twime_parse_order_script(std::string_view text) {
    TwimeOrderScriptParseResult parsed;
    std::size_t line_number = 0;
    std::vector<std::string> labels;
    bool disconnect_seen = false;
    while (!text.empty()) {
        const auto end = text.find('\n');
        auto line = text.substr(0, end);
        text = end == std::string_view::npos ? std::string_view{} : text.substr(end + 1);
        ++line_number;
        if (const auto comment = line.find('#'); comment != std::string_view::npos) {
            line = line.substr(0, comment);
        }
        if (!line.empty() && line.back() == '\r') {
            line.remove_suffix(1);
        }
        const auto words = split_words(line);
        if (words.empty()) {
            continue;
        }
        const auto fail = [&](const std::string& why) {
            parsed.steps.clear();
            parsed.error = "line " + std::to_string(line_number) + ": " + why;
            return parsed;
        };

        TwimeScriptStep step;
        std::string joined;
        for (const auto word : words) {
            joined += joined.empty() ? "" : " ";
            joined += word;
        }
        step.text = joined;

        std::size_t positional = 0;
        std::vector<std::string_view> options;
        const auto verb = words[0];
        std::vector<std::string_view> arguments;
        for (std::size_t i = 1; i < words.size(); ++i) {
            if (words[i].find('=') != std::string_view::npos) {
                options.push_back(words[i]);
            } else {
                if (!options.empty()) {
                    return fail("positional value after an option: " + std::string(words[i]));
                }
                arguments.push_back(words[i]);
            }
        }
        (void)positional;

        const auto known_label = [&](std::string_view label) {
            return std::find(labels.begin(), labels.end(), label) != labels.end();
        };

        if (verb == "new") {
            step.action = TwimeScriptAction::New;
            if (arguments.size() != 4) {
                return fail("new needs: <label> buy|sell <price> day|ioc|fok");
            }
            step.label = std::string(arguments[0]);
            if (!alphanumeric(step.label) || step.label.empty() || step.label.size() > 16) {
                return fail("a label is 1 to 16 letters or digits");
            }
            if (known_label(step.label)) {
                return fail("label " + step.label + " is already used");
            }
            if (arguments[1] == "buy") {
                step.side = TwimeOrderSide::Buy;
            } else if (arguments[1] == "sell") {
                step.side = TwimeOrderSide::Sell;
            } else {
                return fail("side must be buy or sell");
            }
            const auto price = twime_parse_decimal5(arguments[2]);
            if (!price.has_value() || *price <= 0) {
                return fail("price must be a positive decimal with at most 5 decimals");
            }
            step.price_mantissa = *price;
            if (arguments[3] == "day") {
                step.time_in_force = TwimeOrderTimeInForce::Day;
            } else if (arguments[3] == "ioc") {
                step.time_in_force = TwimeOrderTimeInForce::IOC;
            } else if (arguments[3] == "fok") {
                step.time_in_force = TwimeOrderTimeInForce::FOK;
            } else if (arguments[3] == "boc") {
                step.time_in_force = TwimeOrderTimeInForce::BOC;
            } else if (arguments[3].substr(0, 4) == "gtd:") {
                const auto date = parse_date_ns(arguments[3].substr(4));
                if (!date.has_value()) {
                    return fail("gtd needs a date as gtd:YYYY-MM-DD");
                }
                step.time_in_force = TwimeOrderTimeInForce::GTD;
                step.expire_date_ns = *date;
            } else {
                return fail("time in force must be day, ioc, fok or gtd:YYYY-MM-DD");
            }
            labels.push_back(step.label);
        } else if (verb == "cancel") {
            step.action = TwimeScriptAction::Cancel;
            if (arguments.size() != 1 || !known_label(arguments[0])) {
                return fail("cancel needs the label of an earlier new");
            }
            step.label = std::string(arguments[0]);
        } else if (verb == "replace") {
            step.action = TwimeScriptAction::Replace;
            if (arguments.size() != 2 || !known_label(arguments[0])) {
                return fail("replace needs the label of an earlier new and a price");
            }
            step.label = std::string(arguments[0]);
            const auto price = twime_parse_decimal5(arguments[1]);
            if (!price.has_value() || *price <= 0) {
                return fail("price must be a positive decimal with at most 5 decimals");
            }
            step.price_mantissa = *price;
        } else if (verb == "cancel-id") {
            step.action = TwimeScriptAction::CancelId;
            std::int64_t order_id = 0;
            if (arguments.size() == 1) {
                const auto [end, error] =
                    std::from_chars(arguments[0].data(), arguments[0].data() + arguments[0].size(), order_id);
                if (error != std::errc{} || end != arguments[0].data() + arguments[0].size()) {
                    order_id = 0;
                }
            }
            if (order_id <= 0) {
                return fail("cancel-id needs a positive exchange OrderID");
            }
            step.order_id = order_id;
        } else if (verb == "wait") {
            step.action = TwimeScriptAction::Wait;
            std::uint32_t seconds = 0;
            if (arguments.size() == 1) {
                const auto [end, error] =
                    std::from_chars(arguments[0].data(), arguments[0].data() + arguments[0].size(), seconds);
                if (error != std::errc{} || end != arguments[0].data() + arguments[0].size()) {
                    seconds = 0;
                }
            }
            if (seconds == 0 || seconds > 120 || !options.empty()) {
                return fail("wait takes a number of seconds, 1 to 120, and nothing else");
            }
            step.wait_ms = seconds * 1000;
            parsed.steps.push_back(std::move(step));
            continue;
        } else if (verb == "disconnect") {
            step.action = TwimeScriptAction::Disconnect;
            if (!arguments.empty() || !options.empty()) {
                return fail("disconnect takes nothing");
            }
            disconnect_seen = true;
            parsed.steps.push_back(std::move(step));
            continue;
        } else if (verb == "mass-cancel") {
            step.action = TwimeScriptAction::MassCancel;
            if (arguments.size() == 1 && arguments[0] == "all-futures") {
                step.mass_all_types = kTwimeSecurityTypeFuture;
            } else if (arguments.size() == 1 && arguments[0] == "all-options") {
                step.mass_all_types = kTwimeSecurityTypeOption;
            } else if (arguments.size() == 1 && arguments[0] == "all-multilegs") {
                step.mass_all_types = kTwimeSecurityTypeMultileg;
            } else if (!arguments.empty()) {
                return fail("mass-cancel takes nothing (the script's instrument), all-futures, all-options or "
                            "all-multilegs");
            }
        } else if (verb == "mass-cancel-by-limit") {
            step.action = TwimeScriptAction::MassCancelByLimit;
            if (!arguments.empty()) {
                return fail("mass-cancel-by-limit takes no values");
            }
        } else {
            return fail("unknown request " + std::string(verb));
        }

        bool expect_given = false;
        for (const auto option : options) {
            const auto equals = option.find('=');
            const auto key = option.substr(0, equals);
            const auto value = option.substr(equals + 1);
            if (key == "expect") {
                const auto expect = parse_expect(value, step.expect_affected);
                if (!expect.has_value()) {
                    return fail("unknown expect=" + std::string(value));
                }
                step.expect = *expect;
                expect_given = true;
            } else if (key == "qty" && step.action == TwimeScriptAction::New) {
                const auto quantity = parse_count(value);
                if (!quantity.has_value() || *quantity == 0) {
                    return fail("qty must be a positive whole number");
                }
                step.quantity = *quantity;
            } else if (key == "qty" && step.action == TwimeScriptAction::Replace) {
                const auto quantity = parse_count(value);
                if (!quantity.has_value() || *quantity == 0) {
                    return fail("qty must be a positive whole number");
                }
                step.replace_quantity = *quantity;
            } else if (key == "flags" &&
                       (step.action == TwimeScriptAction::New || step.action == TwimeScriptAction::Cancel ||
                        step.action == TwimeScriptAction::CancelId || step.action == TwimeScriptAction::Replace)) {
                if (value == "nocheck") {
                    step.client_flags = kTwimeClientFlagDontCheckLimits;
                } else if (value == "ncc") {
                    step.client_flags = kTwimeClientFlagNccRequest;
                } else if (value == "nocheck+ncc") {
                    step.client_flags = kTwimeClientFlagDontCheckLimits | kTwimeClientFlagNccRequest;
                } else {
                    return fail("flags must be nocheck, ncc or nocheck+ncc");
                }
            } else if (key == "display" && step.action == TwimeScriptAction::New) {
                const auto quantity = parse_count(value);
                if (!quantity.has_value() || *quantity == 0) {
                    return fail("display must be a positive whole number");
                }
                step.display_qty = *quantity;
            } else if (key == "variance" && step.action == TwimeScriptAction::New) {
                const auto quantity = parse_count(value);
                if (!quantity.has_value()) {
                    return fail("variance must be a whole number");
                }
                step.display_variance_qty = *quantity;
            } else if (key == "iceberg" && step.action == TwimeScriptAction::New && value == "x") {
                step.iceberg_extended = true;
            } else if (key == "iceberg" && step.action == TwimeScriptAction::CancelId && value == "yes") {
                step.display_qty = 1;
            } else if (key == "account" && step.action == TwimeScriptAction::New) {
                if (value.size() != kAccountLength || !alphanumeric(value)) {
                    return fail("account must be 7 letters or digits");
                }
                step.account = std::string(value);
            } else {
                return fail("option " + std::string(key) + " does not apply here");
            }
        }
        if (disconnect_seen) {
            return fail("disconnect must be the last step");
        }
        if (!expect_given) {
            return fail("every step needs expect=");
        }
        if (step.action == TwimeScriptAction::New) {
            const bool iceberg = step.display_qty != 0;
            if (!iceberg && (step.display_variance_qty != 0 || step.iceberg_extended)) {
                return fail("variance= and iceberg=x need display=");
            }
            if (iceberg && (step.display_qty > step.quantity || step.display_variance_qty >= step.display_qty)) {
                return fail("display must not exceed qty, and variance must be below display");
            }
            if (iceberg && !step.iceberg_extended && step.time_in_force != TwimeOrderTimeInForce::Day &&
                step.time_in_force != TwimeOrderTimeInForce::GTD) {
                return fail("an iceberg order is day or gtd unless iceberg=x is given");
            }
        }
        if (!expect_fits(step.action, step.expect, step.time_in_force)) {
            return fail("expect=" + std::string(twime_script_expect_name(step.expect)) + " does not fit this request");
        }
        parsed.steps.push_back(std::move(step));
    }
    if (parsed.steps.empty() && parsed.error.empty()) {
        parsed.error = "the script has no steps";
    }
    return parsed;
}

TwimeLiveOrderScript::TwimeLiveOrderScript(TwimeLiveOrderScriptConfig config, TwimeLiveSessionRunner& runner,
                                           TwimeSessionClock& clock)
    : config_(std::move(config)), runner_(runner), clock_(clock) {}

TwimeLiveOrderScript::~TwimeLiveOrderScript() = default;

std::optional<std::string> TwimeLiveOrderScript::configuration_problem() const {
    if (config_.security_id <= 0) {
        return "a SecurityID is required";
    }
    if (config_.account.size() != kAccountLength || !alphanumeric(config_.account)) {
        return "the account must be the 7-character client code";
    }
    if (config_.steps.empty()) {
        return "the script has no steps";
    }
    if (config_.steps.size() > config_.max_steps) {
        return "the script has more than " + std::to_string(config_.max_steps) + " steps";
    }
    for (const auto& step : config_.steps) {
        if (step.action == TwimeScriptAction::New && (step.quantity == 0 || step.quantity > config_.max_quantity)) {
            return "quantity above the allowed " + std::to_string(config_.max_quantity) + ": " + step.text;
        }
        if (step.replace_quantity > config_.max_quantity) {
            return "quantity above the allowed " + std::to_string(config_.max_quantity) + ": " + step.text;
        }
        if (step.price_mantissa < 0 || step.price_mantissa > kMaxPriceMantissa) {
            return "price out of range: " + step.text;
        }
    }
    if (config_.first_cl_ord_id == 0 ||
        config_.first_cl_ord_id >= std::numeric_limits<std::uint64_t>::max() - 4 * config_.max_steps) {
        return "a ClOrdID above every one this login has used is required";
    }
    if (config_.session_active_timeout_ms == 0 || config_.response_timeout_ms == 0 || config_.settle_timeout_ms == 0 ||
        config_.close_timeout_ms == 0) {
        return "timeouts must be above zero";
    }
    return std::nullopt;
}

bool TwimeLiveOrderScript::start() {
    if (phase_ != Phase::NotStarted) {
        return false;
    }
    for (const auto& step : config_.steps) {
        result_.steps.push_back({.text = step.text});
    }
    if (const auto problem = configuration_problem()) {
        stop_without_session(*problem);
        return false;
    }
    auto* session = runner_.order_entry_session();
    if (session == nullptr) {
        stop_without_session("order sending is not armed for a TEST session (--armed-test-order-send)");
        return false;
    }
    TwimeOrderFlowConfig flow_config;
    flow_config.first_cl_ord_id = config_.first_cl_ord_id;
    // One request at a time; the second slot lets the clean-up cancel while an unanswered request is pending.
    flow_config.max_pending_requests = 2;
    flow_config.cl_ord_id_store = config_.cl_ord_id_store;
    flow_ = std::make_unique<TwimeOrderFlow>(std::move(flow_config), *session, clock_);

    const auto started = runner_.start();
    if (!started.ok) {
        stop_without_session("session did not start: " + started.message);
        return false;
    }
    phase_ = Phase::WaitingForSession;
    deadline_ms_ = clock_.now_ms() + config_.session_active_timeout_ms;
    log("script armed: " + std::to_string(config_.steps.size()) + " steps, SecurityID " +
        std::to_string(config_.security_id) + ", first ClOrdID " + std::to_string(config_.first_cl_ord_id));
    return true;
}

bool TwimeLiveOrderScript::poll_once() {
    if (phase_ == Phase::NotStarted || phase_ == Phase::Finished) {
        return false;
    }
    const auto polled = runner_.poll_once();
    if (!polled.ok) {
        log("session: " + polled.message);
    }
    if (phase_ == Phase::Closing) {
        (void)runner_.stop_if_needed();
    }
    read_order_events();
    advance();
    return phase_ != Phase::Finished;
}

bool TwimeLiveOrderScript::finished() const noexcept {
    return phase_ == Phase::Finished;
}

const TwimeLiveOrderScriptResult& TwimeLiveOrderScript::result() const noexcept {
    return result_;
}

const std::vector<std::string>& TwimeLiveOrderScript::log_lines() const noexcept {
    return log_lines_;
}

const TwimeOrderFlow* TwimeLiveOrderScript::order_flow() const noexcept {
    return flow_.get();
}

const TwimeTrackedOrder* TwimeLiveOrderScript::order_of(std::int64_t order_id) const {
    return flow_ && order_id != 0 ? flow_->find_order(order_id) : nullptr;
}

bool TwimeLiveOrderScript::is_iceberg(std::int64_t order_id) const {
    return std::find(iceberg_orders_.begin(), iceberg_orders_.end(), order_id) != iceberg_orders_.end();
}

bool TwimeLiveOrderScript::resting(const TwimeTrackedOrder& order) noexcept {
    return (order.state == TwimeTrackedOrderState::Active || order.state == TwimeTrackedOrderState::PartiallyFilled) &&
           order.leaves_qty > 0;
}

void TwimeLiveOrderScript::read_order_events() {
    if (!flow_) {
        return;
    }
    for (const auto& event : flow_->drain_events()) {
        const auto ids = "ClOrdID " + std::to_string(event.cl_ord_id) + ", OrderID " + std::to_string(event.order_id);
        switch (event.type) {
        case TwimeOrderFlowEventType::RequestSent:
            break;
        case TwimeOrderFlowEventType::OrderAccepted:
            log("accepted: " + ids + ", price " + twime_format_decimal5(event.price_mantissa) + ", resting " +
                std::to_string(event.leaves_qty) + ", trading session " + std::to_string(event.trading_session_id));
            break;
        case TwimeOrderFlowEventType::RequestRejected:
            log("rejected: " + ids + ", template " + std::to_string(event.template_id) + ", reason " +
                std::to_string(event.reason_code));
            break;
        case TwimeOrderFlowEventType::RequestUncertain:
            log("outcome unknown, the session ended before an answer: " + ids);
            break;
        case TwimeOrderFlowEventType::RequestNotSent:
            log("queued but never sent, the session ended first: " + ids);
            break;
        case TwimeOrderFlowEventType::OrderExecution:
            log("trade: " + ids + ", trade " + std::to_string(event.trade_id) + ", quantity " +
                std::to_string(event.last_qty) + ", price " + twime_format_decimal5(event.price_mantissa) + ", left " +
                std::to_string(event.leaves_qty));
            break;
        case TwimeOrderFlowEventType::OrderCancelled:
            log("cancelled: " + ids + ", quantity " + std::to_string(event.last_qty));
            break;
        case TwimeOrderFlowEventType::OrderReplaced:
            log("replaced: " + ids + ", previous OrderID " + std::to_string(event.prev_order_id) + ", price " +
                twime_format_decimal5(event.price_mantissa) + ", resting " + std::to_string(event.leaves_qty));
            break;
        case TwimeOrderFlowEventType::MassCancelAccepted:
            log("mass cancel accepted: ClOrdID " + std::to_string(event.cl_ord_id) + ", orders cancelled " +
                std::to_string(event.total_affected_orders));
            break;
        case TwimeOrderFlowEventType::FloodPenaltyStarted:
            log("flood penalty from the exchange: " + std::to_string(event.reason_code) + " us");
            break;
        case TwimeOrderFlowEventType::UnsolicitedUpdate:
            log("update with no ClOrdID (another source or a mass cancel): template " +
                std::to_string(event.template_id) + ", OrderID " + std::to_string(event.order_id));
            break;
        case TwimeOrderFlowEventType::UnmatchedResponse:
            log("message not from this script's requests: template " + std::to_string(event.template_id) + ", " + ids);
            break;
        default:
            log("order flow event " + std::to_string(static_cast<int>(event.type)) + ": " + ids);
            break;
        }
    }
}

void TwimeLiveOrderScript::advance() {
    const auto state = runner_.session().state();
    const auto now = clock_.now_ms();
    switch (phase_) {
    case Phase::NotStarted:
    case Phase::Finished:
        return;
    case Phase::WaitingForSession:
        if (state == TwimeSessionState::Active) {
            phase_ = Phase::RunningStep;
            start_step();
        } else if (session_ended(state) || now >= deadline_ms_) {
            stopped_early_ = true;
            stop_reason_ = "the session did not become Active; nothing was sent";
            close();
        }
        return;
    case Phase::RunningStep:
        if (resend_at_ms_ != 0) {
            if (now >= resend_at_ms_) {
                resend_at_ms_ = 0;
                start_step();
            }
            return;
        }
        check_step();
        return;
    case Phase::Cleanup:
        if (resend_at_ms_ != 0 && now < resend_at_ms_) {
            return;
        }
        resend_at_ms_ = 0;
        advance_cleanup();
        return;
    case Phase::Closing:
        if (session_ended(state)) {
            result_.session_closed_cleanly = state == TwimeSessionState::Terminated;
            if (!result_.session_closed_cleanly && result_.passed) {
                result_.passed = false;
                result_.detail = "the session ended without a clean termination";
            }
            phase_ = Phase::Finished;
            log("session closed: " + std::string(state == TwimeSessionState::Terminated ? "Terminated" : "not clean"));
        } else if (now >= deadline_ms_) {
            if (result_.passed) {
                result_.passed = false;
                result_.detail = "the session did not terminate before its deadline";
            }
            (void)runner_.request_stop();
            phase_ = Phase::Finished;
            log("no answer to Terminate in time; the connection was closed");
        }
        return;
    }
}

void TwimeLiveOrderScript::start_step() {
    if (step_index_ >= config_.steps.size()) {
        begin_cleanup("");
        return;
    }
    const auto& step = config_.steps[step_index_];
    answered_ = rejected_ = uncertain_ = not_sent_ = false;
    answer_order_id_ = 0;
    affected_orders_ = 0;
    settle_deadline_ms_ = 0;

    TwimeOrderSubmitResult submitted;
    std::int64_t cancel_target = 0;
    if (step.action == TwimeScriptAction::CancelId) {
        cancel_target = step.order_id;
    } else if (step.action == TwimeScriptAction::Cancel && labels_.contains(step.label)) {
        cancel_target = labels_.at(step.label);
    }
    if (cancel_target != 0 && cancel_targets_.contains(cancel_target)) {
        finish_step(TwimeScriptStepOutcome::NotSent, "this OrderID is not eligible for another cancel");
        return;
    }
    switch (step.action) {
    case TwimeScriptAction::New:
        submitted = flow_->submit_new_order({
            .security_id = config_.security_id,
            .side = step.side,
            .price_mantissa = step.price_mantissa,
            .quantity = step.quantity,
            .time_in_force = step.time_in_force,
            .expire_date_ns = step.expire_date_ns,
            .account = step.account.empty() ? config_.account : step.account,
            .client_flags = step.client_flags,
            .iceberg = step.display_qty != 0 ? std::optional<TwimeIcebergParams>(TwimeIcebergParams{
                                                   .display_qty = step.display_qty,
                                                   .display_variance_qty = step.display_variance_qty,
                                                   .extended = step.iceberg_extended,
                                               })
                                             : std::nullopt,
        });
        break;
    case TwimeScriptAction::CancelId:
        submitted = flow_->submit_cancel({.order_id = step.order_id,
                                          .security_id = config_.security_id,
                                          .account = config_.account,
                                          .client_flags = step.client_flags,
                                          .iceberg = step.display_qty != 0});
        break;
    case TwimeScriptAction::Wait:
        wait_until_ms_ = clock_.now_ms() + step.wait_ms;
        log("step " + std::to_string(step_index_ + 1) + " wait: " + std::to_string(step.wait_ms / 1000) +
            " s, sending nothing");
        return;
    case TwimeScriptAction::Disconnect:
        (void)runner_.abort_connection();
        result_.disconnected = true;
        result_.steps[step_index_].outcome = TwimeScriptStepOutcome::AsExpected;
        result_.steps[step_index_].observed = "connection closed without Terminate; orders left as they are";
        log("step " + std::to_string(step_index_ + 1) + " disconnect: connection closed without Terminate");
        summarize();
        phase_ = Phase::Finished;
        return;
    case TwimeScriptAction::Cancel:
    case TwimeScriptAction::Replace: {
        const auto label = labels_.find(step.label);
        if (label == labels_.end()) {
            finish_step(TwimeScriptStepOutcome::NotSent, "order " + step.label + " has no OrderID (never accepted)");
            return;
        }
        const bool iceberg = is_iceberg(label->second);
        if (step.action == TwimeScriptAction::Cancel) {
            submitted = flow_->submit_cancel({.order_id = label->second,
                                              .security_id = config_.security_id,
                                              .account = config_.account,
                                              .client_flags = step.client_flags,
                                              .iceberg = iceberg});
        } else if (iceberg && step.replace_quantity != 0) {
            finish_step(TwimeScriptStepOutcome::NotSent, "an iceberg order's quantity cannot be replaced");
            return;
        } else {
            const auto* order = order_of(label->second);
            const bool change_quantity = step.replace_quantity != 0;
            submitted = flow_->submit_replace({
                .order_id = label->second,
                .security_id = config_.security_id,
                .price_mantissa = step.price_mantissa,
                .quantity = change_quantity ? step.replace_quantity : (order != nullptr ? order->order_qty : 1),
                .mode = change_quantity ? TwimeOrderReplaceMode::ChangeOrderQty
                                        : TwimeOrderReplaceMode::DontChangeOrderQty,
                .account = config_.account,
                .client_flags = step.client_flags,
                .iceberg = iceberg,
            });
        }
        break;
    }
    case TwimeScriptAction::MassCancel:
        submitted = flow_->submit_mass_cancel({
            .security_id = step.mass_all_types != 0 ? std::nullopt : std::optional<std::int32_t>(config_.security_id),
            .side = TwimeMassCancelSide::AllOrders,
            .security_type_mask = step.mass_all_types != 0 ? step.mass_all_types : kTwimeSecurityTypeFuture,
            .account = config_.account,
        });
        break;
    case TwimeScriptAction::MassCancelByLimit:
        submitted = flow_->submit_mass_cancel_by_bf_limit(config_.account);
        break;
    }
    if (held_back(submitted)) {
        return;
    }
    if (!submitted.sent()) {
        finish_step(TwimeScriptStepOutcome::NotSent,
                    "the order flow did not send it: " + std::string(twime_order_submit_status_name(submitted.status)));
        return;
    }
    // Record a posted cancel before inspecting its reply. A local rate hold posts nothing.
    if (cancel_target != 0) {
        cancel_targets_.insert(cancel_target);
    } else if (step.action == TwimeScriptAction::MassCancel || step.action == TwimeScriptAction::MassCancelByLimit) {
        cancel_targets_.insert(own_orders_.begin(), own_orders_.end());
    }
    pending_cl_ord_id_ = submitted.cl_ord_id;
    sent_ms_ = clock_.now_ms();
    deadline_ms_ = sent_ms_ + config_.response_timeout_ms;
    result_.steps[step_index_].cl_ord_id = submitted.cl_ord_id;
    log("step " + std::to_string(step_index_ + 1) + " sent: " + step.text + " (ClOrdID " +
        std::to_string(submitted.cl_ord_id) + ")");
}

void TwimeLiveOrderScript::check_step() {
    const auto& step = config_.steps[step_index_];
    auto& step_result = result_.steps[step_index_];
    const auto now = clock_.now_ms();
    if (step.action == TwimeScriptAction::Wait) {
        if (session_ended(runner_.session().state())) {
            finish_step(TwimeScriptStepOutcome::Unexpected, "the session ended during the wait");
        } else if (now >= wait_until_ms_) {
            finish_step(TwimeScriptStepOutcome::AsExpected,
                        "waited " + std::to_string(step.wait_ms / 1000) + " s");
        }
        return;
    }
    const auto* request = flow_->find_request(pending_cl_ord_id_);
    if (request == nullptr) {
        finish_step(TwimeScriptStepOutcome::Unknown, "the request record is missing");
        return;
    }

    switch (request->state) {
    case TwimeOrderRequestState::PendingAck:
        if (session_ended(runner_.session().state())) {
            finish_step(TwimeScriptStepOutcome::Unknown, "the session ended before an answer");
        } else if (now >= deadline_ms_) {
            finish_step(TwimeScriptStepOutcome::Unknown,
                        "no answer within " + std::to_string(config_.response_timeout_ms) + " ms; not repeated");
        }
        return;
    case TwimeOrderRequestState::Uncertain:
        finish_step(TwimeScriptStepOutcome::Unknown, "the session ended before an answer");
        return;
    case TwimeOrderRequestState::NotSent:
    case TwimeOrderRequestState::ResolvedNotApplied:
        finish_step(TwimeScriptStepOutcome::NotSent, "the session ended before it left");
        return;
    case TwimeOrderRequestState::RejectedBusiness:
    case TwimeOrderRequestState::RejectedSession:
    case TwimeOrderRequestState::RejectedFlood: {
        step_result.reject_code = request->reject_code;
        if (step_result.answer_ms == 0) {
            step_result.answer_ms = now - sent_ms_;
        }
        // MOEX refuses a FOK it cannot fill completely with reason 4103 ("The FOK order has not been fully
        // matched") rather than cancelling it, so for a FOK that refusal means "not filled".
        const bool fok_not_matched = step.action == TwimeScriptAction::New &&
                                     step.time_in_force == TwimeOrderTimeInForce::FOK &&
                                     request->reject_code == kTwimeRejectFokNotFullyMatched;
        const auto observed = fok_not_matched ? "not filled: FOK refused, reason 4103 (not fully matched)"
                                              : "rejected, reason " + std::to_string(request->reject_code);
        const bool expected = step.expect == TwimeScriptExpect::Rejected ||
                              (fok_not_matched && step.expect == TwimeScriptExpect::NotFilled);
        finish_step(expected ? TwimeScriptStepOutcome::AsExpected : TwimeScriptStepOutcome::Unexpected, observed);
        return;
    }
    case TwimeOrderRequestState::Accepted:
        break;
    }

    if (step_result.answer_ms == 0) {
        step_result.answer_ms = now - sent_ms_;
    }
    const auto ok_if = [&](bool expected) {
        return expected ? TwimeScriptStepOutcome::AsExpected : TwimeScriptStepOutcome::Unexpected;
    };

    switch (step.action) {
    case TwimeScriptAction::New: {
        const auto order_id = request->result_order_id;
        const auto* order = order_of(order_id);
        if (order_id <= 0 || !order || order->cl_ord_id != pending_cl_ord_id_ ||
            order->security_id != config_.security_id || order->side != step.side) {
            finish_step(TwimeScriptStepOutcome::Unknown, "acceptance does not identify the submitted order");
            return;
        }
        if (labels_.find(step.label) == labels_.end()) {
            labels_[step.label] = order_id;
            own_orders_.push_back(order_id);
            if (step.display_qty != 0) {
                iceberg_orders_.push_back(order_id);
            }
            step_result.order_id = order_id;
        }
        if (settle_deadline_ms_ == 0) {
            settle_deadline_ms_ = now + (can_rest(step.time_in_force) ? kDaySettleMs : config_.settle_timeout_ms);
        }
        step_result.filled_qty = order->filled_qty;
        const bool done =
            order->state == TwimeTrackedOrderState::Filled || order->state == TwimeTrackedOrderState::Cancelled;
        if (!done && now < settle_deadline_ms_) {
            return;
        }
        if (!done && !can_rest(step.time_in_force)) {
            // Acceptance alone proves neither a fill nor a cancellation. IOC and FOK cannot rest.
            cancel_targets_.insert(order_id);
            finish_step(TwimeScriptStepOutcome::Unknown, "missing terminal IOC or FOK report");
            return;
        }
        const std::string observed =
            "accepted as OrderID " + std::to_string(order_id) + ", filled " + std::to_string(order->filled_qty) +
            " of " + std::to_string(step.quantity) +
            (resting(*order) ? ", resting " + std::to_string(order->leaves_qty) : ", not resting");
        switch (step.expect) {
        case TwimeScriptExpect::Accepted:
            finish_step(ok_if(order->filled_qty == 0 && resting(*order)), observed);
            return;
        case TwimeScriptExpect::Filled:
            finish_step(ok_if(order->filled_qty == step.quantity && !order->trade_ids.empty() &&
                              order->state == TwimeTrackedOrderState::Filled && order->leaves_qty == 0),
                        observed);
            return;
        case TwimeScriptExpect::NotFilled:
            finish_step(ok_if(order->filled_qty == 0 && order->state == TwimeTrackedOrderState::Cancelled), observed);
            return;
        default:
            finish_step(TwimeScriptStepOutcome::Unexpected, observed);
            return;
        }
    }
    case TwimeScriptAction::Cancel: {
        const auto* order = order_of(labels_[step.label]);
        step_result.order_id = labels_[step.label];
        const bool cancelled = order != nullptr && order->state == TwimeTrackedOrderState::Cancelled;
        finish_step(ok_if(cancelled && step.expect == TwimeScriptExpect::Cancelled),
                    cancelled ? "cancelled, quantity " + std::to_string(order->cancelled_qty) : "cancel answered");
        return;
    }
    case TwimeScriptAction::CancelId: {
        const auto* order = order_of(step.order_id);
        step_result.order_id = step.order_id;
        const bool cancelled = order != nullptr && order->state == TwimeTrackedOrderState::Cancelled;
        finish_step(ok_if(cancelled && step.expect == TwimeScriptExpect::Cancelled),
                    cancelled ? "cancelled, quantity " + std::to_string(order->cancelled_qty) : "cancel answered");
        return;
    }
    case TwimeScriptAction::Disconnect:
    case TwimeScriptAction::Wait:
        return;
    case TwimeScriptAction::Replace: {
        const auto new_id = request->result_order_id;
        step_result.order_id = new_id;
        if (request->replace_cancelled_order) {
            finish_step(TwimeScriptStepOutcome::Unexpected, "the exchange cancelled the order instead of replacing it");
            return;
        }
        if (new_id != 0 && new_id != labels_[step.label]) {
            if (is_iceberg(labels_[step.label])) {
                iceberg_orders_.push_back(new_id);
            }
            labels_[step.label] = new_id;
            own_orders_.push_back(new_id);
        }
        const auto* order = order_of(new_id);
        finish_step(ok_if(order != nullptr && resting(*order)),
                    "replaced, new OrderID " + std::to_string(new_id) + ", price " +
                        twime_format_decimal5(order != nullptr ? order->price_mantissa : 0));
        return;
    }
    case TwimeScriptAction::MassCancelByLimit:
    case TwimeScriptAction::MassCancel: {
        affected_orders_ = request->total_affected_orders;
        if (settle_deadline_ms_ == 0) {
            settle_deadline_ms_ = now + config_.settle_timeout_ms;
        }
        const bool any_resting = std::any_of(own_orders_.begin(), own_orders_.end(), [&](std::int64_t id) {
            const auto* order = order_of(id);
            return order != nullptr && resting(*order);
        });
        if (any_resting && now < settle_deadline_ms_) {
            return;
        }
        const bool count_ok = step.expect_affected < 0 || step.expect_affected == affected_orders_;
        finish_step(ok_if(count_ok && !any_resting),
                    "mass cancel accepted, orders cancelled " + std::to_string(affected_orders_) +
                        (any_resting ? ", but an order of this script still rests" : ""));
        return;
    }
    }
}

void TwimeLiveOrderScript::finish_step(TwimeScriptStepOutcome outcome, std::string observed) {
    auto& step_result = result_.steps[step_index_];
    step_result.outcome = outcome;
    step_result.observed = observed;
    log("step " + std::to_string(step_index_ + 1) + " " + std::string(twime_script_step_outcome_name(outcome)) + ": " +
        observed);
    if (outcome == TwimeScriptStepOutcome::Unknown) {
        result_.outcome_unknown = true;
    }
    if (outcome != TwimeScriptStepOutcome::AsExpected) {
        stopped_early_ = true;
        stop_reason_ = "step " + std::to_string(step_index_ + 1) + " " +
                       std::string(twime_script_step_outcome_name(outcome)) + ": " + observed;
        begin_cleanup(stop_reason_);
        return;
    }
    ++step_index_;
    start_step();
}

void TwimeLiveOrderScript::begin_cleanup(std::string reason) {
    phase_ = Phase::Cleanup;
    cleanup_queue_.clear();
    for (const auto id : own_orders_) {
        const auto* order = order_of(id);
        if (order != nullptr && resting(*order) && cancel_targets_.insert(id).second) {
            cleanup_queue_.push_back(id);
        }
    }
    cleanup_order_id_ = 0;
    if (!cleanup_queue_.empty()) {
        // Clean-up only ever cancels this script's own resting orders (own_orders_), one OrderCancelRequest each;
        // these requests are not in the written script, so the log says so.
        log("clean-up (beyond the written script): " + std::to_string(cleanup_queue_.size()) +
            " of this script's own order(s) still rest" +
            (reason.empty() ? std::string{} : " after: " + reason));
    }
    advance_cleanup();
}

void TwimeLiveOrderScript::advance_cleanup() {
    const auto now = clock_.now_ms();
    const auto state = runner_.session().state();
    if (cleanup_order_id_ != 0) {
        const auto* request = flow_->find_request(pending_cl_ord_id_);
        const bool pending = request != nullptr && request->state == TwimeOrderRequestState::PendingAck;
        if (pending && now < deadline_ms_ && !session_ended(state)) {
            return;
        }
        const auto* order = order_of(cleanup_order_id_);
        if (request != nullptr && request->state == TwimeOrderRequestState::Accepted) {
            ++result_.cleanup_cancels_confirmed;
        } else if (pending) {
            result_.outcome_unknown = true;
        }
        log("clean-up cancel of OrderID " + std::to_string(cleanup_order_id_) + ": " +
            (order != nullptr && !resting(*order) ? "no longer rests" : "may still rest"));
        cleanup_order_id_ = 0;
    }
    while (!cleanup_queue_.empty()) {
        if (session_ended(state) || state != TwimeSessionState::Active) {
            break;
        }
        const auto id = cleanup_queue_.front();
        const auto submitted = flow_->submit_cancel({.order_id = id,
                                                     .security_id = config_.security_id,
                                                     .account = config_.account,
                                                     .iceberg = is_iceberg(id)});
        if (held_back(submitted)) {
            return;
        }
        cleanup_queue_.pop_front();
        if (!submitted.sent()) {
            log("clean-up cancel of OrderID " + std::to_string(id) +
                " not sent: " + std::string(twime_order_submit_status_name(submitted.status)));
            continue;
        }
        ++result_.cleanup_cancels_sent;
        cleanup_order_id_ = id;
        pending_cl_ord_id_ = submitted.cl_ord_id;
        deadline_ms_ = now + config_.response_timeout_ms;
        log("clean-up cancel sent (beyond the written script): ClOrdID " + std::to_string(submitted.cl_ord_id) + ", OrderID " + std::to_string(id));
        return;
    }
    close();
}

bool TwimeLiveOrderScript::held_back(const TwimeOrderSubmitResult& submitted) {
    if (submitted.status != TwimeOrderSubmitStatus::FloodPenaltyActive &&
        submitted.status != TwimeOrderSubmitStatus::RateLimited) {
        resend_give_up_ms_ = 0;
        return false;
    }
    const auto now = clock_.now_ms();
    if (resend_give_up_ms_ == 0) {
        resend_give_up_ms_ = now + config_.response_timeout_ms;
    }
    if (now >= resend_give_up_ms_) {
        resend_give_up_ms_ = 0;
        return false;
    }
    resend_at_ms_ = std::max<std::uint64_t>({now + 1, flow_->flood_penalty_until_ms(), now + submitted.retry_after_ms});
    log("held back by flood control (" + std::string(twime_order_submit_status_name(submitted.status)) +
        "); sending again in " + std::to_string(resend_at_ms_ - now) + " ms");
    return true;
}

void TwimeLiveOrderScript::close() {
    summarize();
    const auto state = runner_.session().state();
    const bool sends_terminate = state == TwimeSessionState::Active || state == TwimeSessionState::Recovering ||
                                 state == TwimeSessionState::Establishing;
    (void)runner_.request_stop();
    if (!sends_terminate) {
        result_.session_closed_cleanly = state == TwimeSessionState::Terminated;
        if (!result_.session_closed_cleanly && result_.passed) {
            result_.passed = false;
            result_.detail = "no active session to terminate";
        }
        phase_ = Phase::Finished;
        return;
    }
    phase_ = Phase::Closing;
    deadline_ms_ = clock_.now_ms() + config_.close_timeout_ms;
}

void TwimeLiveOrderScript::summarize() {
    // Totals over the script's own orders.
    for (const auto id : own_orders_) {
        const auto* order = order_of(id);
        if (order == nullptr) {
            continue;
        }
        if (order->side == TwimeOrderSide::Buy) {
            result_.bought_qty += order->filled_qty;
        } else if (order->side == TwimeOrderSide::Sell) {
            result_.sold_qty += order->filled_qty;
        }
        if (resting(*order)) {
            result_.orders_possibly_resting.push_back(id);
        }
    }
    result_.net_position = static_cast<std::int64_t>(result_.bought_qty) - static_cast<std::int64_t>(result_.sold_qty);
    const bool all_ran = std::all_of(result_.steps.begin(), result_.steps.end(), [](const auto& step) {
        return step.outcome == TwimeScriptStepOutcome::AsExpected;
    });
    // A disconnect leaves the script's orders resting on purpose; they are reported, not counted as a failure.
    result_.passed = all_ran && !stopped_early_ && !result_.outcome_unknown &&
                     (result_.disconnected || result_.orders_possibly_resting.empty());
    if (result_.detail.empty()) {
        result_.detail = !result_.passed ? (stop_reason_.empty() ? "an order may still rest" : stop_reason_)
                         : result_.disconnected
                             ? "every step gave the expected result; the connection was dropped on purpose"
                             : "every step gave the expected result and nothing rests";
    }
    log(std::string(result_.passed ? "passed: " : "failed: ") + result_.detail + "; bought " +
        std::to_string(result_.bought_qty) + ", sold " + std::to_string(result_.sold_qty));
}

void TwimeLiveOrderScript::stop_without_session(std::string detail) {
    result_.detail = std::move(detail);
    result_.passed = false;
    phase_ = Phase::Finished;
    log("refused: " + result_.detail);
}

void TwimeLiveOrderScript::log(std::string line) {
    // Bounded: an all-day run must not grow without limit. The oldest half goes once the cap is reached.
    constexpr std::size_t kMaxLogLines = 20000;
    if (log_lines_.size() >= kMaxLogLines) {
        const auto dropped = log_lines_.size() / 2;
        log_lines_.erase(log_lines_.begin(), log_lines_.begin() + static_cast<std::ptrdiff_t>(dropped));
        log_lines_.push_back("order-script: (" + std::to_string(dropped) + " earlier lines dropped)");
    }
    log_lines_.push_back("order-script: " + std::move(line));
}

} // namespace moex::twime_trade
