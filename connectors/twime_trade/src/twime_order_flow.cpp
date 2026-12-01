#include "moex/twime_trade/twime_order_flow.hpp"

#include "moex/twime_sbe/twime_schema.hpp"

#include <algorithm>
#include <limits>
#include <utility>

namespace moex::twime_trade {

namespace {

using moex::twime_sbe::DecodedTwimeField;
using moex::twime_sbe::DecodedTwimeMessage;
using moex::twime_sbe::kTwimeTimestampNull;
using moex::twime_sbe::TwimeEncodeRequest;
using moex::twime_sbe::TwimeFieldValue;
using moex::twime_sbe::TwimeLayer;

constexpr std::uint16_t kTemplateFloodReject = 5007;
constexpr std::uint16_t kTemplateSessionReject = 5008;
constexpr std::uint16_t kTemplateBusinessReject = 5009;
constexpr std::uint16_t kTemplateNewOrderSingle = 6000;
constexpr std::uint16_t kTemplateOrderMassCancelRequest = 6004;
constexpr std::uint16_t kTemplateOrderCancelRequest = 6006;
constexpr std::uint16_t kTemplateOrderReplaceRequest = 6007;
constexpr std::uint16_t kTemplateOrderMassCancelResponse = 7007;
constexpr std::uint16_t kTemplateNewOrderSingleResponse = 7015;
constexpr std::uint16_t kTemplateOrderCancelResponse = 7017;
constexpr std::uint16_t kTemplateOrderReplaceResponse = 7018;
constexpr std::uint16_t kTemplateExecutionSingleReport = 7019;
constexpr std::uint16_t kTemplateExecutionMultilegReport = 7020;

constexpr std::int32_t kInt32Null = std::numeric_limits<std::int32_t>::max();
constexpr std::uint64_t kClOrdIdNull = std::numeric_limits<std::uint64_t>::max();
constexpr std::size_t kAccountLength = 7;
constexpr std::size_t kSecurityGroupLength = 25;
constexpr std::uint8_t kSecurityTypeKnownBits = 0x07;

const DecodedTwimeField* find_field(const DecodedTwimeMessage& message, std::string_view name) {
    for (const auto& field : message.fields) {
        if (field.metadata != nullptr && field.metadata->name == name) {
            return &field;
        }
    }
    return nullptr;
}

std::uint64_t unsigned_or_zero(const DecodedTwimeMessage& message, std::string_view name) {
    const auto* field = find_field(message, name);
    if (field == nullptr) {
        return 0;
    }
    if (field->metadata->nullable && field->metadata->has_null_value &&
        field->value.unsigned_value == field->metadata->null_value) {
        return 0;
    }
    return field->value.unsigned_value;
}

std::int64_t signed_or_zero(const DecodedTwimeMessage& message, std::string_view name) {
    const auto* field = find_field(message, name);
    return field == nullptr ? 0 : field->value.signed_value;
}

std::int64_t decimal_or_zero(const DecodedTwimeMessage& message, std::string_view name) {
    const auto* field = find_field(message, name);
    return field == nullptr ? 0 : field->value.decimal5.mantissa;
}

std::optional<TwimeOrderSide> side_from_wire(std::uint64_t wire_value) {
    if (wire_value == 1) {
        return TwimeOrderSide::Buy;
    }
    if (wire_value == 2) {
        return TwimeOrderSide::Sell;
    }
    return std::nullopt;
}

std::string_view side_name(TwimeOrderSide side) {
    return side == TwimeOrderSide::Buy ? "Buy" : "Sell";
}

std::string_view time_in_force_name(TwimeOrderTimeInForce value) {
    switch (value) {
    case TwimeOrderTimeInForce::Day:
        return "Day";
    case TwimeOrderTimeInForce::IOC:
        return "IOC";
    case TwimeOrderTimeInForce::FOK:
        return "FOK";
    case TwimeOrderTimeInForce::GTD:
        return "GTD";
    case TwimeOrderTimeInForce::BOC:
        return "BOC";
    }
    return "Day";
}

std::string_view replace_mode_name(TwimeOrderReplaceMode value) {
    switch (value) {
    case TwimeOrderReplaceMode::DontChangeOrderQty:
        return "DontChangeOrderQty";
    case TwimeOrderReplaceMode::ChangeOrderQty:
        return "ChangeOrderQty";
    case TwimeOrderReplaceMode::CheckOrderQtyAndCancelOrder:
        return "CheckOrderQtyAndCancelOrder";
    case TwimeOrderReplaceMode::FixStyleReplace:
        return "FixStyleReplace";
    }
    return "DontChangeOrderQty";
}

std::string_view mass_cancel_side_name(TwimeMassCancelSide value) {
    switch (value) {
    case TwimeMassCancelSide::AllOrders:
        return "AllOrders";
    case TwimeMassCancelSide::Buy:
        return "Buy";
    case TwimeMassCancelSide::Sell:
        return "Sell";
    }
    return "AllOrders";
}

bool is_open(TwimeTrackedOrderState state) {
    return state == TwimeTrackedOrderState::Active || state == TwimeTrackedOrderState::PartiallyFilled;
}

bool awaits_outcome(TwimeOrderRequestState state) {
    return state == TwimeOrderRequestState::PendingAck || state == TwimeOrderRequestState::Uncertain;
}

bool raises_exposure(TwimeOrderRequestKind kind) {
    return kind == TwimeOrderRequestKind::NewOrder || kind == TwimeOrderRequestKind::Replace;
}

} // namespace

TwimeOrderFlow::TwimeOrderFlow(TwimeOrderFlowConfig config, TwimeSession& session, TwimeFakeClock& clock)
    : config_(std::move(config)), session_(session), clock_(clock),
      next_cl_ord_id_(config_.first_cl_ord_id == 0 ? 1 : config_.first_cl_ord_id) {
    session_.set_application_listener(this);
}

TwimeOrderFlow::~TwimeOrderFlow() {
    session_.set_application_listener(nullptr);
}

std::optional<TwimeOrderSubmitStatus> TwimeOrderFlow::precheck(TwimeOrderRequestKind kind) const {
    if (session_.state() != TwimeSessionState::Active) {
        return TwimeOrderSubmitStatus::SessionNotActive;
    }
    if (clock_.now_ms() < flood_penalty_until_ms_) {
        return TwimeOrderSubmitStatus::FloodPenaltyActive;
    }
    if (next_cl_ord_id_ == kClOrdIdNull) {
        return TwimeOrderSubmitStatus::ClOrdIdExhausted;
    }
    if (raises_exposure(kind)) {
        // Cancels are never blocked by these two limits: they only reduce exposure.
        if (config_.block_new_orders_while_uncertain && uncertain_requests_ > 0) {
            return TwimeOrderSubmitStatus::UncertainOutcomeBlocksNewOrders;
        }
        if (pending_requests_ >= config_.max_pending_requests) {
            return TwimeOrderSubmitStatus::TooManyPendingRequests;
        }
    }
    return std::nullopt;
}

TwimeOrderSubmitResult TwimeOrderFlow::send(TwimeOrderRequestRecord record, const TwimeEncodeRequest& request) {
    const auto cl_ord_id = record.cl_ord_id;
    record.state = TwimeOrderRequestState::PendingAck;
    record.sent_at_ms = clock_.now_ms();

    // Register before sending: if the transport fails mid-write the session faults inside the call, and the
    // state-change callback must find this request so it becomes Uncertain instead of being forgotten.
    std::uint64_t previous_busy = 0;
    TwimeTrackedOrder* target = nullptr;
    if (record.target_order_id != 0) {
        if (const auto it = orders_.find(record.target_order_id); it != orders_.end()) {
            target = &it->second;
            previous_busy = target->busy_cl_ord_id;
            target->busy_cl_ord_id = cl_ord_id;
        }
    }
    const auto kind = record.kind;
    requests_.emplace(cl_ord_id, std::move(record));
    ++pending_requests_;

    const auto sent = session_.send_application_message(request);

    TwimeOrderSubmitResult result;
    result.cl_ord_id = cl_ord_id;
    result.sequence_number = sent.sequence_number;
    result.retry_after_ms = sent.retry_after_ms;

    switch (sent.status) {
    case TwimeApplicationSendStatus::Sent:
        result.status = TwimeOrderSubmitStatus::Sent;
        break;
    case TwimeApplicationSendStatus::TransportFailed:
        // Bytes may have reached the exchange. The ClOrdID stays consumed and the request stays tracked.
        result.status = TwimeOrderSubmitStatus::TransportFailed;
        break;
    case TwimeApplicationSendStatus::SessionNotActive:
        result.status = TwimeOrderSubmitStatus::SessionNotActive;
        break;
    case TwimeApplicationSendStatus::RateLimited:
        result.status = TwimeOrderSubmitStatus::RateLimited;
        break;
    case TwimeApplicationSendStatus::NotClientApplicationMessage:
    case TwimeApplicationSendStatus::EncodeFailed:
        result.status = TwimeOrderSubmitStatus::EncodeFailed;
        break;
    }

    if (result.status != TwimeOrderSubmitStatus::Sent && result.status != TwimeOrderSubmitStatus::TransportFailed) {
        // Nothing left the process: forget the request and reuse the ClOrdID.
        requests_.erase(cl_ord_id);
        --pending_requests_;
        if (target != nullptr) {
            target->busy_cl_ord_id = previous_busy;
        }
        result.cl_ord_id = 0;
        return result;
    }

    ++next_cl_ord_id_;
    ++counters_.requests_sent;
    requests_.at(cl_ord_id).outbound_sequence_number = sent.sequence_number;
    events_.push_back(TwimeOrderFlowEvent{
        .type = TwimeOrderFlowEventType::RequestSent,
        .request_kind = kind,
        .cl_ord_id = cl_ord_id,
        .order_id = requests_.at(cl_ord_id).target_order_id,
        .template_id = request.template_id,
        .sequence_number = sent.sequence_number,
    });
    return result;
}

TwimeOrderSubmitResult TwimeOrderFlow::submit_new_order(const TwimeNewOrderParams& params) {
    if (const auto refused = precheck(TwimeOrderRequestKind::NewOrder)) {
        return {.status = *refused};
    }
    const bool gtd = params.time_in_force == TwimeOrderTimeInForce::GTD;
    if (params.security_id <= 0 || params.security_id == kInt32Null || params.quantity == 0 ||
        params.cl_ord_link_id == kInt32Null || params.account.empty() || params.account.size() > kAccountLength ||
        gtd != (params.expire_date_ns != 0) || params.expire_date_ns == kTwimeTimestampNull) {
        return {.status = TwimeOrderSubmitStatus::InvalidParameters};
    }

    TwimeEncodeRequest request;
    request.message_name = "NewOrderSingle";
    request.template_id = kTemplateNewOrderSingle;
    request.fields = {
        {"ClOrdID", TwimeFieldValue::unsigned_integer(next_cl_ord_id_)},
        {"ExpireDate", TwimeFieldValue::timestamp(gtd ? params.expire_date_ns : kTwimeTimestampNull)},
        {"Price", TwimeFieldValue::decimal(params.price_mantissa)},
        {"SecurityID", TwimeFieldValue::signed_integer(params.security_id)},
        {"ClOrdLinkID", TwimeFieldValue::signed_integer(params.cl_ord_link_id)},
        {"OrderQty", TwimeFieldValue::unsigned_integer(params.quantity)},
        {"ComplianceID", TwimeFieldValue::enum_name(config_.compliance_id)},
        {"TimeInForce", TwimeFieldValue::enum_name(time_in_force_name(params.time_in_force))},
        {"Side", TwimeFieldValue::enum_name(side_name(params.side))},
        {"ClientFlags", TwimeFieldValue::unsigned_integer(0)},
        {"Account", TwimeFieldValue::string(params.account)},
    };

    return send(
        TwimeOrderRequestRecord{
            .cl_ord_id = next_cl_ord_id_,
            .kind = TwimeOrderRequestKind::NewOrder,
            .security_id = params.security_id,
            .price_mantissa = params.price_mantissa,
            .quantity = params.quantity,
        },
        request);
}

TwimeOrderSubmitResult TwimeOrderFlow::submit_cancel(const TwimeCancelOrderParams& params) {
    if (const auto refused = precheck(TwimeOrderRequestKind::Cancel)) {
        return {.status = *refused};
    }
    if (params.order_id <= 0 || params.security_id <= 0 || params.security_id == kInt32Null ||
        params.account.size() > kAccountLength) {
        return {.status = TwimeOrderSubmitStatus::InvalidParameters};
    }
    if (const auto it = orders_.find(params.order_id); it != orders_.end()) {
        if (!is_open(it->second.state)) {
            return {.status = TwimeOrderSubmitStatus::OrderNotActive};
        }
        if (it->second.busy_cl_ord_id != 0) {
            // A cancel may supersede a request whose outcome is unknown, but not one still awaiting its reply.
            const auto busy = requests_.find(it->second.busy_cl_ord_id);
            if (busy != requests_.end() && busy->second.state == TwimeOrderRequestState::PendingAck) {
                return {.status = TwimeOrderSubmitStatus::OrderBusy};
            }
        }
    }

    TwimeEncodeRequest request;
    request.message_name = "OrderCancelRequest";
    request.template_id = kTemplateOrderCancelRequest;
    request.fields = {
        {"ClOrdID", TwimeFieldValue::unsigned_integer(next_cl_ord_id_)},
        {"OrderID", TwimeFieldValue::signed_integer(params.order_id)},
        {"SecurityID", TwimeFieldValue::signed_integer(params.security_id)},
        {"ClientFlags", TwimeFieldValue::unsigned_integer(0)},
        {"Account", TwimeFieldValue::string(params.account)},
    };

    return send(
        TwimeOrderRequestRecord{
            .cl_ord_id = next_cl_ord_id_,
            .kind = TwimeOrderRequestKind::Cancel,
            .target_order_id = params.order_id,
            .security_id = params.security_id,
        },
        request);
}

TwimeOrderSubmitResult TwimeOrderFlow::submit_replace(const TwimeReplaceOrderParams& params) {
    if (const auto refused = precheck(TwimeOrderRequestKind::Replace)) {
        return {.status = *refused};
    }
    if (params.order_id <= 0 || params.security_id <= 0 || params.security_id == kInt32Null || params.quantity == 0 ||
        params.cl_ord_link_id == kInt32Null || params.account.size() > kAccountLength) {
        return {.status = TwimeOrderSubmitStatus::InvalidParameters};
    }
    if (const auto it = orders_.find(params.order_id); it != orders_.end()) {
        if (!is_open(it->second.state)) {
            return {.status = TwimeOrderSubmitStatus::OrderNotActive};
        }
        if (it->second.busy_cl_ord_id != 0) {
            return {.status = TwimeOrderSubmitStatus::OrderBusy};
        }
    }

    TwimeEncodeRequest request;
    request.message_name = "OrderReplaceRequest";
    request.template_id = kTemplateOrderReplaceRequest;
    request.fields = {
        {"ClOrdID", TwimeFieldValue::unsigned_integer(next_cl_ord_id_)},
        {"OrderID", TwimeFieldValue::signed_integer(params.order_id)},
        {"Price", TwimeFieldValue::decimal(params.price_mantissa)},
        {"OrderQty", TwimeFieldValue::unsigned_integer(params.quantity)},
        {"ClOrdLinkID", TwimeFieldValue::signed_integer(params.cl_ord_link_id)},
        {"SecurityID", TwimeFieldValue::signed_integer(params.security_id)},
        {"ComplianceID", TwimeFieldValue::enum_name(config_.compliance_id)},
        {"Mode", TwimeFieldValue::enum_name(replace_mode_name(params.mode))},
        {"ClientFlags", TwimeFieldValue::unsigned_integer(0)},
        {"Account", TwimeFieldValue::string(params.account)},
    };

    return send(
        TwimeOrderRequestRecord{
            .cl_ord_id = next_cl_ord_id_,
            .kind = TwimeOrderRequestKind::Replace,
            .target_order_id = params.order_id,
            .security_id = params.security_id,
            .price_mantissa = params.price_mantissa,
            .quantity = params.quantity,
        },
        request);
}

TwimeOrderSubmitResult TwimeOrderFlow::submit_mass_cancel(const TwimeMassCancelParams& params) {
    if (const auto refused = precheck(TwimeOrderRequestKind::MassCancel)) {
        return {.status = *refused};
    }
    if ((params.security_id.has_value() && (*params.security_id <= 0 || *params.security_id == kInt32Null)) ||
        (params.cl_ord_link_id.has_value() && *params.cl_ord_link_id == kInt32Null) ||
        (params.security_type_mask & ~kSecurityTypeKnownBits) != 0 || params.account.size() > kAccountLength ||
        params.security_group.size() > kSecurityGroupLength) {
        return {.status = TwimeOrderSubmitStatus::InvalidParameters};
    }

    TwimeEncodeRequest request;
    request.message_name = "OrderMassCancelRequest";
    request.template_id = kTemplateOrderMassCancelRequest;
    request.fields = {
        {"ClOrdID", TwimeFieldValue::unsigned_integer(next_cl_ord_id_)},
        {"ClOrdLinkID", TwimeFieldValue::signed_integer(params.cl_ord_link_id.value_or(kInt32Null))},
        {"SecurityID", TwimeFieldValue::signed_integer(params.security_id.value_or(kInt32Null))},
        {"SecurityType", TwimeFieldValue::unsigned_integer(params.security_type_mask)},
        {"Side", TwimeFieldValue::enum_name(mass_cancel_side_name(params.side))},
        {"Account", TwimeFieldValue::string(params.account)},
        {"SecurityGroup", TwimeFieldValue::string(params.security_group)},
    };

    return send(
        TwimeOrderRequestRecord{
            .cl_ord_id = next_cl_ord_id_,
            .kind = TwimeOrderRequestKind::MassCancel,
            .security_id = params.security_id.value_or(0),
        },
        request);
}

bool TwimeOrderFlow::resolve_uncertain_as_not_applied(std::uint64_t cl_ord_id) {
    const auto it = requests_.find(cl_ord_id);
    if (it == requests_.end() || it->second.state != TwimeOrderRequestState::Uncertain) {
        return false;
    }
    close_request(it->second, TwimeOrderRequestState::ResolvedNotApplied);
    release_busy_order(it->second);
    events_.push_back(TwimeOrderFlowEvent{
        .type = TwimeOrderFlowEventType::RequestResolvedNotApplied,
        .request_kind = it->second.kind,
        .cl_ord_id = cl_ord_id,
        .order_id = it->second.target_order_id,
    });
    return true;
}

const TwimeOrderRequestRecord* TwimeOrderFlow::find_request(std::uint64_t cl_ord_id) const {
    const auto it = requests_.find(cl_ord_id);
    return it == requests_.end() ? nullptr : &it->second;
}

const TwimeTrackedOrder* TwimeOrderFlow::find_order(std::int64_t order_id) const {
    const auto it = orders_.find(order_id);
    return it == orders_.end() ? nullptr : &it->second;
}

std::size_t TwimeOrderFlow::pending_request_count() const noexcept {
    return pending_requests_;
}

std::size_t TwimeOrderFlow::uncertain_request_count() const noexcept {
    return uncertain_requests_;
}

std::uint64_t TwimeOrderFlow::next_cl_ord_id() const noexcept {
    return next_cl_ord_id_;
}

std::uint64_t TwimeOrderFlow::flood_penalty_until_ms() const noexcept {
    return flood_penalty_until_ms_;
}

const TwimeOrderFlowCounters& TwimeOrderFlow::counters() const noexcept {
    return counters_;
}

std::vector<TwimeOrderFlowEvent> TwimeOrderFlow::drain_events() {
    return std::exchange(events_, {});
}

TwimeOrderRequestRecord* TwimeOrderFlow::claim_request(std::uint64_t cl_ord_id, TwimeOrderRequestKind kind) {
    const auto it = requests_.find(cl_ord_id);
    if (it == requests_.end() || it->second.kind != kind || !awaits_outcome(it->second.state)) {
        return nullptr;
    }
    return &it->second;
}

void TwimeOrderFlow::close_request(TwimeOrderRequestRecord& record, TwimeOrderRequestState state) {
    if (record.state == TwimeOrderRequestState::PendingAck) {
        --pending_requests_;
    } else if (record.state == TwimeOrderRequestState::Uncertain) {
        --uncertain_requests_;
    }
    record.state = state;
    if (state == TwimeOrderRequestState::Uncertain) {
        ++uncertain_requests_;
    } else if (state == TwimeOrderRequestState::Accepted) {
        ++counters_.requests_accepted;
    } else if (state != TwimeOrderRequestState::ResolvedNotApplied) {
        ++counters_.requests_rejected;
    }
}

void TwimeOrderFlow::release_busy_order(const TwimeOrderRequestRecord& record) {
    if (record.target_order_id == 0) {
        return;
    }
    const auto it = orders_.find(record.target_order_id);
    if (it != orders_.end() && it->second.busy_cl_ord_id == record.cl_ord_id) {
        it->second.busy_cl_ord_id = 0;
    }
}

void TwimeOrderFlow::reject_request(const DecodedTwimeMessage& message, TwimeOrderRequestState state,
                                    std::int64_t reason_code, std::uint64_t sequence_number) {
    const auto cl_ord_id = unsigned_or_zero(message, "ClOrdID");
    const auto it = requests_.find(cl_ord_id);
    if (it == requests_.end() || !awaits_outcome(it->second.state)) {
        ++counters_.unmatched_responses;
        events_.push_back(TwimeOrderFlowEvent{
            .type = TwimeOrderFlowEventType::UnmatchedResponse,
            .cl_ord_id = cl_ord_id,
            .reason_code = reason_code,
            .template_id = message.header.template_id,
            .sequence_number = sequence_number,
        });
        return;
    }

    auto& record = it->second;
    record.reject_code = reason_code;
    close_request(record, state);
    release_busy_order(record);
    events_.push_back(TwimeOrderFlowEvent{
        .type = TwimeOrderFlowEventType::RequestRejected,
        .request_kind = record.kind,
        .cl_ord_id = cl_ord_id,
        .order_id = record.target_order_id,
        .reason_code = reason_code,
        .template_id = message.header.template_id,
        .sequence_number = sequence_number,
    });
}

void TwimeOrderFlow::on_twime_inbound_message(const DecodedTwimeMessage& message, std::uint64_t sequence_number,
                                              bool retransmitted) {
    const auto template_id = message.header.template_id;
    const auto cl_ord_id = unsigned_or_zero(message, "ClOrdID");

    const auto note_unmatched = [&](std::int64_t order_id) {
        if (requests_.contains(cl_ord_id)) {
            return;
        }
        ++counters_.unmatched_responses;
        events_.push_back(TwimeOrderFlowEvent{
            .type = TwimeOrderFlowEventType::UnmatchedResponse,
            .cl_ord_id = cl_ord_id,
            .order_id = order_id,
            .template_id = template_id,
            .sequence_number = sequence_number,
            .retransmitted = retransmitted,
        });
    };

    switch (template_id) {
    case kTemplateBusinessReject:
        reject_request(message, TwimeOrderRequestState::RejectedBusiness, signed_or_zero(message, "OrdRejReason"),
                       sequence_number);
        return;
    case kTemplateSessionReject:
        reject_request(message, TwimeOrderRequestState::RejectedSession,
                       static_cast<std::int64_t>(unsigned_or_zero(message, "SessionRejectReason")), sequence_number);
        return;
    case kTemplateFloodReject: {
        const auto penalty_ms = unsigned_or_zero(message, "PenaltyRemain");
        flood_penalty_until_ms_ = std::max(flood_penalty_until_ms_, clock_.now_ms() + penalty_ms);
        reject_request(message, TwimeOrderRequestState::RejectedFlood, static_cast<std::int64_t>(penalty_ms),
                       sequence_number);
        events_.push_back(TwimeOrderFlowEvent{
            .type = TwimeOrderFlowEventType::FloodPenaltyStarted,
            .cl_ord_id = cl_ord_id,
            .reason_code = static_cast<std::int64_t>(penalty_ms),
            .template_id = template_id,
        });
        return;
    }
    case kTemplateNewOrderSingleResponse: {
        const auto order_id = signed_or_zero(message, "OrderID");
        const auto order_qty = static_cast<std::uint32_t>(unsigned_or_zero(message, "OrderQty"));
        if (auto* record = claim_request(cl_ord_id, TwimeOrderRequestKind::NewOrder)) {
            record->result_order_id = order_id;
            close_request(*record, TwimeOrderRequestState::Accepted);
        } else {
            note_unmatched(order_id);
        }
        // A repeated response must not reset fills already applied to the order.
        const auto [it, inserted] = orders_.try_emplace(order_id);
        if (inserted) {
            it->second = TwimeTrackedOrder{
                .order_id = order_id,
                .cl_ord_id = cl_ord_id,
                .security_id = static_cast<std::int32_t>(signed_or_zero(message, "SecurityID")),
                .side = side_from_wire(unsigned_or_zero(message, "Side")),
                .price_mantissa = decimal_or_zero(message, "Price"),
                .order_qty = order_qty,
                .leaves_qty = order_qty,
                .last_inbound_sequence_number = sequence_number,
            };
        }
        events_.push_back(TwimeOrderFlowEvent{
            .type = TwimeOrderFlowEventType::OrderAccepted,
            .request_kind = TwimeOrderRequestKind::NewOrder,
            .cl_ord_id = cl_ord_id,
            .order_id = order_id,
            .price_mantissa = decimal_or_zero(message, "Price"),
            .leaves_qty = order_qty,
            .template_id = template_id,
            .sequence_number = sequence_number,
            .retransmitted = retransmitted,
        });
        return;
    }
    case kTemplateOrderCancelResponse: {
        const auto order_id = signed_or_zero(message, "OrderID");
        if (auto* record = claim_request(cl_ord_id, TwimeOrderRequestKind::Cancel)) {
            record->result_order_id = order_id;
            close_request(*record, TwimeOrderRequestState::Accepted);
        } else {
            note_unmatched(order_id);
        }
        auto& order = orders_[order_id];
        order.order_id = order_id;
        order.cancelled_qty = static_cast<std::uint32_t>(unsigned_or_zero(message, "OrderQty"));
        order.leaves_qty = 0;
        if (order.state != TwimeTrackedOrderState::Filled && order.state != TwimeTrackedOrderState::Replaced) {
            order.state = TwimeTrackedOrderState::Cancelled;
        }
        if (order.busy_cl_ord_id == cl_ord_id) {
            order.busy_cl_ord_id = 0;
        }
        order.last_inbound_sequence_number = sequence_number;
        events_.push_back(TwimeOrderFlowEvent{
            .type = TwimeOrderFlowEventType::OrderCancelled,
            .request_kind = TwimeOrderRequestKind::Cancel,
            .cl_ord_id = cl_ord_id,
            .order_id = order_id,
            .last_qty = order.cancelled_qty,
            .template_id = template_id,
            .sequence_number = sequence_number,
            .retransmitted = retransmitted,
        });
        return;
    }
    case kTemplateOrderReplaceResponse: {
        const auto order_id = signed_or_zero(message, "OrderID");
        const auto prev_order_id = signed_or_zero(message, "PrevOrderID");
        const auto order_qty = static_cast<std::uint32_t>(unsigned_or_zero(message, "OrderQty"));
        if (auto* record = claim_request(cl_ord_id, TwimeOrderRequestKind::Replace)) {
            record->result_order_id = order_id;
            close_request(*record, TwimeOrderRequestState::Accepted);
        } else {
            note_unmatched(order_id);
        }

        auto& previous = orders_[prev_order_id];
        previous.order_id = prev_order_id;
        previous.leaves_qty = 0;
        if (previous.state != TwimeTrackedOrderState::Filled && previous.state != TwimeTrackedOrderState::Cancelled) {
            previous.state = TwimeTrackedOrderState::Replaced;
        }
        if (previous.busy_cl_ord_id == cl_ord_id) {
            previous.busy_cl_ord_id = 0;
        }
        previous.last_inbound_sequence_number = sequence_number;
        const auto security_id = previous.security_id;
        const auto side = previous.side;

        const auto [it, inserted] = orders_.try_emplace(order_id);
        if (inserted) {
            it->second = TwimeTrackedOrder{
                .order_id = order_id,
                .cl_ord_id = cl_ord_id,
                .prev_order_id = prev_order_id,
                .security_id = security_id,
                .side = side,
                .price_mantissa = decimal_or_zero(message, "Price"),
                .order_qty = order_qty,
                .leaves_qty = order_qty,
                .last_inbound_sequence_number = sequence_number,
            };
        }
        events_.push_back(TwimeOrderFlowEvent{
            .type = TwimeOrderFlowEventType::OrderReplaced,
            .request_kind = TwimeOrderRequestKind::Replace,
            .cl_ord_id = cl_ord_id,
            .order_id = order_id,
            .prev_order_id = prev_order_id,
            .price_mantissa = decimal_or_zero(message, "Price"),
            .leaves_qty = order_qty,
            .template_id = template_id,
            .sequence_number = sequence_number,
            .retransmitted = retransmitted,
        });
        return;
    }
    case kTemplateOrderMassCancelResponse: {
        const auto affected = static_cast<std::int32_t>(signed_or_zero(message, "TotalAffectedOrders"));
        if (auto* record = claim_request(cl_ord_id, TwimeOrderRequestKind::MassCancel)) {
            record->total_affected_orders = affected;
            close_request(*record, TwimeOrderRequestState::Accepted);
        } else {
            note_unmatched(0);
        }
        // Per-order state is not inferred from the count: each order changes only on its own response.
        events_.push_back(TwimeOrderFlowEvent{
            .type = TwimeOrderFlowEventType::MassCancelAccepted,
            .request_kind = TwimeOrderRequestKind::MassCancel,
            .cl_ord_id = cl_ord_id,
            .total_affected_orders = affected,
            .template_id = template_id,
            .sequence_number = sequence_number,
            .retransmitted = retransmitted,
        });
        return;
    }
    case kTemplateExecutionSingleReport:
    case kTemplateExecutionMultilegReport: {
        const auto order_id = signed_or_zero(message, "OrderID");
        const auto last_qty = static_cast<std::uint32_t>(unsigned_or_zero(message, "LastQty"));
        const auto leaves_qty = static_cast<std::uint32_t>(unsigned_or_zero(message, "OrderQty"));
        const auto [it, inserted] = orders_.try_emplace(order_id);
        auto& order = it->second;
        if (inserted) {
            order.order_id = order_id;
            order.cl_ord_id = cl_ord_id;
            order.security_id = static_cast<std::int32_t>(signed_or_zero(message, "SecurityID"));
            order.side = side_from_wire(unsigned_or_zero(message, "Side"));
            order.order_qty = last_qty + leaves_qty;
        }
        order.filled_qty += last_qty;
        order.leaves_qty = leaves_qty;
        if (is_open(order.state)) {
            order.state = leaves_qty == 0 ? TwimeTrackedOrderState::Filled : TwimeTrackedOrderState::PartiallyFilled;
        }
        order.last_inbound_sequence_number = sequence_number;
        ++counters_.executions;
        events_.push_back(TwimeOrderFlowEvent{
            .type = TwimeOrderFlowEventType::OrderExecution,
            .cl_ord_id = cl_ord_id,
            .order_id = order_id,
            .trade_id = signed_or_zero(message, "TrdMatchID"),
            .price_mantissa = decimal_or_zero(message, "LastPx"),
            .last_qty = last_qty,
            .leaves_qty = leaves_qty,
            .template_id = template_id,
            .sequence_number = sequence_number,
            .retransmitted = retransmitted,
        });
        return;
    }
    default:
        if (message.metadata != nullptr && message.metadata->layer == TwimeLayer::Application) {
            // EmptyBook, SystemEvent and iceberg responses are not interpreted in this phase.
            ++counters_.ignored_application_messages;
        }
        return;
    }
}

void TwimeOrderFlow::on_twime_session_state_changed(TwimeSessionState state) {
    if (state != TwimeSessionState::Faulted && state != TwimeSessionState::Terminated &&
        state != TwimeSessionState::Rejected) {
        return;
    }
    if (pending_requests_ == 0) {
        return;
    }

    std::vector<std::uint64_t> affected;
    affected.reserve(pending_requests_);
    for (const auto& [cl_ord_id, record] : requests_) {
        if (record.state == TwimeOrderRequestState::PendingAck) {
            affected.push_back(cl_ord_id);
        }
    }
    std::sort(affected.begin(), affected.end());
    for (const auto cl_ord_id : affected) {
        auto& record = requests_.at(cl_ord_id);
        close_request(record, TwimeOrderRequestState::Uncertain);
        events_.push_back(TwimeOrderFlowEvent{
            .type = TwimeOrderFlowEventType::RequestUncertain,
            .request_kind = record.kind,
            .cl_ord_id = cl_ord_id,
            .order_id = record.target_order_id,
        });
    }
}

} // namespace moex::twime_trade
