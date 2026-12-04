// Regression cases for the session-level findings of the 4 December 2026 review of pull request 71.

#include "moex/twime_trade/transport/twime_scripted_transport.hpp"
#include "moex/twime_trade/twime_session.hpp"

#include "twime_trade_test_support.hpp"

#include <iostream>
#include <limits>
#include <string>
#include <utility>
#include <vector>

namespace {

using moex::twime_sbe::TwimeFieldValue;
using moex::twime_sbe::test::require;
using moex::twime_trade::TwimeApplicationSendStatus;
using moex::twime_trade::TwimeFakeTransport;
using moex::twime_trade::TwimeInMemoryRecoveryStateStore;
using moex::twime_trade::TwimeRecoveryState;
using moex::twime_trade::TwimeSession;
using moex::twime_trade::TwimeSessionClock;
using moex::twime_trade::TwimeSessionCommandType;
using moex::twime_trade::TwimeSessionConfig;
using moex::twime_trade::TwimeSessionEventType;
using moex::twime_trade::TwimeSessionState;
using moex::twime_trade::test::encode_bytes;
using moex::twime_trade::test::find_last_event;
using moex::twime_trade::test::require_state;
using moex::twime_trade::test::script_message;
using moex::twime_trade::transport::TwimeScriptedTransport;

moex::twime_sbe::TwimeEncodeRequest message(std::string_view name,
                                            std::initializer_list<std::pair<std::string_view, TwimeFieldValue>> set) {
    auto request = moex::twime_trade::test::make_request(name);
    for (const auto& [field_name, value] : set) {
        bool found = false;
        for (auto& field : request.fields) {
            if (field.name == field_name) {
                field.value = value;
                found = true;
            }
        }
        require(found, "test message names an unknown field");
    }
    return request;
}

moex::twime_sbe::TwimeEncodeRequest ack(std::uint64_t next_seq_no) {
    return message("EstablishmentAck", {{"NextSeqNo", TwimeFieldValue::unsigned_integer(next_seq_no)}});
}

struct Recorder final : moex::twime_trade::TwimeApplicationListener {
    void on_twime_inbound_message(const moex::twime_sbe::DecodedTwimeMessage& decoded, std::uint64_t sequence_number,
                                  bool /*retransmitted*/) override {
        if (decoded.metadata->layer == moex::twime_sbe::TwimeLayer::Application) {
            application_numbers.push_back(sequence_number);
        }
    }
    void on_twime_session_state_changed(TwimeSessionState state) override {
        calls.push_back("state");
        states.push_back(state);
    }
    void on_twime_application_messages_not_sent(std::span<const std::uint64_t> numbers) override {
        calls.push_back("not_sent");
        not_sent.insert(not_sent.end(), numbers.begin(), numbers.end());
    }

