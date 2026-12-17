#include "moex/twime_trade/twime_order_flow.hpp"

#include "moex/twime_trade/twime_cl_ord_id_store.hpp"

#include "moex/twime_sbe/twime_schema.hpp"
#include "twime_generated_messages.hpp"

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
using moex::twime_sbe::TwimeTemplateId;

constexpr std::int32_t kInt32Null = std::numeric_limits<std::int32_t>::max();
constexpr std::uint32_t kUInt32Null = std::numeric_limits<std::uint32_t>::max();
constexpr std::uint64_t kClOrdIdNull = std::numeric_limits<std::uint64_t>::max();
// Decimal5 mantissa range from the specification (2.1.2).
constexpr std::int64_t kMaxPriceMantissa = 9'999'999'999'999'999;
constexpr std::size_t kAccountLength = 7;
constexpr std::size_t kSecurityGroupLength = 25;
constexpr std::uint8_t kSecurityTypeKnownBits =
    kTwimeSecurityTypeFuture | kTwimeSecurityTypeOption | kTwimeSecurityTypeMultileg;
constexpr std::uint8_t kClientFlagKnownBits = kTwimeClientFlagDontCheckLimits | kTwimeClientFlagNccRequest;
// FlagsSet bit 27: the trade is part of a multileg trade.
constexpr std::uint64_t kFlagMultiLegTrade = 1ULL << 27;

const DecodedTwimeField* find_field(const DecodedTwimeMessage& message, std::string_view name) {
    for (const auto& field : message.fields) {
        if (field.metadata != nullptr && field.metadata->name == name) {
            return &field;
        }
    }
    return nullptr;
}

// Null values read as zero: a ClOrdID of zero therefore means "null" (an unsolicited message).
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
    if (field == nullptr) {
        return 0;
    }
    if (field->metadata->nullable && field->metadata->has_null_value &&
        static_cast<std::uint64_t>(field->value.signed_value) == field->metadata->null_value) {
        return 0;
    }
    return field->value.signed_value;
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

// Wire values of the schema enums. An out-of-range enum value (only reachable through a cast) maps to nothing,
// and the request is refused instead of being sent with a default.
std::optional<std::uint8_t> side_wire(TwimeOrderSide side) {
    switch (side) {
    case TwimeOrderSide::Buy:
        return 1;
    case TwimeOrderSide::Sell:
        return 2;
    }
    return std::nullopt;
}

std::optional<std::uint8_t> time_in_force_wire(TwimeOrderTimeInForce value) {
    switch (value) {
    case TwimeOrderTimeInForce::Day:
        return 0;
    case TwimeOrderTimeInForce::IOC:
        return 3;
    case TwimeOrderTimeInForce::FOK:
        return 4;
    case TwimeOrderTimeInForce::GTD:
        return 6;
    case TwimeOrderTimeInForce::BOC:
        return 122;
    }
    return std::nullopt;
}

std::optional<std::uint8_t> replace_mode_wire(TwimeOrderReplaceMode value) {
    switch (value) {
    case TwimeOrderReplaceMode::DontChangeOrderQty:
        return 0;
    case TwimeOrderReplaceMode::ChangeOrderQty:
        return 1;
    case TwimeOrderReplaceMode::CheckOrderQtyAndCancelOrder:
        return 2;
    case TwimeOrderReplaceMode::FixStyleReplace:
        return 3;
    }
    return std::nullopt;
}

std::optional<std::uint8_t> mass_cancel_side_wire(TwimeMassCancelSide value) {
    switch (value) {
    case TwimeMassCancelSide::AllOrders:
        return 89;
    case TwimeMassCancelSide::Buy:
        return 1;
    case TwimeMassCancelSide::Sell:
        return 2;
    }
    return std::nullopt;
}

