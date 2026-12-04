#pragma once

#include "moex/twime_trade/twime_order_flow.hpp"

#include "twime_trade_test_support.hpp"

#include <initializer_list>
#include <utility>

namespace moex::twime_trade::test {

using moex::twime_sbe::TwimeFieldValue;
using moex::twime_sbe::test::require;

inline constexpr std::uint64_t kFirstInboundSeq = 11;

inline moex::twime_sbe::TwimeEncodeRequest
make_message(std::string_view name, std::initializer_list<std::pair<std::string_view, TwimeFieldValue>> overrides) {
    auto request = make_request(name);
    for (const auto& [field_name, value] : overrides) {
        bool found = false;
        for (auto& field : request.fields) {
            if (field.name == field_name) {
                field.value = value;
                found = true;
            }
        }
        require(found, "test message override names an unknown field");
    }
    return request;
}

// Session on the fake transport, established and Active, with an order flow attached.
struct OrderFlowFixture {
    explicit OrderFlowFixture(TwimeSessionConfig session_config = {}, TwimeOrderFlowConfig flow_config = {})
        : session(with_session_id(std::move(session_config)), transport, recovery_store, clock),
          flow(std::move(flow_config), session, clock) {
        establish(kFirstInboundSeq);
    }

    static TwimeSessionConfig with_session_id(TwimeSessionConfig config) {
        config.session_id = "order_flow_test";
        return config;
    }

    void establish(std::uint64_t next_seq_no) {
        session.apply_command({TwimeSessionCommandType::Connect});
        script_message(transport, make_message("EstablishmentAck",
                                               {{"NextSeqNo", TwimeFieldValue::unsigned_integer(next_seq_no)}}));
        session.poll_transport();
        require_state(session.state(), TwimeSessionState::Active, "fixture session did not become Active");
        static_cast<void>(session.drain_events());
        static_cast<void>(transport.drain_outbound());
        next_inbound_seq = next_seq_no;
    }

    // Sequenced application-layer message from the exchange.
    void inject(const moex::twime_sbe::TwimeEncodeRequest& message) {
        script_message(transport, message);
        ++next_inbound_seq;
        session.poll_transport();
    }

    // Session-layer message (rejects): carries no sequence number.
    void inject_unsequenced(const moex::twime_sbe::TwimeEncodeRequest& message) {
        script_message(transport, message);
        session.poll_transport();
    }

    moex::twime_sbe::DecodedTwimeMessage last_outbound() {
        const auto frames = transport.drain_outbound();
        require(!frames.empty(), "no outbound frame was sent");
        return decode_bytes(frames.back().bytes);
    }

    TwimeNewOrderParams buy(std::uint32_t quantity = 5) const {
        return {
            .security_id = 347990,
            .side = TwimeOrderSide::Buy,
            .price_mantissa = 10'150'000,
            .quantity = quantity,
            .account = "TST0001",
        };
    }

    // Submits a day order and feeds back its acceptance; returns the ClOrdID.
    std::uint64_t accept_new_order(std::int64_t order_id, std::uint32_t quantity = 5) {
        const auto submitted = flow.submit_new_order(buy(quantity));
        require(submitted.sent(), "fixture new order was not sent");
        inject(
            make_message("NewOrderSingleResponse", {{"ClOrdID", TwimeFieldValue::unsigned_integer(submitted.cl_ord_id)},
                                                    {"OrderID", TwimeFieldValue::signed_integer(order_id)},
                                                    {"OrderQty", TwimeFieldValue::unsigned_integer(quantity)}}));
        return submitted.cl_ord_id;
    }

    TwimeFakeTransport transport;
    TwimeInMemoryRecoveryStateStore recovery_store;
    TwimeSessionClock clock{1'715'000'000};
    TwimeSession session;
    TwimeOrderFlow flow;
    std::uint64_t next_inbound_seq{kFirstInboundSeq};
};

inline bool has_event(const std::vector<TwimeOrderFlowEvent>& events, TwimeOrderFlowEventType type) {
    for (const auto& event : events) {
        if (event.type == type) {
            return true;
        }
    }
    return false;
}

} // namespace moex::twime_trade::test
