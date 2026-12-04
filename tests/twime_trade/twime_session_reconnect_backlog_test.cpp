#include "moex/twime_trade/transport/twime_scripted_transport.hpp"
#include "moex/twime_trade/twime_session.hpp"

#include "twime_trade_test_support.hpp"

#include <iostream>

namespace {

using moex::twime_sbe::test::require;
using moex::twime_trade::TwimeApplicationSendStatus;
using moex::twime_trade::TwimeSession;
using moex::twime_trade::TwimeSessionCommandType;
using moex::twime_trade::TwimeSessionState;
using moex::twime_trade::test::require_state;
using moex::twime_trade::transport::TwimeScriptedTransport;

void establish(TwimeSession& session, TwimeScriptedTransport& transport) {
    session.apply_command({TwimeSessionCommandType::Connect});
    auto ack = moex::twime_trade::test::make_request("EstablishmentAck");
    for (auto& field : ack.fields) {
        if (field.name == "NextSeqNo") {
            field.value = moex::twime_sbe::TwimeFieldValue::unsigned_integer(11);
        }
    }
    transport.queue_read_bytes(moex::twime_trade::test::encode_bytes(ack));
    session.poll_transport();
    require_state(session.state(), TwimeSessionState::Active, "session did not become Active");
    static_cast<void>(transport.drain_written_bytes());
}

} // namespace

int main() {
    try {
        const auto order = moex::twime_trade::test::make_request("NewOrderSingle");

        {
            // A reconnect after a fault must start a clean stream: bytes queued for the dead connection are dropped.
            moex::twime_trade::TwimeSessionConfig config;
            config.session_id = "reconnect_after_fault_test";
            TwimeScriptedTransport transport;
            moex::twime_trade::TwimeInMemoryRecoveryStateStore recovery_store;
            moex::twime_trade::TwimeSessionClock clock(1'715'000'000);
            TwimeSession session(config, transport, recovery_store, clock);
            establish(session, transport);

            transport.queue_write_would_block();
            require(session.send_application_message(order).status == TwimeApplicationSendStatus::Sent,
                    "a message queued behind a blocked socket still counts as sent");
            require(transport.drain_written_bytes().empty(), "blocked write must not reach the transport");

            // The socket stays blocked for the flush attempt in the next poll, so the order is still queued in
            // the session when the connection dies.
            transport.queue_write_would_block();
            transport.queue_remote_close();
            session.poll_transport();
            require_state(session.state(), TwimeSessionState::Faulted, "remote close must fault the session");
            require(transport.drain_written_bytes().empty(), "the queued order must not have left before the fault");

            clock.advance(1500);
            session.apply_command({TwimeSessionCommandType::Connect});
            require_state(session.state(), TwimeSessionState::Establishing, "Connect must reconnect from Faulted");
            const auto frames = moex::twime_trade::test::decode_streamed_frames(transport.drain_written_bytes());
            require(frames.size() == 1 && frames.front().metadata->name == "Establish",
                    "the new connection must start with Establish and nothing else");
            require(session.recovery_state().recovery_epoch == 2,
                    "reconnect after a fault must load the dirty snapshot and bump the recovery epoch");
        }

        {
            // A peer that stops reading must not let the outbound queue grow without bound.
            moex::twime_trade::TwimeSessionConfig config;
            config.session_id = "outbound_backlog_test";
            config.max_pending_outbound_bytes = 64; // room for one 55-byte NewOrderSingle, not two
            TwimeScriptedTransport transport;
            moex::twime_trade::TwimeInMemoryRecoveryStateStore recovery_store;
            moex::twime_trade::TwimeSessionClock clock(1'715'000'000);
            TwimeSession session(config, transport, recovery_store, clock);
            establish(session, transport);

            transport.queue_write_would_block();
            require(session.send_application_message(order).status == TwimeApplicationSendStatus::Sent,
                    "first message must queue within the backlog cap");
            transport.queue_write_would_block();
            require(session.send_application_message(order).status == TwimeApplicationSendStatus::NotSentSessionFaulted,
                    "a message beyond the backlog cap must fail");
            require_state(session.state(), TwimeSessionState::Faulted, "backlog overflow must fault the session");
        }
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
    return 0;
}
