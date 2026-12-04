#include "moex/twime_trade/transport/twime_scripted_transport.hpp"
#include "moex/twime_trade/twime_session.hpp"

#include "twime_trade_test_support.hpp"

#include <iostream>
#include <optional>
#include <utility>
#include <vector>

namespace {

using moex::twime_sbe::TwimeFieldValue;
using moex::twime_sbe::test::require;
using moex::twime_trade::TwimeSession;
using moex::twime_trade::TwimeSessionCommandType;
using moex::twime_trade::TwimeSessionState;
using moex::twime_trade::test::encode_bytes;
using moex::twime_trade::test::require_state;
using moex::twime_trade::transport::TwimeScriptedTransport;

moex::twime_sbe::TwimeEncodeRequest message(std::string_view name,
                                            std::initializer_list<std::pair<std::string_view, TwimeFieldValue>> set) {
    auto request = moex::twime_trade::test::make_request(name);
    for (const auto& [field_name, value] : set) {
        for (auto& field : request.fields) {
            if (field.name == field_name) {
                field.value = value;
            }
        }
    }
    return request;
}

struct Recorder final : moex::twime_trade::TwimeApplicationListener {
    struct Seen {
        std::uint64_t sequence_number;
        std::uint64_t cl_ord_id;
        bool retransmitted;
    };

    void on_twime_inbound_message(const moex::twime_sbe::DecodedTwimeMessage& decoded, std::uint64_t sequence_number,
                                  bool retransmitted) override {
        if (decoded.metadata->layer != moex::twime_sbe::TwimeLayer::Application) {
            return;
        }
        const auto* cl_ord_id = moex::twime_trade::test::find_field(decoded, "ClOrdID");
        seen.push_back({sequence_number, cl_ord_id == nullptr ? 0 : cl_ord_id->value.unsigned_value, retransmitted});
    }
    void on_twime_session_state_changed(TwimeSessionState) override {}

    std::vector<Seen> seen;
};

// Decodes what the session wrote and returns the single RetransmitRequest as (FromSeqNo, Count).
// The last RetransmitRequest taken off the wire; the exchange's reply echoes its Timestamp.
std::optional<moex::twime_sbe::DecodedTwimeMessage> last_retransmit_request;

std::pair<std::uint64_t, std::uint64_t> take_retransmit_request(TwimeScriptedTransport& transport) {
    const auto frames = moex::twime_trade::test::decode_streamed_frames(transport.drain_written_bytes());
    require(frames.size() == 1 && frames.front().metadata->name == "RetransmitRequest",
            "expected exactly one RetransmitRequest on the wire");
    last_retransmit_request = frames.front();
    return {moex::twime_trade::test::find_field(frames.front(), "FromSeqNo")->value.unsigned_value,
            moex::twime_trade::test::find_field(frames.front(), "Count")->value.unsigned_value};
}

// Feeds one retransmission batch as specification 3.1.6 describes it: the header naming the first message,
// then `count` responses whose ClOrdID is their number.
void feed_retransmission(TwimeSession& session, TwimeScriptedTransport& transport, std::uint64_t from,
                         std::uint64_t count) {
    require(last_retransmit_request.has_value(), "no RetransmitRequest to answer");
    const auto reply = moex::twime_trade::test::make_retransmission_reply(*last_retransmit_request);
    for (const auto& field : reply.fields) {
        if (field.name == "NextSeqNo") {
            require(field.value.unsigned_value == from, "the reply must answer the request taken last");
        }
    }
    transport.queue_read_bytes(encode_bytes(reply));
    for (std::uint64_t number = from; number < from + count; ++number) {
        transport.queue_read_bytes(
            encode_bytes(message("NewOrderSingleResponse", {{"ClOrdID", TwimeFieldValue::unsigned_integer(number)}})));
    }
    session.poll_transport();
}

void establish(TwimeSession& session, TwimeScriptedTransport& transport, std::uint64_t next_seq_no) {
    session.apply_command({TwimeSessionCommandType::Connect});
    static_cast<void>(transport.drain_written_bytes());
    transport.queue_read_bytes(
        encode_bytes(message("EstablishmentAck", {{"NextSeqNo", TwimeFieldValue::unsigned_integer(next_seq_no)}})));
    session.poll_transport();
}

} // namespace

