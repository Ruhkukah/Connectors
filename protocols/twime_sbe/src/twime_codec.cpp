#include "moex/twime_sbe/twime_codec.hpp"

#include "twime_generated_metadata.hpp"

#include <utility>
#include <algorithm>
#include <array>
#include <bit>
#include <cctype>
#include <cstring>
#include <optional>
#include <sstream>

namespace moex::twime_sbe {

namespace {

template <typename T> T load_le(std::span<const std::byte> bytes) {
    std::array<std::byte, sizeof(T)> local{};
    std::copy_n(bytes.begin(), sizeof(T), local.begin());
    T value{};
    std::memcpy(&value, local.data(), sizeof(T));
    if constexpr (std::endian::native == std::endian::little) {
        return value;
    }
    if constexpr (sizeof(T) == sizeof(std::uint16_t)) {
        const auto raw = static_cast<std::uint16_t>(value);
        return static_cast<T>((raw >> 8U) | (raw << 8U));
    }
    if constexpr (sizeof(T) == sizeof(std::uint32_t)) {
        const auto raw = static_cast<std::uint32_t>(value);
        return static_cast<T>(((raw & 0x000000FFu) << 24U) | ((raw & 0x0000FF00u) << 8U) | ((raw & 0x00FF0000u) >> 8U) |
                              ((raw & 0xFF000000u) >> 24U));
    }
    if constexpr (sizeof(T) == sizeof(std::uint64_t)) {
        const auto raw = static_cast<std::uint64_t>(value);
        return static_cast<T>(((raw & 0x00000000000000FFULL) << 56U) | ((raw & 0x000000000000FF00ULL) << 40U) |
                              ((raw & 0x0000000000FF0000ULL) << 24U) | ((raw & 0x00000000FF000000ULL) << 8U) |
                              ((raw & 0x000000FF00000000ULL) >> 8U) | ((raw & 0x0000FF0000000000ULL) >> 24U) |
                              ((raw & 0x00FF000000000000ULL) >> 40U) | ((raw & 0xFF00000000000000ULL) >> 56U));
    }
    return value;
}

template <typename T> void store_le(T value, std::span<std::byte> bytes) {
    T local = value;
    if constexpr (std::endian::native != std::endian::little) {
        if constexpr (sizeof(T) == sizeof(std::uint16_t)) {
            const auto raw = static_cast<std::uint16_t>(value);
            local = static_cast<T>((raw >> 8U) | (raw << 8U));
        } else if constexpr (sizeof(T) == sizeof(std::uint32_t)) {
            const auto raw = static_cast<std::uint32_t>(value);
            local = static_cast<T>(((raw & 0x000000FFu) << 24U) | ((raw & 0x0000FF00u) << 8U) |
                                   ((raw & 0x00FF0000u) >> 8U) | ((raw & 0xFF000000u) >> 24U));
        } else if constexpr (sizeof(T) == sizeof(std::uint64_t)) {
            const auto raw = static_cast<std::uint64_t>(value);
            local = static_cast<T>(((raw & 0x00000000000000FFULL) << 56U) | ((raw & 0x000000000000FF00ULL) << 40U) |
                                   ((raw & 0x0000000000FF0000ULL) << 24U) | ((raw & 0x00000000FF000000ULL) << 8U) |
                                   ((raw & 0x000000FF00000000ULL) >> 8U) | ((raw & 0x0000FF0000000000ULL) >> 24U) |
                                   ((raw & 0x00FF000000000000ULL) >> 40U) | ((raw & 0xFF00000000000000ULL) >> 56U));
        }
    }
    std::memcpy(bytes.data(), &local, sizeof(T));
}

std::string trim_copy(std::string_view value) {
    std::size_t first = 0;
    while (first < value.size() && std::isspace(static_cast<unsigned char>(value[first])) != 0) {
        ++first;
    }
    std::size_t last = value.size();
    while (last > first && std::isspace(static_cast<unsigned char>(value[last - 1])) != 0) {
        --last;
    }
    return std::string(value.substr(first, last - first));
}

const TwimeFieldInput* find_input_field(const TwimeEncodeRequest& request, std::string_view name) {
    for (const auto& field : request.fields) {
        if (field.name == name) {
            return &field;
        }
    }
    return nullptr;
}

const TwimeEnumValueMetadata* find_enum_value_by_name(const TwimeEnumMetadata& metadata, std::string_view name) {
    for (std::size_t index = 0; index < metadata.value_count; ++index) {
        if (metadata.values[index].name == name) {
            return metadata.values + index;
        }
    }
    return nullptr;
}

const TwimeEnumValueMetadata* find_enum_value_by_wire(const TwimeEnumMetadata& metadata, std::int64_t wire_value) {
    for (std::size_t index = 0; index < metadata.value_count; ++index) {
        if (metadata.values[index].wire_value == wire_value) {
            return metadata.values + index;
        }
    }
    return nullptr;
}

std::optional<std::uint64_t> parse_set_names(const TwimeSetMetadata& metadata, std::string_view names) {
    if (names.empty()) {
        return std::uint64_t{0};
    }
    std::uint64_t mask = 0;
    std::size_t start = 0;
    while (start <= names.size()) {
        const auto next = names.find('|', start);
        const auto token =
            trim_copy(names.substr(start, next == std::string_view::npos ? names.size() - start : next - start));
        if (token.empty()) {
            return std::nullopt;
        }
        bool matched = false;
        for (std::size_t index = 0; index < metadata.choice_count; ++index) {
            if (metadata.choices[index].name == token) {
                mask |= (static_cast<std::uint64_t>(1) << metadata.choices[index].bit_index);
                matched = true;
                break;
            }
        }
        if (!matched) {
            return std::nullopt;
        }
        if (next == std::string_view::npos) {
            break;
        }
        start = next + 1;
    }
    return mask;
}

bool is_allowed_set_mask(const TwimeSetMetadata& metadata, std::uint64_t mask) {
    std::uint64_t allowed_mask = 0;
    for (std::size_t index = 0; index < metadata.choice_count; ++index) {
        allowed_mask |= (static_cast<std::uint64_t>(1) << metadata.choices[index].bit_index);
    }
    return (mask & ~allowed_mask) == 0;
}

TwimeFieldValue decode_string_value(const TwimeTypeMetadata& type, std::span<const std::byte> bytes,
                                    TwimeDecodeError& error) {
    TwimeFieldValue value = TwimeFieldValue::string({});
    value.string_length =
        static_cast<std::uint8_t>(std::min<std::size_t>(type.fixed_length, value.string_bytes.size()));
    std::size_t logical_end = 0;
    for (std::size_t index = 0; index < value.string_length; ++index) {
        const auto ch = static_cast<unsigned char>(std::to_integer<unsigned char>(bytes[index]));
        value.string_bytes[index] = static_cast<char>(ch);
        if (ch == 0U || ch == static_cast<unsigned char>(' ')) {
            continue;
        }
        if (ch < 0x20U || ch == 0x7FU) {
            error = TwimeDecodeError::InvalidStringEncoding;
            return {};
        }
        logical_end = index + 1;
    }
    while (logical_end > 0 &&
           (value.string_bytes[logical_end - 1] == '\0' || value.string_bytes[logical_end - 1] == ' ')) {
        --logical_end;
    }
    value.string_length = static_cast<std::uint8_t>(logical_end);
    return value;
}

std::optional<TwimeFieldValue> make_null_value(const TwimeFieldMetadata& field) {
    if (!field.nullable || !field.has_null_value) {
        return std::nullopt;
    }

    const auto& type = *field.type;
    switch (type.kind) {
    case TwimeFieldKind::Primitive:
    case TwimeFieldKind::Enum:
    case TwimeFieldKind::Set:
        return TwimeFieldValue::unsigned_integer(field.null_value);
    case TwimeFieldKind::DeltaMillisecs:
        return TwimeFieldValue::delta_millisecs(static_cast<std::uint32_t>(field.null_value));
    case TwimeFieldKind::TimeStamp:
        return TwimeFieldValue::timestamp(field.null_value);
    case TwimeFieldKind::String:
        return TwimeFieldValue::string({});
    case TwimeFieldKind::Decimal5:
    case TwimeFieldKind::Composite:
    default:
        return std::nullopt;
    }
}

TwimeFieldValue decode_field_value(const TwimeFieldMetadata& field, std::span<const std::byte> bytes,
                                   TwimeDecodeError& error) {
    const auto& type = *field.type;
    error = TwimeDecodeError::Ok;

    switch (type.kind) {
    case TwimeFieldKind::Primitive: {
        switch (type.primitive_type) {
        case TwimePrimitiveType::Int8:
            return TwimeFieldValue::signed_integer(load_le<std::int8_t>(bytes));
        case TwimePrimitiveType::Int16:
            return TwimeFieldValue::signed_integer(load_le<std::int16_t>(bytes));
        case TwimePrimitiveType::Int32:
            return TwimeFieldValue::signed_integer(load_le<std::int32_t>(bytes));
        case TwimePrimitiveType::Int64:
            return TwimeFieldValue::signed_integer(load_le<std::int64_t>(bytes));
        case TwimePrimitiveType::UInt8:
            return TwimeFieldValue::unsigned_integer(load_le<std::uint8_t>(bytes));
        case TwimePrimitiveType::UInt16:
            return TwimeFieldValue::unsigned_integer(load_le<std::uint16_t>(bytes));
        case TwimePrimitiveType::UInt32:
            return TwimeFieldValue::unsigned_integer(load_le<std::uint32_t>(bytes));
        case TwimePrimitiveType::UInt64:
            return TwimeFieldValue::unsigned_integer(load_le<std::uint64_t>(bytes));
        default:
            error = TwimeDecodeError::InvalidFieldValue;
            return {};
        }
    }
    case TwimeFieldKind::DeltaMillisecs:
        return TwimeFieldValue::delta_millisecs(load_le<std::uint32_t>(bytes));
    case TwimeFieldKind::TimeStamp:
        return TwimeFieldValue::timestamp(load_le<std::uint64_t>(bytes));
    case TwimeFieldKind::Decimal5:
        return TwimeFieldValue::decimal(load_le<std::int64_t>(bytes));
    case TwimeFieldKind::String:
        return decode_string_value(type, bytes, error);
    case TwimeFieldKind::Enum: {
        std::int64_t wire_value = 0;
        switch (type.primitive_type) {
        case TwimePrimitiveType::Char:
            wire_value = load_le<char>(bytes);
            break;
        case TwimePrimitiveType::UInt8:
            wire_value = load_le<std::uint8_t>(bytes);
            break;
        default:
            error = TwimeDecodeError::InvalidFieldValue;
            return {};
        }
        if (type.enum_metadata == nullptr || find_enum_value_by_wire(*type.enum_metadata, wire_value) == nullptr) {
            error = TwimeDecodeError::InvalidEnumValue;
            return {};
        }
        return TwimeFieldValue::unsigned_integer(static_cast<std::uint64_t>(wire_value));
    }
    case TwimeFieldKind::Set: {
        std::uint64_t wire_value = 0;
        switch (type.primitive_type) {
        case TwimePrimitiveType::UInt8:
            wire_value = load_le<std::uint8_t>(bytes);
            break;
        case TwimePrimitiveType::UInt64:
            wire_value = load_le<std::uint64_t>(bytes);
            break;
        default:
            error = TwimeDecodeError::InvalidFieldValue;
            return {};
        }
        if (type.set_metadata == nullptr || !is_allowed_set_mask(*type.set_metadata, wire_value)) {
            error = TwimeDecodeError::InvalidSetValue;
            return {};
        }
        return TwimeFieldValue::unsigned_integer(wire_value);
    }
    case TwimeFieldKind::Composite:
    default:
        error = TwimeDecodeError::InvalidFieldValue;
        return {};
    }
}

TwimeDecodeError encode_field_value(const TwimeFieldMetadata& field, const TwimeFieldValue& value,
                                    std::span<std::byte> out_bytes) {
    const auto& type = *field.type;
    if (out_bytes.size() != field.encoded_size) {
        return TwimeDecodeError::BufferTooSmall;
    }

    switch (type.kind) {
    case TwimeFieldKind::Primitive: {
        if (value.kind == TwimeValueKind::Signed) {
            switch (type.primitive_type) {
            case TwimePrimitiveType::Int8:
                if (!std::in_range<std::int8_t>(value.signed_value)) {
                    return TwimeDecodeError::InvalidFieldValue;
                }
                store_le<std::int8_t>(static_cast<std::int8_t>(value.signed_value), out_bytes);
                return TwimeDecodeError::Ok;
            case TwimePrimitiveType::Int16:
                if (!std::in_range<std::int16_t>(value.signed_value)) {
                    return TwimeDecodeError::InvalidFieldValue;
                }
                store_le<std::int16_t>(static_cast<std::int16_t>(value.signed_value), out_bytes);
                return TwimeDecodeError::Ok;
            case TwimePrimitiveType::Int32:
                if (!std::in_range<std::int32_t>(value.signed_value)) {
                    return TwimeDecodeError::InvalidFieldValue;
                }
                store_le<std::int32_t>(static_cast<std::int32_t>(value.signed_value), out_bytes);
                return TwimeDecodeError::Ok;
            case TwimePrimitiveType::Int64:
                store_le<std::int64_t>(value.signed_value, out_bytes);
                return TwimeDecodeError::Ok;
            default:
                return TwimeDecodeError::InvalidFieldValue;
            }
        }
        if (value.kind == TwimeValueKind::Unsigned) {
            switch (type.primitive_type) {
            case TwimePrimitiveType::UInt8:
                if (!std::in_range<std::uint8_t>(value.unsigned_value)) {
                    return TwimeDecodeError::InvalidFieldValue;
                }
                store_le<std::uint8_t>(static_cast<std::uint8_t>(value.unsigned_value), out_bytes);
                return TwimeDecodeError::Ok;
            case TwimePrimitiveType::UInt16:
                if (!std::in_range<std::uint16_t>(value.unsigned_value)) {
                    return TwimeDecodeError::InvalidFieldValue;
                }
                store_le<std::uint16_t>(static_cast<std::uint16_t>(value.unsigned_value), out_bytes);
                return TwimeDecodeError::Ok;
            case TwimePrimitiveType::UInt32:
                if (!std::in_range<std::uint32_t>(value.unsigned_value)) {
                    return TwimeDecodeError::InvalidFieldValue;
                }
                store_le<std::uint32_t>(static_cast<std::uint32_t>(value.unsigned_value), out_bytes);
                return TwimeDecodeError::Ok;
            case TwimePrimitiveType::UInt64:
                store_le<std::uint64_t>(value.unsigned_value, out_bytes);
                return TwimeDecodeError::Ok;
            default:
                return TwimeDecodeError::InvalidFieldValue;
            }
        }
        return TwimeDecodeError::InvalidFieldValue;
    }
    case TwimeFieldKind::DeltaMillisecs:
        if (value.kind != TwimeValueKind::DeltaMillisecs && value.kind != TwimeValueKind::Unsigned) {
            return TwimeDecodeError::InvalidFieldValue;
        }
        if (!std::in_range<std::uint32_t>(value.unsigned_value)) {
            return TwimeDecodeError::InvalidFieldValue;
        }
        store_le<std::uint32_t>(static_cast<std::uint32_t>(value.unsigned_value), out_bytes);
        return TwimeDecodeError::Ok;
    case TwimeFieldKind::TimeStamp:
        if (value.kind != TwimeValueKind::TimeStamp && value.kind != TwimeValueKind::Unsigned) {
            return TwimeDecodeError::InvalidFieldValue;
        }
        store_le<std::uint64_t>(value.unsigned_value, out_bytes);
        return TwimeDecodeError::Ok;
    case TwimeFieldKind::Decimal5:
        if (value.kind != TwimeValueKind::Decimal5) {
            return TwimeDecodeError::InvalidFieldValue;
        }
        store_le<std::int64_t>(value.decimal5.mantissa, out_bytes);
        return TwimeDecodeError::Ok;
    case TwimeFieldKind::String: {
        if (value.kind != TwimeValueKind::String) {
            return TwimeDecodeError::InvalidStringEncoding;
        }
        if (value.string_truncated || value.string_length > type.fixed_length) {
            return TwimeDecodeError::InvalidStringEncoding;
        }
        std::fill(out_bytes.begin(), out_bytes.end(), std::byte{0});
        for (std::size_t index = 0; index < value.string_length; ++index) {
            const auto ch = static_cast<unsigned char>(value.string_bytes[index]);
            if (ch != 0U && (ch < 0x20U || ch == 0x7FU)) {
                return TwimeDecodeError::InvalidStringEncoding;
            }
            out_bytes[index] = static_cast<std::byte>(value.string_bytes[index]);
        }
        return TwimeDecodeError::Ok;
    }
    case TwimeFieldKind::Enum: {
        std::int64_t wire_value = 0;
        if (value.kind == TwimeValueKind::EnumName || value.kind == TwimeValueKind::String) {
            const auto* enum_value = type.enum_metadata == nullptr
                                         ? nullptr
                                         : find_enum_value_by_name(*type.enum_metadata, value.string_view());
            if (enum_value == nullptr) {
                return TwimeDecodeError::InvalidEnumValue;
            }
            wire_value = enum_value->wire_value;
        } else if (value.kind == TwimeValueKind::Unsigned || value.kind == TwimeValueKind::Signed) {
            // A numeric value must be one of the schema's values: anything else would be truncated to the
            // one-byte wire type and could turn into a different valid value (257 into Buy).
            wire_value = value.kind == TwimeValueKind::Signed ? value.signed_value
                                                              : static_cast<std::int64_t>(value.unsigned_value);
            if (value.kind == TwimeValueKind::Unsigned && !std::in_range<std::int64_t>(value.unsigned_value)) {
                return TwimeDecodeError::InvalidEnumValue;
            }
            if (type.enum_metadata == nullptr || find_enum_value_by_wire(*type.enum_metadata, wire_value) == nullptr) {
                return TwimeDecodeError::InvalidEnumValue;
            }
        } else {
            return TwimeDecodeError::InvalidFieldValue;
        }

        switch (type.primitive_type) {
        case TwimePrimitiveType::Char:
            store_le<char>(static_cast<char>(wire_value), out_bytes);
            return TwimeDecodeError::Ok;
        case TwimePrimitiveType::UInt8:
            store_le<std::uint8_t>(static_cast<std::uint8_t>(wire_value), out_bytes);
            return TwimeDecodeError::Ok;
        default:
            return TwimeDecodeError::InvalidFieldValue;
        }
    }
    case TwimeFieldKind::Set: {
        std::uint64_t mask = 0;
        if (value.kind == TwimeValueKind::SetName || value.kind == TwimeValueKind::String) {
            if (type.set_metadata == nullptr) {
                return TwimeDecodeError::InvalidFieldValue;
            }
            const auto parsed_mask = parse_set_names(*type.set_metadata, value.string_view());
            if (!parsed_mask.has_value()) {
                return TwimeDecodeError::InvalidSetValue;
            }
            mask = *parsed_mask;
        } else if (value.kind == TwimeValueKind::Unsigned) {
            mask = value.unsigned_value;
        } else {
            return TwimeDecodeError::InvalidFieldValue;
        }
        if (type.set_metadata == nullptr || !is_allowed_set_mask(*type.set_metadata, mask)) {
            return TwimeDecodeError::InvalidSetValue;
        }
        switch (type.primitive_type) {
        case TwimePrimitiveType::UInt8:
            store_le<std::uint8_t>(static_cast<std::uint8_t>(mask), out_bytes);
            return TwimeDecodeError::Ok;
        case TwimePrimitiveType::UInt64:
            store_le<std::uint64_t>(mask, out_bytes);
            return TwimeDecodeError::Ok;
        default:
            return TwimeDecodeError::InvalidFieldValue;
        }
    }
    case TwimeFieldKind::Composite:
    default:
        return TwimeDecodeError::InvalidFieldValue;
    }
}

} // namespace

TwimeDecodeError TwimeCodec::encode_message(const TwimeEncodeRequest& request,
                                            std::vector<std::byte>& out_bytes) const {
    const TwimeMessageMetadata* metadata = nullptr;
    if (!request.message_name.empty()) {
        metadata = TwimeSchemaView::find_message_by_name(request.message_name);
    }
    if (metadata == nullptr && request.template_id != 0) {
        metadata = TwimeSchemaView::find_message_by_template_id(request.template_id);
    }
    if (metadata == nullptr) {
        return TwimeDecodeError::UnknownTemplateId;
    }

    out_bytes.assign(kTwimeMessageHeaderSize + metadata->block_length, std::byte{0});
    const TwimeMessageHeader header{
        static_cast<std::uint16_t>(metadata->block_length),
        metadata->template_id,
        TwimeSchemaView::info().schema_id,
        TwimeSchemaView::info().schema_version,
    };
    const auto header_bytes = encode_twime_message_header(header);
    std::copy(header_bytes.begin(), header_bytes.end(), out_bytes.begin());

    for (std::size_t index = 0; index < metadata->field_count; ++index) {
        const auto& field = metadata->fields[index];
        const auto* input = find_input_field(request, field.name);
        const TwimeFieldValue* field_value = nullptr;
        TwimeFieldValue default_value{};
        if (input == nullptr) {
            const auto null_value = make_null_value(field);
            if (!null_value.has_value()) {
                return TwimeDecodeError::InvalidFieldValue;
            }
            default_value = *null_value;
            field_value = &default_value;
        } else {
            field_value = &input->value;
        }
        auto result = encode_field_value(
            field, *field_value,
            std::span<std::byte>(out_bytes.data() + kTwimeMessageHeaderSize + field.offset, field.encoded_size));
        if (result != TwimeDecodeError::Ok) {
            return result;
        }
    }

    return TwimeDecodeError::Ok;
}

TwimeDecodeError TwimeCodec::decode_message(std::span<const std::byte> bytes, DecodedTwimeMessage& out_message) const {
    if (bytes.size() < kTwimeMessageHeaderSize) {
        return TwimeDecodeError::NeedMoreData;
    }

    TwimeMessageHeader header{};
    auto header_error = decode_twime_message_header(bytes.first(kTwimeMessageHeaderSize), header);
    if (header_error != TwimeDecodeError::Ok) {
        return header_error;
    }

    if (header.schema_id != TwimeSchemaView::info().schema_id) {
        return TwimeDecodeError::UnsupportedSchemaId;
    }
    if (header.version != TwimeSchemaView::info().schema_version) {
        return TwimeDecodeError::UnsupportedVersion;
    }

    const auto* metadata = TwimeSchemaView::find_message_by_template_id(header.template_id);
    if (metadata == nullptr) {
        return TwimeDecodeError::UnknownTemplateId;
    }
    if (header.block_length != metadata->block_length) {
        return TwimeDecodeError::InvalidBlockLength;
    }

    const auto expected_size = kTwimeMessageHeaderSize + metadata->block_length;
    if (bytes.size() < expected_size) {
        return TwimeDecodeError::NeedMoreData;
    }
    if (bytes.size() > expected_size) {
        return TwimeDecodeError::TrailingBytes;
    }

    out_message.header = header;
    out_message.metadata = metadata;
    out_message.fields.clear();
    out_message.fields.reserve(metadata->field_count);

    for (std::size_t index = 0; index < metadata->field_count; ++index) {
        const auto& field = metadata->fields[index];
        const auto field_bytes = bytes.subspan(kTwimeMessageHeaderSize + field.offset, field.encoded_size);
        TwimeDecodeError field_error = TwimeDecodeError::Ok;
        auto value = decode_field_value(field, field_bytes, field_error);
        if (field_error != TwimeDecodeError::Ok) {
            return field_error;
        }
        out_message.fields.push_back(DecodedTwimeField{&field, value});
    }

    return TwimeDecodeError::Ok;
}

} // namespace moex::twime_sbe
