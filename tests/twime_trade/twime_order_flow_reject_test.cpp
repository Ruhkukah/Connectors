#include "twime_order_flow_test_support.hpp"

#include <iostream>

int main() {
    try {
        using namespace moex::twime_trade;
        using namespace moex::twime_trade::test;

        {
            OrderFlowFixture fx;

            const auto first = fx.flow.submit_new_order(fx.buy());
            fx.inject_unsequenced(
                make_message("BusinessMessageReject", {{"ClOrdID", TwimeFieldValue::unsigned_integer(first.cl_ord_id)},
                                                       {"OrdRejReason", TwimeFieldValue::signed_integer(-12)}}));
            const auto* rejected = fx.flow.find_request(first.cl_ord_id);
            require(rejected->state == TwimeOrderRequestState::RejectedBusiness && rejected->reject_code == -12,
                    "business reject must close the request with its reason");
            require(fx.flow.pending_request_count() == 0, "rejected request must not stay pending");

            const auto second = fx.flow.submit_new_order(fx.buy());
            fx.inject_unsequenced(make_message(
                "SessionReject", {{"ClOrdID", TwimeFieldValue::unsigned_integer(second.cl_ord_id)},
                                  {"SessionRejectReason", TwimeFieldValue::enum_name("ClOrdIdIsNotUnique")}}));
            require(fx.flow.find_request(second.cl_ord_id)->state == TwimeOrderRequestState::RejectedSession &&
                        fx.flow.find_request(second.cl_ord_id)->reject_code == 101,
                    "session reject must close the request with its reason");

            // A second reject for an already closed request changes nothing.
            fx.inject_unsequenced(make_message("BusinessMessageReject",
                                               {{"ClOrdID", TwimeFieldValue::unsigned_integer(first.cl_ord_id)}}));
            require(fx.flow.counters().unmatched_responses == 1 && fx.flow.counters().requests_rejected == 2,
                    "repeated reject must be counted as unmatched only");

            // FloodReject closes the request and blocks every submit until the penalty has elapsed.
            const auto third = fx.flow.submit_new_order(fx.buy());
            fx.inject_unsequenced(
                make_message("FloodReject", {{"ClOrdID", TwimeFieldValue::unsigned_integer(third.cl_ord_id)},
                                             {"PenaltyRemain", TwimeFieldValue::unsigned_integer(1'500'000)}}));
            require(fx.flow.find_request(third.cl_ord_id)->state == TwimeOrderRequestState::RejectedFlood,
                    "flood reject must close the request");
            require(fx.flow.flood_penalty_until_ms() == fx.clock.now_ms() + 1500, "flood penalty deadline mismatch");
            require(fx.flow.submit_new_order(fx.buy()).status == TwimeOrderSubmitStatus::FloodPenaltyActive,
                    "new order must be refused during the flood penalty");
            require(fx.flow.submit_mass_cancel({}).status == TwimeOrderSubmitStatus::FloodPenaltyActive,
                    "mass cancel must be refused during the flood penalty");
            fx.clock.advance(1499);
            require(fx.flow.submit_new_order(fx.buy()).status == TwimeOrderSubmitStatus::FloodPenaltyActive,
                    "penalty must hold until its last millisecond");
            fx.clock.advance(1);
            require(fx.flow.submit_new_order(fx.buy()).sent(), "orders must flow again after the penalty");
            require(has_event(fx.flow.drain_events(), TwimeOrderFlowEventType::FloodPenaltyStarted),
                    "flood penalty event missing");
            require_state(fx.session.state(), TwimeSessionState::Active, "rejects must not disturb the session");
        }

        {
            // The local trading rate limit refuses the order without faulting the session or burning a ClOrdID.
            TwimeSessionConfig session_config;
            session_config.max_trading_messages_per_window = 2;
            OrderFlowFixture fx(session_config);

            require(fx.flow.submit_new_order(fx.buy()).sent() && fx.flow.submit_new_order(fx.buy()).sent(),
                    "orders inside the rate limit must be sent");
            const auto limited = fx.flow.submit_new_order(fx.buy());
            require(limited.status == TwimeOrderSubmitStatus::RateLimited && limited.cl_ord_id == 0 &&
                        limited.retry_after_ms > 0,
                    "third order in the window must be rate limited with a retry hint");
            require_state(fx.session.state(), TwimeSessionState::Active, "local rate limit must not fault the session");
            require(fx.flow.next_cl_ord_id() == 3 && fx.flow.pending_request_count() == 2 &&
                        fx.transport.outbound_frames().size() == 2,
                    "rate-limited order must leave no trace");
            require(fx.session.sequence_state().next_outbound_seq() == 3,
                    "rate-limited order must not consume an outbound sequence number");

            fx.clock.advance(limited.retry_after_ms);
            const auto retried = fx.flow.submit_new_order(fx.buy());
            require(retried.sent() && retried.cl_ord_id == 3, "order must be sent after the window with ClOrdID 3");
        }

        {
            // The pending-request cap applies to orders and replaces but never to cancels.
            OrderFlowFixture fx({}, {.max_pending_requests = 1});
            fx.accept_new_order(9001);
            require(fx.flow.submit_new_order(fx.buy()).sent(), "order within the cap must be sent");
            require(fx.flow.submit_new_order(fx.buy()).status == TwimeOrderSubmitStatus::TooManyPendingRequests,
                    "order beyond the cap must be refused");
            require(fx.flow.submit_cancel({.order_id = 9001, .security_id = 347990, .account = "TST0001"}).sent(),
                    "cancel must not be blocked by the pending-request cap");
        }
        {
            // With certification logging off the flow behaves the same and no text is produced per message.
            TwimeSessionConfig session_config;
            session_config.cert_log_enabled = false;
            OrderFlowFixture fx(session_config);
            fx.accept_new_order(9001);
            require(fx.flow.find_order(9001) != nullptr &&
                        fx.flow.find_order(9001)->state == TwimeTrackedOrderState::Active,
                    "order flow must work with certification logging disabled");
            require(fx.session.cert_log_lines().empty(), "no certification log lines must be produced when disabled");
            require(fx.session.outbound_journal().last_n(1).front().cert_log_line.empty() &&
                        !fx.session.outbound_journal().last_n(1).front().bytes.empty(),
                    "journal must keep the bytes but no text when logging is disabled");
        }
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
    return 0;
}
