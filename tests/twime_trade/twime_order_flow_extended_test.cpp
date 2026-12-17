#include "twime_order_flow_test_support.hpp"

#include <iostream>
#include <string>

namespace {

using namespace moex::twime_trade;
using namespace moex::twime_trade::test;

std::uint64_t unsigned_field(const moex::twime_sbe::DecodedTwimeMessage& message, std::string_view name) {
    const auto* field = find_field(message, name);
    require(field != nullptr, "field missing: " + std::string(name));
    return field->value.unsigned_value;
}

std::string name_of(const moex::twime_sbe::DecodedTwimeMessage& message) {
    return std::string(message.metadata->name);
}

void client_flags_reach_the_wire() {
    OrderFlowFixture fx;
    auto order = fx.buy();
    order.client_flags = kTwimeClientFlagDontCheckLimits;
    require(fx.flow.submit_new_order(order).sent(), "an order with the don't-check-limits flag must be sent");
    auto sent = fx.last_outbound();
    require(name_of(sent) == "NewOrderSingle" && unsigned_field(sent, "ClientFlags") == 1, "ClientFlags must be 1");

    require(fx.flow
                .submit_cancel({.order_id = 77,
                                .security_id = 347990,
                                .account = "TST0001",
                                .client_flags = kTwimeClientFlagNccRequest})
                .sent(),
            "a cancel with the clearing-centre flag must be sent");
    sent = fx.last_outbound();
    require(name_of(sent) == "OrderCancelRequest" && unsigned_field(sent, "ClientFlags") == 2, "ClientFlags must be 2");

    require(fx.flow
                .submit_replace({.order_id = 78,
                                 .security_id = 347990,
                                 .price_mantissa = 10'160'000,
                                 .quantity = 4,
                                 .mode = TwimeOrderReplaceMode::ChangeOrderQty,
                                 .account = "TST0001",
                                 .client_flags = 3})
                .sent(),
            "a replace with both flags must be sent");
    sent = fx.last_outbound();
    require(name_of(sent) == "OrderReplaceRequest" && unsigned_field(sent, "ClientFlags") == 3 &&
                unsigned_field(sent, "Mode") == 1 && unsigned_field(sent, "OrderQty") == 4,
            "the replace must carry the flags, the mode and the new quantity");

    order.client_flags = 4;
    require(fx.flow.submit_new_order(order).status == TwimeOrderSubmitStatus::InvalidParameters,
            "an unknown flag bit must be refused");
}

void iceberg_order_is_sent_accepted_replaced_and_cancelled() {
    OrderFlowFixture fx;
    auto order = fx.buy(10);
    order.iceberg = TwimeIcebergParams{.display_qty = 4, .display_variance_qty = 1};
    const auto submitted = fx.flow.submit_new_order(order);
    require(submitted.sent(), "an iceberg order must be sent");
    auto sent = fx.last_outbound();
    require(name_of(sent) == "NewOrderIceberg" && unsigned_field(sent, "OrderQty") == 10 &&
                unsigned_field(sent, "DisplayQty") == 4 && unsigned_field(sent, "DisplayVarianceQty") == 1,
            "NewOrderIceberg must carry the whole and the shown quantity");

    fx.inject(
        make_message("NewOrderIcebergResponse", {{"ClOrdID", TwimeFieldValue::unsigned_integer(submitted.cl_ord_id)},
                                                 {"OrderID", TwimeFieldValue::signed_integer(900)},
                                                 {"OrderQty", TwimeFieldValue::unsigned_integer(10)}}));
    const auto* tracked = fx.flow.find_order(900);
    require(tracked != nullptr && tracked->state == TwimeTrackedOrderState::Active && tracked->order_qty == 10,
            "the iceberg acceptance must create the order with its whole quantity");
    require(has_event(fx.flow.drain_events(), TwimeOrderFlowEventType::OrderAccepted), "acceptance must be published");

    require(fx.flow
                .submit_replace({.order_id = 900,
                                 .security_id = 347990,
                                 .price_mantissa = 10'140'000,
                                 .quantity = 10,
                                 .account = "TST0001",
                                 .iceberg = true})
                .sent(),
            "an iceberg replace must be sent");
    sent = fx.last_outbound();
    require(name_of(sent) == "OrderIcebergReplaceRequest" && find_field(sent, "OrderQty") == nullptr,
            "an iceberg replace changes the price only");
    require(fx.flow.submit_replace({.order_id = 901,
                                    .security_id = 347990,
                                    .price_mantissa = 10'140'000,
                                    .quantity = 5,
                                    .mode = TwimeOrderReplaceMode::ChangeOrderQty,
                                    .account = "TST0001",
                                    .iceberg = true})
                    .status == TwimeOrderSubmitStatus::InvalidParameters,
            "an iceberg replace cannot change the quantity");

    require(
        fx.flow.submit_cancel({.order_id = 902, .security_id = 347990, .account = "TST0001", .iceberg = true}).sent(),
        "an iceberg cancel must be sent");
    require(name_of(fx.last_outbound()) == "OrderIcebergCancelRequest", "an iceberg order has its own cancel message");

    // NewOrderIcebergX carries TimeInForce; the plain message is Day or GTD only.
    auto ioc = fx.buy(10);
    ioc.time_in_force = TwimeOrderTimeInForce::IOC;
    ioc.iceberg = TwimeIcebergParams{.display_qty = 4};
    require(fx.flow.submit_new_order(ioc).status == TwimeOrderSubmitStatus::InvalidParameters,
            "NewOrderIceberg cannot be IOC");
    ioc.iceberg->extended = true;
    require(fx.flow.submit_new_order(ioc).sent(), "NewOrderIcebergX may be IOC");
    sent = fx.last_outbound();
    require(name_of(sent) == "NewOrderIcebergX" && unsigned_field(sent, "TimeInForce") == 3,
            "NewOrderIcebergX must carry the time in force");

    auto bad = fx.buy(10);
    bad.iceberg = TwimeIcebergParams{.display_qty = 11};
    require(fx.flow.submit_new_order(bad).status == TwimeOrderSubmitStatus::InvalidParameters,
            "the shown quantity cannot exceed the order quantity");
    bad.iceberg = TwimeIcebergParams{.display_qty = 0};
    require(fx.flow.submit_new_order(bad).status == TwimeOrderSubmitStatus::InvalidParameters,
            "the shown quantity is required");
    bad.iceberg = TwimeIcebergParams{.display_qty = 4, .display_variance_qty = 4};
    require(fx.flow.submit_new_order(bad).status == TwimeOrderSubmitStatus::InvalidParameters,
            "the variance must be below the shown quantity");
}

void mass_cancel_by_limit_and_across_instruments() {
    OrderFlowFixture fx;
    const auto by_limit = fx.flow.submit_mass_cancel_by_bf_limit("TST0001");
    require(by_limit.sent(), "cancel-by-limit must be sent");
    auto sent = fx.last_outbound();
    require(name_of(sent) == "OrderMassCancelByBFLimitRequest", "cancel-by-limit has its own message");
    fx.inject(
        make_message("OrderMassCancelResponse", {{"ClOrdID", TwimeFieldValue::unsigned_integer(by_limit.cl_ord_id)},
                                                 {"TotalAffectedOrders", TwimeFieldValue::signed_integer(3)}}));
    const auto* record = fx.flow.find_request(by_limit.cl_ord_id);
    require(record != nullptr && record->state == TwimeOrderRequestState::Accepted &&
                record->total_affected_orders == 3,
            "cancel-by-limit is answered like a mass cancel");
    require(fx.flow.submit_mass_cancel_by_bf_limit("SHORT").status == TwimeOrderSubmitStatus::InvalidParameters,
            "cancel-by-limit needs a 7-character account");

    require(fx.flow.submit_mass_cancel({.security_type_mask = kTwimeSecurityTypeOption, .account = "TST0001"}).sent(),
            "a mass cancel across all instruments must be sent");
    sent = fx.last_outbound();
    const auto* security_id = find_field(sent, "SecurityID");
    require(security_id != nullptr && security_id->value.signed_value == 2147483647 &&
                unsigned_field(sent, "SecurityType") == 2,
            "all instruments is the null SecurityID, with the type mask");
}

} // namespace

int main() {
    try {
        client_flags_reach_the_wire();
        iceberg_order_is_sent_accepted_replaced_and_cancelled();
        mass_cancel_by_limit_and_across_instruments();
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
    return 0;
}
