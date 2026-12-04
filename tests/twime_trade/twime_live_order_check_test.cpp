#include "moex/twime_trade/twime_live_order_check.hpp"
#include "moex/twime_trade/twime_manual_operator_gate.hpp"

#include "twime_live_session_test_support.hpp"
#include "twime_order_flow_test_support.hpp"

#include <chrono>
#include <exception>
#include <functional>
#include <iostream>
#include <limits>
#include <memory>
#include <thread>

namespace {

using namespace moex::twime_trade;
using moex::twime_sbe::DecodedTwimeMessage;
using moex::twime_sbe::TwimeFieldValue;
using moex::twime_sbe::test::require;
using moex::twime_trade::test::decode_bytes;
using moex::twime_trade::test::encode_bytes;
using moex::twime_trade::test::find_field;
using moex::twime_trade::test::make_message;
using moex::twime_trade::test::make_request;

constexpr std::uint64_t kWallClockMs = 1'800'000'000'000ULL;
constexpr std::uint64_t kFirstClOrdId = 1'796'400'000'000ULL;
constexpr std::int32_t kSecurityId = 347990;
constexpr std::int64_t kPrice = 10'150'000;
constexpr std::int64_t kOrderId = 9001;
constexpr auto kServerTimeout = std::chrono::milliseconds(5000);

// A runner on a local fake exchange. The fake exchange sends no heartbeats, so the silence timeout is off.
struct Harness {
    explicit Harness(bool arm_order_send = true) {
        config = moex::twime_trade::test::make_live_session_config(server.port(), "order_check_test");
        config.session.inbound_silence_timeout_intervals = 0;
        config.tcp.runtime_arm_state.test_order_send_armed = arm_order_send;
        runner = std::make_unique<TwimeLiveSessionRunner>(config, persistence, clock);
        runner->set_time_source([this] { return runner_clock(); });
        runner->set_wall_clock_source([] { return kWallClockMs; });
    }

