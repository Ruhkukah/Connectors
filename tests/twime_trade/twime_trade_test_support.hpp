#pragma once

#include "moex/twime_trade/twime_fake_transport.hpp"
#include "moex/twime_trade/twime_session.hpp"
#include "moex/twime_trade/transport/twime_tcp_config.hpp"

#include "twime_test_support.hpp"

#include "moex/twime_sbe/twime_frame_assembler.hpp"

#include <span>

namespace moex::twime_trade::test {

inline moex::twime_sbe::TwimeEncodeRequest make_request(std::string_view message_name) {
    return moex::twime_sbe::test::make_sample_request(message_name);
}

inline std::vector<std::byte> encode_bytes(const moex::twime_sbe::TwimeEncodeRequest& request) {
    moex::twime_sbe::TwimeCodec codec;
    std::vector<std::byte> bytes;
    moex::twime_sbe::test::require(codec.encode_message(request, bytes) == moex::twime_sbe::TwimeDecodeError::Ok,
                                   "failed to encode TWIME message");
    return bytes;
}

inline void script_message(TwimeFakeTransport& transport, const moex::twime_sbe::TwimeEncodeRequest& request) {
    transport.script_inbound_frame(TwimeFakeTransportFrame{.bytes = encode_bytes(request)});
}

inline moex::twime_sbe::DecodedTwimeMessage decode_bytes(std::span<const std::byte> bytes) {
    moex::twime_sbe::TwimeCodec codec;
    moex::twime_sbe::DecodedTwimeMessage decoded;
    moex::twime_sbe::test::require(codec.decode_message(bytes, decoded) == moex::twime_sbe::TwimeDecodeError::Ok,
                                   "failed to decode TWIME frame");
    return decoded;
}

inline const moex::twime_sbe::DecodedTwimeField* find_field(const moex::twime_sbe::DecodedTwimeMessage& message,
                                                            std::string_view name) {
    for (const auto& field : message.fields) {
        if (field.metadata != nullptr && field.metadata->name == name) {
            return &field;
        }
    }
    return nullptr;
}

// The exchange's reply header to a RetransmitRequest, as specification 3.1.6 defines it: NextSeqNo is the number
// of the first retransmitted message, Count the number of messages, RequestTimestamp the request's Timestamp.
inline moex::twime_sbe::TwimeEncodeRequest
make_retransmission_reply(const moex::twime_sbe::DecodedTwimeMessage& retransmit_request) {
    auto reply = make_request("Retransmission");
    for (auto& field : reply.fields) {
        if (field.name == "NextSeqNo") {
            field.value = moex::twime_sbe::TwimeFieldValue::unsigned_integer(
                find_field(retransmit_request, "FromSeqNo")->value.unsigned_value);
        } else if (field.name == "Count") {
            field.value = moex::twime_sbe::TwimeFieldValue::unsigned_integer(
                find_field(retransmit_request, "Count")->value.unsigned_value);
        } else if (field.name == "RequestTimestamp") {
            field.value = moex::twime_sbe::TwimeFieldValue::timestamp(
                find_field(retransmit_request, "Timestamp")->value.unsigned_value);
        }
    }
    return reply;
}

// The reply to the last RetransmitRequest the session sent.
inline moex::twime_sbe::TwimeEncodeRequest make_retransmission_reply(const TwimeSession& session) {
    const auto entries = session.outbound_journal().entries();
    for (auto it = entries.rbegin(); it != entries.rend(); ++it) {
        if (it->message_name == "RetransmitRequest") {
            return make_retransmission_reply(decode_bytes(it->bytes));
        }
    }
    moex::twime_sbe::test::require(false, "no RetransmitRequest was sent");
    return {};
}

inline const TwimeSessionEvent* find_last_event(const std::vector<TwimeSessionEvent>& events,
                                                TwimeSessionEventType type) {
    for (auto it = events.rbegin(); it != events.rend(); ++it) {
        if (it->type == type) {
            return &*it;
        }
    }
    return nullptr;
}

// The result points into `events`, so a temporary list (such as `session.drain_events()`) would leave it dangling.
const TwimeSessionEvent* find_last_event(std::vector<TwimeSessionEvent>&& events, TwimeSessionEventType type) = delete;

inline bool has_event(const std::vector<TwimeSessionEvent>& events, TwimeSessionEventType type) {
    return find_last_event(events, type) != nullptr;
}

inline void require_state(TwimeSessionState actual, TwimeSessionState expected, const std::string& message) {
    moex::twime_sbe::test::require(actual == expected, message);
}

inline std::vector<std::byte> concatenate_frames(const std::vector<std::vector<std::byte>>& frames) {
    std::size_t total_size = 0;
    for (const auto& frame : frames) {
        total_size += frame.size();
    }

    std::vector<std::byte> bytes;
    bytes.reserve(total_size);
    for (const auto& frame : frames) {
        bytes.insert(bytes.end(), frame.begin(), frame.end());
    }
    return bytes;
}

inline std::vector<moex::twime_sbe::DecodedTwimeMessage> decode_streamed_frames(std::span<const std::byte> bytes,
                                                                                std::size_t max_frame_size = 4096) {
    moex::twime_sbe::TwimeFrameAssembler assembler(max_frame_size);
    const auto feed_result = assembler.feed(bytes);
    moex::twime_sbe::test::require(feed_result.error == moex::twime_sbe::TwimeDecodeError::Ok,
                                   "failed to assemble TWIME frames from byte stream");

    std::vector<moex::twime_sbe::DecodedTwimeMessage> decoded_messages;
    while (assembler.has_frame()) {
        decoded_messages.push_back(decode_bytes(assembler.pop_frame().bytes));
    }
    return decoded_messages;
}

inline moex::twime_trade::transport::TwimeTcpConfig make_local_tcp_config(std::uint16_t port) {
    moex::twime_trade::transport::TwimeTcpConfig config;
    config.environment = moex::twime_trade::transport::TwimeTcpEnvironment::Test;
    config.endpoint.host = "127.0.0.1";
    config.endpoint.port = port;
    config.endpoint.allow_non_loopback = false;
    config.endpoint.allow_non_localhost_dns = false;
    return config;
}

inline moex::twime_trade::transport::TwimeTcpConfig make_external_test_tcp_config(std::string_view host,
                                                                                  std::uint16_t port) {
    auto config = make_local_tcp_config(port);
    config.endpoint.host = std::string(host);
    config.test_network_gate.external_test_endpoint_enabled = true;
    return config;
}

} // namespace moex::twime_trade::test
