// Regression cases for the session-level findings of the 4 December 2026 review of pull request 71.

#include "moex/twime_trade/transport/twime_scripted_transport.hpp"
#include "moex/twime_trade/twime_live_session_runner.hpp"
#include "moex/twime_trade/twime_order_flow.hpp"
#include "moex/twime_trade/twime_session.hpp"
#include "moex/twime_trade/twime_session_persistence.hpp"

#include "twime_live_session_test_support.hpp"
#include "twime_trade_test_support.hpp"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <optional>
#include <limits>
#include <memory>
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
using moex::twime_trade::test::has_event;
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
            calls.push_back("message");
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

// An in-memory transport whose writes accept `write_budget` more bytes and then fail.
struct WriteBudgetTransport final : moex::twime_trade::transport::ITwimeByteTransport {
    moex::twime_trade::transport::TwimeTransportResult open() override {
        return inner.open();
    }
    moex::twime_trade::transport::TwimeTransportResult close() override {
        return inner.close();
    }
    moex::twime_trade::transport::TwimeTransportResult write(std::span<const std::byte> bytes) override {
        using moex::twime_trade::transport::TwimeTransportStatus;
        if (!write_budget.has_value()) {
            return inner.write(bytes);
        }
        if (*write_budget == 0) {
            return {.status = TwimeTransportStatus::Fault,
                    .event = moex::twime_trade::transport::TwimeTransportEvent::Fault};
        }
        const auto accepted = std::min(bytes.size(), *write_budget);
        *write_budget -= accepted;
        auto result = inner.write(bytes.first(accepted));
        result.bytes_transferred = accepted;
        return result;
    }
    moex::twime_trade::transport::TwimeTransportPollResult poll_read(std::span<std::byte> out) override {
        return inner.poll_read(out);
    }
    [[nodiscard]] moex::twime_trade::transport::TwimeTransportState state() const noexcept override {
        return inner.state();
    }
    [[nodiscard]] moex::twime_trade::transport::TwimeTransportMetrics metrics() const noexcept override {
        return inner.metrics();
    }

