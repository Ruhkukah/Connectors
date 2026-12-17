// Regression cases for the order-flow findings of the 4 December 2026 review of pull request 71.

#include "moex/twime_trade/transport/twime_scripted_transport.hpp"

#include "twime_order_flow_test_support.hpp"

#include <iostream>
#include <limits>
#include <string>

namespace {

using namespace moex::twime_trade;
using namespace moex::twime_trade::test;

constexpr std::uint64_t kNullClOrdId = std::numeric_limits<std::uint64_t>::max();
constexpr std::uint64_t kFlagMultiLegTrade = 1ULL << 27;

moex::twime_sbe::TwimeEncodeRequest accepted(std::uint64_t cl_ord_id, std::int64_t order_id,
                                             std::int32_t trading_session_id, std::uint32_t quantity = 5) {
    return make_message("NewOrderSingleResponse",
                        {{"ClOrdID", TwimeFieldValue::unsigned_integer(cl_ord_id)},
                         {"OrderID", TwimeFieldValue::signed_integer(order_id)},
                         {"OrderQty", TwimeFieldValue::unsigned_integer(quantity)},
                         {"TradingSessionID", TwimeFieldValue::signed_integer(trading_session_id)}});
}

moex::twime_sbe::TwimeEncodeRequest execution(std::int64_t order_id, std::uint32_t last_qty, std::uint32_t leaves_qty,
                                              std::int64_t trade_id, std::uint64_t flags = 0) {
    return make_message("ExecutionSingleReport", {{"OrderID", TwimeFieldValue::signed_integer(order_id)},
                                                  {"LastQty", TwimeFieldValue::unsigned_integer(last_qty)},
                                                  {"OrderQty", TwimeFieldValue::unsigned_integer(leaves_qty)},
                                                  {"TrdMatchID", TwimeFieldValue::signed_integer(trade_id)},
                                                  {"Flags", TwimeFieldValue::unsigned_integer(flags)}});
}

void clearing_removes_orders_of_that_trading_session() {
    // Finding 4: EmptyBook removes every order of its trading session, and only those.
    OrderFlowFixture fx;
    const auto first = fx.flow.submit_new_order(fx.buy());
    const auto second = fx.flow.submit_new_order(fx.buy());
    const auto other = fx.flow.submit_new_order(fx.buy());
    fx.inject(accepted(first.cl_ord_id, 9001, 1200));
    fx.inject(accepted(second.cl_ord_id, 9002, 1200));
    fx.inject(accepted(other.cl_ord_id, 9003, 1300));
    static_cast<void>(fx.flow.drain_events());

    fx.inject(make_message("EmptyBook", {{"TradingSessionID", TwimeFieldValue::signed_integer(1200)}}));
    require(fx.flow.find_order(9001)->state == TwimeTrackedOrderState::RemovedAtClearing &&
                fx.flow.find_order(9002)->state == TwimeTrackedOrderState::RemovedAtClearing,
            "orders of the cleared trading session must be removed");
    require(fx.flow.find_order(9003)->state == TwimeTrackedOrderState::Active,
            "orders of another trading session must stay");
    std::size_t removals = 0;
    for (const auto& event : fx.flow.drain_events()) {
        removals += event.type == TwimeOrderFlowEventType::OrderRemovedAtClearing ? 1 : 0;
    }
    require(removals == 2, "each removal must be published");
    require(fx.flow.submit_cancel({.order_id = 9001, .security_id = 347990, .account = "TST0001"}).status ==
                TwimeOrderSubmitStatus::OrderNotActive,
            "a removed order must not be cancelled again");

    // A multi-day order comes back for the next trading session with its ClOrdID and a new OrderID.
    fx.inject(accepted(first.cl_ord_id, 9101, 1201));
    const auto* relisted = fx.flow.find_order(9101);
    require(relisted != nullptr && relisted->state == TwimeTrackedOrderState::Active && relisted->prev_order_id == 9001,
            "the relisted order must be tracked under its new OrderID");
    require(fx.flow.find_request(first.cl_ord_id)->result_order_id == 9101, "the request must follow the order");
    require(has_event(fx.flow.drain_events(), TwimeOrderFlowEventType::OrderRelisted), "relisting must be published");
    require(fx.flow.counters().unmatched_responses == 0, "a relisting is not an unmatched response");
}

void mass_cancel_sends_an_inactive_link_filter() {
    // Finding 5: an absent link filter is zero; a non-zero value would override the other filters.
    OrderFlowFixture fx;
    require(fx.flow
                .submit_mass_cancel({.security_id = 347990,
                                     .security_type_mask = kTwimeSecurityTypeFuture | kTwimeSecurityTypeOption,
                                     .account = "TST0001"})
                .sent(),
            "a security-only mass cancel must be sent");
    const auto wire = fx.last_outbound();
    require(find_field(wire, "ClOrdLinkID")->value.signed_value == 0, "the link filter must be off");
    require(find_field(wire, "SecurityType")->value.unsigned_value == 0x03, "the instrument types must be sent");
    require(fx.flow.submit_mass_cancel({.account = "TST0001"}).status == TwimeOrderSubmitStatus::InvalidParameters,
            "a mass cancel without instrument types must be refused");
    require(fx.flow
                .submit_mass_cancel(
                    {.cl_ord_link_id = 77, .security_type_mask = kTwimeSecurityTypeFuture, .account = "TST0001"})
                .sent(),
            "a link-filtered mass cancel must be sent");
    require(find_field(fx.last_outbound(), "ClOrdLinkID")->value.signed_value == 77, "the link filter must be sent");
}

void replace_answered_by_a_cancel_is_resolved() {
    // Finding 6: in modes 2 and 3 the exchange may carry out the replace by cancelling the order.
    OrderFlowFixture fx;
    fx.accept_new_order(9001);
    fx.inject(execution(9001, 2, 3, 501));
    const auto replace = fx.flow.submit_replace({.order_id = 9001,
                                                 .security_id = 347990,
                                                 .price_mantissa = 10'150'000,
                                                 .quantity = 2,
                                                 .mode = TwimeOrderReplaceMode::FixStyleReplace,
                                                 .account = "TST0001"});
    require(replace.sent(), "the replace must be sent");
    fx.inject(make_message("OrderCancelResponse", {{"ClOrdID", TwimeFieldValue::unsigned_integer(replace.cl_ord_id)},
                                                   {"OrderID", TwimeFieldValue::signed_integer(9001)}}));
    const auto* request = fx.flow.find_request(replace.cl_ord_id);
    require(request->state == TwimeOrderRequestState::Accepted && request->replace_cancelled_order,
            "the replace must be resolved as carried out by a cancel");
    require(fx.flow.pending_request_count() == 0, "nothing may stay pending");
    require(fx.flow.find_order(9001)->state == TwimeTrackedOrderState::Cancelled &&
                fx.flow.find_order(9001)->busy_cl_ord_id == 0,
            "the order must be cancelled and released");
    require(fx.flow.counters().unmatched_responses == 0, "the cancel answers the replace");
}

void invalid_enum_inputs_are_refused() {
    // Finding 8: an out-of-range enum value must not become a valid default on the wire.
    OrderFlowFixture fx;
    auto bad_side = fx.buy();
    bad_side.side = static_cast<TwimeOrderSide>(99);
    require(fx.flow.submit_new_order(bad_side).status == TwimeOrderSubmitStatus::InvalidParameters,
            "an invalid side must be refused");
    auto bad_tif = fx.buy();
    bad_tif.time_in_force = static_cast<TwimeOrderTimeInForce>(99);
    require(fx.flow.submit_new_order(bad_tif).status == TwimeOrderSubmitStatus::InvalidParameters,
            "an invalid time in force must be refused");
    require(fx.flow.submit_replace({.order_id = 9001,
                                    .security_id = 347990,
                                    .price_mantissa = 1,
                                    .quantity = 1,
                                    .mode = static_cast<TwimeOrderReplaceMode>(99),
                                    .account = "TST0001"})
                    .status == TwimeOrderSubmitStatus::InvalidParameters,
            "an invalid replace mode must be refused");
    require(fx.flow.submit_mass_cancel({.side = static_cast<TwimeMassCancelSide>(99),
                                        .security_type_mask = kTwimeSecurityTypeFuture,
                                        .account = "TST0001"})
                    .status == TwimeOrderSubmitStatus::InvalidParameters,
            "an invalid mass-cancel side must be refused");
    require(fx.transport.outbound_frames().empty() && fx.flow.next_cl_ord_id() == 1, "nothing may be sent");
}

void flood_penalty_is_in_microseconds() {
    // Finding 10.
    OrderFlowFixture fx;
    const auto order = fx.flow.submit_new_order(fx.buy());
    fx.inject_unsequenced(make_message("FloodReject", {{"ClOrdID", TwimeFieldValue::unsigned_integer(order.cl_ord_id)},
                                                       {"PenaltyRemain", TwimeFieldValue::unsigned_integer(5000)}}));
    require(fx.flow.flood_penalty_until_ms() - fx.clock.now_ms() == 5, "5000 microseconds is 5 milliseconds");
    fx.inject_unsequenced(make_message("FloodReject", {{"PenaltyRemain", TwimeFieldValue::unsigned_integer(1)}}));
    require(fx.flow.flood_penalty_until_ms() - fx.clock.now_ms() == 5, "a shorter penalty must not shorten the block");
    fx.clock.advance(5);
    require(fx.flow.submit_new_order(fx.buy()).sent(), "orders flow again after the penalty");
}

void fills_are_counted_once_and_completed_later() {
    // Finding 14.
    {
        OrderFlowFixture fx;
        fx.accept_new_order(9001);
        fx.inject(execution(9001, 2, 3, 700));
        fx.inject(execution(9001, 2, 3, 700));
        const auto* order = fx.flow.find_order(9001);
        require(order->filled_qty == 2 && order->leaves_qty == 3, "a repeated trade must be counted once");
        require(fx.flow.counters().duplicate_executions_ignored == 1, "the repeat must be reported");
    }
    {
        OrderFlowFixture fx;
        const auto order = fx.flow.submit_new_order(fx.buy());
        fx.inject(execution(9001, 2, 3, 701));
        fx.inject(
            make_message("NewOrderSingleResponse", {{"ClOrdID", TwimeFieldValue::unsigned_integer(order.cl_ord_id)},
                                                    {"OrderID", TwimeFieldValue::signed_integer(9001)},
                                                    {"Price", TwimeFieldValue::decimal(10'150'000)},
                                                    {"OrderQty", TwimeFieldValue::unsigned_integer(5)}}));
        const auto* tracked = fx.flow.find_order(9001);
        require(tracked->price_mantissa == 10'150'000 && tracked->filled_qty == 2 && tracked->leaves_qty == 3 &&
                    tracked->state == TwimeTrackedOrderState::PartiallyFilled,
                "a late acceptance must complete the order without undoing its fill");
        bool accepted_with_current_leaves = false;
        for (const auto& event : fx.flow.drain_events()) {
            accepted_with_current_leaves =
                accepted_with_current_leaves ||
                (event.type == TwimeOrderFlowEventType::OrderAccepted && event.leaves_qty == 3);
        }
        require(accepted_with_current_leaves, "the acceptance event must carry the current remaining quantity");
    }
    {
        // A multileg fill: one multileg report and two technical leg reports.
        OrderFlowFixture fx;
        fx.accept_new_order(9001);
        fx.inject(make_message("ExecutionMultilegReport", {{"OrderID", TwimeFieldValue::signed_integer(9001)},
                                                           {"LastQty", TwimeFieldValue::unsigned_integer(1)},
                                                           {"OrderQty", TwimeFieldValue::unsigned_integer(4)},
                                                           {"TrdMatchID", TwimeFieldValue::signed_integer(800)}}));
        fx.inject(execution(9001, 1, 4, 801, kFlagMultiLegTrade));
        fx.inject(execution(9001, 1, 4, 802, kFlagMultiLegTrade));
        const auto* order = fx.flow.find_order(9001);
        require(order->filled_qty == 1 && order->leaves_qty == 4 && order->multileg,
                "only the multileg report may change the order");
        require(fx.flow.counters().leg_executions == 2, "both leg reports must be recognised");
    }
}

void every_replace_mode_can_be_sent() {
    // Finding 15.
    OrderFlowFixture fx;
    std::int64_t order_id = 9001;
    std::uint64_t expected_wire = 0;
    for (const auto mode :
         {TwimeOrderReplaceMode::DontChangeOrderQty, TwimeOrderReplaceMode::ChangeOrderQty,
          TwimeOrderReplaceMode::CheckOrderQtyAndCancelOrder, TwimeOrderReplaceMode::FixStyleReplace}) {
        fx.accept_new_order(order_id);
        const auto replace = fx.flow.submit_replace({.order_id = order_id,
                                                     .security_id = 347990,
                                                     .price_mantissa = 10'200'000,
                                                     .quantity = 5,
                                                     .mode = mode,
                                                     .account = "TST0001"});
        require(replace.sent(), "every replace mode must be sent");
        require(find_field(fx.last_outbound(), "Mode")->value.unsigned_value == expected_wire,
                "the mode must reach the wire unchanged");
        ++order_id;
        ++expected_wire;
    }
}

void one_change_per_order_also_for_unseen_orders() {
    // Finding 16.
    OrderFlowFixture fx;
    const TwimeCancelOrderParams cancel{.order_id = 5555, .security_id = 347990, .account = "TST0001"};
    const auto first = fx.flow.submit_cancel(cancel);
    require(first.sent(), "a cancel of an order not seen here must be sent");
    require(fx.flow.submit_cancel(cancel).status == TwimeOrderSubmitStatus::OrderBusy,
            "a second cancel of the same order must wait");
    require(
        fx.flow.submit_replace(
                   {.order_id = 5555, .security_id = 347990, .price_mantissa = 1, .quantity = 1, .account = "TST0001"})
                .status == TwimeOrderSubmitStatus::OrderBusy,
        "a replace of the same order must wait");
    fx.inject_unsequenced(
        make_message("BusinessMessageReject", {{"ClOrdID", TwimeFieldValue::unsigned_integer(first.cl_ord_id)}}));
    require(fx.flow.submit_cancel(cancel).sent(), "after the reply the order may be changed again");
}

void order_refused_by_the_backlog_is_not_uncertain() {
    // Finding 17: an order that certainly did not leave is not reported as uncertain.
    TwimeSessionConfig config;
    config.session_id = "review_flow_backlog";
    config.max_pending_outbound_bytes = 64;
    transport::TwimeScriptedTransport transport;
    TwimeInMemoryRecoveryStateStore store;
    TwimeSessionClock clock(1'715'000'000);
    TwimeSession session(config, transport, store, clock);
    TwimeOrderFlow flow({}, session, clock);
    session.apply_command({TwimeSessionCommandType::Connect});
    transport.queue_read_bytes(encode_bytes(make_message("EstablishmentAck", {})));
    session.poll_transport();
    static_cast<void>(transport.drain_written_bytes());

    const TwimeNewOrderParams order{
        .security_id = 347990, .price_mantissa = 100000, .quantity = 1, .account = "TST0001"};
    transport.queue_write_would_block();
    const auto queued = flow.submit_new_order(order);
    require(queued.sent() && queued.cl_ord_id == 1, "the first order is queued");
    transport.queue_write_would_block();
    const auto refused = flow.submit_new_order(order);
    require(refused.status == TwimeOrderSubmitStatus::NotSentSessionFaulted && refused.cl_ord_id == 0,
            "the order beyond the cap is not sent");
    require(flow.next_cl_ord_id() == 2, "the refused order must not use a ClOrdID");
    require(flow.find_request(1)->state == TwimeOrderRequestState::NotSent,
            "the queued order never left, so it is not sent rather than uncertain");
    require(flow.uncertain_request_count() == 0 && flow.pending_request_count() == 0,
            "nothing may be uncertain or pending");
    require(flow.counters().requests_not_sent == 1, "the not-sent order must be counted");
    session.poll_transport();
    require(transport.drain_written_bytes().empty(), "the queued order must never be written");
}

void mandatory_fields_are_checked() {
    // Finding 18.
    OrderFlowFixture fx;
    auto short_account = fx.buy();
    short_account.account = "TST01";
    auto null_quantity = fx.buy();
    null_quantity.quantity = std::numeric_limits<std::uint32_t>::max();
    auto huge_price = fx.buy();
    huge_price.price_mantissa = 10'000'000'000'000'000;
    for (const auto& params : {short_account, null_quantity, huge_price}) {
        require(fx.flow.submit_new_order(params).status == TwimeOrderSubmitStatus::InvalidParameters,
                "a new order with an invalid mandatory field must be refused");
    }
    require(fx.flow.submit_cancel({.order_id = 1, .security_id = 347990}).status ==
                TwimeOrderSubmitStatus::InvalidParameters,
            "a cancel without an account must be refused");
    require(fx.flow.submit_replace({.order_id = 1,
                                    .security_id = 347990,
                                    .price_mantissa = 1,
                                    .quantity = std::numeric_limits<std::uint32_t>::max(),
                                    .account = "TST0001"})
                    .status == TwimeOrderSubmitStatus::InvalidParameters,
            "a replace with the null quantity must be refused");
    require(fx.flow.submit_mass_cancel({.security_type_mask = kTwimeSecurityTypeFuture}).status ==
                TwimeOrderSubmitStatus::InvalidParameters,
            "a mass cancel without an account must be refused");
    require(fx.transport.outbound_frames().empty(), "nothing may be sent");
}

void unsolicited_updates_are_not_unmatched() {
    // Review answer to Q5: a null ClOrdID marks a change made by someone else.
    OrderFlowFixture fx;
    fx.accept_new_order(9001);
    fx.inject(make_message("OrderCancelResponse", {{"ClOrdID", TwimeFieldValue::unsigned_integer(kNullClOrdId)},
                                                   {"OrderID", TwimeFieldValue::signed_integer(9001)}}));
    require(fx.flow.find_order(9001)->state == TwimeTrackedOrderState::Cancelled, "the order must be cancelled");
    require(fx.flow.counters().unsolicited_updates == 1 && fx.flow.counters().unmatched_responses == 0,
            "a null ClOrdID is unsolicited, not unmatched");
    require(has_event(fx.flow.drain_events(), TwimeOrderFlowEventType::UnsolicitedUpdate), "and published as such");
}

void replace_confirmation_never_restores_filled_quantity() {
    // Re-review N6: in either order, and repeated, a replace confirmation keeps what has filled.
    for (const bool fill_first : {false, true}) {
        OrderFlowFixture fx;
        fx.accept_new_order(700);
        const auto replace = fx.flow.submit_replace({.order_id = 700,
                                                     .security_id = 347990,
                                                     .price_mantissa = 10'150'000,
                                                     .quantity = 5,
                                                     .account = "TST0001"});
        const auto confirmation =
            make_message("OrderReplaceResponse", {{"ClOrdID", TwimeFieldValue::unsigned_integer(replace.cl_ord_id)},
                                                  {"PrevOrderID", TwimeFieldValue::signed_integer(700)},
                                                  {"OrderID", TwimeFieldValue::signed_integer(701)},
                                                  {"OrderQty", TwimeFieldValue::unsigned_integer(5)}});
        if (fill_first) {
            fx.inject(execution(701, 2, 3, 901));
            fx.inject(confirmation);
        } else {
            fx.inject(confirmation);
            fx.inject(execution(701, 2, 3, 901));
        }
        fx.inject(confirmation);
        const auto* order = fx.flow.find_order(701);
        require(order->leaves_qty == 3 && order->filled_qty == 2 &&
                    order->state == TwimeTrackedOrderState::PartiallyFilled,
                "a replace confirmation must not restore filled quantity");
        require(order->prev_order_id == 700 && order->price_mantissa != 0,
                "the confirmation fills in what was missing");
        require(fx.flow.find_order(700)->state == TwimeTrackedOrderState::Replaced, "the old order is replaced");
        require(fx.flow.find_request(replace.cl_ord_id)->state == TwimeOrderRequestState::Accepted,
                "the replace is done");
        require(fx.flow.counters().repeated_responses == 1, "the repeat must be counted, not published");
    }
}

void replayed_acceptance_does_not_retire_the_relisted_order() {
    // Re-review N7: an acceptance for an order already seen is a repeat, not a relisting.
    OrderFlowFixture fx;
    auto params = fx.buy();
    params.time_in_force = TwimeOrderTimeInForce::GTD;
    params.expire_date_ns = 1'800'000'000'000'000'000ULL;
    const auto order = fx.flow.submit_new_order(params);
    fx.inject(accepted(order.cl_ord_id, 700, 20));
    fx.inject(make_message("EmptyBook", {{"TradingSessionID", TwimeFieldValue::signed_integer(20)}}));
    fx.inject(accepted(order.cl_ord_id, 701, 21));
    require(fx.flow.find_request(order.cl_ord_id)->result_order_id == 701, "relisted under 701");
    static_cast<void>(fx.flow.drain_events());

    fx.inject(accepted(order.cl_ord_id, 700, 20));
    require(fx.flow.find_order(701)->state == TwimeTrackedOrderState::Active, "the relisted order must stay active");
    require(fx.flow.find_request(order.cl_ord_id)->result_order_id == 701, "the request must keep following 701");
    require(fx.flow.drain_events().empty() && fx.flow.counters().repeated_responses == 1,
            "the replayed acceptance changes nothing and publishes nothing");

    // A new OrderID that is not for a later trading session is reported, not taken as a relisting.
    fx.inject(accepted(order.cl_ord_id, 702, 21));
    require(fx.flow.find_order(701)->state == TwimeTrackedOrderState::Active &&
                fx.flow.find_request(order.cl_ord_id)->result_order_id == 701,
            "an unexplained second order must not replace the current one");
    require(has_event(fx.flow.drain_events(), TwimeOrderFlowEventType::UnmatchedResponse), "it must be reported");
}

void account_must_be_seven_real_characters() {
    // Re-review N9.
    OrderFlowFixture fx;
    for (const std::string account : {std::string(7, '\0'), std::string("TST 001"), std::string("TST-001"),
                                      std::string("TST00\0"
                                                  "1",
                                                  7)}) {
        auto params = fx.buy();
        params.account = account;
        require(fx.flow.submit_new_order(params).status == TwimeOrderSubmitStatus::InvalidParameters,
                "an account with padding, spaces or punctuation must be refused");
        require(fx.flow.submit_cancel({.order_id = 1, .security_id = 347990, .account = account}).status ==
                    TwimeOrderSubmitStatus::InvalidParameters,
                "also for a cancel");
    }
    require(fx.transport.outbound_frames().empty(), "nothing may be sent");
    require(fx.flow.submit_mass_cancel({.security_type_mask = kTwimeSecurityTypeFuture, .account = "TST0%%%"}).sent(),
            "a mass cancel for every client of the firm uses the documented %%% suffix");
    require(fx.flow.submit_mass_cancel({.security_type_mask = kTwimeSecurityTypeFuture, .account = "TS%%%01"}).status ==
                TwimeOrderSubmitStatus::InvalidParameters,
            "the wildcard is only the last three characters");
}

void repeated_leg_reports_are_ignored() {
    // Re-review note on finding 14: technical leg reports are de-duplicated as well.
    OrderFlowFixture fx;
    fx.accept_new_order(9001);
    fx.inject(make_message("ExecutionMultilegReport", {{"OrderID", TwimeFieldValue::signed_integer(9001)},
                                                       {"LastQty", TwimeFieldValue::unsigned_integer(1)},
                                                       {"OrderQty", TwimeFieldValue::unsigned_integer(4)},
                                                       {"TrdMatchID", TwimeFieldValue::signed_integer(800)}}));
    fx.inject(execution(9001, 1, 4, 801, kFlagMultiLegTrade));
    fx.inject(execution(9001, 1, 4, 801, kFlagMultiLegTrade));
    require(fx.flow.counters().leg_executions == 1 && fx.flow.counters().duplicate_executions_ignored == 1,
            "a repeated leg report must be ignored");
}

void fill_before_relisting_still_links() {
    // Third review, finding 3: a fill that arrives before the relisted order's acceptance must not stop the link.
    OrderFlowFixture fx;
    auto params = fx.buy();
    params.time_in_force = TwimeOrderTimeInForce::GTD;
    params.expire_date_ns = 1'800'000'000'000'000'000ULL;
    const auto order = fx.flow.submit_new_order(params);
    fx.inject(accepted(order.cl_ord_id, 700, 20));
    fx.inject(make_message("EmptyBook", {{"TradingSessionID", TwimeFieldValue::signed_integer(20)}}));
    fx.inject(make_message("ExecutionSingleReport", {{"ClOrdID", TwimeFieldValue::unsigned_integer(order.cl_ord_id)},
                                                     {"OrderID", TwimeFieldValue::signed_integer(701)},
                                                     {"LastQty", TwimeFieldValue::unsigned_integer(1)},
                                                     {"OrderQty", TwimeFieldValue::unsigned_integer(4)},
                                                     {"TrdMatchID", TwimeFieldValue::signed_integer(950)},
                                                     {"Flags", TwimeFieldValue::unsigned_integer(0)},
                                                     {"TradingSessionID", TwimeFieldValue::signed_integer(21)}}));
    static_cast<void>(fx.flow.drain_events());
    fx.inject(accepted(order.cl_ord_id, 701, 21));
    const auto* successor = fx.flow.find_order(701);
    require(fx.flow.find_request(order.cl_ord_id)->result_order_id == 701 && successor->prev_order_id == 700,
            "the relisted order must be linked to its predecessor");
    require(successor->filled_qty == 1 && successor->leaves_qty == 4, "and keep the fill that came first");
    require(has_event(fx.flow.drain_events(), TwimeOrderFlowEventType::OrderRelisted), "the relisting is published");
    fx.inject(accepted(order.cl_ord_id, 701, 21));
    require(fx.flow.counters().repeated_responses == 1, "a second acceptance for 701 is a repeat");
}

void repeated_leg_reports_of_unseen_orders_are_ignored() {
    // Third review, finding 7.
    OrderFlowFixture fx;
    const auto leg = execution(903, 1, 0, 881, kFlagMultiLegTrade);
    fx.inject(leg);
    fx.inject(leg);
    require(fx.flow.counters().leg_executions == 1 && fx.flow.counters().duplicate_executions_ignored == 1,
            "a repeated leg report must be ignored even before its order is known");
    require(fx.flow.find_order(903) == nullptr, "a leg report alone must not create an order");
}

void first_unsolicited_replace_after_a_fill_is_published() {
    // Fourth review, finding 4: a fill that arrives before the first confirmation of a replacement made by someone
    // else does not turn that confirmation into a repeat.
    OrderFlowFixture fx;
    fx.accept_new_order(700);
    fx.inject(execution(701, 1, 4, 960));
    static_cast<void>(fx.flow.drain_events());
    const auto confirmation =
        make_message("OrderReplaceResponse", {{"ClOrdID", TwimeFieldValue::unsigned_integer(kNullClOrdId)},
                                              {"PrevOrderID", TwimeFieldValue::signed_integer(700)},
                                              {"OrderID", TwimeFieldValue::signed_integer(701)},
                                              {"OrderQty", TwimeFieldValue::unsigned_integer(5)}});
    fx.inject(confirmation);
    const auto events = fx.flow.drain_events();
    require(has_event(events, TwimeOrderFlowEventType::OrderReplaced) &&
                has_event(events, TwimeOrderFlowEventType::UnsolicitedUpdate),
            "the first confirmation is published as a replacement made by someone else");
    require(fx.flow.counters().repeated_responses == 0, "it is not a repeat");
    const auto* order = fx.flow.find_order(701);
    require(order->prev_order_id == 700 && order->filled_qty == 1 && order->leaves_qty == 4,
            "the link is recorded and the fill's balance kept");
    require(fx.flow.find_order(700)->state == TwimeTrackedOrderState::Replaced, "the old order is replaced");

    fx.inject(confirmation);
    require(fx.flow.counters().repeated_responses == 1, "the same confirmation again is a repeat");
    require(!has_event(fx.flow.drain_events(), TwimeOrderFlowEventType::OrderReplaced), "and is not published again");
}

} // namespace

int main() {
    try {
        clearing_removes_orders_of_that_trading_session();
        mass_cancel_sends_an_inactive_link_filter();
        replace_answered_by_a_cancel_is_resolved();
        invalid_enum_inputs_are_refused();
        flood_penalty_is_in_microseconds();
        fills_are_counted_once_and_completed_later();
        every_replace_mode_can_be_sent();
        one_change_per_order_also_for_unseen_orders();
        order_refused_by_the_backlog_is_not_uncertain();
        mandatory_fields_are_checked();
        unsolicited_updates_are_not_unmatched();
        replace_confirmation_never_restores_filled_quantity();
        replayed_acceptance_does_not_retire_the_relisted_order();
        account_must_be_seven_real_characters();
        repeated_leg_reports_are_ignored();
        fill_before_relisting_still_links();
        repeated_leg_reports_of_unseen_orders_are_ignored();
        first_unsolicited_replace_after_a_fill_is_published();
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
    return 0;
}
