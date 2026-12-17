#include "twime_order_flow_test_support.hpp"

#include <iostream>

int main() {
    try {
        using namespace moex::twime_trade;
        using namespace moex::twime_trade::test;

        {
            // Keepalive is 1000 ms and the default limit is three intervals of total inbound silence.
            OrderFlowFixture fx;
            const auto in_flight = fx.flow.submit_new_order(fx.buy());
            require(in_flight.sent(), "order must be sent before the peer goes silent");

            fx.clock.advance(2999);
            fx.session.on_timer_tick();
            require_state(fx.session.state(), TwimeSessionState::Active, "silence below the limit must be tolerated");

            // Any inbound message, a heartbeat included, restarts the timer.
            fx.inject_unsequenced(make_message("Sequence", {{"NextSeqNo", TwimeFieldValue::unsigned_integer(11)}}));
            fx.clock.advance(3000);
            fx.session.on_timer_tick();
            require_state(fx.session.state(), TwimeSessionState::Active,
                          "silence of exactly the limit after a heartbeat must be tolerated");

            fx.clock.advance(1);
            fx.session.on_timer_tick();
            require_state(fx.session.state(), TwimeSessionState::Faulted, "silence beyond the limit must fault");
            const auto events = fx.session.drain_events();
            const auto* timeout = find_last_event(events, TwimeSessionEventType::InboundSilenceTimeout);
            require(timeout != nullptr && timeout->reason_code == 3001, "silence timeout event must report the gap");

            // The order that was in flight has an unknown outcome, not a rejection.
            require(fx.flow.find_request(in_flight.cl_ord_id)->state == TwimeOrderRequestState::Uncertain,
                    "a request in flight when the peer went silent must become Uncertain");
        }

        {
            // The timeout also covers a session stuck in recovery.
            OrderFlowFixture fx;
            fx.inject_unsequenced(make_message("Sequence", {{"NextSeqNo", TwimeFieldValue::unsigned_integer(16)}}));
            require_state(fx.session.state(), TwimeSessionState::Recovering, "gap must start recovery");
            fx.clock.advance(3001);
            fx.session.on_timer_tick();
            require_state(fx.session.state(), TwimeSessionState::Faulted,
                          "a retransmission that never arrives must fault the session");
        }

        {
            TwimeSessionConfig config;
            config.inbound_silence_timeout_intervals = 0;
            OrderFlowFixture fx(config);
            fx.clock.advance(60'000);
            fx.session.on_timer_tick();
            require_state(fx.session.state(), TwimeSessionState::Active, "the timeout can be disabled");
        }
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
    return 0;
}