    moex::test::LocalTcpServer server;
    moex::twime_trade::test::ScopedEnvVar credentials{"MOEX_TWIME_TEST_CREDENTIALS", "LOGIN"};
    TwimeInMemorySessionPersistenceStore persistence;
    TwimeSessionClock clock{0};
    moex::twime_trade::test::ManualRunnerClock runner_clock;
    TwimeLiveSessionConfig config;
    std::unique_ptr<TwimeLiveSessionRunner> runner;
};

TwimeLiveOrderCheckConfig make_check_config(std::uint32_t response_timeout_ms = 60000) {
    TwimeLiveOrderCheckConfig config;
    config.order = {
        .security_id = kSecurityId,
        .side = TwimeOrderSide::Buy,
        .price_mantissa = kPrice,
        .quantity = 1,
        .account = "TST0001",
    };
    config.first_cl_ord_id = kFirstClOrdId;
    config.session_active_timeout_ms = 60000;
    config.response_timeout_ms = response_timeout_ms;
    config.close_timeout_ms = 60000;
    return config;
}

// The client's next message, skipping its Sequence heartbeats. TWIME messages are a fixed block after the
// 8-byte header, whose first two bytes give the block length.
DecodedTwimeMessage next_client_message(moex::test::LocalTcpServer& server) {
    while (true) {
        auto frame = server.receive_exact(8, kServerTimeout);
        const auto block_length = static_cast<std::size_t>(std::to_integer<std::uint8_t>(frame[0])) |
                                  (static_cast<std::size_t>(std::to_integer<std::uint8_t>(frame[1])) << 8U);
        if (block_length > 0) {
            const auto body = server.receive_exact(block_length, kServerTimeout);
            frame.insert(frame.end(), body.begin(), body.end());
        }
        auto decoded = decode_bytes(frame);
        if (decoded.metadata->name != "Sequence") {
            return decoded;
        }
    }
}

std::string_view name_of(const DecodedTwimeMessage& message) {
    return message.metadata->name;
}

// Accepts the client, answers its Establish and returns the order it sends.
DecodedTwimeMessage establish_and_read_order(moex::test::LocalTcpServer& server) {
    require(server.wait_for_client(kServerTimeout), "expected the check to connect");
    const auto establish = next_client_message(server);
    require(name_of(establish) == "Establish", "the check must start with Establish");
    server.send_bytes(
        encode_bytes(make_message("EstablishmentAck", {{"NextSeqNo", TwimeFieldValue::unsigned_integer(11)}})));
    auto order = next_client_message(server);
    require(name_of(order) == "NewOrderSingle", "the first application message must be the order");
    return order;
}

// Requires that the client's next message is Terminate, answers it and closes the connection.
void answer_terminate(moex::test::LocalTcpServer& server) {
    const auto terminate = next_client_message(server);
    require(name_of(terminate) == "Terminate", "the check must end the session with Terminate and send nothing else");
    server.send_bytes(encode_bytes(make_request("Terminate")));
    server.close_client();
}

moex::twime_sbe::TwimeEncodeRequest acceptance(std::uint64_t cl_ord_id) {
    return make_message("NewOrderSingleResponse", {{"ClOrdID", TwimeFieldValue::unsigned_integer(cl_ord_id)},
                                                   {"OrderID", TwimeFieldValue::signed_integer(kOrderId)},
                                                   {"Price", TwimeFieldValue::decimal(kPrice)},
                                                   {"SecurityID", TwimeFieldValue::signed_integer(kSecurityId)},
                                                   {"OrderQty", TwimeFieldValue::unsigned_integer(1)}});
}

// Runs the server script on its own thread and the check on this one, then reports the server's failure first:
// a client that waits in vain is only a symptom.
void run_case(Harness& harness, TwimeLiveOrderCheck& check,
              const std::function<void(moex::test::LocalTcpServer&)>& server_script, std::uint64_t step_ms = 1) {
    std::exception_ptr server_error;
    std::exception_ptr client_error;
    {
        std::jthread server_thread([&] {
            try {
                server_script(harness.server);
            } catch (...) {
                server_error = std::current_exception();
            }
        });
        try {
            require(check.start(), "the order check must start");
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(15);
            while (check.poll_once()) {
                require(std::chrono::steady_clock::now() < deadline, "the order check did not finish");
                harness.runner_clock.advance(step_ms);
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
        } catch (...) {
            client_error = std::current_exception();
        }
    }
    if (server_error) {
        std::rethrow_exception(server_error);
    }
    if (client_error) {
        std::rethrow_exception(client_error);
    }
}

void accepted_order_is_cancelled() {
    Harness harness;
    TwimeLiveOrderCheck check(make_check_config(), *harness.runner, harness.clock);
    run_case(harness, check, [](moex::test::LocalTcpServer& server) {
        const auto order = establish_and_read_order(server);
        require(find_field(order, "ClOrdID")->value.unsigned_value == kFirstClOrdId, "order ClOrdID mismatch");
        require(find_field(order, "SecurityID")->value.signed_value == kSecurityId, "order SecurityID mismatch");
        require(find_field(order, "Price")->value.decimal5.mantissa == kPrice, "order price mismatch");
        require(find_field(order, "OrderQty")->value.unsigned_value == 1, "the order must be for one lot");
        require(find_field(order, "Side")->value.unsigned_value == 1, "the order must be a buy");
        require(find_field(order, "TimeInForce")->value.unsigned_value == 0, "the order must be a day order");
        require(find_field(order, "Account")->value.string_view() == "TST0001", "order account mismatch");
        server.send_bytes(encode_bytes(acceptance(kFirstClOrdId)));

        const auto cancel = next_client_message(server);
        require(name_of(cancel) == "OrderCancelRequest", "an accepted order must be cancelled next");
        require(find_field(cancel, "ClOrdID")->value.unsigned_value == kFirstClOrdId + 1,
                "the cancel must take the next ClOrdID");
        require(find_field(cancel, "OrderID")->value.signed_value == kOrderId, "the cancel must name the order");
        require(find_field(cancel, "SecurityID")->value.signed_value == kSecurityId, "cancel SecurityID mismatch");
        require(find_field(cancel, "Account")->value.string_view() == "TST0001", "cancel account mismatch");
        server.send_bytes(encode_bytes(
            make_message("OrderCancelResponse", {{"ClOrdID", TwimeFieldValue::unsigned_integer(kFirstClOrdId + 1)},
                                                 {"OrderID", TwimeFieldValue::signed_integer(kOrderId)},
                                                 {"OrderQty", TwimeFieldValue::unsigned_integer(1)}})));
        answer_terminate(server);
    });

    const auto& result = check.result();
    require(result.outcome == TwimeLiveOrderCheckOutcome::PlacedAndCancelled, "accepted order must be cancelled");
    require(result.order_cl_ord_id == kFirstClOrdId && result.order_id == kOrderId, "order ids mismatch");
    require(result.cancel_cl_ord_id == kFirstClOrdId + 1 && result.cancelled_qty == 1, "cancel result mismatch");
    require(result.filled_qty == 0 && result.reject_code == 0, "nothing filled or rejected");
    require(result.order_sent_ms != 0 && result.order_answered_ms >= result.order_sent_ms &&
                result.cancel_answered_ms >= result.cancel_sent_ms && result.cancel_sent_ms != 0,
            "step times must be recorded");
    require(result.session_closed_cleanly, "the session must end with an answered Terminate");
    require(check.order_flow()->counters().requests_sent == 2, "exactly one order and one cancel");
}

void rejected_order_is_not_cancelled() {
    Harness harness;
    TwimeLiveOrderCheck check(make_check_config(), *harness.runner, harness.clock);
    run_case(harness, check, [](moex::test::LocalTcpServer& server) {
        static_cast<void>(establish_and_read_order(server));
        server.send_bytes(encode_bytes(
            make_message("BusinessMessageReject", {{"ClOrdID", TwimeFieldValue::unsigned_integer(kFirstClOrdId)},
                                                   {"OrdRejReason", TwimeFieldValue::signed_integer(31)}})));
        answer_terminate(server);
    });

    const auto& result = check.result();
    require(result.outcome == TwimeLiveOrderCheckOutcome::OrderRejected, "a rejected order must be reported");
    require(result.reject_code == 31 && result.order_id == 0, "the reject reason must be kept");
    require(result.cancel_cl_ord_id == 0, "a rejected order must not be cancelled");
    require(check.order_flow()->counters().requests_sent == 1, "only the order is sent");
}

void unanswered_order_is_not_repeated() {
    Harness harness;
    TwimeLiveOrderCheck check(make_check_config(200), *harness.runner, harness.clock);
    run_case(harness, check, [](moex::test::LocalTcpServer& server) {
        static_cast<void>(establish_and_read_order(server));
        // No answer: the next message must be Terminate, with no cancel, second order or mass cancel before it.
        answer_terminate(server);
    });

    const auto& result = check.result();
    require(result.outcome == TwimeLiveOrderCheckOutcome::OrderOutcomeUnknown,
            "an unanswered order must be reported as unknown");
    require(result.order_cl_ord_id == kFirstClOrdId && result.cancel_cl_ord_id == 0, "nothing but the order");
    require(check.order_flow()->counters().requests_sent == 1, "the order must not be repeated");
}

void filled_order_needs_no_cancel() {
    Harness harness;
    TwimeLiveOrderCheck check(make_check_config(), *harness.runner, harness.clock);
    run_case(harness, check, [](moex::test::LocalTcpServer& server) {
        static_cast<void>(establish_and_read_order(server));
        // Acceptance and a complete fill in one write.
        auto bytes = encode_bytes(acceptance(kFirstClOrdId));
        const auto fill = encode_bytes(
            make_message("ExecutionSingleReport", {{"ClOrdID", TwimeFieldValue::unsigned_integer(kFirstClOrdId)},
                                                   {"OrderID", TwimeFieldValue::signed_integer(kOrderId)},
                                                   {"SecurityID", TwimeFieldValue::signed_integer(kSecurityId)},
                                                   {"LastPx", TwimeFieldValue::decimal(kPrice)},
                                                   {"LastQty", TwimeFieldValue::unsigned_integer(1)},
                                                   {"OrderQty", TwimeFieldValue::unsigned_integer(0)},
                                                   {"TrdMatchID", TwimeFieldValue::signed_integer(77)}}));
        bytes.insert(bytes.end(), fill.begin(), fill.end());
        server.send_bytes(bytes);

        // If the two arrived in separate reads, the check may have sent a cancel in between; the exchange refuses
        // it, since nothing is left.
        auto next = next_client_message(server);
        if (name_of(next) == "OrderCancelRequest") {
            server.send_bytes(encode_bytes(make_message(
                "BusinessMessageReject",
                {{"ClOrdID", TwimeFieldValue::unsigned_integer(find_field(next, "ClOrdID")->value.unsigned_value)},
                 {"OrdRejReason", TwimeFieldValue::signed_integer(14)}})));
            next = next_client_message(server);
        }
        require(name_of(next) == "Terminate", "after a complete fill the check must only end the session");
        server.send_bytes(encode_bytes(make_request("Terminate")));
        server.close_client();
    });

    const auto& result = check.result();
    require(result.outcome == TwimeLiveOrderCheckOutcome::OrderFilled, "a complete fill must be reported");
    require(result.filled_qty == 1 && result.order_id == kOrderId, "the fill must be counted once");
}

void lost_session_leaves_order_unknown() {
    Harness harness;
    TwimeLiveOrderCheck check(make_check_config(), *harness.runner, harness.clock);
    run_case(harness, check, [](moex::test::LocalTcpServer& server) {
        static_cast<void>(establish_and_read_order(server));
        server.close_client();
    });

    const auto& result = check.result();
    require(result.outcome == TwimeLiveOrderCheckOutcome::OrderOutcomeUnknown,
            "an order whose session ended unanswered must be reported as unknown");
    require(!result.session_closed_cleanly, "a lost connection is not a clean close");
    require(check.order_flow()->counters().requests_sent == 1, "nothing is sent after the loss");
}

void unarmed_check_sends_nothing() {
    Harness harness(false);
    TwimeLiveOrderCheck check(make_check_config(), *harness.runner, harness.clock);
    require(!check.start(), "an unarmed check must not start");
    require(check.finished() && check.result().outcome == TwimeLiveOrderCheckOutcome::Refused,
            "an unarmed check must be refused");
    require(check.order_flow() == nullptr, "no order flow may be attached");
    require(!harness.server.wait_for_client(std::chrono::milliseconds(200)), "an unarmed check must not connect");
}

void more_than_one_lot_is_refused() {
    Harness harness;
    auto config = make_check_config();
    config.order.quantity = 2;
    TwimeLiveOrderCheck check(config, *harness.runner, harness.clock);
    require(!check.start() && check.result().outcome == TwimeLiveOrderCheckOutcome::Refused,
            "the check must refuse more than one lot");

    auto gtd = make_check_config();
    gtd.order.time_in_force = TwimeOrderTimeInForce::GTD;
    gtd.order.expire_date_ns = kWallClockMs * 1'000'000ULL;
    TwimeLiveOrderCheck gtd_check(gtd, *harness.runner, harness.clock);
    require(!gtd_check.start() && gtd_check.result().outcome == TwimeLiveOrderCheckOutcome::Refused,
            "the check must refuse anything but a day order");

    auto no_cl_ord_id = make_check_config();
    no_cl_ord_id.first_cl_ord_id = 0;
    TwimeLiveOrderCheck no_id_check(no_cl_ord_id, *harness.runner, harness.clock);
    require(!no_id_check.start() && no_id_check.result().outcome == TwimeLiveOrderCheckOutcome::Refused,
            "the check must refuse a missing ClOrdID");
    require(!harness.server.wait_for_client(std::chrono::milliseconds(200)), "a refused check must not connect");
}

void order_send_gate_needs_its_own_arm() {
    auto local = moex::twime_trade::test::make_local_tcp_config(9000);
    transport::TwimeRuntimeArmState arms;
    require(!TwimeManualOperatorGate::validate_test_order_send(local, arms).allowed,
            "a loopback session without the order arm must not send orders");
    arms.test_order_send_armed = true;
    require(TwimeManualOperatorGate::validate_test_order_send(local, arms).allowed,
            "a loopback TEST session with the order arm may send orders");

    auto production = local;
    production.environment = transport::TwimeTcpEnvironment::Prod;
    require(!TwimeManualOperatorGate::validate_test_order_send(production, arms).allowed,
            "orders must never be allowed outside TEST");

    auto external = moex::twime_trade::test::make_external_test_tcp_config("91.208.232.53", 59000);
    require(!TwimeManualOperatorGate::validate_test_order_send(external, arms).allowed,
            "an external endpoint also needs the network and session arms");
    arms.test_network_armed = true;
    arms.test_session_armed = true;
    require(TwimeManualOperatorGate::validate_test_order_send(external, arms).allowed,
            "an external TEST endpoint with every arm may send orders");
    arms.prod_armed = true;
    require(!TwimeManualOperatorGate::validate_test_order_send(external, arms).allowed,
            "a production arm must block TEST orders");
}

void decimal5_prices_round_trip() {
    require(twime_parse_decimal5("101.5") == 10'150'000, "101.5");
    require(twime_parse_decimal5("0.00001") == 1, "0.00001");
    require(twime_parse_decimal5("-0.25") == -25'000, "-0.25");
    require(twime_parse_decimal5("78500") == 7'850'000'000, "78500");
    for (const auto* invalid : {"", "-", ".5", "5.", "1.000001", "1e5", "+1", "12a", " 1", "1 ", "99999999999999"}) {
        require(!twime_parse_decimal5(invalid).has_value(), "invalid price text must be refused");
    }
    require(twime_format_decimal5(10'150'000) == "101.5", "format 101.5");
    require(twime_format_decimal5(1) == "0.00001", "format 0.00001");
    require(twime_format_decimal5(-25'000) == "-0.25", "format -0.25");
    require(twime_format_decimal5(7'850'000'000) == "78500", "format 78500");
    require(twime_format_decimal5(std::numeric_limits<std::int64_t>::min()) == "-92233720368547.75808",
            "format of the most negative value");
}

} // namespace

int main() {
    try {
        decimal5_prices_round_trip();
        order_send_gate_needs_its_own_arm();
        unarmed_check_sends_nothing();
        more_than_one_lot_is_refused();
        accepted_order_is_cancelled();
        rejected_order_is_not_cancelled();
        unanswered_order_is_not_repeated();
        filled_order_needs_no_cancel();
        lost_session_leaves_order_unknown();
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
    return 0;
}
