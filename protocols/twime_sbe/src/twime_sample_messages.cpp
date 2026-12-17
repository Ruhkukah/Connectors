#include "moex/twime_sbe/twime_sample_messages.hpp"

#include "moex/twime_sbe/twime_schema.hpp"

namespace moex::twime_sbe {

TwimeFieldValue twime_sample_field_value(const TwimeFieldMetadata& field) {
    const auto& type = *field.type;
    if (field.name == "ClOrdID") {
        return TwimeFieldValue::unsigned_integer(102);
    }
    if (field.name == "ExpireDate") {
        return TwimeFieldValue::timestamp(kTwimeTimestampNull);
    }
    if (field.name == "Timestamp" || field.name == "RequestTimestamp") {
        return TwimeFieldValue::timestamp(1'715'000'000'000'000'000ULL);
    }
    if (field.name == "KeepaliveInterval") {
        return TwimeFieldValue::delta_millisecs(1000);
    }
    if (field.name == "Credentials") {
        return TwimeFieldValue::string("LOGIN");
    }
    if (field.name == "Price" || field.name == "LastPx" || field.name == "LegPrice") {
        return TwimeFieldValue::decimal(100000);
    }
    if (field.name == "SecurityID") {
        return TwimeFieldValue::signed_integer(347990);
    }
    if (field.name == "ClOrdLinkID") {
        return TwimeFieldValue::signed_integer(7895424);
    }
    if (field.name == "OrderQty") {
        return TwimeFieldValue::unsigned_integer(5);
    }
    if (field.name == "ComplianceID") {
        return TwimeFieldValue::enum_name("Algorithm");
    }
    if (field.name == "TimeInForce") {
        return TwimeFieldValue::enum_name("Day");
    }
    if (field.name == "Side") {
        return TwimeFieldValue::enum_name("Buy");
    }
    if (field.name == "ClientFlags" || field.name == "Flags" || field.name == "Flags2") {
        return TwimeFieldValue::unsigned_integer(0);
    }
    if (field.name == "Account") {
        return TwimeFieldValue::string("AAAA");
    }
    if (field.name == "SecurityGroup") {
        return TwimeFieldValue::string("FUT");
    }
    if (field.name == "SecurityType") {
        return TwimeFieldValue::set_name("Future");
    }
    if (field.name == "OrderID") {
        return TwimeFieldValue::signed_integer(9001001);
    }
    if (field.name == "PrevOrderID") {
        return TwimeFieldValue::signed_integer(9001000);
    }
    if (field.name == "DisplayOrderID") {
        return TwimeFieldValue::signed_integer(9001002);
    }
    if (field.name == "DisplayQty") {
        return TwimeFieldValue::unsigned_integer(1);
    }
    if (field.name == "DisplayVarianceQty") {
        return TwimeFieldValue::unsigned_integer(0);
    }
    if (field.name == "Mode") {
        return TwimeFieldValue::enum_name("ChangeOrderQty");
    }
    if (field.name == "TotalAffectedOrders") {
        return TwimeFieldValue::signed_integer(2);
    }
    if (field.name == "TradingSessionID") {
        return TwimeFieldValue::signed_integer(1200);
    }
    if (field.name == "EventId") {
        return TwimeFieldValue::signed_integer(7001);
    }
    if (field.name == "TradSesEvent") {
        return TwimeFieldValue::enum_name("SessionDataReady");
    }
    if (field.name == "TrdMatchID") {
        return TwimeFieldValue::signed_integer(456789);
    }
    if (field.name == "LastQty") {
        return TwimeFieldValue::unsigned_integer(1);
    }
    if (field.name == "FromSeqNo") {
        return TwimeFieldValue::unsigned_integer(21);
    }
    if (field.name == "NextSeqNo") {
        return TwimeFieldValue::unsigned_integer(26);
    }
    if (field.name == "Count") {
        return TwimeFieldValue::unsigned_integer(5);
    }
    if (field.name == "TerminationCode") {
        return TwimeFieldValue::enum_name("Finished");
    }
    if (field.name == "EstablishmentRejectCode") {
        return TwimeFieldValue::enum_name("Credentials");
    }
    if (field.name == "QueueSize") {
        return TwimeFieldValue::unsigned_integer(2);
    }
    if (field.name == "PenaltyRemain") {
        return TwimeFieldValue::unsigned_integer(1000);
    }
    if (field.name == "RefTagID") {
        return TwimeFieldValue::unsigned_integer(59);
    }
    if (field.name == "SessionRejectReason") {
        return TwimeFieldValue::enum_name("Other");
    }
    if (field.name == "OrdRejReason") {
        return TwimeFieldValue::signed_integer(-12);
    }

    switch (type.kind) {
    case TwimeFieldKind::Primitive:
        if (type.primitive_type == TwimePrimitiveType::Int8 || type.primitive_type == TwimePrimitiveType::Int16 ||
            type.primitive_type == TwimePrimitiveType::Int32 || type.primitive_type == TwimePrimitiveType::Int64) {
            return TwimeFieldValue::signed_integer(1);
        }
        return TwimeFieldValue::unsigned_integer(1);
    case TwimeFieldKind::String:
        return TwimeFieldValue::string("X");
    case TwimeFieldKind::TimeStamp:
        return TwimeFieldValue::timestamp(1'715'000'000'000'000'000ULL);
    case TwimeFieldKind::DeltaMillisecs:
        return TwimeFieldValue::delta_millisecs(1000);
    case TwimeFieldKind::Decimal5:
        return TwimeFieldValue::decimal(100000);
    case TwimeFieldKind::Enum:
        if (type.enum_metadata != nullptr && type.enum_metadata->value_count > 0) {
            return TwimeFieldValue::enum_name(type.enum_metadata->values[0].name);
        }
        return TwimeFieldValue::unsigned_integer(0);
    case TwimeFieldKind::Set:
        if (type.set_metadata != nullptr && type.set_metadata->choice_count > 0) {
            return TwimeFieldValue::set_name(type.set_metadata->choices[0].name);
        }
        return TwimeFieldValue::unsigned_integer(0);
    case TwimeFieldKind::Composite:
    default:
        return TwimeFieldValue::unsigned_integer(0);
    }
}

TwimeEncodeRequest make_twime_sample_request(std::string_view message_name) {
    TwimeEncodeRequest request;
    request.message_name = std::string(message_name);
    const auto* metadata = TwimeSchemaView::find_message_by_name(message_name);
    if (metadata == nullptr) {
        return request;
    }
    request.template_id = metadata->template_id;
    request.fields.reserve(metadata->field_count);
    for (std::size_t index = 0; index < metadata->field_count; ++index) {
        const auto& field = metadata->fields[index];
        request.fields.push_back(TwimeFieldInput{std::string(field.name), twime_sample_field_value(field)});
    }
    return request;
}

} // namespace moex::twime_sbe
