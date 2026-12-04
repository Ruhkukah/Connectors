#include "twime_order_flow_test_support.hpp"

#include <iostream>

int main() {
    try {
        using namespace moex::twime_trade;
        using namespace moex::twime_trade::test;

        OrderFlowFixture fx;

        // Locally invalid orders are refused without consuming a ClOrdID or touching the wire.
        auto invalid = fx.buy();
        invalid.quantity = 0;
        require(fx.flow.submit_new_order(invalid).status == TwimeOrderSubmitStatus::InvalidParameters,
                "zero quantity must be refused");
        invalid = fx.buy();
        invalid.account = "TOOLONG8";
        require(fx.flow.submit_new_order(invalid).status == TwimeOrderSubmitStatus::InvalidParameters,
                "over-long account must be refused");
        invalid = fx.buy();
        invalid.time_in_force = TwimeOrderTimeInForce::GTD;
        require(fx.flow.submit_new_order(invalid).status == TwimeOrderSubmitStatus::InvalidParameters,
                "GTD without an expiry must be refused");
        invalid = fx.buy();
        invalid.expire_date_ns = 1;
        require(fx.flow.submit_new_order(invalid).status == TwimeOrderSubmitStatus::InvalidParameters,
                "an expiry on a non-GTD order must be refused");
        require(fx.flow.next_cl_ord_id() == 1 && fx.transport.outbound_frames().empty(),
                "refused orders must not consume a ClOrdID or send bytes");

        const auto submitted = fx.flow.submit_new_order(fx.buy());
        require(submitted.sent() && submitted.cl_ord_id == 1, "first order must be sent with ClOrdID 1");
        require(submitted.sequence_number == 1, "first application message must use outbound sequence 1");
        require(fx.session.sequence_state().next_outbound_seq() == 2, "outbound sequence must advance");

        const auto wire = fx.last_outbound();
        require(wire.header.template_id == 6000, "NewOrderSingle template id mismatch");
        require(find_field(wire, "ClOrdID")->value.unsigned_value == 1, "ClOrdID on the wire mismatch");
        require(find_field(wire, "SecurityID")->value.signed_value == 347990, "SecurityID on the wire mismatch");
        require(find_field(wire, "Price")->value.decimal5.mantissa == 10'150'000, "Price on the wire mismatch");
        require(find_field(wire, "OrderQty")->value.unsigned_value == 5, "OrderQty on the wire mismatch");
        require(find_field(wire, "Side")->value.unsigned_value == 1, "Side on the wire mismatch");
        require(find_field(wire, "TimeInForce")->value.unsigned_value == 0, "TimeInForce on the wire mismatch");
        require(find_field(wire, "ExpireDate")->value.unsigned_value == moex::twime_sbe::kTwimeTimestampNull,
                "a Day order must carry a null ExpireDate");
        require(find_field(wire, "Account")->value.string_view() == "TST0001", "Account on the wire mismatch");

        const auto* request = fx.flow.find_request(1);
        require(request != nullptr && request->state == TwimeOrderRequestState::PendingAck,
                "request must await its response");
        require(fx.flow.pending_request_count() == 1, "one request must be pending");

        fx.inject(make_message("NewOrderSingleResponse", {{"ClOrdID", TwimeFieldValue::unsigned_integer(1)},
                                                          {"OrderID", TwimeFieldValue::signed_integer(9001)},
                                                          {"Price", TwimeFieldValue::decimal(10'150'000)},
                                                          {"OrderQty", TwimeFieldValue::unsigned_integer(5)}}));
        require(request->state == TwimeOrderRequestState::Accepted && request->result_order_id == 9001,
                "request must be accepted with the exchange order id");
        require(fx.flow.pending_request_count() == 0, "no request must remain pending");
        const auto* order = fx.flow.find_order(9001);
        require(order != nullptr && order->state == TwimeTrackedOrderState::Active && order->leaves_qty == 5,
                "accepted order must be tracked as Active");
        require(order->side == TwimeOrderSide::Buy && order->cl_ord_id == 1, "tracked order identity mismatch");

        fx.inject(make_message("ExecutionSingleReport", {{"ClOrdID", TwimeFieldValue::unsigned_integer(1)},
                                                         {"OrderID", TwimeFieldValue::signed_integer(9001)},
                                                         {"TrdMatchID", TwimeFieldValue::signed_integer(70001)},
                                                         {"LastQty", TwimeFieldValue::unsigned_integer(2)},
                                                         {"OrderQty", TwimeFieldValue::unsigned_integer(3)}}));
        require(order->state == TwimeTrackedOrderState::PartiallyFilled && order->filled_qty == 2 &&
                    order->leaves_qty == 3,
                "partial fill must leave the order PartiallyFilled");

        fx.inject(make_message("ExecutionSingleReport", {{"ClOrdID", TwimeFieldValue::unsigned_integer(1)},
                                                         {"OrderID", TwimeFieldValue::signed_integer(9001)},
                                                         {"TrdMatchID", TwimeFieldValue::signed_integer(70002)},
                                                         {"LastQty", TwimeFieldValue::unsigned_integer(3)},
                                                         {"OrderQty", TwimeFieldValue::unsigned_integer(0)}}));
        require(order->state == TwimeTrackedOrderState::Filled && order->filled_qty == 5 && order->leaves_qty == 0,
                "final fill must leave the order Filled");
        require(fx.flow.counters().executions == 2, "two executions must be counted");

        const auto events = fx.flow.drain_events();
        require(has_event(events, TwimeOrderFlowEventType::RequestSent) &&
                    has_event(events, TwimeOrderFlowEventType::OrderAccepted) &&
                    has_event(events, TwimeOrderFlowEventType::OrderExecution),
                "order flow events missing");
        require(fx.flow.drain_events().empty(), "drain_events must clear the queue");

        // A filled order cannot be cancelled or replaced locally.
        require(fx.flow.submit_cancel({.order_id = 9001, .security_id = 347990, .account = "TST0001"}).status ==
                    TwimeOrderSubmitStatus::OrderNotActive,
                "cancel of a filled order must be refused");

        // A response for a ClOrdID this instance never sent is tracked but flagged.
        fx.inject(make_message("NewOrderSingleResponse", {{"ClOrdID", TwimeFieldValue::unsigned_integer(777)},
                                                          {"OrderID", TwimeFieldValue::signed_integer(9002)}}));
        require(fx.flow.counters().unmatched_responses == 1 && fx.flow.find_order(9002) != nullptr,
                "foreign response must be tracked and counted as unmatched");

        // Orders are refused once the session is no longer Active.
        fx.session.apply_command({TwimeSessionCommandType::SendTerminate});
        require(fx.flow.submit_new_order(fx.buy()).status == TwimeOrderSubmitStatus::SessionNotActive,
                "orders must be refused while Terminating");
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
    return 0;
}
