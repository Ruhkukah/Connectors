#include "moex/twime_sbe/twime_codec.hpp"

#include "moex/twime_sbe/twime_schema.hpp"
#include "twime_test_support.hpp"

#include <iostream>

int main() {
    try {
        moex::twime_sbe::TwimeCodec codec;

        auto enum_request = moex::twime_sbe::test::make_sample_request("NewOrderSingle");
        std::vector<std::byte> bytes;
        moex::twime_sbe::test::require(codec.encode_message(enum_request, bytes) ==
                                           moex::twime_sbe::TwimeDecodeError::Ok,
                                       "valid enum name did not encode");

        for (auto& field : enum_request.fields) {
            if (field.name == "ComplianceID") {
                field.value = moex::twime_sbe::TwimeFieldValue::enum_name("UnknownCompliance");
            }
        }
        moex::twime_sbe::test::require(codec.encode_message(enum_request, bytes) ==
                                           moex::twime_sbe::TwimeDecodeError::InvalidEnumValue,
                                       "invalid enum name did not fail");

        auto response = moex::twime_sbe::test::make_sample_request("OrderReplaceResponse");
        using Error = moex::twime_sbe::TwimeDecodeError;
        moex::twime_sbe::test::require(codec.encode_message(response, bytes) == Error::Ok, "replace response");
        moex::twime_sbe::DecodedTwimeMessage decoded;
        // ComplianceID is the final byte of template 7018. MOEX accepts space or empty.
        for (auto blank : {std::byte{0x20}, std::byte{0}}) {
            bytes.back() = blank;
            moex::twime_sbe::test::require(codec.decode_message(bytes, decoded) == Error::Ok,
                                           "blank ComplianceID broke a replacement acknowledgement");
        }
        bytes.back() = std::byte{'?'};
        moex::twime_sbe::test::require(codec.decode_message(bytes, decoded) == Error::InvalidEnumValue,
                                       "unknown ComplianceID accepted");

        auto set_request = moex::twime_sbe::test::make_sample_request("OrderMassCancelRequest");
        for (auto& field : set_request.fields) {
            if (field.name == "SecurityType") {
                field.value = moex::twime_sbe::TwimeFieldValue::set_name("Future|Option");
            }
        }
        moex::twime_sbe::test::require(codec.encode_message(set_request, bytes) ==
                                           moex::twime_sbe::TwimeDecodeError::Ok,
                                       "valid set token list did not encode");

        for (auto& field : set_request.fields) {
            if (field.name == "SecurityType") {
                field.value = moex::twime_sbe::TwimeFieldValue::set_name("Future|Bogus");
            }
        }
        moex::twime_sbe::test::require(codec.encode_message(set_request, bytes) ==
                                           moex::twime_sbe::TwimeDecodeError::InvalidSetValue,
                                       "mixed valid/invalid set token list did not fail");

        for (auto& field : set_request.fields) {
            if (field.name == "SecurityType") {
                field.value = moex::twime_sbe::TwimeFieldValue::set_name("Bogus");
            }
        }
        moex::twime_sbe::test::require(codec.encode_message(set_request, bytes) ==
                                           moex::twime_sbe::TwimeDecodeError::InvalidSetValue,
                                       "invalid set token did not fail");

        for (auto& field : set_request.fields) {
            if (field.name == "SecurityType") {
                field.value = moex::twime_sbe::TwimeFieldValue::unsigned_integer(0x80);
            }
        }
        moex::twime_sbe::test::require(codec.encode_message(set_request, bytes) ==
                                           moex::twime_sbe::TwimeDecodeError::InvalidSetValue,
                                       "invalid raw set mask did not fail");
        // Every enum and set name in the schema survives the value type, so each can be encoded by name.
        for (const auto& enum_metadata : moex::twime_sbe::TwimeSchemaView::enums()) {
            for (std::size_t index = 0; index < enum_metadata.value_count; ++index) {
                const auto name = enum_metadata.values[index].name;
                const auto value = moex::twime_sbe::TwimeFieldValue::enum_name(name);
                moex::twime_sbe::test::require(!value.string_truncated && value.string_view() == name,
                                               "enum name does not fit the field value type");
            }
        }
        for (const auto& set_metadata : moex::twime_sbe::TwimeSchemaView::sets()) {
            for (std::size_t index = 0; index < set_metadata.choice_count; ++index) {
                const auto name = set_metadata.choices[index].name;
                const auto value = moex::twime_sbe::TwimeFieldValue::set_name(name);
                moex::twime_sbe::test::require(!value.string_truncated && value.string_view() == name,
                                               "set choice name does not fit the field value type");
            }
        }
        {
            auto replace = moex::twime_sbe::test::make_sample_request("OrderReplaceRequest");
            for (auto& field : replace.fields) {
                if (field.name == "Mode") {
                    field.value = moex::twime_sbe::TwimeFieldValue::enum_name("CheckOrderQtyAndCancelOrder");
                }
            }
            std::vector<std::byte> encoded;
            moex::twime_sbe::TwimeCodec codec;
            moex::twime_sbe::test::require(codec.encode_message(replace, encoded) ==
                                               moex::twime_sbe::TwimeDecodeError::Ok,
                                           "replace mode 2 must encode by name");
        }
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
    return 0;
}
