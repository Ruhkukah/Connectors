#include "twime_order_flow_test_support.hpp"

#include <iostream>

int main() {
    try {
        using namespace moex::twime_trade;
        using namespace moex::twime_trade::test;

        {
            // Unexpected disconnect with a request in flight: the outcome is unknown, never "rejected".
            OrderFlowFixture fx;
            const auto submitted = fx.flow.submit_new_order(fx.buy());
            fx.transport.script_peer_close();
            fx.session.poll_transport();
            require_state(fx.session.state(), TwimeSessionState::Faulted, "peer close must fault the session");
            require(fx.flow.find_request(submitted.cl_ord_id)->state == TwimeOrderRequestState::Uncertain,
                    "in-flight request must become Uncertain on disconnect");
            require(fx.flow.pending_request_count() == 0 && fx.flow.uncertain_request_count() == 1,
                    "request must move from pending to uncertain");
            require(has_event(fx.flow.drain_events(), TwimeOrderFlowEventType::RequestUncertain),
                    "RequestUncertain event missing");
        }

        OrderFlowFixture fx;
        fx.accept_new_order(9001);
        const auto in_flight = fx.flow.submit_new_order(fx.buy());
        const auto in_flight_replace = fx.flow.submit_replace({.order_id = 9001,
                                                               .security_id = 347990,
                                                               .price_mantissa = 10'100'000,
                                                               .quantity = 5,
                                                               .account = "TST0001"});
        require(in_flight.sent() && in_flight_replace.sent(), "requests must be sent before the session ends");

        // Clean termination before the replies arrive.
        fx.session.apply_command({TwimeSessionCommandType::SendTerminate});
        fx.inject_unsequenced(make_message("Terminate", {}));
        require_state(fx.session.state(), TwimeSessionState::Terminated, "session must terminate");
        require(fx.flow.uncertain_request_count() == 2, "both in-flight requests must be Uncertain");

        // Next session: the acknowledgement points at the same inbound position, so nothing was missed yet.
        fx.clock.advance(2000);
        fx.establish(fx.next_inbound_seq);

        require(fx.flow.submit_new_order(fx.buy()).status == TwimeOrderSubmitStatus::UncertainOutcomeBlocksNewOrders,
                "new orders must be blocked while an outcome is unknown");
        require(fx.flow.submit_replace({.order_id = 9001,
                                        .security_id = 347990,
                                        .price_mantissa = 10'100'000,
                                        .quantity = 5,
                                        .account = "TST0001"})
                        .status == TwimeOrderSubmitStatus::UncertainOutcomeBlocksNewOrders,
                "replaces must be blocked while an outcome is unknown");

        // A cancel is still allowed, and may supersede the replace whose outcome is unknown.
        const auto cancel = fx.flow.submit_cancel({.order_id = 9001, .security_id = 347990, .account = "TST0001"});
        require(cancel.sent(), "cancel must be allowed while outcomes are unknown");
        require(fx.flow.find_order(9001)->busy_cl_ord_id == cancel.cl_ord_id, "cancel must own the order now");

        // The exchange did apply the new order: its late response resolves the uncertainty.
        fx.inject(
            make_message("NewOrderSingleResponse", {{"ClOrdID", TwimeFieldValue::unsigned_integer(in_flight.cl_ord_id)},
                                                    {"OrderID", TwimeFieldValue::signed_integer(9002)}}));
        require(fx.flow.find_request(in_flight.cl_ord_id)->state == TwimeOrderRequestState::Accepted,
                "late response must resolve the uncertain request");
        require(fx.flow.find_order(9002) != nullptr && fx.flow.uncertain_request_count() == 1,
                "late response must create the order and leave one uncertain request");
        require(fx.flow.counters().unmatched_responses == 0, "late response must match its request");

        // The replace is declared not applied by the operator; only Uncertain requests can be resolved this way.
        require(!fx.flow.resolve_uncertain_as_not_applied(cancel.cl_ord_id),
                "a pending request must not be resolvable by the operator");
        require(!fx.flow.resolve_uncertain_as_not_applied(424242), "an unknown request must not be resolvable");
        require(fx.flow.resolve_uncertain_as_not_applied(in_flight_replace.cl_ord_id),
                "uncertain request must be resolvable by the operator");
        require(fx.flow.find_request(in_flight_replace.cl_ord_id)->state == TwimeOrderRequestState::ResolvedNotApplied,
                "resolved request state mismatch");
        require(fx.flow.find_order(9001)->busy_cl_ord_id == cancel.cl_ord_id,
                "resolving the superseded replace must not release the newer cancel");
        require(fx.flow.uncertain_request_count() == 0, "no uncertain request must remain");
        require(fx.flow.submit_new_order(fx.buy()).sent(), "new orders must flow once every outcome is known");

        {
            // With the block disabled the layer still reports Uncertain but accepts new orders.
            OrderFlowFixture open({}, {.block_new_orders_while_uncertain = false});
            const auto first = open.flow.submit_new_order(open.buy());
            open.session.apply_command({TwimeSessionCommandType::SendTerminate});
            open.inject_unsequenced(make_message("Terminate", {}));
            open.clock.advance(2000);
            open.establish(open.next_inbound_seq);
            require(open.flow.find_request(first.cl_ord_id)->state == TwimeOrderRequestState::Uncertain,
                    "request must still be Uncertain");
            require(open.flow.submit_new_order(open.buy()).sent(), "block can be disabled by configuration");
        }
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
    return 0;
}
