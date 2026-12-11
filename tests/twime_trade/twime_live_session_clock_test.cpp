#include "moex/twime_trade/twime_live_session_runner.hpp"

#include "twime_live_session_test_support.hpp"

#include <chrono>
#include <exception>
#include <iostream>
#include <string>

// The session clock must keep the sub-millisecond rest between polls. On TEST (11 Dec) the runner polled about
// every 1.1 ms and the dropped rest made the session clock run about 10% slow: a 60 s wait took 65.8 s.
int main() {
    try {
        using namespace moex::twime_trade;

        moex::test::LocalTcpServer server;
        moex::twime_trade::test::ScopedEnvVar env("MOEX_TWIME_TEST_CREDENTIALS", "LOGIN");
        auto config = moex::twime_trade::test::make_live_session_config(server.port(), "session_clock");
        TwimeInMemorySessionPersistenceStore persistence;
        TwimeSessionClock clock(0);
        moex::twime_trade::test::ManualRunnerClock runner_clock;

        TwimeLiveSessionRunner runner(config, persistence, clock);
        runner.set_time_source([&runner_clock] { return runner_clock(); });
        (void)runner.start();
        const auto start_ms = clock.now_ms();
        for (int i = 0; i < 1000; ++i) {
            runner_clock.now += std::chrono::microseconds(1500);
            (void)runner.poll_once();
        }
        const auto elapsed = clock.now_ms() - start_ms;
        moex::twime_sbe::test::require(elapsed >= 1490 && elapsed <= 1500,
                                       "1000 polls of 1.5 ms must move the session clock about 1500 ms (the old code gave about 1000), not " +
                                           std::to_string(elapsed));
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
    return 0;
}