    TwimeFakeTransport inner;
    std::optional<std::size_t> write_budget;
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
    require(has_event(session.drain_events(), TwimeSessionEventType::RecoveryStateUnusable),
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
        require(has_event(session.drain_events(), TwimeSessionEventType::MessageCounterResetAmbiguous),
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
        require(has_event(session.drain_events(), TwimeSessionEventType::RecoveryStateUnusable),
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

void failed_write_of_the_current_order_is_not_sent() {
    // Re-review N2: when writing the order itself fails, with no byte or only part of it written, the order did
    // not leave: no ClOrdID is used and nothing is left uncertain.
    for (const std::size_t budget : {std::size_t{0}, std::size_t{10}}) {
        TwimeSessionConfig config;
        config.session_id = "review_current_write_fault";
        WriteBudgetTransport transport;
        TwimeInMemoryRecoveryStateStore store;
        TwimeSessionClock clock(1'715'000'000);
        TwimeSession session(config, transport, store, clock);
        moex::twime_trade::TwimeOrderFlow flow({}, session, clock);
        session.apply_command({TwimeSessionCommandType::Connect});
        script_message(transport.inner, ack(11));
        session.poll_transport();
        require_state(session.state(), TwimeSessionState::Active, "session must be Active");
        static_cast<void>(transport.inner.drain_outbound());

        transport.write_budget = budget;
        const auto result = flow.submit_new_order(
            {.security_id = 347990, .price_mantissa = 100000, .quantity = 1, .account = "TST0001"});
        require(result.status == moex::twime_trade::TwimeOrderSubmitStatus::NotSentSessionFaulted &&
                    result.cl_ord_id == 0,
                "an order whose write failed must be reported as not sent");
        require_state(session.state(), TwimeSessionState::Faulted, "the write failure must fault the session");
        require(flow.next_cl_ord_id() == 1 && flow.pending_request_count() == 0 && flow.uncertain_request_count() == 0,
                "the order must leave no ClOrdID, pending request or uncertainty behind");
        require(transport.inner.outbound_frames().empty(), "no complete order may have been written");
        for (const auto& entry : session.outbound_journal().entries()) {
            require(entry.message_name != "NewOrderSingle", "the journal must not record the order as sent");
        }
    }
}

void overnight_stop_survives_retries_and_restarts() {
    // Re-review N1: the stop on an ambiguous overnight gap is saved; a retry or a new process does not ask for the
    // range, and the saved confirmation time does not move.
    constexpr std::uint64_t evening = 1'715'000'000;
    constexpr std::uint64_t next_morning = 1'740'000'000;
    TwimeSessionConfig config;
    config.session_id = "review_overnight_latch";
    TwimeInMemoryRecoveryStateStore store;
    store.save(config.session_id, TwimeRecoveryState{.next_outbound_seq = 1,
                                                     .next_expected_inbound_seq = 11,
                                                     .last_clean_shutdown = true,
                                                     .last_activity_ms = evening});
    TwimeSessionClock clock(next_morning);
    {
        TwimeFakeTransport transport;
        TwimeSession session(config, transport, store, clock);
        for (int attempt = 1; attempt <= 2; ++attempt) {
            session.apply_command({TwimeSessionCommandType::Connect});
            if (attempt == 1) {
                script_message(transport, ack(15));
                session.poll_transport();
            }
            require_state(session.state(), TwimeSessionState::Faulted, "every attempt must stop");
            require(has_event(session.drain_events(), TwimeSessionEventType::MessageCounterResetAmbiguous),
                    "the reason must be reported on every attempt");
            for (const auto& frame : transport.outbound_frames()) {
                require(moex::twime_trade::test::decode_bytes(frame.bytes).metadata->name != "RetransmitRequest",
                        "the ambiguous range must never be requested");
            }
            clock.advance(2000);
        }
        require(transport.outbound_frames().size() == 1, "the retry must not even open a connection");
    }
    const auto saved = store.load(config.session_id);
    require(saved->reconciliation_required, "the stop must be saved");
    require(saved->last_activity_ms == evening && saved->next_expected_inbound_seq == 11,
            "the saved position and its confirmation time must stay as they were");
    {
        // A new process with the same saved state stops as well.
        TwimeFakeTransport transport;
        TwimeSession session(config, transport, store, clock);
        session.apply_command({TwimeSessionCommandType::Connect});
        require_state(session.state(), TwimeSessionState::Faulted, "a restart must stop too");
        require(transport.outbound_frames().empty(), "a restart must not connect");
    }
}

void runner_never_writes_positions_it_does_not_own() {
    // Re-review N3: a refused runner call must not replace the saved position with the session's empty one, and
    // must not invent a saved position where there was none.
    {
        moex::twime_trade::TwimeInMemorySessionPersistenceStore store;
        moex::twime_trade::TwimeLiveSessionConfig config;
        config.tcp.endpoint.host = "127.0.0.1";
        moex::twime_trade::TwimeSessionPersistenceSnapshot saved;
        saved.recovery_state.next_expected_inbound_seq = 90;
        store.save(config.session.session_id, saved);
        TwimeSessionClock clock(1000);
        moex::twime_trade::TwimeLiveSessionRunner runner(config, store, clock);
        require(!runner.poll_once().ok, "a poll before start must be refused");
        require(store.load(config.session.session_id)->recovery_state.next_expected_inbound_seq == 90,
                "the refusal must not change the saved position");
    }
    {
        moex::twime_trade::TwimeInMemorySessionPersistenceStore store;
        moex::twime_trade::TwimeLiveSessionConfig config;
        config.tcp.endpoint.host = "127.0.0.1";
        TwimeSessionClock clock(1000);
        moex::twime_trade::TwimeLiveSessionRunner runner(config, store, clock);
        require(!runner.poll_once().ok, "a poll before start must be refused");
        require(!store.load(config.session.session_id).has_value(), "the refusal must not create a saved position");
    }
}

void stale_writer_cannot_roll_back_the_file() {
    // Re-review N4: a store that read a position before another writer moved it on cannot write back what it read.
    const auto root = moex::twime_trade::test::temp_state_dir("twime_review_writer_handoff");
    moex::twime_trade::TwimeFileSessionPersistenceStore late_writer(root);
    moex::twime_trade::TwimeSessionPersistenceSnapshot snapshot;
    {
        moex::twime_trade::TwimeFileSessionPersistenceStore writer(root);
        snapshot.recovery_state.next_expected_inbound_seq = 77;
        require(writer.save("handoff", snapshot), "the first writer must save");
        require(late_writer.load("handoff")->recovery_state.next_expected_inbound_seq == 77,
                "the other store reads 77");
        snapshot.recovery_state.next_expected_inbound_seq = 90;
        require(writer.save("handoff", snapshot), "the first writer moves on to 90");
    }
    auto stale = snapshot;
    stale.recovery_state.next_expected_inbound_seq = 77;
    stale.reconnect_attempt_count = 5;
    require(!late_writer.save("handoff", stale), "writing back an older read must be refused");
    require(moex::twime_trade::TwimeFileSessionPersistenceStore(root)
                    .load("handoff")
                    ->recovery_state.next_expected_inbound_seq == 90,
            "the newer position must survive");
    auto fresh = *late_writer.load("handoff");
    require(fresh.recovery_state.next_expected_inbound_seq == 90, "a store that is not the writer reads the file");
    fresh.reconnect_attempt_count = 5;
    require(late_writer.save("handoff", fresh), "after reading again it may write");
}

void saved_state_is_found_under_the_old_default_key() {
    // Re-review N5: the default session id is also the key of the saved state, so it must not change.
    require(TwimeSessionConfig{}.session_id == "twime_fake_session", "the default key must stay as it was");
    TwimeInMemoryRecoveryStateStore store;
    store.save(
        "twime_fake_session",
        TwimeRecoveryState{.next_outbound_seq = 1, .next_expected_inbound_seq = 11, .last_activity_ms = 1'715'000'000});
    TwimeFakeTransport transport;
    TwimeSessionClock clock(1'715'000'000 + 60'000);
    TwimeSession session(TwimeSessionConfig{}, transport, store, clock);
    session.apply_command({TwimeSessionCommandType::Connect});
    script_message(transport, ack(15));
    session.poll_transport();
    require_state(session.state(), TwimeSessionState::Recovering,
                  "the saved position must be found and recovered from");
}

void impossible_positions_are_never_used() {
    // Re-review N8: the UInt64 null value is not a sequence number.
    constexpr auto null_position = std::numeric_limits<std::uint64_t>::max();
    const auto root = moex::twime_trade::test::temp_state_dir("twime_review_reserved_position");
    {
        moex::twime_trade::TwimeFileSessionPersistenceStore store(root);
        moex::twime_trade::TwimeSessionPersistenceSnapshot snapshot;
        snapshot.recovery_state.next_expected_inbound_seq = null_position;
        require(!store.save("reserved", snapshot), "an impossible position must not be saved");
    }
    std::ofstream(root / "reserved.state") << "next_outbound_seq=1\nnext_expected_inbound_seq=18446744073709551615\n"
                                              "last_establishment_id=0\nrecovery_epoch=1\nlast_clean_shutdown=1\n"
                                              "reject_seen=0\nlast_reject_code=0\nactive_keepalive_interval_ms=0\n"
                                              "reconnect_attempt_count=0\nlast_transition_time_ms=0\n";
    require(moex::twime_trade::TwimeFileSessionPersistenceStore(root).load("reserved")->recovery_state.untrusted,
            "a saved impossible position must load as untrusted");

    TwimeInMemoryRecoveryStateStore memory;
    memory.save("review_reserved",
                TwimeRecoveryState{.next_outbound_seq = 1, .next_expected_inbound_seq = null_position});
    TwimeSessionConfig config;
    config.session_id = "review_reserved";
    TwimeFakeTransport transport;
    TwimeSessionClock clock(1'715'000'000);
    TwimeSession session(config, transport, memory, clock);
    session.apply_command({TwimeSessionCommandType::Connect});
    require_state(session.state(), TwimeSessionState::Faulted, "an impossible position must stop the connect");
    require(transport.outbound_frames().empty(), "nothing may be sent");
}

void removed_damaged_file_unblocks_the_same_store() {
    // Re-review N10: once a person has moved an unreadable file away, the store that found it can save again.
    const auto root = moex::twime_trade::test::temp_state_dir("twime_review_quarantine");
    std::ofstream(root / "repair.state") << "invalid";
    moex::twime_trade::TwimeFileSessionPersistenceStore store(root);
    require(store.load("repair")->recovery_state.untrusted, "the damaged file must be found");
    require(!store.save("repair", {}), "it must not be overwritten");
    std::filesystem::rename(root / "repair.state", root / "repair.quarantined");
    require(store.save("repair", {}), "after it has been moved away the same store may save");
}

void active_only_after_held_back_messages_are_delivered() {
    // Re-review note: a listener that starts sending on Active must not act ahead of live messages still held
    // back during recovery.
    TwimeSessionConfig config;
    config.session_id = "review_active_after_replay";
    TwimeFakeTransport transport;
    TwimeInMemoryRecoveryStateStore store;
    store.save(
        config.session_id,
        TwimeRecoveryState{.next_outbound_seq = 1, .next_expected_inbound_seq = 11, .last_activity_ms = 1'715'000'000});
    TwimeSessionClock clock(1'715'000'000 + 60'000);
    TwimeSession session(config, transport, store, clock);
    Recorder recorder;
    session.set_application_listener(&recorder);
    session.apply_command({TwimeSessionCommandType::Connect});
    script_message(transport, ack(13));
    session.poll_transport();
    require_state(session.state(), TwimeSessionState::Recovering, "messages 11 and 12 must be recovered");

    // Message 13 arrives live before the exchange starts on the request, so it is held back.
    script_message(transport, moex::twime_trade::test::make_request("NewOrderSingleResponse"));
    session.poll_transport();
    script_message(transport, moex::twime_trade::test::make_retransmission_reply(session));
    script_message(transport, moex::twime_trade::test::make_request("NewOrderSingleResponse"));
    script_message(transport, moex::twime_trade::test::make_request("NewOrderSingleResponse"));
    recorder.calls.clear();
    session.poll_transport();

    require_state(session.state(), TwimeSessionState::Active, "the session must end Active");
    require(recorder.application_numbers == std::vector<std::uint64_t>({11, 12, 13}), "all three in exchange order");
    require(recorder.calls == std::vector<std::string>({"message", "message", "message", "state"}),
            "Active must come after the held-back message was handed on");
}

void session_cannot_write_back_a_moved_on_position() {
    // Third review, finding 1: the session's own saves are refused when someone else moved the saved position
    // on after the session read it, including during a normal Connect.
    using moex::twime_trade::TwimeFileSessionPersistenceStore;
    using moex::twime_trade::TwimePersistentRecoveryStateStore;
    using moex::twime_trade::TwimeSessionPersistenceSnapshot;
    {
        const auto root = moex::twime_trade::test::temp_state_dir("twime_review_adapter_handoff");
        TwimeFileSessionPersistenceStore successor_store(root);
        TwimePersistentRecoveryStateStore adapter(successor_store);
        TwimeRecoveryState read_earlier;
        {
            TwimeFileSessionPersistenceStore owner(root);
            TwimeSessionPersistenceSnapshot snapshot;
            snapshot.recovery_state.next_expected_inbound_seq = 77;
            require(owner.save("adapter", snapshot), "the owner saves 77");
            read_earlier = *adapter.load("adapter");
            snapshot.recovery_state.next_expected_inbound_seq = 90;
            require(owner.save("adapter", snapshot), "the owner moves on to 90");
        }
        require(!adapter.save("adapter", read_earlier), "the session must not write back what it read earlier");
        require(TwimeFileSessionPersistenceStore(root).load("adapter")->recovery_state.next_expected_inbound_seq == 90,
                "the newer position must survive");
    }
    {
        // The previous owner's last save lands between the session's read and its first save.
        struct LateOwner final : moex::twime_trade::TwimeApplicationListener {
            std::unique_ptr<TwimeFileSessionPersistenceStore> owner;
            TwimeSessionPersistenceSnapshot snapshot;
            void on_twime_inbound_message(const moex::twime_sbe::DecodedTwimeMessage&, std::uint64_t, bool) override {}
            void on_twime_session_state_changed(TwimeSessionState state) override {
                if (state == TwimeSessionState::Connecting && owner) {
                    snapshot.recovery_state.next_expected_inbound_seq = 90;
                    snapshot.recovery_state.reconciliation_required = true;
                    require(owner->save("overlap", snapshot), "the previous owner's last save");
                    owner.reset();
                }
            }
        } late_owner;
        const auto root = moex::twime_trade::test::temp_state_dir("twime_review_connect_handoff");
        late_owner.owner = std::make_unique<TwimeFileSessionPersistenceStore>(root);
        late_owner.snapshot.recovery_state.next_expected_inbound_seq = 77;
        require(late_owner.owner->save("overlap", late_owner.snapshot), "the previous owner saves 77");

        TwimeFileSessionPersistenceStore successor_store(root);
        TwimePersistentRecoveryStateStore adapter(successor_store);
        TwimeSessionConfig config;
        config.session_id = "overlap";
        TwimeSessionClock clock(1000);
        TwimeFakeTransport transport;
        TwimeSession session(config, transport, adapter, clock);
        session.set_application_listener(&late_owner);
        session.apply_command({TwimeSessionCommandType::Connect});
        require_state(session.state(), TwimeSessionState::Faulted, "the session must stop");
        require(has_event(session.drain_events(), TwimeSessionEventType::RecoveryStateUnusable),
                "because its save was refused");
        require(transport.outbound_frames().empty(), "Establish must not be sent");
        const auto on_disk = TwimeFileSessionPersistenceStore(root).load("overlap")->recovery_state;
        require(on_disk.next_expected_inbound_seq == 90 && on_disk.reconciliation_required,
                "the newer position and its stop must survive");
    }
}

void manual_mode_keeps_recovering_until_the_range_is_in() {
    // Third review, finding 2: with automatic requests off, a gap keeps the session Recovering and orders
    // blocked until an operator has recovered the range.
    TwimeSessionConfig config;
    config.session_id = "review_manual_gap";
    config.auto_request_retransmit_on_gap = false;
    TwimeFakeTransport transport;
    TwimeInMemoryRecoveryStateStore store;
    TwimeSessionClock clock(1'715'000'000);
    TwimeSession session(config, transport, store, clock);
    Recorder recorder;
    session.set_application_listener(&recorder);
    session.apply_command({TwimeSessionCommandType::Connect});
    script_message(transport, ack(11));
    session.poll_transport();
    static_cast<void>(transport.drain_outbound());

    script_message(transport, message("Sequence", {{"NextSeqNo", TwimeFieldValue::unsigned_integer(14)}}));
    session.poll_transport();
    require_state(session.state(), TwimeSessionState::Recovering, "a gap must not leave the session Active");
    require(transport.outbound_frames().empty(), "in manual mode nothing is requested automatically");
    require(session.send_application_message(moex::twime_trade::test::make_request("NewOrderSingle")).status ==
                TwimeApplicationSendStatus::SessionNotActive,
            "orders must wait while messages are missing");

    // A live message arriving meanwhile waits behind the missing range.
    script_message(transport, moex::twime_trade::test::make_request("NewOrderSingleResponse"));
    session.poll_transport();
    require(recorder.application_numbers.empty(), "a live message must wait for the missing range");

    const auto request = [&](std::uint64_t from, std::uint32_t count) {
        static_cast<void>(session.drain_events());
        session.apply_command(
            {.type = TwimeSessionCommandType::RequestRetransmit, .from_seq_no = from, .count = count});
        return !has_event(session.drain_events(), TwimeSessionEventType::RetransmitRequestRefused);
    };
    require(!request(12, 2), "a request that does not start at the next missing message is refused");
    require(!request(11, 4), "a request beyond the missing range is refused");
    require(request(11, 3), "the missing range may be requested");

    script_message(transport, moex::twime_trade::test::make_retransmission_reply(session));
    for (int index = 0; index < 3; ++index) {
        script_message(transport, moex::twime_trade::test::make_request("NewOrderSingleResponse"));
    }
    session.poll_transport();
    require_state(session.state(), TwimeSessionState::Active, "Active once the range is in");
    require(recorder.application_numbers == std::vector<std::uint64_t>({11, 12, 13, 14}),
            "the recovered messages, then the held-back one");
}

void local_sends_do_not_move_the_confirmation_time() {
    // Third review, finding 4: only the exchange confirms which numbering period a position belongs to.
    constexpr std::uint64_t just_before_window = 1'720'799'999; // 00:59:59.999 Moscow time
    TwimeSessionConfig config;
    config.session_id = "review_confirmation_time";
    TwimeInMemoryRecoveryStateStore store;
    TwimeSessionClock clock(just_before_window);
    {
        TwimeFakeTransport transport;
        TwimeSession session(config, transport, store, clock);
        session.apply_command({TwimeSessionCommandType::Connect});
        script_message(transport, ack(11));
        session.poll_transport();
        clock.advance(2);
        require(session.send_application_message(moex::twime_trade::test::make_request("NewOrderSingle")).status ==
                    TwimeApplicationSendStatus::Sent,
                "an order is sent inside the reset window");
    }
    require(store.load(config.session_id)->last_activity_ms == just_before_window,
            "the order must not move the confirmation time");

    clock.advance(4LL * 60 * 60 * 1000);
    TwimeFakeTransport transport;
    TwimeSession session(config, transport, store, clock);
    session.apply_command({TwimeSessionCommandType::Connect});
    script_message(transport, ack(15));
    session.poll_transport();
    require_state(session.state(), TwimeSessionState::Faulted, "the gap after the window must stop the session");
    require(store.load(config.session_id)->reconciliation_required, "and be saved as a stop");
    for (const auto& frame : transport.outbound_frames()) {
        require(moex::twime_trade::test::decode_bytes(frame.bytes).metadata->name != "RetransmitRequest",
                "the range must not be requested");
    }
}

void stalled_recovery_faults() {
    // Third review, finding 5: heartbeats alone do not keep a recovery that makes no progress alive.
    TwimeSessionConfig config;
    config.session_id = "review_stalled_recovery";
    TwimeFakeTransport transport;
    TwimeInMemoryRecoveryStateStore store;
    TwimeSessionClock clock(1'715'000'000);
    TwimeSession session(config, transport, store, clock);
    session.apply_command({TwimeSessionCommandType::Connect});
    script_message(transport, ack(11));
    session.poll_transport();
    const auto heartbeat = message("Sequence", {{"NextSeqNo", TwimeFieldValue::unsigned_integer(14)}});
    script_message(transport, heartbeat);
    session.poll_transport();
    require_state(session.state(), TwimeSessionState::Recovering, "the gap starts a recovery");

    for (int second = 1; second <= 30; ++second) {
        clock.advance(1000);
        script_message(transport, heartbeat);
        session.poll_transport();
        session.on_timer_tick();
    }
    require_state(session.state(), TwimeSessionState::Recovering, "30 seconds without progress are still allowed");
    clock.advance(1);
    session.on_timer_tick();
    require_state(session.state(), TwimeSessionState::Faulted, "a recovery without progress must stop");
    const auto events = session.drain_events();
    const auto* stalled = find_last_event(events, TwimeSessionEventType::RecoveryStalled);
    require(stalled != nullptr && stalled->gap_from == 11 && stalled->gap_to == 13, "with the missing range");
    require(store.load(config.session_id)->next_expected_inbound_seq == 11, "the saved position still starts there");
}

void runner_that_never_started_writes_nothing() {
    // Third review, finding 6: a refused call on a runner that never started is read-only and takes no lock.
    using moex::twime_trade::TwimeFileSessionPersistenceStore;
    const auto root = moex::twime_trade::test::temp_state_dir("twime_review_idle_runner");
    moex::twime_trade::TwimeLiveSessionConfig config;
    config.tcp.endpoint.host = "127.0.0.1";
    moex::twime_trade::TwimeSessionPersistenceSnapshot earlier_run;
    earlier_run.recovery_state.next_expected_inbound_seq = 90;
    earlier_run.reconnect_attempt_count = 9;
    {
        TwimeFileSessionPersistenceStore writer(root);
        require(writer.save(config.session.session_id, earlier_run), "an earlier run's state");
    }
    TwimeFileSessionPersistenceStore runner_store(root);
    TwimeSessionClock clock(1000);
    moex::twime_trade::TwimeLiveSessionRunner runner(config, runner_store, clock);
    require(!runner.poll_once().ok, "a poll before start must be refused");

    TwimeFileSessionPersistenceStore other_writer(root);
    auto on_disk = *other_writer.load(config.session.session_id);
    require(on_disk.reconnect_attempt_count == 9, "the earlier run's figures must stay");
    on_disk.reconnect_attempt_count = 10;
    require(other_writer.save(config.session.session_id, on_disk), "the idle runner must not hold the writer lock");
}

// A listener that, each time the session announces Recovering, asks for four messages from 11 and then for three,
// and records which of the two requests went out.
struct AskOnRecovering final : moex::twime_trade::TwimeApplicationListener {
    [[nodiscard]] std::size_t requests_sent() const {
        const auto entries = session->outbound_journal().entries();
        return static_cast<std::size_t>(std::count_if(entries.begin(), entries.end(), [](const auto& entry) {
            return entry.message_name == "RetransmitRequest";
        }));
    }
    bool ask(std::uint32_t count) {
        const auto before = requests_sent();
        session->apply_command({.type = TwimeSessionCommandType::RequestRetransmit, .from_seq_no = 11, .count = count});
        return requests_sent() > before;
    }
    void on_twime_inbound_message(const moex::twime_sbe::DecodedTwimeMessage& decoded, std::uint64_t sequence_number,
                                  bool /*retransmitted*/) override {
        if (decoded.metadata->layer == moex::twime_sbe::TwimeLayer::Application) {
            application_numbers.push_back(sequence_number);
        }
    }
    void on_twime_session_state_changed(TwimeSessionState state) override {
        if (state == TwimeSessionState::Recovering) {
            const bool four_sent = ask(4);
            const bool three_sent = ask(3);
            attempts.emplace_back(four_sent, three_sent);
        }
    }

    TwimeSession* session{nullptr};
    std::vector<std::uint64_t> application_numbers;
    std::vector<std::pair<bool, bool>> attempts;
};

void requests_from_the_recovering_call_stay_within_the_range() {
    // Fourth review, finding 1: the missing range is recorded before Recovering is announced, so a listener that
    // asks for messages from that call is held to the range. Before EstablishmentAck nothing may be asked for.
    using Attempts = std::vector<std::pair<bool, bool>>;
    for (const bool automatic : {false, true}) {
        // A heartbeat shows messages 11 to 13 missing.
        TwimeSessionConfig config;
        config.session_id = "review_recovering_call";
        config.auto_request_retransmit_on_gap = automatic;
        TwimeFakeTransport transport;
        TwimeInMemoryRecoveryStateStore store;
        TwimeSessionClock clock(1'715'000'000);
        TwimeSession session(config, transport, store, clock);
        AskOnRecovering listener;
        listener.session = &session;
        session.set_application_listener(&listener);
        session.apply_command({TwimeSessionCommandType::Connect});
        script_message(transport, ack(11));
        session.poll_transport();
        script_message(transport, message("Sequence", {{"NextSeqNo", TwimeFieldValue::unsigned_integer(14)}}));
        session.poll_transport();
        require(listener.attempts == Attempts{{false, true}}, "a request beyond the range is refused, the range sent");
        require(listener.requests_sent() == 1, "and nothing else is asked for, in either mode");

        // Message 14 arrives live before the exchange starts on the request.
        script_message(transport, moex::twime_trade::test::make_request("NewOrderSingleResponse"));
        script_message(transport, moex::twime_trade::test::make_retransmission_reply(session));
        for (int index = 0; index < 3; ++index) {
            script_message(transport, moex::twime_trade::test::make_request("NewOrderSingleResponse"));
        }
        session.poll_transport();
        require_state(session.state(), TwimeSessionState::Active, "Active once the range is in");
        require(listener.application_numbers == std::vector<std::uint64_t>({11, 12, 13, 14}),
                "every message is handed on once, under its own number");
        require(session.sequence_state().next_expected_inbound_seq() == 15, "the cursor follows the last message");
    }
    {
        // A dirty restart is Recovering before EstablishmentAck, and Recovering again when the acknowledgement
        // shows messages 11 to 13 missing.
        TwimeSessionConfig config;
        config.session_id = "review_recovering_call_at_ack";
        config.auto_request_retransmit_on_gap = false;
        TwimeFakeTransport transport;
        TwimeInMemoryRecoveryStateStore store;
        store.save(config.session_id, TwimeRecoveryState{.next_outbound_seq = 1,
                                                         .next_expected_inbound_seq = 11,
                                                         .last_clean_shutdown = false,
                                                         .last_activity_ms = 1'715'000'000});
        TwimeSessionClock clock(1'715'000'000 + 60'000);
        TwimeSession session(config, transport, store, clock);
        AskOnRecovering listener;
        listener.session = &session;
        session.set_application_listener(&listener);
        session.apply_command({TwimeSessionCommandType::Connect});
        require(listener.attempts == Attempts{{false, false}}, "before EstablishmentAck nothing may be asked for");
        script_message(transport, ack(14));
        session.poll_transport();
        require(listener.attempts == Attempts({{false, false}, {false, true}}),
                "after it, only the missing range may be");
        require(listener.requests_sent() == 1, "one request in all");
        script_message(transport, moex::twime_trade::test::make_retransmission_reply(session));
        for (int index = 0; index < 3; ++index) {
            script_message(transport, moex::twime_trade::test::make_request("NewOrderSingleResponse"));
        }
        session.poll_transport();
        require_state(session.state(), TwimeSessionState::Active, "Active once the range is in");
        require(listener.application_numbers == std::vector<std::uint64_t>({11, 12, 13}), "the recovered messages");
    }
}

void second_retransmission_header_faults() {
    // Fourth review, finding 2: one request has one Retransmission. Repeating it is not progress and must not keep
    // a recovery waiting.
    TwimeSessionConfig config;
    config.session_id = "review_repeated_header";
    TwimeFakeTransport transport;
    TwimeInMemoryRecoveryStateStore store;
    TwimeSessionClock clock(1'715'000'000);
    TwimeSession session(config, transport, store, clock);
    session.apply_command({TwimeSessionCommandType::Connect});
    script_message(transport, ack(11));
    session.poll_transport();
    script_message(transport, message("Sequence", {{"NextSeqNo", TwimeFieldValue::unsigned_integer(14)}}));
    session.poll_transport();
    const auto header = moex::twime_trade::test::make_retransmission_reply(session);
    script_message(transport, header);
    session.poll_transport();
    require_state(session.state(), TwimeSessionState::Recovering, "the first Retransmission is accepted");

    clock.advance(20'000);
    script_message(transport, header);
    session.poll_transport();
    require_state(session.state(), TwimeSessionState::Faulted, "a second one for the same request must stop");
    const auto events = session.drain_events();
    const auto* violation = find_last_event(events, TwimeSessionEventType::RetransmissionProtocolViolation);
    require(violation != nullptr && violation->gap_from == 11 && violation->gap_to == 13, "naming the request");
    require(store.load(config.session_id)->next_expected_inbound_seq == 11, "the saved position still starts there");
}

void nothing_is_numbered_before_establishment() {
    // Fourth review, finding 3: before EstablishmentAck a numbered message cannot be numbered. The session stops
    // without handing it on or saving anything, and a heartbeat's NextSeqNo starts no recovery.
    constexpr std::uint64_t previous_confirmation = 1'715'000'000;
    TwimeSessionConfig config;
    config.session_id = "review_before_establishment";
    TwimeInMemoryRecoveryStateStore store;
    store.save(config.session_id, TwimeRecoveryState{.next_outbound_seq = 1,
                                                     .next_expected_inbound_seq = 11,
                                                     .last_activity_ms = previous_confirmation});
    TwimeSessionClock clock(1'740'000'000); // a Moscow-night reset window has passed since the confirmation
    {
        TwimeFakeTransport transport;
        TwimeSession session(config, transport, store, clock);
        Recorder recorder;
        session.set_application_listener(&recorder);
        session.apply_command({TwimeSessionCommandType::Connect});
        script_message(transport, moex::twime_trade::test::make_request("NewOrderSingleResponse"));
        session.poll_transport();
        require_state(session.state(), TwimeSessionState::Faulted, "a numbered message before the ack must stop");
        require(recorder.application_numbers.empty(), "it must not be handed on");
        const auto saved = *store.load(config.session_id);
        require(saved.next_expected_inbound_seq == 11 && saved.last_activity_ms == previous_confirmation,
                "neither the position nor its confirmation time may move");
    }
    {
        // So the next session still sees the gap across the reset window, and stops for reconciliation.
        clock.advance(2'000);
        TwimeFakeTransport transport;
        TwimeSession session(config, transport, store, clock);
        session.apply_command({TwimeSessionCommandType::Connect});
        script_message(transport, ack(15));
        session.poll_transport();
        require_state(session.state(), TwimeSessionState::Faulted, "the ambiguous gap must stop the session");
        require(store.load(config.session_id)->reconciliation_required, "and be saved as a stop");
        for (const auto& frame : transport.outbound_frames()) {
            require(moex::twime_trade::test::decode_bytes(frame.bytes).metadata->name != "RetransmitRequest",
                    "the range must not be requested");
        }
    }
    {
        TwimeSessionConfig fresh;
        fresh.session_id = "review_heartbeat_before_establishment";
        TwimeInMemoryRecoveryStateStore fresh_store;
        fresh_store.save(fresh.session_id, TwimeRecoveryState{.next_outbound_seq = 1,
                                                              .next_expected_inbound_seq = 11,
                                                              .last_activity_ms = clock.now_ms()});
        TwimeFakeTransport transport;
        TwimeSession session(fresh, transport, fresh_store, clock);
        session.apply_command({TwimeSessionCommandType::Connect});
        script_message(transport, message("Sequence", {{"NextSeqNo", TwimeFieldValue::unsigned_integer(14)}}));
        session.poll_transport();
        require_state(session.state(), TwimeSessionState::Establishing, "a heartbeat before the ack starts nothing");
        script_message(transport, ack(11));
        session.poll_transport();
        require_state(session.state(), TwimeSessionState::Active, "the ack decides where the session stands");
        for (const auto& frame : transport.outbound_frames()) {
            require(moex::twime_trade::test::decode_bytes(frame.bytes).metadata->name != "RetransmitRequest",
                    "nothing may be requested");
        }
    }
}

void stalled_re_request_reports_what_is_outstanding() {
    // Fourth review, finding 5: a stalled operator re-request of processed messages reports its own range.
    for (const std::uint64_t replayed : {0, 1}) {
        TwimeSessionConfig config;
        config.session_id = "review_stalled_re_request";
        TwimeFakeTransport transport;
        TwimeInMemoryRecoveryStateStore store;
        TwimeSessionClock clock(1'715'000'000);
        TwimeSession session(config, transport, store, clock);
        session.apply_command({TwimeSessionCommandType::Connect});
        script_message(transport, ack(11));
        session.poll_transport();
        session.apply_command({.type = TwimeSessionCommandType::RequestRetransmit, .from_seq_no = 5, .count = 2});
        if (replayed != 0) {
            script_message(transport, moex::twime_trade::test::make_retransmission_reply(session));
            script_message(transport, moex::twime_trade::test::make_request("NewOrderSingleResponse"));
            session.poll_transport();
        }
        clock.advance(30'001);
        session.on_timer_tick();
        require_state(session.state(), TwimeSessionState::Faulted, "a re-request left unanswered must stop");
        const auto events = session.drain_events();
        const auto* stalled = find_last_event(events, TwimeSessionEventType::RecoveryStalled);
        require(stalled != nullptr && stalled->gap_from == 5 + replayed && stalled->gap_to == 6,
                "the range reported is the part of the re-request still outstanding");
    }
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
        failed_write_of_the_current_order_is_not_sent();
        overnight_stop_survives_retries_and_restarts();
        runner_never_writes_positions_it_does_not_own();
        stale_writer_cannot_roll_back_the_file();
        saved_state_is_found_under_the_old_default_key();
        impossible_positions_are_never_used();
        removed_damaged_file_unblocks_the_same_store();
        active_only_after_held_back_messages_are_delivered();
        session_cannot_write_back_a_moved_on_position();
        manual_mode_keeps_recovering_until_the_range_is_in();
        local_sends_do_not_move_the_confirmation_time();
        stalled_recovery_faults();
        runner_that_never_started_writes_nothing();
        requests_from_the_recovering_call_stay_within_the_range();
        second_retransmission_header_faults();
        nothing_is_numbered_before_establishment();
        stalled_re_request_reports_what_is_outstanding();
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
    return 0;
}
