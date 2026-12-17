#include "moex/twime_trade/twime_live_order_script.hpp"

#include "twime_live_session_test_support.hpp"
#include "twime_order_flow_test_support.hpp"

#include <chrono>
#include <exception>
#include <functional>
#include <iostream>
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
constexpr std::int32_t kSecurityId = 4519450;
constexpr auto kServerTimeout = std::chrono::milliseconds(5000);

struct Harness {
    Harness() {
        config = moex::twime_trade::test::make_live_session_config(server.port(), "order_script_test");
        config.session.inbound_silence_timeout_intervals = 0;
        config.tcp.runtime_arm_state.test_order_send_armed = true;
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

TwimeLiveOrderScriptConfig make_config(std::string_view script) {
    const auto parsed = twime_parse_order_script(script);
    require(parsed.error.empty(), "test script must parse: " + parsed.error);
    TwimeLiveOrderScriptConfig config;
    config.security_id = kSecurityId;
    config.account = "TST0001";
    config.steps = parsed.steps;
    config.first_cl_ord_id = kFirstClOrdId;
    config.session_active_timeout_ms = 60000;
    config.response_timeout_ms = 60000;
    config.close_timeout_ms = 60000;
    return config;
}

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

DecodedTwimeMessage expect_message(moex::test::LocalTcpServer& server, std::string_view name) {
    auto message = next_client_message(server);
    require(message.metadata->name == name,
            "expected " + std::string(name) + ", got " + std::string(message.metadata->name));
    return message;
}

std::uint64_t cl_ord_id_of(const DecodedTwimeMessage& message) {
    return find_field(message, "ClOrdID")->value.unsigned_value;
}

void establish(moex::test::LocalTcpServer& server) {
    require(server.wait_for_client(kServerTimeout), "expected the script to connect");
    static_cast<void>(expect_message(server, "Establish"));
    server.send_bytes(
        encode_bytes(make_message("EstablishmentAck", {{"NextSeqNo", TwimeFieldValue::unsigned_integer(11)}})));
}

void answer_terminate(moex::test::LocalTcpServer& server) {
    static_cast<void>(expect_message(server, "Terminate"));
    server.send_bytes(encode_bytes(make_request("Terminate")));
    server.close_client();
}

std::vector<std::byte> accept_new(const DecodedTwimeMessage& order, std::int64_t order_id) {
    return encode_bytes(make_message(
        "NewOrderSingleResponse",
        {{"ClOrdID", TwimeFieldValue::unsigned_integer(cl_ord_id_of(order))},
         {"OrderID", TwimeFieldValue::signed_integer(order_id)},
         {"Price", TwimeFieldValue::decimal(find_field(order, "Price")->value.decimal5.mantissa)},
         {"SecurityID", TwimeFieldValue::signed_integer(kSecurityId)},
         {"OrderQty", TwimeFieldValue::unsigned_integer(find_field(order, "OrderQty")->value.unsigned_value)},
         {"Side", TwimeFieldValue::unsigned_integer(find_field(order, "Side")->value.unsigned_value)}}));
}

std::vector<std::byte> fill(std::uint64_t cl_ord_id, std::int64_t order_id, std::int64_t price, std::int64_t trade_id) {
    return encode_bytes(
        make_message("ExecutionSingleReport", {{"ClOrdID", TwimeFieldValue::unsigned_integer(cl_ord_id)},
                                               {"OrderID", TwimeFieldValue::signed_integer(order_id)},
                                               {"SecurityID", TwimeFieldValue::signed_integer(kSecurityId)},
                                               {"LastPx", TwimeFieldValue::decimal(price)},
                                               {"LastQty", TwimeFieldValue::unsigned_integer(1)},
                                               {"OrderQty", TwimeFieldValue::unsigned_integer(0)},
                                               {"TrdMatchID", TwimeFieldValue::signed_integer(trade_id)}}));
}

std::vector<std::byte> cancelled(std::uint64_t cl_ord_id, std::int64_t order_id) {
    return encode_bytes(make_message("OrderCancelResponse", {{"ClOrdID", TwimeFieldValue::unsigned_integer(cl_ord_id)},
                                                             {"OrderID", TwimeFieldValue::signed_integer(order_id)},
                                                             {"OrderQty", TwimeFieldValue::unsigned_integer(1)}}));
}

std::vector<std::byte> joined(std::vector<std::byte> first, const std::vector<std::byte>& second) {
    first.insert(first.end(), second.begin(), second.end());
    return first;
}

void run_case(Harness& harness, TwimeLiveOrderScript& script,
              const std::function<void(moex::test::LocalTcpServer&)>& server_script) {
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
            require(script.start(), "the script must start");
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
            while (script.poll_once()) {
                require(std::chrono::steady_clock::now() < deadline, "the script did not finish");
                harness.runner_clock.advance(1);
                std::this_thread::sleep_for(std::chrono::microseconds(200));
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

void scripts_parse_and_refuse_mistakes() {
    const auto good = twime_parse_order_script("# comment\n"
                                               "new A buy 5200 day expect=accepted\n"
                                               "replace A 5190.5 expect=replaced\n"
                                               "cancel A expect=cancelled\n"
                                               "new R sell 5600 day account=ZZ99999 expect=rejected  # refusal\n"
                                               "mass-cancel expect=mass-cancelled:2\n"
                                               "new S sell 5272 ioc qty=1 expect=filled\n");
    require(good.error.empty() && good.steps.size() == 6, "a valid script must parse: " + good.error);
    require(good.steps[1].price_mantissa == 519'050'000, "replace price mismatch");
    require(good.steps[3].account == "ZZ99999", "account override mismatch");
    require(good.steps[4].expect_affected == 2, "mass cancel count mismatch");
    require(good.steps[5].time_in_force == TwimeOrderTimeInForce::IOC, "ioc mismatch");

    const char* bad[] = {
        "cancel A expect=cancelled\n",                                              // unknown label
        "new A buy 5200 day\n",                                                     // no expect
        "new A buy 5200 ioc expect=accepted\n",                                     // an IOC cannot rest
        "new A buy 5200 day expect=cancelled\n",                                    // does not fit a new order
        "new A buy 5200.123456 day expect=accepted\n",                              // six decimals
        "new A buy 5200 day account=ZZ9 expect=rejected\n",                         // short account
        "mass-cancel FZ00%%% expect=mass-cancelled\n",                              // no values for mass cancel
        "new A buy 5200 day expect=accepted\nnew A buy 5100 day expect=accepted\n", // label reused
        "",                                                                         // empty
    };
    for (const auto* text : bad) {
        require(!twime_parse_order_script(text).error.empty(), std::string("must refuse: ") + text);
    }
}

void replace_moves_the_label_to_the_new_order() {
    Harness harness;
    TwimeLiveOrderScript script(make_config("new A buy 5200 day expect=accepted\n"
                                            "replace A 5190 expect=replaced\n"
                                            "cancel A expect=cancelled\n"),
                                *harness.runner, harness.clock);
    run_case(harness, script, [](moex::test::LocalTcpServer& server) {
        establish(server);
        const auto order = expect_message(server, "NewOrderSingle");
        require(cl_ord_id_of(order) == kFirstClOrdId, "first ClOrdID mismatch");
        server.send_bytes(accept_new(order, 9001));
        const auto replace = expect_message(server, "OrderReplaceRequest");
        require(find_field(replace, "OrderID")->value.signed_value == 9001, "replace must name the order");
        require(find_field(replace, "Price")->value.decimal5.mantissa == 519'000'000, "replace price mismatch");
        server.send_bytes(encode_bytes(
            make_message("OrderReplaceResponse", {{"ClOrdID", TwimeFieldValue::unsigned_integer(cl_ord_id_of(replace))},
                                                  {"OrderID", TwimeFieldValue::signed_integer(9002)},
                                                  {"PrevOrderID", TwimeFieldValue::signed_integer(9001)},
                                                  {"Price", TwimeFieldValue::decimal(519'000'000)},
                                                  {"OrderQty", TwimeFieldValue::unsigned_integer(1)}})));
        const auto cancel = expect_message(server, "OrderCancelRequest");
        require(find_field(cancel, "OrderID")->value.signed_value == 9002, "the cancel must name the new order");
        server.send_bytes(cancelled(cl_ord_id_of(cancel), 9002));
        answer_terminate(server);
    });
    const auto& result = script.result();
    require(result.passed, "replace script must pass: " + result.detail);
    require(result.cleanup_cancels_sent == 0 && result.orders_possibly_resting.empty(), "nothing left to clean up");
    require(script.order_flow()->counters().requests_sent == 3, "exactly three requests");
    require(result.session_closed_cleanly, "clean close");
}

void mass_cancel_covers_both_orders() {
    Harness harness;
    TwimeLiveOrderScript script(make_config("new A buy 5200 day expect=accepted\n"
                                            "new B buy 5195 day expect=accepted\n"
                                            "mass-cancel expect=mass-cancelled:2\n"),
                                *harness.runner, harness.clock);
    run_case(harness, script, [](moex::test::LocalTcpServer& server) {
        establish(server);
        server.send_bytes(accept_new(expect_message(server, "NewOrderSingle"), 9001));
        server.send_bytes(accept_new(expect_message(server, "NewOrderSingle"), 9002));
        const auto mass = expect_message(server, "OrderMassCancelRequest");
        require(find_field(mass, "SecurityID")->value.signed_value == kSecurityId,
                "mass cancel must name the instrument");
        require(find_field(mass, "Account")->value.string_view() == "TST0001", "mass cancel must name the account");
        const auto id = cl_ord_id_of(mass);
        auto bytes = joined(cancelled(id, 9001), cancelled(id, 9002));
        bytes =
            joined(bytes, encode_bytes(make_message("OrderMassCancelResponse",
                                                    {{"ClOrdID", TwimeFieldValue::unsigned_integer(id)},
                                                     {"TotalAffectedOrders", TwimeFieldValue::signed_integer(2)}})));
        server.send_bytes(bytes);
        answer_terminate(server);
    });
    const auto& result = script.result();
    require(result.passed, "mass cancel script must pass: " + result.detail);
    require(result.cleanup_cancels_sent == 0, "no clean-up after a full mass cancel");
}

void ioc_round_trip_ends_flat() {
    Harness harness;
    auto config = make_config("new S sell 5272 ioc expect=filled\n"
                              "new B buy 5277 ioc expect=filled\n"
                              "new N buy 5100 ioc expect=not-filled\n");
    TwimeLiveOrderScript script(config, *harness.runner, harness.clock);
    run_case(harness, script, [](moex::test::LocalTcpServer& server) {
        establish(server);
        const auto sell = expect_message(server, "NewOrderSingle");
        require(find_field(sell, "TimeInForce")->value.unsigned_value != 0, "the trade must not be a day order");
        server.send_bytes(joined(accept_new(sell, 9001), fill(cl_ord_id_of(sell), 9001, 527'200'000, 501)));
        const auto buy = expect_message(server, "NewOrderSingle");
        server.send_bytes(joined(accept_new(buy, 9002), fill(cl_ord_id_of(buy), 9002, 527'700'000, 502)));
        const auto miss = expect_message(server, "NewOrderSingle");
        server.send_bytes(joined(accept_new(miss, 9003), cancelled(cl_ord_id_of(miss), 9003)));
        answer_terminate(server);
    });
    const auto& result = script.result();
    require(result.passed, "round trip must pass: " + result.detail);
    require(result.sold_qty == 1 && result.bought_qty == 1 && result.net_position == 0, "the position must be flat");
}

void surprise_stops_the_script_and_cleans_up() {
    Harness harness;
    TwimeLiveOrderScript script(make_config("new R sell 5600 day expect=rejected\n"
                                            "new A buy 5200 day expect=accepted\n"),
                                *harness.runner, harness.clock);
    run_case(harness, script, [](moex::test::LocalTcpServer& server) {
        establish(server);
        // The exchange accepts what the script expected it to refuse.
        server.send_bytes(accept_new(expect_message(server, "NewOrderSingle"), 9001));
        const auto cancel = expect_message(server, "OrderCancelRequest");
        require(find_field(cancel, "OrderID")->value.signed_value == 9001, "the clean-up must cancel the order");
        server.send_bytes(cancelled(cl_ord_id_of(cancel), 9001));
        answer_terminate(server);
    });
    const auto& result = script.result();
    require(!result.passed, "an unexpected acceptance must fail the script");
    require(result.steps[0].outcome == TwimeScriptStepOutcome::Unexpected, "step 1 unexpected");
    require(result.steps[1].outcome == TwimeScriptStepOutcome::NotRun, "step 2 must not run");
    require(result.cleanup_cancels_sent == 1 && result.cleanup_cancels_confirmed == 1, "one clean-up cancel");
    require(result.orders_possibly_resting.empty(), "nothing rests after the clean-up");
}

void incomplete_ioc_never_sends_offset_or_cancel() {
    Harness harness;
    auto config = make_config("new B buy 5100 ioc expect=filled\nnew S sell 5099 ioc expect=filled\n");
    config.settle_timeout_ms = 250;
    TwimeLiveOrderScript script(config, *harness.runner, harness.clock);
    run_case(harness, script, [](moex::test::LocalTcpServer& server) {
        establish(server);
        server.send_bytes(accept_new(expect_message(server, "NewOrderSingle"), 9001));
        answer_terminate(server);
    });
    require(!script.result().passed && script.result().outcome_unknown &&
                script.order_flow()->counters().requests_sent == 1,
            "an IOC without a terminal report cannot trigger a sell or cleanup cancel");
}

void missed_ioc_never_sends_offset() {
    Harness harness;
    TwimeLiveOrderScript script(make_config("new B buy 5100 ioc expect=filled\n"
                                            "new S sell 5099 ioc expect=filled\n"),
                                *harness.runner, harness.clock);
    run_case(harness, script, [](moex::test::LocalTcpServer& server) {
        establish(server);
        const auto buy = expect_message(server, "NewOrderSingle");
        server.send_bytes(joined(accept_new(buy, 9001), cancelled(cl_ord_id_of(buy), 9001)));
        answer_terminate(server);
    });
    require(!script.result().passed && script.result().net_position == 0 &&
                script.order_flow()->counters().requests_sent == 1,
            "a missed opening IOC cannot justify a sell");
}

void a_cancel_is_never_repeated_in_cleanup() {
    for (const bool mass : {false, true}) {
        for (const bool reject : {true, false}) {
            Harness harness;
            auto config = make_config(mass ? "new A buy 5200 day expect=accepted\nmass-cancel expect=mass-cancelled:1\n"
                                           : "new A buy 5200 day expect=accepted\ncancel A expect=cancelled\n");
            config.response_timeout_ms = 250;
            TwimeLiveOrderScript script(config, *harness.runner, harness.clock);
            run_case(harness, script, [=](moex::test::LocalTcpServer& server) {
                establish(server);
                server.send_bytes(accept_new(expect_message(server, "NewOrderSingle"), 9001));
                const auto cancel = expect_message(server, mass ? "OrderMassCancelRequest" : "OrderCancelRequest");
                if (reject) {
                    server.send_bytes(encode_bytes(make_message(
                        "BusinessMessageReject", {{"ClOrdID", TwimeFieldValue::unsigned_integer(cl_ord_id_of(cancel))},
                                                  {"OrdRejReason", TwimeFieldValue::signed_integer(31)}})));
                }
                answer_terminate(server);
            });
            const auto& result = script.result();
            require(!result.passed && result.outcome_unknown == !reject, "retain the failed cancel outcome");
            require(result.cleanup_cancels_sent == 0 && script.order_flow()->counters().requests_sent == 2,
                    "a cancel cannot be repeated by cleanup");
            require(result.orders_possibly_resting.size() == 1, "preserve the unresolved order for reconciliation");
        }
    }
}

void expected_rejection_passes() {
    Harness harness;
    TwimeLiveOrderScript script(make_config("new R buy 5200 day account=ZZ99999 expect=rejected\n"), *harness.runner,
                                harness.clock);
    run_case(harness, script, [](moex::test::LocalTcpServer& server) {
        establish(server);
        const auto order = expect_message(server, "NewOrderSingle");
        require(find_field(order, "Account")->value.string_view() == "ZZ99999", "the override account must be sent");
        server.send_bytes(encode_bytes(
            make_message("BusinessMessageReject", {{"ClOrdID", TwimeFieldValue::unsigned_integer(cl_ord_id_of(order))},
                                                   {"OrdRejReason", TwimeFieldValue::signed_integer(31)}})));
        answer_terminate(server);
    });
    const auto& result = script.result();
    require(result.passed, "an expected rejection must pass: " + result.detail);
    require(result.steps[0].observed.find("31") != std::string::npos, "the reason must be reported");
}

// MOEX refuses a FOK it cannot fill completely with reason 4103 (seen on TEST T1, 10 Dec); that is "not filled".
void fok_refusal_4103_counts_as_not_filled() {
    for (const auto& [expect, should_pass] :
         {std::pair{"not-filled", true}, std::pair{"rejected", true}, std::pair{"filled", false}}) {
        Harness harness;
        TwimeLiveOrderScript script(make_config("new F buy 5200 fok expect=" + std::string(expect) + "\n"),
                                    *harness.runner, harness.clock);
        run_case(harness, script, [](moex::test::LocalTcpServer& server) {
            establish(server);
            const auto order = expect_message(server, "NewOrderSingle");
            server.send_bytes(encode_bytes(make_message(
                "BusinessMessageReject", {{"ClOrdID", TwimeFieldValue::unsigned_integer(cl_ord_id_of(order))},
                                          {"OrdRejReason", TwimeFieldValue::signed_integer(4103)}})));
            answer_terminate(server);
        });
        require(script.result().passed == should_pass,
                std::string("FOK refused with 4103, expect=") + expect + ": " + script.result().detail);
    }
}

void unanswered_request_is_not_repeated() {
    Harness harness;
    auto config = make_config("new A buy 5200 day expect=accepted\nnew B buy 5190 day expect=accepted\n");
    config.response_timeout_ms = 200;
    TwimeLiveOrderScript script(config, *harness.runner, harness.clock);
    run_case(harness, script, [](moex::test::LocalTcpServer& server) {
        establish(server);
        static_cast<void>(expect_message(server, "NewOrderSingle"));
        // No answer: the script must neither repeat it nor go on to the next order.
        answer_terminate(server);
    });
    const auto& result = script.result();
    require(!result.passed && result.outcome_unknown, "an unanswered order leaves the outcome unknown");
    require(result.steps[0].outcome == TwimeScriptStepOutcome::Unknown, "step 1 unknown");
    require(script.order_flow()->counters().requests_sent == 1, "nothing else is sent");
}

void new_verbs_parse() {
    const auto good = twime_parse_order_script("new G buy 5200 gtd:2026-12-10 expect=accepted\n"
                                               "cancel-id 1234567 expect=cancelled\n"
                                               "disconnect\n");
    require(good.error.empty() && good.steps.size() == 3, "new verbs must parse: " + good.error);
    require(good.steps[0].time_in_force == TwimeOrderTimeInForce::GTD, "gtd mismatch");
    // 2026-12-10 00:00 UTC
    require(good.steps[0].expire_date_ns == 1'796'860'800ULL * 1'000'000'000ULL, "expiry mismatch");
    require(good.steps[1].action == TwimeScriptAction::CancelId && good.steps[1].order_id == 1234567,
            "cancel-id mismatch");
    require(good.steps[2].action == TwimeScriptAction::Disconnect, "disconnect mismatch");

    const char* bad[] = {
        "disconnect\nnew A buy 5200 day expect=accepted\n", // disconnect not last
        "disconnect expect=cancelled\n",                    // disconnect takes nothing
        "new G buy 5200 gtd:2026-13-01 expect=accepted\n",  // no such month
        "new G buy 5200 gtd:2026-02-30 expect=accepted\n",  // no such day
        "new G buy 5200 gtd:20261210 expect=accepted\n",    // wrong form
        "cancel-id 0 expect=cancelled\n",                   // no order id
        "cancel-id 12x expect=cancelled\n",                 // not a number
        "cancel-id 5 expect=accepted\n",                    // does not fit a cancel
    };
    for (const auto* text : bad) {
        require(!twime_parse_order_script(text).error.empty(), std::string("must refuse: ") + text);
    }
}

void extended_verbs_parse() {
    const auto good = twime_parse_order_script("new A buy 5200 day qty=2 flags=nocheck expect=accepted\n"
                                               "replace A 5190 qty=1 flags=ncc expect=replaced\n"
                                               "cancel A flags=nocheck+ncc expect=rejected\n"
                                               "new I buy 5200 day qty=2 display=1 expect=accepted\n"
                                               "new X buy 5200 ioc qty=2 display=1 iceberg=x expect=not-filled\n"
                                               "cancel-id 77 iceberg=yes flags=ncc expect=cancelled\n"
                                               "mass-cancel all-futures expect=mass-cancelled\n"
                                               "mass-cancel all-options expect=mass-cancelled:0\n"
                                               "mass-cancel-by-limit expect=rejected\n");
    require(good.error.empty() && good.steps.size() == 9, "extended verbs must parse: " + good.error);
    require(good.steps[0].client_flags == kTwimeClientFlagDontCheckLimits, "nocheck flag mismatch");
    require(good.steps[1].replace_quantity == 1 && good.steps[1].client_flags == kTwimeClientFlagNccRequest,
            "replace qty/flags mismatch");
    require(good.steps[2].client_flags == 3, "both flags mismatch");
    require(good.steps[3].display_qty == 1 && !good.steps[3].iceberg_extended, "iceberg mismatch");
    require(good.steps[4].display_qty == 1 && good.steps[4].iceberg_extended, "iceberg x mismatch");
    require(good.steps[5].display_qty != 0 && good.steps[5].client_flags == kTwimeClientFlagNccRequest,
            "cancel-id iceberg mismatch");
    require(good.steps[6].mass_all_types == kTwimeSecurityTypeFuture, "all-futures mismatch");
    require(good.steps[7].mass_all_types == kTwimeSecurityTypeOption && good.steps[7].expect_affected == 0,
            "all-options mismatch");
    require(good.steps[8].action == TwimeScriptAction::MassCancelByLimit, "mass-cancel-by-limit mismatch");

    const char* bad[] = {
        "new A buy 5200 day flags=other expect=accepted\n",                // unknown flag
        "new A buy 5200 day display=2 expect=accepted\n",                  // shown part above the quantity
        "new A buy 5200 day qty=2 variance=1 expect=accepted\n",           // variance without display
        "new A buy 5200 day qty=2 display=1 variance=1 expect=accepted\n", // variance not below display
        "new A buy 5200 ioc qty=2 display=1 expect=not-filled\n",          // plain iceberg cannot be IOC
        "mass-cancel everything expect=mass-cancelled\n",                  // unknown scope
        "mass-cancel-by-limit all expect=mass-cancelled\n",                // takes no values
        "mass-cancel-by-limit expect=cancelled\n",                         // does not fit
        "mass-cancel flags=ncc expect=mass-cancelled\n",                   // flags do not apply
    };
    for (const auto* text : bad) {
        require(!twime_parse_order_script(text).error.empty(), std::string("must refuse: ") + text);
    }
}

void boc_and_multileg_mass_cancel_parse() {
    const auto good = twime_parse_order_script("new B buy 5200 boc expect=accepted\n"
                                               "new C buy 5200 boc expect=not-filled\n"
                                               "new X buy 5200 boc qty=2 display=1 iceberg=x expect=accepted\n"
                                               "mass-cancel all-multilegs expect=mass-cancelled:0\n");
    require(good.error.empty(), "boc and all-multilegs must parse: " + good.error);
    require(good.steps[0].time_in_force == TwimeOrderTimeInForce::BOC, "boc mismatch");
    require(good.steps[2].iceberg_extended, "BOC iceberg must use the extended form");
    require(good.steps[3].mass_all_types == kTwimeSecurityTypeMultileg, "multileg mask mismatch");
    // The plain iceberg message has no TimeInForce, so it cannot carry BOC.
    require(!twime_parse_order_script("new X buy 5200 boc qty=2 display=1 expect=accepted\n").error.empty(),
            "a plain BOC iceberg must be refused");
    require(!twime_parse_order_script("mass-cancel all-spreads expect=mass-cancelled\n").error.empty(),
            "an unknown mass-cancel scope must be refused");
}

void wait_keeps_the_order_resting_then_cancels() {
    Harness harness;
    TwimeLiveOrderScript script(make_config("new A buy 5200 day expect=accepted\n"
                                            "wait 1\n"
                                            "cancel A expect=cancelled\n"),
                                *harness.runner, harness.clock);
    std::uint64_t accepted_at_ms = 0;
    std::uint64_t cancel_at_ms = 0;
    run_case(harness, script, [&](moex::test::LocalTcpServer& server) {
        establish(server);
        const auto order = expect_message(server, "NewOrderSingle");
        server.send_bytes(accept_new(order, 9001));
        accepted_at_ms = harness.clock.now_ms();
        const auto cancel = expect_message(server, "OrderCancelRequest");
        cancel_at_ms = harness.clock.now_ms();
        server.send_bytes(cancelled(cl_ord_id_of(cancel), 9001));
        answer_terminate(server);
    });
    const auto& result = script.result();
    require(result.passed, "wait script must pass: " + result.detail);
    require(result.steps[1].observed == "waited 1 s", "wait must be reported: " + result.steps[1].observed);
    require(cancel_at_ms >= accepted_at_ms + 1000, "the cancel must come after the wait");
    require(script.order_flow()->counters().requests_sent == 2, "the wait sends nothing");
    for (const auto* bad : {"wait\n", "wait 0\n", "wait 121\n", "wait 5 expect=accepted\n", "wait 1.5\n"}) {
        require(!twime_parse_order_script(bad).error.empty(), std::string("must refuse: ") + bad);
    }
}

void cancel_by_order_id_then_disconnect() {
    Harness harness;
    TwimeLiveOrderScript script(make_config("cancel-id 7001 expect=cancelled\n"
                                            "new K buy 5200 gtd:2026-12-10 expect=accepted\n"
                                            "disconnect\n"),
                                *harness.runner, harness.clock);
    run_case(harness, script, [](moex::test::LocalTcpServer& server) {
        establish(server);
        const auto cancel = expect_message(server, "OrderCancelRequest");
        require(find_field(cancel, "OrderID")->value.signed_value == 7001, "cancel-id must name the order");
        server.send_bytes(cancelled(cl_ord_id_of(cancel), 7001));
        const auto order = expect_message(server, "NewOrderSingle");
        require(find_field(order, "TimeInForce")->value.unsigned_value == 6, "a GTD order must say so");
        require(find_field(order, "ExpireDate")->value.unsigned_value == 1'796'860'800ULL * 1'000'000'000ULL,
                "the expiry must be sent");
        server.send_bytes(accept_new(order, 9001));
        // The script closes the connection: no Terminate, no clean-up cancel, only heartbeats before the close.
        std::vector<std::byte> rest;
        const auto deadline = std::chrono::steady_clock::now() + kServerTimeout;
        while (true) {
            require(std::chrono::steady_clock::now() < deadline, "the script must drop the connection");
            const auto asked = std::chrono::steady_clock::now();
            const auto chunk = server.receive_up_to(4096, std::chrono::milliseconds(200));
            if (chunk.empty() && std::chrono::steady_clock::now() - asked < std::chrono::milliseconds(150)) {
                break; // end of stream
            }
            rest.insert(rest.end(), chunk.begin(), chunk.end());
        }
        std::size_t offset = 0;
        while (offset + 8 <= rest.size()) {
            const auto block_length = static_cast<std::size_t>(std::to_integer<std::uint8_t>(rest[offset])) |
                                      (static_cast<std::size_t>(std::to_integer<std::uint8_t>(rest[offset + 1])) << 8U);
            const std::vector<std::byte> frame(rest.begin() + static_cast<std::ptrdiff_t>(offset),
                                               rest.begin() + static_cast<std::ptrdiff_t>(offset + 8 + block_length));
            const auto decoded = decode_bytes(frame);
            require(decoded.metadata->name == "Sequence",
                    "nothing but heartbeats before the drop, got " + std::string(decoded.metadata->name));
            offset += 8 + block_length;
        }
    });
    const auto& result = script.result();
    require(result.passed && result.disconnected, "the disconnect script must pass: " + result.detail);
    require(result.cleanup_cancels_sent == 0, "a disconnect leaves the orders as they are");
    require(script.order_flow()->counters().requests_sent == 2, "two requests only");
}

void quantity_above_limit_is_refused() {
    Harness harness;
    TwimeLiveOrderScript script(make_config("new A buy 5200 day qty=2 expect=accepted\n"), *harness.runner,
                                harness.clock);
    require(!script.start(), "two lots must be refused when the limit is one");
    require(script.result().detail.find("quantity") != std::string::npos, "the refusal must say why");
}

} // namespace

int main() {
    try {
        scripts_parse_and_refuse_mistakes();
        new_verbs_parse();
        extended_verbs_parse();
        cancel_by_order_id_then_disconnect();
        quantity_above_limit_is_refused();
        replace_moves_the_label_to_the_new_order();
        mass_cancel_covers_both_orders();
        ioc_round_trip_ends_flat();
        surprise_stops_the_script_and_cleans_up();
        a_cancel_is_never_repeated_in_cleanup();
        missed_ioc_never_sends_offset();
        incomplete_ioc_never_sends_offset_or_cancel();
        expected_rejection_passes();
        fok_refusal_4103_counts_as_not_filled();
        boc_and_multileg_mass_cancel_parse();
        wait_keeps_the_order_resting_then_cancels();
        unanswered_request_is_not_repeated();
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
    return 0;
}
