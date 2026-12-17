#include "moex/twime_sbe/twime_codec.hpp"

#include "twime_test_support.hpp"

#include <iostream>

int main() {
    try {
        moex::twime_sbe::TwimeCodec codec;
        auto request = moex::twime_sbe::test::make_sample_request("Terminate");
        std::vector<std::byte> bytes;
        moex::twime_sbe::test::require(codec.encode_message(request, bytes) == moex::twime_sbe::TwimeDecodeError::Ok,
                                       "failed to encode terminate message");

        moex::twime_sbe::DecodedTwimeMessage decoded;
        moex::twime_sbe::test::require(codec.decode_message(std::span<const std::byte>(bytes.data(), 3), decoded) ==
                                           moex::twime_sbe::TwimeDecodeError::NeedMoreData,
                                       "NeedMoreData not returned");
        moex::twime_sbe::test::require(
            codec.decode_message(std::span<const std::byte>(bytes.data(), moex::twime_sbe::kTwimeMessageHeaderSize),
                                 decoded) == moex::twime_sbe::TwimeDecodeError::NeedMoreData,
            "NeedMoreData for header-only frame not returned");

        auto invalid_block_length = bytes;
        invalid_block_length[0] = std::byte{0x02};
        invalid_block_length[1] = std::byte{0x00};
        moex::twime_sbe::test::require(codec.decode_message(invalid_block_length, decoded) ==
                                           moex::twime_sbe::TwimeDecodeError::InvalidBlockLength,
                                       "InvalidBlockLength not returned");

        auto unknown_template = bytes;
        unknown_template[2] = std::byte{0xFF};
        unknown_template[3] = std::byte{0x7F};
        moex::twime_sbe::test::require(codec.decode_message(unknown_template, decoded) ==
                                           moex::twime_sbe::TwimeDecodeError::UnknownTemplateId,
                                       "UnknownTemplateId not returned");

        auto invalid_enum = bytes;
        invalid_enum.back() = std::byte{0xFF};
        moex::twime_sbe::test::require(codec.decode_message(invalid_enum, decoded) ==
                                           moex::twime_sbe::TwimeDecodeError::InvalidEnumValue,
                                       "InvalidEnumValue not returned");

        auto unsupported_schema = bytes;
        unsupported_schema[4] = std::byte{0x00};
        unsupported_schema[5] = std::byte{0x00};
        moex::twime_sbe::test::require(codec.decode_message(unsupported_schema, decoded) ==
                                           moex::twime_sbe::TwimeDecodeError::UnsupportedSchemaId,
                                       "UnsupportedSchemaId not returned");

        auto unsupported_version = bytes;
        unsupported_version[6] = std::byte{0x01};
        unsupported_version[7] = std::byte{0x00};
        moex::twime_sbe::test::require(codec.decode_message(unsupported_version, decoded) ==
                                           moex::twime_sbe::TwimeDecodeError::UnsupportedVersion,
                                       "UnsupportedVersion not returned");

        auto trailing = bytes;
        trailing.push_back(std::byte{0x00});
        moex::twime_sbe::test::require(codec.decode_message(trailing, decoded) ==
                                           moex::twime_sbe::TwimeDecodeError::TrailingBytes,
                                       "TrailingBytes not returned");

        auto invalid_string_request = moex::twime_sbe::test::make_sample_request("NewOrderSingle");
        std::vector<std::byte> string_bytes;
        moex::twime_sbe::test::require(codec.encode_message(invalid_string_request, string_bytes) ==
                                           moex::twime_sbe::TwimeDecodeError::Ok,
                                       "failed to encode string test request");
        const auto* string_metadata = moex::twime_sbe::TwimeSchemaView::find_message_by_name("NewOrderSingle");
        const auto* account_meta = [&string_metadata]() -> const moex::twime_sbe::TwimeFieldMetadata* {
            for (std::size_t index = 0; index < string_metadata->field_count; ++index) {
                if (string_metadata->fields[index].name == "Account") {
                    return string_metadata->fields + index;
                }
            }
            return nullptr;
        }();
        moex::twime_sbe::test::require(account_meta != nullptr, "Account metadata missing");
        string_bytes[moex::twime_sbe::kTwimeMessageHeaderSize + account_meta->offset + 1] = std::byte{0x1F};
        moex::twime_sbe::test::require(codec.decode_message(string_bytes, decoded) ==
                                           moex::twime_sbe::TwimeDecodeError::InvalidStringEncoding,
                                       "InvalidStringEncoding not returned");
        // Encoding refuses values that do not fit the wire type instead of wrapping or truncating them.
        const auto encode_with = [&codec](std::string_view field_name, const moex::twime_sbe::TwimeFieldValue& value) {
            auto order = moex::twime_sbe::test::make_sample_request("NewOrderSingle");
            for (auto& field : order.fields) {
                if (field.name == field_name) {
                    field.value = value;
                }
            }
            std::vector<std::byte> encoded;
            return codec.encode_message(order, encoded);
        };
        using moex::twime_sbe::TwimeDecodeError;
        using moex::twime_sbe::TwimeFieldValue;
        moex::twime_sbe::test::require(encode_with("OrderQty", TwimeFieldValue::unsigned_integer(5)) ==
                                           TwimeDecodeError::Ok,
                                       "in-range order must encode");
        moex::twime_sbe::test::require(encode_with("OrderQty", TwimeFieldValue::unsigned_integer(4'294'967'301ULL)) ==
                                           TwimeDecodeError::InvalidFieldValue,
                                       "OrderQty beyond uint32 must be refused, not wrapped to 5");
        moex::twime_sbe::test::require(encode_with("SecurityID", TwimeFieldValue::signed_integer(4'295'315'286LL)) ==
                                           TwimeDecodeError::InvalidFieldValue,
                                       "SecurityID beyond int32 must be refused, not wrapped");
        moex::twime_sbe::test::require(encode_with("Side", TwimeFieldValue::signed_integer(2)) == TwimeDecodeError::Ok,
                                       "a valid enum value given as a number must encode");
        moex::twime_sbe::test::require(encode_with("Side", TwimeFieldValue::signed_integer(257)) ==
                                           TwimeDecodeError::InvalidEnumValue,
                                       "Side 257 must be refused, not truncated to 1 (Buy)");
        moex::twime_sbe::test::require(encode_with("Side", TwimeFieldValue::signed_integer(-255)) ==
                                           TwimeDecodeError::InvalidEnumValue,
                                       "a negative enum value must be refused");
        moex::twime_sbe::test::require(
            encode_with("Side", TwimeFieldValue::unsigned_integer(0x8000'0000'0000'0001ULL)) ==
                TwimeDecodeError::InvalidEnumValue,
            "an unsigned enum value beyond int64 must be refused");
        moex::twime_sbe::test::require(encode_with("Account", TwimeFieldValue::string("ABCDEFGH")) !=
                                           TwimeDecodeError::Ok,
                                       "Account longer than 7 characters must be refused");
        moex::twime_sbe::test::require(
            encode_with("Account", TwimeFieldValue::string("ABCDEFGHIJKLMNOPQRSTUVWXYZ0123")) != TwimeDecodeError::Ok,
            "a string longer than any TWIME field must be refused, not truncated");
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
    return 0;
}