int main() {
    try {
        {
            moex::twime_trade::TwimeSessionConfig config;
            config.session_id = "recovery_backlog_test";
            TwimeScriptedTransport transport;
            moex::twime_trade::TwimeInMemoryRecoveryStateStore recovery_store;
            moex::twime_trade::TwimeSessionClock clock(1'715'000'000);
            TwimeSession session(config, transport, recovery_store, clock);
            Recorder recorder;
            session.set_application_listener(&recorder);

            // First session ever: nothing to recover, the acknowledgement just sets the starting point.
            establish(session, transport, 11);
            require_state(session.state(), TwimeSessionState::Active, "first session must become Active");
            require(transport.drain_written_bytes().empty(), "a first session must not request retransmission");

            // Clean shutdown.
            session.apply_command({TwimeSessionCommandType::SendTerminate});
            transport.queue_read_bytes(encode_bytes(message("Terminate", {})));
            session.poll_transport();
            require_state(session.state(), TwimeSessionState::Terminated, "session must terminate cleanly");
            require(session.recovery_state().last_clean_shutdown, "shutdown must be recorded as clean");
            static_cast<void>(transport.drain_written_bytes());

            // While away, the exchange sent 25 messages (11..35). They must be recovered even though the
            // shutdown was clean, ten per request.
            clock.advance(2000);
            establish(session, transport, 36);
            require_state(session.state(), TwimeSessionState::Recovering,
                          "messages missed across a clean shutdown must start recovery");
            require(take_retransmit_request(transport) == std::pair<std::uint64_t, std::uint64_t>{11, 10},
                    "first chunk must request 11..20");

            // The heartbeat keeps running during recovery.
            clock.advance(1000);
            session.on_timer_tick();
            const auto heartbeat = moex::twime_trade::test::decode_streamed_frames(transport.drain_written_bytes());
            require(heartbeat.size() == 1 && heartbeat.front().metadata->name == "Sequence",
                    "a heartbeat must be sent while Recovering");

            // A live message and a peer heartbeat arrive before the first batch: neither may disturb recovery.
            transport.queue_read_bytes(
                encode_bytes(message("ExecutionSingleReport", {{"ClOrdID", TwimeFieldValue::unsigned_integer(36)}})));
            transport.queue_read_bytes(
                encode_bytes(message("Sequence", {{"NextSeqNo", TwimeFieldValue::unsigned_integer(37)}})));
            session.poll_transport();
            require_state(session.state(), TwimeSessionState::Recovering, "live traffic must not end recovery");
            require(recorder.seen.empty(), "a live message must be held back until the backlog is in");
            require(session.sequence_state().next_expected_inbound_seq() == 11,
                    "a held-back live message must not move the recovery cursor");
            require(transport.drain_written_bytes().empty(), "live traffic must not trigger another request");

            feed_retransmission(session, transport, 11, 10);
            require(take_retransmit_request(transport) == std::pair<std::uint64_t, std::uint64_t>{21, 10},
                    "second chunk must request 21..30");
            require(session.sequence_state().next_expected_inbound_seq() == 21, "cursor must follow the first chunk");

            // Another live message between the request and its Retransmission.
            transport.queue_read_bytes(
                encode_bytes(message("ExecutionSingleReport", {{"ClOrdID", TwimeFieldValue::unsigned_integer(37)}})));
            feed_retransmission(session, transport, 21, 10);
            require(take_retransmit_request(transport) == std::pair<std::uint64_t, std::uint64_t>{31, 5},
                    "last chunk must request the remaining 31..35");
            require_state(session.state(), TwimeSessionState::Recovering, "recovery must continue until the end");

            feed_retransmission(session, transport, 31, 5);
            require_state(session.state(), TwimeSessionState::Active, "session must be Active after the backlog");
            require(transport.drain_written_bytes().empty(), "no further request once the backlog is in");
            require(session.sequence_state().next_expected_inbound_seq() == 38,
                    "cursor must cover the backlog and both live messages");

            // Everything was delivered once, in exchange order, with the retransmitted flag set correctly.
            require(recorder.seen.size() == 27, "25 recovered and 2 live messages must be delivered");
            for (std::size_t index = 0; index < recorder.seen.size(); ++index) {
                const auto expected_number = 11 + index;
                require(recorder.seen[index].sequence_number == expected_number &&
                            recorder.seen[index].cl_ord_id == expected_number,
                        "messages must be delivered in exchange order with their own numbers");
                require(recorder.seen[index].retransmitted == (expected_number < 36),
                        "only recovered messages must be flagged as retransmitted");
            }

            // Back to normal: the next live message is numbered and delivered directly.
            transport.queue_read_bytes(
                encode_bytes(message("ExecutionSingleReport", {{"ClOrdID", TwimeFieldValue::unsigned_integer(38)}})));
            session.poll_transport();
            require(recorder.seen.back().sequence_number == 38 && !recorder.seen.back().retransmitted,
                    "live delivery must resume after recovery");
        }

        {
            // A missed range beyond the configured bound is not chased ten messages at a time.
            moex::twime_trade::TwimeSessionConfig config;
            config.session_id = "recovery_backlog_bound_test";
            config.max_recovery_backlog_messages = 100;
            TwimeScriptedTransport transport;
            moex::twime_trade::TwimeInMemoryRecoveryStateStore recovery_store;
            recovery_store.save(
                config.session_id,
                {.next_outbound_seq = 1, .next_expected_inbound_seq = 11, .last_activity_ms = 1'715'000'000});
            moex::twime_trade::TwimeSessionClock clock(1'715'000'000);
            TwimeSession session(config, transport, recovery_store, clock);

            establish(session, transport, 111);
            require_state(session.state(), TwimeSessionState::Recovering, "a range of exactly the bound is recovered");
            require(take_retransmit_request(transport).first == 11, "recovery must start at the cursor");

            TwimeScriptedTransport other_transport;
            config.session_id = "recovery_backlog_over_bound_test";
            recovery_store.save(
                config.session_id,
                {.next_outbound_seq = 1, .next_expected_inbound_seq = 11, .last_activity_ms = 1'715'000'000});
            TwimeSession over(config, other_transport, recovery_store, clock);
            establish(over, other_transport, 112);
            require_state(over.state(), TwimeSessionState::Faulted, "a range beyond the bound must fault");
        }

        {
            // A gap announced by a peer heartbeat is chunked the same way.
            moex::twime_trade::TwimeSessionConfig config;
            config.session_id = "recovery_backlog_fake_test";
            moex::twime_trade::TwimeFakeTransport transport;
            moex::twime_trade::TwimeInMemoryRecoveryStateStore recovery_store;
            moex::twime_trade::TwimeSessionClock clock(1'715'000'000);
            TwimeSession session(config, transport, recovery_store, clock);
            session.apply_command({TwimeSessionCommandType::Connect});
            moex::twime_trade::test::script_message(
                transport, message("EstablishmentAck", {{"NextSeqNo", TwimeFieldValue::unsigned_integer(11)}}));
            session.poll_transport();

            moex::twime_trade::test::script_message(
                transport, message("Sequence", {{"NextSeqNo", TwimeFieldValue::unsigned_integer(26)}}));
            session.poll_transport();
            require_state(session.state(), TwimeSessionState::Recovering, "a gap of 15 must start recovery");
            require(session.outbound_journal().last_n(1).front().cert_log_line.find("FromSeqNo=11, Count=10") !=
                        std::string::npos,
                    "first chunk must request 11..20");

            moex::twime_trade::test::script_message(transport,
                                                    moex::twime_trade::test::make_retransmission_reply(session));
            for (std::uint64_t number = 11; number <= 20; ++number) {
                moex::twime_trade::test::script_message(transport, message("NewOrderSingleResponse", {}));
            }
            session.poll_transport();
            require_state(session.state(), TwimeSessionState::Recovering, "recovery must continue");
            require(session.outbound_journal().last_n(1).front().cert_log_line.find("FromSeqNo=21, Count=5") !=
                        std::string::npos,
                    "second chunk must request 21..25");
        }
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
    return 0;
}