bool is_alphanumeric(char ch) {
    return (ch >= '0' && ch <= '9') || (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z');
}

// The 7-character client code (a 4-character firm code and a 3-character client code). Padding bytes or spaces
// would encode as a shorter or empty code, so every character must be a letter or digit.
bool valid_account(std::string_view account) {
    return account.size() == kAccountLength && std::all_of(account.begin(), account.end(), is_alphanumeric);
}

// A mass cancel may end the code in "%%%" to mean every client account of the firm (specification 4.1.8).
bool valid_mass_cancel_account(std::string_view account) {
    return account.size() == kAccountLength && std::all_of(account.begin(), account.begin() + 4, is_alphanumeric) &&
           (account.substr(4) == "%%%" || std::all_of(account.begin() + 4, account.end(), is_alphanumeric));
}

bool valid_security_id(std::int32_t security_id) {
    return security_id > 0 && security_id != kInt32Null;
}

bool valid_quantity(std::uint32_t quantity) {
    return quantity != 0 && quantity != kUInt32Null;
}

bool valid_price(std::int64_t mantissa) {
    return mantissa >= -kMaxPriceMantissa && mantissa <= kMaxPriceMantissa;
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

bool session_closed(TwimeSessionState state) {
    return state == TwimeSessionState::Faulted || state == TwimeSessionState::Terminated ||
           state == TwimeSessionState::Rejected;
}

} // namespace

TwimeOrderFlow::TwimeOrderFlow(TwimeOrderFlowConfig config, TwimeSession& session, TwimeSessionClock& clock)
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

bool TwimeOrderFlow::target_busy_with_pending_request(std::int64_t order_id) const {
    const auto busy = busy_targets_.find(order_id);
    if (busy == busy_targets_.end()) {
        return false;
    }
    const auto request = requests_.find(busy->second);
    return request != requests_.end() && request->second.state == TwimeOrderRequestState::PendingAck;
}

TwimeOrderSubmitResult TwimeOrderFlow::send(TwimeOrderRequestRecord record, const TwimeEncodeRequest& request) {
    const auto cl_ord_id = record.cl_ord_id;
    if (config_.cl_ord_id_store != nullptr && !config_.cl_ord_id_store->reserve(cl_ord_id)) {
        return TwimeOrderSubmitResult{.status = TwimeOrderSubmitStatus::ClOrdIdNotReserved};
    }
    const auto target_order_id = record.target_order_id;
    record.state = TwimeOrderRequestState::PendingAck;
    record.sent_at_ms = clock_.now_ms();

    // Register before sending, so that responses and session callbacks during the call find the request.
    std::optional<std::uint64_t> previous_busy;
    if (target_order_id != 0) {
        if (const auto it = busy_targets_.find(target_order_id); it != busy_targets_.end()) {
            previous_busy = it->second;
        }
        mark_busy(target_order_id, cl_ord_id);
    }
    const auto kind = record.kind;
    requests_.emplace(cl_ord_id, std::move(record));
    ++pending_requests_;

    submitting_cl_ord_id_ = cl_ord_id;
    const auto sent = session_.send_application_message(request);
    submitting_cl_ord_id_ = 0;

    TwimeOrderSubmitResult result;
    result.cl_ord_id = cl_ord_id;
    result.sequence_number = sent.sequence_number;
    result.retry_after_ms = sent.retry_after_ms;

    switch (sent.status) {
    case TwimeApplicationSendStatus::Sent:
        result.status = TwimeOrderSubmitStatus::Sent;
        break;
    case TwimeApplicationSendStatus::NotSentSessionFaulted:
        result.status = TwimeOrderSubmitStatus::NotSentSessionFaulted;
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

    if (result.status != TwimeOrderSubmitStatus::Sent) {
        // Nothing of this request reached the exchange: forget it and reuse the ClOrdID.
        requests_.erase(cl_ord_id);
        --pending_requests_;
        if (target_order_id != 0) {
            busy_targets_.erase(target_order_id);
            if (const auto order = orders_.find(target_order_id); order != orders_.end()) {
                order->second.busy_cl_ord_id = 0;
            }
            if (previous_busy.has_value()) {
                mark_busy(target_order_id, *previous_busy);
            }
        }
        result.cl_ord_id = 0;
        result.sequence_number = 0;
        return result;
    }

    ++next_cl_ord_id_;
    ++counters_.requests_sent;
    auto& stored = requests_.at(cl_ord_id);
    stored.outbound_sequence_number = sent.sequence_number;
    events_.push_back(TwimeOrderFlowEvent{
        .type = TwimeOrderFlowEventType::RequestSent,
        .request_kind = kind,
        .cl_ord_id = cl_ord_id,
        .order_id = target_order_id,
        .template_id = request.template_id,
        .sequence_number = sent.sequence_number,
    });
    if (session_closed(session_.state()) && stored.state == TwimeOrderRequestState::PendingAck) {
        // The message left before the session ended, so its outcome is unknown.
        close_request(stored, TwimeOrderRequestState::Uncertain);
        events_.push_back(TwimeOrderFlowEvent{
            .type = TwimeOrderFlowEventType::RequestUncertain,
            .request_kind = kind,
            .cl_ord_id = cl_ord_id,
            .order_id = target_order_id,
        });
    }
    return result;
}

TwimeOrderSubmitResult TwimeOrderFlow::submit_new_order(const TwimeNewOrderParams& params) {
    if (const auto refused = precheck(TwimeOrderRequestKind::NewOrder)) {
        return {.status = *refused};
    }
    const bool gtd = params.time_in_force == TwimeOrderTimeInForce::GTD;
    const auto side = side_wire(params.side);
    const auto time_in_force = time_in_force_wire(params.time_in_force);
    if (!side || !time_in_force || !valid_security_id(params.security_id) || !valid_quantity(params.quantity) ||
        !valid_price(params.price_mantissa) || params.cl_ord_link_id == kInt32Null || !valid_account(params.account) ||
        gtd != (params.expire_date_ns != 0) || params.expire_date_ns == kTwimeTimestampNull ||
        (params.client_flags & ~kClientFlagKnownBits) != 0) {
        return {.status = TwimeOrderSubmitStatus::InvalidParameters};
    }

    TwimeEncodeRequest request;
    if (params.iceberg.has_value()) {
        const auto& iceberg = *params.iceberg;
        // NewOrderIceberg has no TimeInForce: it is a Day order, or a multi-day one when ExpireDate is set.
        const bool day = params.time_in_force == TwimeOrderTimeInForce::Day;
        if (iceberg.display_qty == 0 || iceberg.display_qty > params.quantity ||
            iceberg.display_qty == kUInt32Null || iceberg.display_variance_qty == kUInt32Null ||
            iceberg.display_variance_qty >= iceberg.display_qty || (!iceberg.extended && !day && !gtd)) {
            return {.status = TwimeOrderSubmitStatus::InvalidParameters};
        }
        request.message_name = iceberg.extended ? "NewOrderIcebergX" : "NewOrderIceberg";
        request.template_id = static_cast<std::uint16_t>(iceberg.extended ? TwimeTemplateId::NewOrderIcebergX
                                                                          : TwimeTemplateId::NewOrderIceberg);
        request.fields = {
            {"ClOrdID", TwimeFieldValue::unsigned_integer(next_cl_ord_id_)},
            {"ExpireDate", TwimeFieldValue::timestamp(gtd ? params.expire_date_ns : kTwimeTimestampNull)},
            {"Price", TwimeFieldValue::decimal(params.price_mantissa)},
            {"SecurityID", TwimeFieldValue::signed_integer(params.security_id)},
            {"ClOrdLinkID", TwimeFieldValue::signed_integer(params.cl_ord_link_id)},
            {"DisplayQty", TwimeFieldValue::unsigned_integer(iceberg.display_qty)},
            {"DisplayVarianceQty", TwimeFieldValue::unsigned_integer(iceberg.display_variance_qty)},
            {"OrderQty", TwimeFieldValue::unsigned_integer(params.quantity)},
            {"ComplianceID", TwimeFieldValue::enum_name(config_.compliance_id)},
        };
        if (iceberg.extended) {
            request.fields.push_back({"TimeInForce", TwimeFieldValue::unsigned_integer(*time_in_force)});
        }
        request.fields.push_back({"Side", TwimeFieldValue::unsigned_integer(*side)});
        request.fields.push_back({"ClientFlags", TwimeFieldValue::unsigned_integer(params.client_flags)});
        request.fields.push_back({"Account", TwimeFieldValue::string(params.account)});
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
    request.message_name = "NewOrderSingle";
    request.template_id = static_cast<std::uint16_t>(TwimeTemplateId::NewOrderSingle);
    request.fields = {
        {"ClOrdID", TwimeFieldValue::unsigned_integer(next_cl_ord_id_)},
        {"ExpireDate", TwimeFieldValue::timestamp(gtd ? params.expire_date_ns : kTwimeTimestampNull)},
        {"Price", TwimeFieldValue::decimal(params.price_mantissa)},
        {"SecurityID", TwimeFieldValue::signed_integer(params.security_id)},
        {"ClOrdLinkID", TwimeFieldValue::signed_integer(params.cl_ord_link_id)},
        {"OrderQty", TwimeFieldValue::unsigned_integer(params.quantity)},
        {"ComplianceID", TwimeFieldValue::enum_name(config_.compliance_id)},
        {"TimeInForce", TwimeFieldValue::unsigned_integer(*time_in_force)},
        {"Side", TwimeFieldValue::unsigned_integer(*side)},
        {"ClientFlags", TwimeFieldValue::unsigned_integer(params.client_flags)},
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
    if (params.order_id <= 0 || !valid_security_id(params.security_id) || !valid_account(params.account) ||
        (params.client_flags & ~kClientFlagKnownBits) != 0) {
        return {.status = TwimeOrderSubmitStatus::InvalidParameters};
    }
    if (const auto it = orders_.find(params.order_id); it != orders_.end() && !is_open(it->second.state)) {
        return {.status = TwimeOrderSubmitStatus::OrderNotActive};
    }
    // A cancel may supersede a request whose outcome is unknown, but not one still awaiting its reply. This holds
    // for orders this instance has not seen as well.
    if (target_busy_with_pending_request(params.order_id)) {
        return {.status = TwimeOrderSubmitStatus::OrderBusy};
    }

    TwimeEncodeRequest request;
    // The two cancel requests have the same fields; an iceberg order is cancelled with its own message.
    request.message_name = params.iceberg ? "OrderIcebergCancelRequest" : "OrderCancelRequest";
    request.template_id = static_cast<std::uint16_t>(params.iceberg ? TwimeTemplateId::OrderIcebergCancelRequest
                                                                    : TwimeTemplateId::OrderCancelRequest);
    request.fields = {
        {"ClOrdID", TwimeFieldValue::unsigned_integer(next_cl_ord_id_)},
        {"OrderID", TwimeFieldValue::signed_integer(params.order_id)},
        {"SecurityID", TwimeFieldValue::signed_integer(params.security_id)},
        {"ClientFlags", TwimeFieldValue::unsigned_integer(params.client_flags)},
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
    const auto mode = replace_mode_wire(params.mode);
    if (!mode || params.order_id <= 0 || !valid_security_id(params.security_id) || !valid_quantity(params.quantity) ||
        !valid_price(params.price_mantissa) || params.cl_ord_link_id == kInt32Null || !valid_account(params.account) ||
        (params.client_flags & ~kClientFlagKnownBits) != 0 ||
        (params.iceberg && params.mode != TwimeOrderReplaceMode::DontChangeOrderQty)) {
        return {.status = TwimeOrderSubmitStatus::InvalidParameters};
    }
    if (const auto it = orders_.find(params.order_id); it != orders_.end() && !is_open(it->second.state)) {
        return {.status = TwimeOrderSubmitStatus::OrderNotActive};
    }
    if (busy_targets_.contains(params.order_id)) {
        return {.status = TwimeOrderSubmitStatus::OrderBusy};
    }

    TwimeEncodeRequest request;
    if (params.iceberg) {
        request.message_name = "OrderIcebergReplaceRequest";
        request.template_id = static_cast<std::uint16_t>(TwimeTemplateId::OrderIcebergReplaceRequest);
        request.fields = {
            {"ClOrdID", TwimeFieldValue::unsigned_integer(next_cl_ord_id_)},
            {"OrderID", TwimeFieldValue::signed_integer(params.order_id)},
            {"Price", TwimeFieldValue::decimal(params.price_mantissa)},
            {"ClOrdLinkID", TwimeFieldValue::signed_integer(params.cl_ord_link_id)},
            {"SecurityID", TwimeFieldValue::signed_integer(params.security_id)},
            {"ComplianceID", TwimeFieldValue::enum_name(config_.compliance_id)},
            {"ClientFlags", TwimeFieldValue::unsigned_integer(params.client_flags)},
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
                .replace_mode = params.mode,
            },
            request);
    }
    request.message_name = "OrderReplaceRequest";
    request.template_id = static_cast<std::uint16_t>(TwimeTemplateId::OrderReplaceRequest);
    request.fields = {
        {"ClOrdID", TwimeFieldValue::unsigned_integer(next_cl_ord_id_)},
        {"OrderID", TwimeFieldValue::signed_integer(params.order_id)},
        {"Price", TwimeFieldValue::decimal(params.price_mantissa)},
        {"OrderQty", TwimeFieldValue::unsigned_integer(params.quantity)},
        {"ClOrdLinkID", TwimeFieldValue::signed_integer(params.cl_ord_link_id)},
        {"SecurityID", TwimeFieldValue::signed_integer(params.security_id)},
        {"ComplianceID", TwimeFieldValue::enum_name(config_.compliance_id)},
        {"Mode", TwimeFieldValue::unsigned_integer(*mode)},
        {"ClientFlags", TwimeFieldValue::unsigned_integer(params.client_flags)},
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
            .replace_mode = params.mode,
        },
        request);
}

TwimeOrderSubmitResult TwimeOrderFlow::submit_mass_cancel(const TwimeMassCancelParams& params) {
    if (const auto refused = precheck(TwimeOrderRequestKind::MassCancel)) {
        return {.status = *refused};
    }
    const auto side = mass_cancel_side_wire(params.side);
    if (!side || (params.security_id.has_value() && !valid_security_id(*params.security_id)) ||
        (params.cl_ord_link_id.has_value() && *params.cl_ord_link_id == kInt32Null) || params.security_type_mask == 0 ||
        (params.security_type_mask & ~kSecurityTypeKnownBits) != 0 || !valid_mass_cancel_account(params.account) ||
        params.security_group.size() > kSecurityGroupLength) {
        return {.status = TwimeOrderSubmitStatus::InvalidParameters};
    }

    TwimeEncodeRequest request;
    request.message_name = "OrderMassCancelRequest";
    request.template_id = static_cast<std::uint16_t>(TwimeTemplateId::OrderMassCancelRequest);
    request.fields = {
        {"ClOrdID", TwimeFieldValue::unsigned_integer(next_cl_ord_id_)},
        // Zero switches the link filter off; any other value overrides Side, SecurityGroup and SecurityID.
        {"ClOrdLinkID", TwimeFieldValue::signed_integer(params.cl_ord_link_id.value_or(0))},
        {"SecurityID", TwimeFieldValue::signed_integer(params.security_id.value_or(kInt32Null))},
        {"SecurityType", TwimeFieldValue::unsigned_integer(params.security_type_mask)},
        {"Side", TwimeFieldValue::unsigned_integer(*side)},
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

TwimeOrderSubmitResult TwimeOrderFlow::submit_mass_cancel_by_bf_limit(std::string_view account) {
    if (const auto refused = precheck(TwimeOrderRequestKind::MassCancel)) {
        return {.status = *refused};
    }
    if (!valid_account(account)) {
        return {.status = TwimeOrderSubmitStatus::InvalidParameters};
    }

    TwimeEncodeRequest request;
    request.message_name = "OrderMassCancelByBFLimitRequest";
    request.template_id = static_cast<std::uint16_t>(TwimeTemplateId::OrderMassCancelByBFLimitRequest);
    request.fields = {
        {"ClOrdID", TwimeFieldValue::unsigned_integer(next_cl_ord_id_)},
        {"Account", TwimeFieldValue::string(std::string(account))},
    };

    // The exchange answers with OrderMassCancelResponse, as for a mass cancel.
    return send(
        TwimeOrderRequestRecord{
            .cl_ord_id = next_cl_ord_id_,
            .kind = TwimeOrderRequestKind::MassCancel,
        },
        request);
}

bool TwimeOrderFlow::resolve_uncertain_as_not_applied(std::uint64_t cl_ord_id) {
    const auto it = requests_.find(cl_ord_id);
    if (it == requests_.end() || it->second.state != TwimeOrderRequestState::Uncertain) {
        return false;
    }
    close_request(it->second, TwimeOrderRequestState::ResolvedNotApplied);
    release_busy(it->second);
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
    switch (state) {
    case TwimeOrderRequestState::Uncertain:
        ++uncertain_requests_;
        break;
    case TwimeOrderRequestState::Accepted:
        ++counters_.requests_accepted;
        break;
    case TwimeOrderRequestState::NotSent:
        ++counters_.requests_not_sent;
        break;
    case TwimeOrderRequestState::RejectedBusiness:
    case TwimeOrderRequestState::RejectedSession:
    case TwimeOrderRequestState::RejectedFlood:
        ++counters_.requests_rejected;
        break;
    case TwimeOrderRequestState::PendingAck:
    case TwimeOrderRequestState::ResolvedNotApplied:
        break;
    }
}

void TwimeOrderFlow::mark_busy(std::int64_t order_id, std::uint64_t cl_ord_id) {
    busy_targets_[order_id] = cl_ord_id;
    if (const auto order = orders_.find(order_id); order != orders_.end()) {
        order->second.busy_cl_ord_id = cl_ord_id;
    }
}

void TwimeOrderFlow::release_busy(const TwimeOrderRequestRecord& record) {
    if (record.target_order_id == 0) {
        return;
    }
    if (const auto busy = busy_targets_.find(record.target_order_id);
        busy != busy_targets_.end() && busy->second == record.cl_ord_id) {
        busy_targets_.erase(busy);
    }
    if (const auto order = orders_.find(record.target_order_id);
        order != orders_.end() && order->second.busy_cl_ord_id == record.cl_ord_id) {
        order->second.busy_cl_ord_id = 0;
    }
}

TwimeTrackedOrder& TwimeOrderFlow::order_record(std::int64_t order_id, bool* inserted) {
    const auto [it, created] = orders_.try_emplace(order_id);
    if (created) {
        it->second.order_id = order_id;
        if (const auto busy = busy_targets_.find(order_id); busy != busy_targets_.end()) {
            it->second.busy_cl_ord_id = busy->second;
        }
    }
    if (inserted != nullptr) {
        *inserted = created;
    }
    return it->second;
}

void TwimeOrderFlow::note_unmatched(const DecodedTwimeMessage& message, std::uint64_t cl_ord_id, std::int64_t order_id,
                                    std::uint64_t sequence_number, bool retransmitted) {
    if (cl_ord_id == 0) {
        // Null ClOrdID: the order was changed by someone else, which the specification calls unsolicited.
        ++counters_.unsolicited_updates;
        events_.push_back(TwimeOrderFlowEvent{
            .type = TwimeOrderFlowEventType::UnsolicitedUpdate,
            .order_id = order_id,
            .template_id = message.header.template_id,
            .sequence_number = sequence_number,
            .retransmitted = retransmitted,
        });
        return;
    }
    if (requests_.contains(cl_ord_id)) {
        // A known ClOrdID: a follow-up about an order this instance placed (fill, IOC remainder cancelled,
        // cancel on disconnect, per-order cancel of a mass cancel).
        return;
    }
    ++counters_.unmatched_responses;
    events_.push_back(TwimeOrderFlowEvent{
        .type = TwimeOrderFlowEventType::UnmatchedResponse,
        .cl_ord_id = cl_ord_id,
        .order_id = order_id,
        .template_id = message.header.template_id,
        .sequence_number = sequence_number,
        .retransmitted = retransmitted,
    });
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
    release_busy(record);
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
    handle_inbound(message, sequence_number, retransmitted);
    prune_if_needed();
}

std::size_t TwimeOrderFlow::retained_request_count() const noexcept {
    return requests_.size();
}

std::size_t TwimeOrderFlow::retained_order_count() const noexcept {
    return orders_.size();
}

void TwimeOrderFlow::prune_if_needed() {
    const auto cap = std::max<std::size_t>(config_.max_retained_records, 1);
    if (requests_.size() > 2 * cap) {
        std::vector<std::uint64_t> settled;
        settled.reserve(requests_.size());
        for (const auto& [cl_ord_id, record] : requests_) {
            if (!awaits_outcome(record.state)) {
                settled.push_back(cl_ord_id);
            }
        }
        const auto excess = requests_.size() - cap;
        const auto drop = std::min(excess, settled.size());
        std::nth_element(settled.begin(), settled.begin() + static_cast<std::ptrdiff_t>(drop), settled.end());
        for (std::size_t i = 0; i < drop; ++i) {
            requests_.erase(settled[i]);
        }
    }
    if (orders_.size() > 2 * cap) {
        std::vector<std::pair<std::uint64_t, std::int64_t>> finished; // last sequence number, OrderID
        finished.reserve(orders_.size());
        for (const auto& [order_id, order] : orders_) {
            if (!is_open(order.state) && order.busy_cl_ord_id == 0 && !busy_targets_.contains(order_id)) {
                finished.emplace_back(order.last_inbound_sequence_number, order_id);
            }
        }
        const auto excess = orders_.size() - cap;
        const auto drop = std::min(excess, finished.size());
        std::nth_element(finished.begin(), finished.begin() + static_cast<std::ptrdiff_t>(drop), finished.end());
        for (std::size_t i = 0; i < drop; ++i) {
            orders_.erase(finished[i].second);
            leg_trade_ids_.erase(finished[i].second);
        }
    }
    if (leg_trade_ids_.size() > 2 * cap) {
        // Leg reports for orders this instance never tracked.
        std::erase_if(leg_trade_ids_, [this](const auto& entry) { return !orders_.contains(entry.first); });
    }
}

void TwimeOrderFlow::handle_inbound(const DecodedTwimeMessage& message, std::uint64_t sequence_number,
                                    bool retransmitted) {
    const auto template_id = message.header.template_id;
    const auto cl_ord_id = unsigned_or_zero(message, "ClOrdID");
    const auto trading_session_id = static_cast<std::int32_t>(signed_or_zero(message, "TradingSessionID"));

    switch (static_cast<TwimeTemplateId>(template_id)) {
    case TwimeTemplateId::BusinessMessageReject:
        reject_request(message, TwimeOrderRequestState::RejectedBusiness, signed_or_zero(message, "OrdRejReason"),
                       sequence_number);
        return;
    case TwimeTemplateId::SessionReject:
        reject_request(message, TwimeOrderRequestState::RejectedSession,
                       static_cast<std::int64_t>(unsigned_or_zero(message, "SessionRejectReason")), sequence_number);
        return;
    case TwimeTemplateId::FloodReject: {
        // PenaltyRemain is in microseconds (specification 3.1.8); the clock counts milliseconds, so round up.
        const auto penalty_us = unsigned_or_zero(message, "PenaltyRemain");
        const auto penalty_ms = (penalty_us + 999) / 1000;
        flood_penalty_until_ms_ = std::max(flood_penalty_until_ms_, clock_.now_ms() + penalty_ms);
        reject_request(message, TwimeOrderRequestState::RejectedFlood, static_cast<std::int64_t>(penalty_us),
                       sequence_number);
        events_.push_back(TwimeOrderFlowEvent{
            .type = TwimeOrderFlowEventType::FloodPenaltyStarted,
            .cl_ord_id = cl_ord_id,
            .reason_code = static_cast<std::int64_t>(penalty_us),
            .template_id = template_id,
        });
        return;
    }
    // An iceberg order's acceptance has the same fields plus the shown part's; OrderQty is the whole quantity.
    case TwimeTemplateId::NewOrderIcebergResponse:
    case TwimeTemplateId::NewOrderSingleResponse: {
        const auto order_id = signed_or_zero(message, "OrderID");
        const auto order_qty = static_cast<std::uint32_t>(unsigned_or_zero(message, "OrderQty"));
        const auto price = decimal_or_zero(message, "Price");
        // An acceptance seen before for this OrderID is a repeat. A record created by a fill that arrived first is
        // not: its first acceptance still links it.
        const auto existing = orders_.find(order_id);
        const bool acceptance_seen_before = existing != orders_.end() && existing->second.acceptance_seen;
        bool claimed = false;
        std::int64_t relisted_from = 0;
        if (auto* record = claim_request(cl_ord_id, TwimeOrderRequestKind::NewOrder)) {
            record->result_order_id = order_id;
            close_request(*record, TwimeOrderRequestState::Accepted);
            claimed = true;
        } else if (const auto known = requests_.find(cl_ord_id);
                   !acceptance_seen_before && known != requests_.end() &&
                   known->second.kind == TwimeOrderRequestKind::NewOrder &&
                   known->second.state == TwimeOrderRequestState::Accepted && known->second.result_order_id != 0 &&
                   known->second.result_order_id != order_id) {
            // A new OrderID for an accepted ClOrdID is a multi-day order relisted for a later trading session
            // (specification 4.2.8). Anything else (an earlier session, or no way to tell) is reported, and the
            // current order is left alone.
            const auto current = orders_.find(known->second.result_order_id);
            if (current != orders_.end() && current->second.trading_session_id != 0 && trading_session_id != 0 &&
                trading_session_id > current->second.trading_session_id) {
                relisted_from = known->second.result_order_id;
                known->second.result_order_id = order_id;
            } else {
                ++counters_.unmatched_responses;
                events_.push_back(TwimeOrderFlowEvent{
                    .type = TwimeOrderFlowEventType::UnmatchedResponse,
                    .cl_ord_id = cl_ord_id,
                    .order_id = order_id,
                    .trading_session_id = trading_session_id,
                    .template_id = template_id,
                    .sequence_number = sequence_number,
                    .retransmitted = retransmitted,
                });
            }
        } else {
            note_unmatched(message, cl_ord_id, order_id, sequence_number, retransmitted);
        }

        bool inserted = false;
        auto& order = order_record(order_id, &inserted);
        if (inserted) {
            order.cl_ord_id = cl_ord_id;
            order.prev_order_id = relisted_from;
            order.security_id = static_cast<std::int32_t>(signed_or_zero(message, "SecurityID"));
            order.trading_session_id = trading_session_id;
            order.side = side_from_wire(unsigned_or_zero(message, "Side"));
            order.price_mantissa = price;
            order.order_qty = order_qty;
            order.leaves_qty = order_qty;
        } else {
            // A repeated acceptance must not undo fills; an execution that arrived first left gaps to fill in.
            if (order.cl_ord_id == 0) {
                order.cl_ord_id = cl_ord_id;
            }
            if (order.prev_order_id == 0) {
                order.prev_order_id = relisted_from;
            }
            if (order.security_id == 0) {
                order.security_id = static_cast<std::int32_t>(signed_or_zero(message, "SecurityID"));
            }
            if (order.trading_session_id == 0) {
                order.trading_session_id = trading_session_id;
            }
            if (!order.side.has_value()) {
                order.side = side_from_wire(unsigned_or_zero(message, "Side"));
            }
            if (order.price_mantissa == 0) {
                order.price_mantissa = price;
            }
            if (order.order_qty == 0) {
                order.order_qty = order_qty;
            }
        }
        order.acceptance_seen = true;
        order.last_inbound_sequence_number = sequence_number;

        if (relisted_from != 0) {
            if (const auto old = orders_.find(relisted_from); old != orders_.end() && is_open(old->second.state)) {
                old->second.state = TwimeTrackedOrderState::RemovedAtClearing;
                old->second.leaves_qty = 0;
            }
        }
        if (!claimed && acceptance_seen_before && relisted_from == 0) {
            // The same acceptance again: nothing has changed, so nothing is published.
            ++counters_.repeated_responses;
            return;
        }
        events_.push_back(TwimeOrderFlowEvent{
            .type =
                relisted_from != 0 ? TwimeOrderFlowEventType::OrderRelisted : TwimeOrderFlowEventType::OrderAccepted,
            .request_kind = TwimeOrderRequestKind::NewOrder,
            .cl_ord_id = cl_ord_id,
            .order_id = order_id,
            .prev_order_id = relisted_from,
            .price_mantissa = order.price_mantissa,
            .leaves_qty = order.leaves_qty,
            .trading_session_id = order.trading_session_id,
            .template_id = template_id,
            .sequence_number = sequence_number,
            .retransmitted = retransmitted,
        });
        return;
    }
    case TwimeTemplateId::OrderCancelResponse: {
        const auto order_id = signed_or_zero(message, "OrderID");
        auto request_kind = TwimeOrderRequestKind::Cancel;
        if (auto* record = claim_request(cl_ord_id, TwimeOrderRequestKind::Cancel)) {
            if (order_id != record->target_order_id) {
                ++counters_.unmatched_responses;
                return; // Keep the requested order busy until its own reply arrives.
            }
            record->result_order_id = order_id;
            close_request(*record, TwimeOrderRequestState::Accepted);
            release_busy(*record);
        } else if (auto* replace = claim_request(cl_ord_id, TwimeOrderRequestKind::Replace);
                   replace != nullptr && replace->target_order_id == order_id) {
            // In modes 2 and 3 the exchange may carry out a replace by cancelling the order (specification
            // 4.1.6, figure 29). The replace is then done.
            replace->replace_cancelled_order = true;
            close_request(*replace, TwimeOrderRequestState::Accepted);
            release_busy(*replace);
            request_kind = TwimeOrderRequestKind::Replace;
        } else {
            note_unmatched(message, cl_ord_id, order_id, sequence_number, retransmitted);
        }

        auto& order = order_record(order_id);
        order.cancelled_qty = static_cast<std::uint32_t>(unsigned_or_zero(message, "OrderQty"));
        order.leaves_qty = 0;
        if (order.trading_session_id == 0) {
            order.trading_session_id = trading_session_id;
        }
        if (is_open(order.state)) {
            order.state = TwimeTrackedOrderState::Cancelled;
        }
        order.last_inbound_sequence_number = sequence_number;
        events_.push_back(TwimeOrderFlowEvent{
            .type = TwimeOrderFlowEventType::OrderCancelled,
            .request_kind = request_kind,
            .cl_ord_id = cl_ord_id,
            .order_id = order_id,
            .last_qty = order.cancelled_qty,
            .trading_session_id = order.trading_session_id,
            .template_id = template_id,
            .sequence_number = sequence_number,
            .retransmitted = retransmitted,
        });
        return;
    }
    case TwimeTemplateId::OrderReplaceResponse: {
        const auto order_id = signed_or_zero(message, "OrderID");
        const auto prev_order_id = signed_or_zero(message, "PrevOrderID");
        const auto order_qty = static_cast<std::uint32_t>(unsigned_or_zero(message, "OrderQty"));
        const auto price = decimal_or_zero(message, "Price");
        // As for acceptances: a confirmation seen before for this OrderID is a repeat, but a record a fill created
        // first has not had its confirmation yet.
        const auto existing = orders_.find(order_id);
        const bool confirmation_seen_before = existing != orders_.end() && existing->second.acceptance_seen;
        bool claimed = false;
        if (auto* record = claim_request(cl_ord_id, TwimeOrderRequestKind::Replace)) {
            if (prev_order_id != record->target_order_id || order_id <= 0) {
                ++counters_.unmatched_responses;
                return;
            }
            record->result_order_id = order_id;
            close_request(*record, TwimeOrderRequestState::Accepted);
            release_busy(*record);
            claimed = true;
        } else {
            note_unmatched(message, cl_ord_id, order_id, sequence_number, retransmitted);
        }

        std::int32_t security_id = 0;
        std::optional<TwimeOrderSide> side;
        if (prev_order_id != 0 && prev_order_id != order_id) {
            auto& previous = order_record(prev_order_id);
            previous.leaves_qty = 0;
            if (is_open(previous.state)) {
                previous.state = TwimeTrackedOrderState::Replaced;
            }
            previous.last_inbound_sequence_number = sequence_number;
            security_id = previous.security_id;
            side = previous.side;
        }

        bool inserted = false;
        auto& order = order_record(order_id, &inserted);
        if (inserted) {
            order.cl_ord_id = cl_ord_id;
            order.prev_order_id = prev_order_id;
            order.security_id = security_id;
            order.side = side;
            order.trading_session_id = trading_session_id;
            order.price_mantissa = price;
            order.order_qty = order_qty;
            order.leaves_qty = order_qty;
        } else if (prev_order_id == order_id) {
            // The same OrderID on both sides is not described by the specification. Only the confirmation of this
            // instance's own request changes the order in place; a repeat changes nothing.
            if (claimed) {
                order.price_mantissa = price;
                order.order_qty = order_qty;
                if (is_open(order.state)) {
                    order.leaves_qty = order_qty;
                }
            }
        } else {
            // The replacement order is already known: a fill arrived before this confirmation, or the confirmation
            // came again. Fill in what is missing; a fill's remaining quantity is later than the confirmation's
            // volume, so it is kept.
            if (order.cl_ord_id == 0) {
                order.cl_ord_id = cl_ord_id;
            }
            if (order.prev_order_id == 0) {
                order.prev_order_id = prev_order_id;
            }
            if (order.security_id == 0) {
                order.security_id = security_id;
            }
            if (!order.side.has_value()) {
                order.side = side;
            }
            if (order.trading_session_id == 0) {
                order.trading_session_id = trading_session_id;
            }
            if (order.price_mantissa == 0) {
                order.price_mantissa = price;
            }
            if (order.order_qty == 0) {
                order.order_qty = order_qty;
            }
            if (order.filled_qty == 0 && is_open(order.state)) {
                order.leaves_qty = order_qty;
            }
        }
        order.acceptance_seen = true;
        order.last_inbound_sequence_number = sequence_number;
        if (!claimed && confirmation_seen_before) {
            ++counters_.repeated_responses;
            return;
        }
        events_.push_back(TwimeOrderFlowEvent{
            .type = TwimeOrderFlowEventType::OrderReplaced,
            .request_kind = TwimeOrderRequestKind::Replace,
            .cl_ord_id = cl_ord_id,
            .order_id = order_id,
            .prev_order_id = prev_order_id,
            .price_mantissa = order.price_mantissa,
            .leaves_qty = order.leaves_qty,
            .trading_session_id = order.trading_session_id,
            .template_id = template_id,
            .sequence_number = sequence_number,
            .retransmitted = retransmitted,
        });
        return;
    }
    case TwimeTemplateId::OrderMassCancelResponse: {
        const auto affected = static_cast<std::int32_t>(signed_or_zero(message, "TotalAffectedOrders"));
        if (auto* record = claim_request(cl_ord_id, TwimeOrderRequestKind::MassCancel)) {
            record->total_affected_orders = affected;
            close_request(*record, TwimeOrderRequestState::Accepted);
        } else {
            note_unmatched(message, cl_ord_id, 0, sequence_number, retransmitted);
        }
        // Per-order state is not inferred from the count: each order changes only on its own response, which
        // the exchange sends before this summary.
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
    case TwimeTemplateId::ExecutionSingleReport:
    case TwimeTemplateId::ExecutionMultilegReport: {
        const auto order_id = signed_or_zero(message, "OrderID");
        const auto last_qty = static_cast<std::uint32_t>(unsigned_or_zero(message, "LastQty"));
        const auto leaves_qty = static_cast<std::uint32_t>(unsigned_or_zero(message, "OrderQty"));
        const auto trade_id = signed_or_zero(message, "TrdMatchID");
        const bool multileg_report =
            static_cast<TwimeTemplateId>(template_id) == TwimeTemplateId::ExecutionMultilegReport;
        const auto known = orders_.find(order_id);
        const bool technical_leg =
            !multileg_report && ((unsigned_or_zero(message, "Flags") & kFlagMultiLegTrade) != 0 ||
                                 (known != orders_.end() && known->second.multileg));
        if (technical_leg) {
            // A multileg fill comes as one ExecutionMultilegReport plus one technical ExecutionSingleReport per
            // leg (specification 4.2.5.4). Only the multileg report changes the order.
            // Leg trade ids are kept apart from the order's own fills, and also for an order not seen yet.
            if (trade_id != 0) {
                auto& leg_ids = leg_trade_ids_[order_id];
                if (std::find(leg_ids.begin(), leg_ids.end(), trade_id) != leg_ids.end()) {
                    ++counters_.duplicate_executions_ignored;
                    return;
                }
                leg_ids.push_back(trade_id);
            }
            ++counters_.leg_executions;
            events_.push_back(TwimeOrderFlowEvent{
                .type = TwimeOrderFlowEventType::LegExecution,
                .cl_ord_id = cl_ord_id,
                .order_id = order_id,
                .trade_id = trade_id,
                .price_mantissa = decimal_or_zero(message, "LastPx"),
                .last_qty = last_qty,
                .trading_session_id = trading_session_id,
                .template_id = template_id,
                .sequence_number = sequence_number,
                .retransmitted = retransmitted,
            });
            return;
        }

        bool inserted = false;
        auto& order = order_record(order_id, &inserted);
        if (trade_id != 0 &&
            std::find(order.trade_ids.begin(), order.trade_ids.end(), trade_id) != order.trade_ids.end()) {
            ++counters_.duplicate_executions_ignored;
            events_.push_back(TwimeOrderFlowEvent{
                .type = TwimeOrderFlowEventType::DuplicateExecutionIgnored,
                .cl_ord_id = cl_ord_id,
                .order_id = order_id,
                .trade_id = trade_id,
                .template_id = template_id,
                .sequence_number = sequence_number,
                .retransmitted = retransmitted,
            });
            return;
        }
        if (trade_id != 0) {
            order.trade_ids.push_back(trade_id);
        }
        if (inserted) {
            order.cl_ord_id = cl_ord_id;
            order.security_id = static_cast<std::int32_t>(signed_or_zero(message, "SecurityID"));
            order.side = side_from_wire(unsigned_or_zero(message, "Side"));
            // Saturates: two wire values near the UInt32 limit must not wrap to a small quantity.
            order.order_qty = static_cast<std::uint32_t>(std::min<std::uint64_t>(
                static_cast<std::uint64_t>(last_qty) + leaves_qty, std::numeric_limits<std::uint32_t>::max()));
        }
        if (order.trading_session_id == 0) {
            order.trading_session_id = trading_session_id;
        }
        if (multileg_report) {
            order.multileg = true;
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
            .trade_id = trade_id,
            .price_mantissa = decimal_or_zero(message, "LastPx"),
            .last_qty = last_qty,
            .leaves_qty = leaves_qty,
            .trading_session_id = order.trading_session_id,
            .template_id = template_id,
            .sequence_number = sequence_number,
            .retransmitted = retransmitted,
        });
        return;
    }
    case TwimeTemplateId::EmptyBook: {
        // After the main clearing starts, every order of that trading session is gone (specification 4.2.6).
        std::vector<std::int64_t> removed;
        for (auto& [order_id, order] : orders_) {
            if (is_open(order.state) && order.trading_session_id == trading_session_id) {
                order.state = TwimeTrackedOrderState::RemovedAtClearing;
                order.leaves_qty = 0;
                order.last_inbound_sequence_number = sequence_number;
                removed.push_back(order_id);
            }
        }
        std::sort(removed.begin(), removed.end());
        for (const auto order_id : removed) {
            events_.push_back(TwimeOrderFlowEvent{
                .type = TwimeOrderFlowEventType::OrderRemovedAtClearing,
                .order_id = order_id,
                .trading_session_id = trading_session_id,
                .template_id = template_id,
                .sequence_number = sequence_number,
                .retransmitted = retransmitted,
            });
        }
        return;
    }
    default:
        if (message.metadata != nullptr && message.metadata->layer == TwimeLayer::Application) {
            // SystemEvent and iceberg responses are not interpreted in this phase.
            ++counters_.ignored_application_messages;
        }
        return;
    }
}

void TwimeOrderFlow::on_twime_application_messages_not_sent(std::span<const std::uint64_t> outbound_sequence_numbers) {
    for (const auto sequence_number : outbound_sequence_numbers) {
        for (auto& [cl_ord_id, record] : requests_) {
            if (record.outbound_sequence_number != sequence_number ||
                record.state != TwimeOrderRequestState::PendingAck) {
                continue;
            }
            close_request(record, TwimeOrderRequestState::NotSent);
            release_busy(record);
            events_.push_back(TwimeOrderFlowEvent{
                .type = TwimeOrderFlowEventType::RequestNotSent,
                .request_kind = record.kind,
                .cl_ord_id = cl_ord_id,
                .order_id = record.target_order_id,
                .sequence_number = sequence_number,
            });
            break;
        }
    }
}

void TwimeOrderFlow::on_twime_session_state_changed(TwimeSessionState state) {
    if (!session_closed(state)) {
        return;
    }
    if (pending_requests_ == 0) {
        return;
    }

    std::vector<std::uint64_t> affected;
    affected.reserve(pending_requests_);
    for (const auto& [cl_ord_id, record] : requests_) {
        if (record.state == TwimeOrderRequestState::PendingAck && cl_ord_id != submitting_cl_ord_id_) {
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
