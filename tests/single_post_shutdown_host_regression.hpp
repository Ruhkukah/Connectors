#pragma once
#include "private_delta_host_regression.hpp"

#include <chrono>
#include <thread>

namespace moex::connector_host::regression {
// SIGTERM under the single-post policy: a scope with a known working order gets
// one shutdown cancel. A refusal leaves it unresolved and frozen, and a second
// shutdown request for the same scope posts nothing.
inline void single_post_shutdown_host_regression(TradingHostConfig config, const plaza2::test::fake::Control& control,
                                                 const std::filesystem::path& root) {
    using namespace private_delta_host_detail;
    control.configure({.zero_position = true, .client_code = "BRK1C01"});
    control.set(fake::Option::PubReplyCode, "3");
    config.orders.sole_instance = true;
    config.orders.cancel_policy = CancelPolicy::SinglePost;
    config.journal_path = root / "single-post-shutdown.ndjson";
    config.identity_state_path = root / "single-post-shutdown.state";
    CgateTradingHost host(config);
    bootstrap(host);
    require(host.has_working_orders(), "single-post shutdown fixture lacks exposure");
    host.set_kill_switch(true);
    const auto before = control.commands().size();
    const auto drain = [&](const char* label) {
        for (int i = 0; i < 60; ++i) {
            require(!host.poll(), label);
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    };
    host.request_shutdown_cancellation(1001);
    drain("single-post shutdown poll");
    require(control.commands().size() == before + 1, "single-post shutdown did not post exactly one cancel");
    const auto status = host.status();
    require(status.find("\"cancel_policy\":\"single\"") != std::string::npos &&
                status.find("\"cancel_frozen\":true") != std::string::npos &&
                status.find("session_refused:3") != std::string::npos,
            "single-post status lacks policy, freeze or unresolved reason");
    host.request_shutdown_cancellation(1001);
    drain("single-post repeated shutdown poll");
    require(control.commands().size() == before + 1, "repeated shutdown renewed an unresolved cancel");
    require(!host.stop(), "single-post shutdown stop");
}
} // namespace moex::connector_host::regression