    std::vector<std::uint64_t> application_numbers;
    std::vector<std::uint64_t> not_sent;
    std::vector<TwimeSessionState> states;
    std::vector<std::string> calls;
};

// A recovery store that fails every save after the first `saves_allowed`.
struct FailingStore final : moex::twime_trade::TwimeRecoveryStateStore {
    explicit FailingStore(int allowed) : saves_allowed(allowed) {}
    [[nodiscard]] std::optional<TwimeRecoveryState> load(std::string_view) const override {
        return stored;
    }
    bool save(std::string_view, const TwimeRecoveryState& state) override {
        if (saves_allowed <= 0) {
            return false;
        }
        --saves_allowed;
        stored = state;
        return true;
    }
    int saves_allowed;
    std::optional<TwimeRecoveryState> stored;
};

void queued_order_is_never_written_after_a_fault() {
    // Finding 1 and 17: after the session fails, a queued order must not leave, and the order layer is told.
    TwimeSessionConfig config;
    config.session_id = "review_fault_drops_queue";
    config.max_pending_outbound_bytes = 64; // one 55-byte NewOrderSingle fits, two do not
    TwimeScriptedTransport transport;
    TwimeInMemoryRecoveryStateStore store;
    TwimeSessionClock clock(1'715'000'000);
    TwimeSession session(config, transport, store, clock);
    Recorder recorder;
    session.set_application_listener(&recorder);

    session.apply_command({TwimeSessionCommandType::Connect});
    transport.queue_read_bytes(encode_bytes(ack(11)));
    session.poll_transport();
    require_state(session.state(), TwimeSessionState::Active, "session must be Active");
    static_cast<void>(transport.drain_written_bytes());

    const auto order = moex::twime_trade::test::make_request("NewOrderSingle");
    transport.queue_write_would_block();
    const auto queued = session.send_application_message(order);
    require(queued.status == TwimeApplicationSendStatus::Sent && queued.sequence_number == 1,
            "an order behind a blocked socket is queued");

    transport.queue_write_would_block();
    const auto refused = session.send_application_message(order);
    require(refused.status == TwimeApplicationSendStatus::NotSentSessionFaulted && refused.sequence_number == 0,
            "an order beyond the backlog cap is not sent and takes no sequence number");
    require(session.sequence_state().next_outbound_seq() == 2, "the refused order must not consume a number");
    require_state(session.state(), TwimeSessionState::Faulted, "the backlog overflow must fault the session");
    require(recorder.not_sent == std::vector<std::uint64_t>{1}, "the queued order must be reported as not sent");
    require(recorder.calls.size() >= 2 && recorder.calls[recorder.calls.size() - 2] == "not_sent" &&
                recorder.calls.back() == "state" && recorder.states.back() == TwimeSessionState::Faulted,
            "not-sent must be reported just before the change to Faulted");

    require(transport.drain_written_bytes().empty(), "nothing may be written while faulting");
    session.poll_transport();
    session.poll_transport();
    require(transport.drain_written_bytes().empty(), "a poll after the fault must not write the queued order");
    require(transport.state() == moex::twime_trade::transport::TwimeTransportState::Closed,
            "the failed connection must be closed");
}

void last_message_of_a_batch_is_delivered_before_the_next_request() {
    // Finding 3: the 10th message of a batch must reach the listener before the next batch is requested, so a
    // failed request cannot skip it.
    TwimeSessionConfig config;
    config.session_id = "review_next_batch_failure";
    config.max_total_messages_per_window = 2; // Establish and the first request; the second request fails
    TwimeFakeTransport transport;
    TwimeInMemoryRecoveryStateStore store;
    TwimeSessionClock clock(1'715'000'000);
    TwimeSession session(config, transport, store, clock);
    Recorder recorder;
    session.set_application_listener(&recorder);

    session.apply_command({TwimeSessionCommandType::Connect});
    script_message(transport, ack(11));
    session.poll_transport();
    script_message(transport, message("Sequence", {{"NextSeqNo", TwimeFieldValue::unsigned_integer(22)}}));
    session.poll_transport();
    require_state(session.state(), TwimeSessionState::Recovering, "a gap of 11 must start recovery");

    script_message(transport, moex::twime_trade::test::make_retransmission_reply(session));
    for (int index = 0; index < 10; ++index) {
        script_message(transport, moex::twime_trade::test::make_request("NewOrderSingleResponse"));
    }
    session.poll_transport();

    require_state(session.state(), TwimeSessionState::Faulted, "the second request must hit the rate limit");
    require(recorder.application_numbers.size() == 10 && recorder.application_numbers.back() == 20,
            "all ten messages, including message 20, must have been delivered");
    require(store.load(config.session_id)->next_expected_inbound_seq == 21,
            "the saved position must cover exactly what was delivered");
}

void unreadable_saved_state_stops_the_connect() {
    // Finding 9: a saved state that cannot be read must stop the session before anything is sent.
    TwimeSessionConfig config;
    config.session_id = "review_untrusted_state";
    TwimeFakeTransport transport;
    TwimeInMemoryRecoveryStateStore store;
    TwimeRecoveryState untrusted;
    untrusted.untrusted = true;
    store.save(config.session_id, untrusted);
    TwimeSessionClock clock(1'715'000'000);
    TwimeSession session(config, transport, store, clock);

    session.apply_command({TwimeSessionCommandType::Connect});
    require_state(session.state(), TwimeSessionState::Faulted, "an unreadable state must stop the connect");
    require(find_last_event(session.drain_events(), TwimeSessionEventType::RecoveryStateUnusable) != nullptr,
            "the reason must be reported");
    require(transport.outbound_frames().empty() && !transport.connected(), "nothing may be sent");
}

void counter_reset_is_handled() {
    // Finding 11: the nightly counter reset.
    {
        // The exchange announces the reset with Terminate(SequenceReset); the next session starts counting at
        // the new NextSeqNo whatever its value, without asking for anything.
        TwimeSessionConfig config;
        config.session_id = "review_announced_reset";
        TwimeFakeTransport transport;
        TwimeInMemoryRecoveryStateStore store;
        TwimeSessionClock clock(1'715'000'000);
        TwimeSession session(config, transport, store, clock);
        session.apply_command({TwimeSessionCommandType::Connect});
        script_message(transport, ack(11));
        session.poll_transport();
        script_message(transport, moex::twime_trade::test::make_request("NewOrderSingleResponse"));
        script_message(transport,
                       message("Terminate", {{"TerminationCode", TwimeFieldValue::enum_name("SequenceReset")}}));
        session.poll_transport();
        require_state(session.state(), TwimeSessionState::Terminated, "a reset Terminate ends the session cleanly");
        require(store.load(config.session_id)->counter_reset_pending, "the announced reset must be saved");

        clock.advance(2000);
        session.apply_command({TwimeSessionCommandType::Connect});
        static_cast<void>(transport.drain_outbound());
        script_message(transport, ack(40));
        session.poll_transport();
        require_state(session.state(), TwimeSessionState::Active, "the new numbering starts at once");
        require(session.sequence_state().next_expected_inbound_seq() == 40, "counting restarts at NextSeqNo");
        require(transport.outbound_frames().empty(), "nothing may be requested after an announced reset");
        require(!store.load(config.session_id)->counter_reset_pending, "the reset is consumed");
    }

    const auto seeded = [](std::uint64_t last_activity_ms) {
        return TwimeRecoveryState{
            .next_outbound_seq = 1,
            .next_expected_inbound_seq = 11,
            .last_clean_shutdown = true,
            .last_activity_ms = last_activity_ms,
        };
    };
    // 1'715'000'000 ms is 23:23 Moscow time; the next reset window runs 01:00-05:00 Moscow time, which is
    // 1'720'800'000 to 1'735'200'000 ms.
    constexpr std::uint64_t evening = 1'715'000'000;
    constexpr std::uint64_t next_morning = 1'740'000'000;
    {
        // Missing messages after a reset window has passed: the range cannot be identified, so stop.
        TwimeSessionConfig config;
        config.session_id = "review_ambiguous_reset";
        TwimeFakeTransport transport;
        TwimeInMemoryRecoveryStateStore store;
        store.save(config.session_id, seeded(evening));
        TwimeSessionClock clock(next_morning);
        TwimeSession session(config, transport, store, clock);
        session.apply_command({TwimeSessionCommandType::Connect});
        static_cast<void>(transport.drain_outbound());
        script_message(transport, ack(15));
        session.poll_transport();
        require_state(session.state(), TwimeSessionState::Faulted, "an ambiguous gap must stop the session");
        require(find_last_event(session.drain_events(), TwimeSessionEventType::MessageCounterResetAmbiguous) != nullptr,
                "the reason must be reported");
        require(transport.outbound_frames().empty(), "nothing may be requested for an ambiguous gap");
    }
    {
        // The usual morning: the new counter is not past the saved position, so it simply starts there.
        TwimeSessionConfig config;
        config.session_id = "review_morning_reset";
        TwimeFakeTransport transport;
        TwimeInMemoryRecoveryStateStore store;
        store.save(config.session_id, seeded(evening));
        TwimeSessionClock clock(next_morning);
        TwimeSession session(config, transport, store, clock);
        session.apply_command({TwimeSessionCommandType::Connect});
        script_message(transport, ack(4));
        session.poll_transport();
        require_state(session.state(), TwimeSessionState::Active, "a lower NextSeqNo is a reset");
        require(session.sequence_state().next_expected_inbound_seq() == 4, "counting restarts at NextSeqNo");
    }
    {
        // The same evening: no window passed, so the gap is recovered.
        TwimeSessionConfig config;
        config.session_id = "review_same_evening";
        TwimeFakeTransport transport;
        TwimeInMemoryRecoveryStateStore store;
        store.save(config.session_id, seeded(evening));
        TwimeSessionClock clock(evening + 60'000);
        TwimeSession session(config, transport, store, clock);
        session.apply_command({TwimeSessionCommandType::Connect});
        script_message(transport, ack(15));
        session.poll_transport();
        require_state(session.state(), TwimeSessionState::Recovering, "a same-evening gap must be recovered");
    }
    {
        // Unknown last activity (a file from before the field existed) counts as a passed window.
        TwimeSessionConfig config;
        config.session_id = "review_unknown_activity";
        TwimeFakeTransport transport;
        TwimeInMemoryRecoveryStateStore store;
        store.save(config.session_id, seeded(0));
        TwimeSessionClock clock(evening + 60'000);
        TwimeSession session(config, transport, store, clock);
        session.apply_command({TwimeSessionCommandType::Connect});
        script_message(transport, ack(15));
        session.poll_transport();
        require_state(session.state(), TwimeSessionState::Faulted, "a gap with unknown history must stop");
    }
    {
        // The check can be switched off, for a clock that is not on wall-clock time.
        TwimeSessionConfig config;
        config.session_id = "review_reset_check_off";
        config.detect_counter_reset_window = false;
        TwimeFakeTransport transport;
        TwimeInMemoryRecoveryStateStore store;
        store.save(config.session_id, seeded(evening));
        TwimeSessionClock clock(next_morning);
        TwimeSession session(config, transport, store, clock);
        session.apply_command({TwimeSessionCommandType::Connect});
        script_message(transport, ack(15));
        session.poll_transport();
        require_state(session.state(), TwimeSessionState::Recovering, "with the check off the gap is recovered");
    }
}

void failed_saves_stop_the_session() {
    // Finding 13: a state that cannot be saved stops the session instead of being ignored.
    {
        TwimeSessionConfig config;
        config.session_id = "review_save_fails_at_connect";
        TwimeFakeTransport transport;
        FailingStore store(0);
        TwimeSessionClock clock(1'715'000'000);
        TwimeSession session(config, transport, store, clock);
        session.apply_command({TwimeSessionCommandType::Connect});
        require_state(session.state(), TwimeSessionState::Faulted, "a failed first save must stop the connect");
        require(find_last_event(session.drain_events(), TwimeSessionEventType::RecoveryStateUnusable) != nullptr,
                "the reason must be reported");
        require(transport.outbound_frames().empty(), "Establish must not be sent without a saved state");
    }
    {
        TwimeSessionConfig config;
        config.session_id = "review_save_fails_later";
        TwimeFakeTransport transport;
        FailingStore store(2); // connect and EstablishmentAck
        TwimeSessionClock clock(1'715'000'000);
        TwimeSession session(config, transport, store, clock);
        session.apply_command({TwimeSessionCommandType::Connect});
        script_message(transport, ack(11));
        session.poll_transport();
        require_state(session.state(), TwimeSessionState::Active, "the first two saves succeed");
        script_message(transport, moex::twime_trade::test::make_request("NewOrderSingleResponse"));
        session.poll_transport();
        require_state(session.state(), TwimeSessionState::Faulted, "a failed later save must stop the session");
        require(store.stored->next_expected_inbound_seq == 11, "the stored position must stay where it was");
    }
}

void login_is_not_written_to_certification_text() {
    // Finding 20: the login sent in Establish must not appear in any text the session produces.
    TwimeSessionConfig config;
    config.session_id = "review_login_redaction";
    config.credentials = "SECRET-LOGIN-42";
    TwimeFakeTransport transport;
    TwimeInMemoryRecoveryStateStore store;
    TwimeSessionClock clock(1'715'000'000);
    TwimeSession session(config, transport, store, clock);
    session.apply_command({TwimeSessionCommandType::Connect});

    const auto events = session.drain_events();
    require(find_last_event(events, TwimeSessionEventType::OutboundMessage) != nullptr, "Establish was sent");
    for (const auto& line : session.cert_log_lines()) {
        require(line.find("SECRET-LOGIN-42") == std::string::npos, "the login leaked into the certification log");
    }
    for (const auto& event : events) {
        require(event.cert_log_line.find("SECRET-LOGIN-42") == std::string::npos, "the login leaked into an event");
    }
    for (const auto& entry : session.outbound_journal().entries()) {
        require(entry.cert_log_line.find("SECRET-LOGIN-42") == std::string::npos, "the login leaked into the journal");
    }
    const auto establish = moex::twime_trade::test::decode_bytes(transport.outbound_frames().front().bytes);
    require(moex::twime_trade::test::find_field(establish, "Credentials")->value.string_view() == "SECRET-LOGIN-42",
            "the wire message itself must still carry the login");
}

void silence_timeout_works_from_clock_zero() {
    // Finding 21: an acknowledgement received at clock time zero must still arm the silence timeout.
    TwimeSessionConfig config;
    config.session_id = "review_clock_zero";
    TwimeFakeTransport transport;
    TwimeInMemoryRecoveryStateStore store;
    TwimeSessionClock clock(0);
    TwimeSession session(config, transport, store, clock);
    session.apply_command({TwimeSessionCommandType::Connect});
    script_message(transport, ack(11));
    session.poll_transport();
    require_state(session.state(), TwimeSessionState::Active, "session must be Active");
    clock.advance(3001);
    session.on_timer_tick();
    require_state(session.state(), TwimeSessionState::Faulted, "silence must be detected from clock zero");
}

void nothing_after_terminate_is_processed() {
    // Review C2: once the exchange's Terminate has arrived, later bytes on that connection are not numbered,
    // saved or delivered; the next session recovers anything real.
    TwimeSessionConfig config;
    config.session_id = "review_after_terminate";
    TwimeFakeTransport transport;
    TwimeInMemoryRecoveryStateStore store;
    TwimeSessionClock clock(1'715'000'000);
    TwimeSession session(config, transport, store, clock);
    Recorder recorder;
    session.set_application_listener(&recorder);
    session.apply_command({TwimeSessionCommandType::Connect});
    script_message(transport, ack(11));
    session.poll_transport();

    script_message(transport, message("Terminate", {{"TerminationCode", TwimeFieldValue::enum_name("Finished")}}));
    script_message(transport, moex::twime_trade::test::make_request("NewOrderSingleResponse"));
    session.poll_transport();
    require_state(session.state(), TwimeSessionState::Terminated, "the session must end");
    require(recorder.application_numbers.empty(), "a message after Terminate must not be delivered");
    require(store.load(config.session_id)->next_expected_inbound_seq == 11, "nor counted");
}

} // namespace

int main() {
    try {
        queued_order_is_never_written_after_a_fault();
        last_message_of_a_batch_is_delivered_before_the_next_request();
        unreadable_saved_state_stops_the_connect();
        counter_reset_is_handled();
        failed_saves_stop_the_session();
        login_is_not_written_to_certification_text();
        silence_timeout_works_from_clock_zero();
        nothing_after_terminate_is_processed();
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
    return 0;
}
