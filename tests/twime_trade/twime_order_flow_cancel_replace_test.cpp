#include "twime_order_flow_test_support.hpp"

#include <iostream>

int main() {
    try {
        using namespace moex::twime_trade;
        using namespace moex::twime_trade::test;

        OrderFlowFixture fx;
        fx.accept_new_order(9001);
        static_cast<void>(fx.transport.drain_outbound());

        const TwimeReplaceOrderParams replace_params{
            .order_id = 9001,
            .security_id = 347990,
            .price_mantissa = 10'200'000,
            .quantity = 4,
            .mode = TwimeOrderReplaceMode::ChangeOrderQty,
            .account = "TST0001",
        };
        const auto replace = fx.flow.submit_replace(replace_params);
        require(replace.sent() && replace.cl_ord_id == 2, "replace must be sent with the next ClOrdID");
        const auto replace_wire = fx.last_outbound();
        require(replace_wire.header.template_id == 6007, "OrderReplaceRequest template id mismatch");
        require(find_field(replace_wire, "OrderID")->value.signed_value == 9001, "replace OrderID mismatch");
        require(find_field(replace_wire, "Mode")->value.unsigned_value == 1, "replace Mode mismatch");
        require(fx.flow.find_order(9001)->busy_cl_ord_id == 2, "order must be busy while the replace is pending");

        // One in-flight change per order: a second replace or a cancel waits for the first reply.
        require(fx.flow.submit_replace(replace_params).status == TwimeOrderSubmitStatus::OrderBusy,
                "second replace on a busy order must be refused");
        require(fx.flow.submit_cancel({.order_id = 9001, .security_id = 347990, .account = "TST0001"}).status ==
                    TwimeOrderSubmitStatus::OrderBusy,
                "cancel on an order with a pending replace must be refused");
        require(fx.flow.next_cl_ord_id() == 3, "refused requests must not consume a ClOrdID");

        fx.inject(make_message("OrderReplaceResponse", {{"ClOrdID", TwimeFieldValue::unsigned_integer(2)},
                                                        {"OrderID", TwimeFieldValue::signed_integer(8002)},
                                                        {"PrevOrderID", TwimeFieldValue::signed_integer(8001)}}));
        require(fx.flow.find_request(2)->state == TwimeOrderRequestState::PendingAck &&
                    fx.flow.find_order(9001)->busy_cl_ord_id == 2,
                "a replacement of a different order must not settle this request");

        fx.inject(make_message("OrderReplaceResponse", {{"ClOrdID", TwimeFieldValue::unsigned_integer(2)},
                                                        {"OrderID", TwimeFieldValue::signed_integer(9002)},
                                                        {"PrevOrderID", TwimeFieldValue::signed_integer(9001)},
                                                        {"Price", TwimeFieldValue::decimal(10'200'000)},
                                                        {"OrderQty", TwimeFieldValue::unsigned_integer(4)}}));
        const auto* previous = fx.flow.find_order(9001);
        const auto* replaced = fx.flow.find_order(9002);
        require(previous->state == TwimeTrackedOrderState::Replaced && previous->busy_cl_ord_id == 0,
                "previous order must be Replaced and released");
        require(replaced != nullptr && replaced->state == TwimeTrackedOrderState::Active &&
                    replaced->prev_order_id == 9001 && replaced->leaves_qty == 4 &&
                    replaced->price_mantissa == 10'200'000 && replaced->side == TwimeOrderSide::Buy,
                "replacement order must be tracked with the new id, price and quantity");
        require(fx.flow.find_request(2)->state == TwimeOrderRequestState::Accepted, "replace must be accepted");
        require(fx.flow.submit_cancel({.order_id = 9001, .security_id = 347990, .account = "TST0001"}).status ==
                    TwimeOrderSubmitStatus::OrderNotActive,
                "cancel of a replaced order id must be refused");

        const auto cancel = fx.flow.submit_cancel({.order_id = 9002, .security_id = 347990, .account = "TST0001"});
        require(cancel.sent() && cancel.cl_ord_id == 3, "cancel must be sent");
        const auto cancel_wire = fx.last_outbound();
        require(cancel_wire.header.template_id == 6006, "OrderCancelRequest template id mismatch");
        require(find_field(cancel_wire, "OrderID")->value.signed_value == 9002, "cancel OrderID mismatch");

        fx.inject(make_message("OrderCancelResponse", {{"ClOrdID", TwimeFieldValue::unsigned_integer(3)},
                                                       {"OrderID", TwimeFieldValue::signed_integer(8002)}}));
        require(fx.flow.find_request(3)->state == TwimeOrderRequestState::PendingAck &&
                    fx.flow.find_order(9002)->busy_cl_ord_id == 3,
                "a cancel of another order must not release this target");

        fx.inject(make_message("OrderCancelResponse", {{"ClOrdID", TwimeFieldValue::unsigned_integer(3)},
                                                       {"OrderID", TwimeFieldValue::signed_integer(9002)},
                                                       {"OrderQty", TwimeFieldValue::unsigned_integer(4)}}));
        require(replaced->state == TwimeTrackedOrderState::Cancelled && replaced->cancelled_qty == 4 &&
                    replaced->leaves_qty == 0,
                "order must be Cancelled after the cancel response");
        require(fx.flow.find_request(3)->state == TwimeOrderRequestState::Accepted, "cancel must be accepted");

        // A rejected cancel releases the order again.
        fx.accept_new_order(9003);
        const auto rejected_cancel =
            fx.flow.submit_cancel({.order_id = 9003, .security_id = 347990, .account = "TST0001"});
        require(rejected_cancel.sent(), "second cancel must be sent");
        fx.inject_unsequenced(make_message("BusinessMessageReject",
                                           {{"ClOrdID", TwimeFieldValue::unsigned_integer(rejected_cancel.cl_ord_id)},
                                            {"OrdRejReason", TwimeFieldValue::signed_integer(-14)}}));
        require(fx.flow.find_request(rejected_cancel.cl_ord_id)->state == TwimeOrderRequestState::RejectedBusiness,
                "cancel must be rejected");
        require(fx.flow.find_order(9003)->state == TwimeTrackedOrderState::Active &&
                    fx.flow.find_order(9003)->busy_cl_ord_id == 0,
                "order must stay Active and be released after a rejected cancel");

        // Mass cancel: absent filters go out as schema nulls; the reply does not change per-order state.
        static_cast<void>(fx.transport.drain_outbound());
        const auto mass = fx.flow.submit_mass_cancel(
            {.security_id = 347990, .security_type_mask = kTwimeSecurityTypeFuture, .account = "TST0001"});
        require(mass.sent(), "mass cancel must be sent");
        const auto mass_wire = fx.last_outbound();
        require(mass_wire.header.template_id == 6004, "OrderMassCancelRequest template id mismatch");
        require(find_field(mass_wire, "SecurityID")->value.signed_value == 347990, "mass cancel SecurityID mismatch");
        require(find_field(mass_wire, "ClOrdLinkID")->value.signed_value == 0,
                "an absent link filter must be sent as zero, which switches the filter off");
        require(find_field(mass_wire, "SecurityType")->value.unsigned_value == kTwimeSecurityTypeFuture,
                "mass cancel must send the requested instrument types");
        require(find_field(mass_wire, "Side")->value.unsigned_value == 89, "mass cancel must default to AllOrders");

        fx.inject(
            make_message("OrderMassCancelResponse", {{"ClOrdID", TwimeFieldValue::unsigned_integer(mass.cl_ord_id)},
                                                     {"TotalAffectedOrders", TwimeFieldValue::signed_integer(1)}}));
        require(fx.flow.find_request(mass.cl_ord_id)->state == TwimeOrderRequestState::Accepted &&
                    fx.flow.find_request(mass.cl_ord_id)->total_affected_orders == 1,
                "mass cancel must be accepted with its affected count");
        require(fx.flow.find_order(9003)->state == TwimeTrackedOrderState::Active,
                "mass cancel reply alone must not change per-order state");

        // The per-order cancel that follows is unsolicited for the order's own ClOrdID but known via the mass cancel.
        fx.inject(make_message("OrderCancelResponse", {{"ClOrdID", TwimeFieldValue::unsigned_integer(mass.cl_ord_id)},
                                                       {"OrderID", TwimeFieldValue::signed_integer(9003)},
                                                       {"OrderQty", TwimeFieldValue::unsigned_integer(5)}}));
        require(fx.flow.find_order(9003)->state == TwimeTrackedOrderState::Cancelled,
                "per-order cancel response must cancel the order");
        require(fx.flow.counters().unmatched_responses == 2, "only the two mismatched targets are unmatched");

        require(fx.flow.submit_mass_cancel({.security_type_mask = 0x08}).status ==
                    TwimeOrderSubmitStatus::InvalidParameters,
                "unknown SecurityType bits must be refused");
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
    return 0;
}
