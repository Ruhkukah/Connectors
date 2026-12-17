#pragma once
#include "add_reply_host_regression.hpp"
#include "private_delta_host_regression.hpp"

namespace moex::connector_host::regression {
inline void single_post_guard_host_regression(TradingHostConfig config, const plaza2::test::fake::Control& control,
                                              const std::filesystem::path& root) {
    using namespace private_delta_host_detail;
    namespace lm = late_move_host_detail;
    auto now = OrderManager::Clock::now();
    config.session.recovery_now = [&] { return now; };
    config.orders.sole_instance = true;
    config.orders.cancel_policy = CancelPolicy::SinglePost;
    config.orders.reply_timeout = std::chrono::milliseconds(100);
    config.session.reply_timeout_ms = 100;
    config.orders.risk.max_position_by_isin[1001] = 2;
    config.orders.risk.max_open_orders = 5;
    const auto set_up = [&](const std::string& name) {
        control.configure({.suppress_auto_replies = true,
                           .suppress_initial_orders = true,
                           .zero_position = true,
                           .client_code = "BRK1C01",
                           .session_id = 321});
        config.journal_path = root / (name + ".ndjson");
        config.identity_state_path = root / (name + ".state");
    };
    const auto step = [&](CgateTradingHost& host, int ms = 1) {
        now += std::chrono::milliseconds(ms);
        for (int i = 0; i < 8; ++i)
            require(!host.poll(), "single-post host poll failed");
    };
    const auto ack = [&](CgateTradingHost& host, std::uint32_t uid) {
        official_cgate99::FORTS_MSG179 reply{};
        reply.order_id = 63013;
        lm::reply(control, uid, 179, reply);
        step(host);
    };
    const auto working = [&](CgateTradingHost& host) {
        lm::order(control, 63013, 63013, 1, 1, 1001, "BRK1C01");
        step(host);
    };
    const auto frozen = [](const auto& host) {
        return host.status().find("\"cancel_frozen\":true") != std::string::npos;
    };
    for (const auto& code : {"invalid", "131077", "allocation"}) {
        const bool allocation = std::string_view(code) == "allocation";
        for (const bool bulk : {false, true}) {
            set_up(std::string("post-") + code + (bulk ? "-mass" : "-single"));
            CgateTradingHost host(config);
            bootstrap(host);
            working(host);
            const auto before = control.commands().size();
            const auto fault = allocation ? fake::Option::PubMsgnewResult : fake::Option::PubPostResult;
            control.set(fault, allocation ? "invalid" : code);
            if (bulk)
                host.request_shutdown_cancellation(1001);
            else
                require(host.cancel("recovered:321:63013").empty(), "seed cancel");
            step(host, 1200);
            require(control.commands().size() == before + (allocation ? 0 : 1),
                    "vendor call repeated after local refusal");
            control.clear(fault);
            step(host, 1200);
            host.request_shutdown_cancellation(1001);
            step(host, 1200);
            require(control.commands().size() == before + 1 && frozen(host), "post count or freeze lost");
            require(!host.stop(), "post test stop");
        }
    }
    for (const bool rejected : {false, true}) {
        set_up(rejected ? "rekey-rejected" : "rekey-uncertain");
        CgateTradingHost host(config);
        bootstrap(host);
        require(host.place(add("original", 1001)).empty(), "rekey Add");
        step(host);
        const auto add_uid = control.commands().back().user_id;
        working(host);
        require(host.cancel("recovered:321:63013").empty(), "cancel recovered");
        step(host);
        const auto sent = control.commands();
        const auto uid = sent.back().user_id;
        if (rejected) {
            official_cgate99::FORTS_MSG177 r{};
            r.code = 17;
            lm::reply(control, uid, 177, r);
        } else
            lm::reply(control, uid, 100, official_cgate99::FORTS_MSG100{});
        step(host);
        require(frozen(host), "first refusal did not freeze");
        ack(host, add_uid);
        lm::order(control, 63013, 63014, 1, 1, 1001, "BRK1C01");
        step(host);
        require(frozen(host) && !host.cancel("original").empty() &&
                    host.status().find("\"client_order_id\":\"recovered:321:63013\"") == std::string::npos &&
                    control.commands().size() == sent.size(),
                "adoption renewed or lost an unresolved cancel");
        lm::order(control, 63013, 63015, 1, 0, 1001, "BRK1C01");
        step(host);
        require(!frozen(host) && host.status().find("\"cancel_incident\":true") != std::string::npos &&
                    control.commands().size() == sent.size(),
                "exact terminal evidence insufficient or incident lost");
        bool refused = false;
        try {
            host.set_kill_switch(false);
        } catch (const std::invalid_argument&) {
            refused = true;
        }
        require(refused && !host.place(add("after-incident", 1001)).empty() && control.commands().size() == sent.size(),
                "host released risk after an incident");
        require(!host.stop(), "adoption stop");
    }
    for (const bool timeout : {false, true}) {
        set_up(timeout ? "mixed-timeout" : "mixed-pending");
        CgateTradingHost host(config);
        bootstrap(host);
        require(host.place(add("bulk-one", 1001)).empty(), "first bulk Add");
        step(host);
        ack(host, control.commands().back().user_id);
        working(host);
        require(host.place(add("bulk-two", 1001)).empty(), "second bulk Add");
        step(host, 120);
        const auto sent = control.commands();
        require(sent.back().name == "DelUserOrders" &&
                    add_reply_host_detail::wire<official_cgate99::DelUserOrders>(sent.back()).ext_id == 2,
                "second Add did not get filtered recovery");
        if (timeout)
            step(host, 120);
        host.set_kill_switch(true);
        host.request_shutdown_cancellation(1001);
        step(host);
        host.request_shutdown_cancellation(1001);
        step(host, 12000);
        const auto after = control.commands();
        require(after.size() == sent.size() + 1 && after.back().name == "DelOrder" &&
                    add_reply_host_detail::wire<official_cgate99::DelOrder>(after.back()).order_id == 63013 &&
                    host.shutdown_reconciliation_pending(),
                "missing first protective cancel or renewed a scope");
        require(!host.stop(), "mixed shutdown stop");
    }
    for (const bool accepted : {false, true}) {
        set_up(accepted ? "restart-clean" : "restart-uncertain");
        const auto marker = config.identity_state_path.string() + ".single-active";
        {
            CgateTradingHost host(config);
            require(std::filesystem::exists(marker), "writer lacked a durable guard before login");
            bootstrap(host);
            working(host);
            host.set_kill_switch(true);
            host.request_shutdown_cancellation(1001);
            if (accepted) {
                official_cgate99::FORTS_MSG186 r{};
                r.num_orders = 1;
                lm::reply(control, control.commands().back().user_id, 186, r);
                step(host);
            } else
                step(host, 120);
            lm::order(control, 63013, 63014, 1, 0, 1001, "BRK1C01");
            step(host);
            require(host.shutdown_reconciliation_pending() != accepted, "wrong drain outcome");
            require(!host.stop(), "writer stopped with storage errors");
        }
        require(std::filesystem::exists(marker) != accepted, "wrong restart marker disposition");
        config.journal_path = root / (accepted ? "clean-next.ndjson" : "uncertain-next.ndjson");
        const auto before = control.commands().size();
        bool blocked = false;
        try {
            CgateTradingHost next(config);
            bootstrap(next);
            require(!next.stop(), "clean successor stop");
        } catch (const std::runtime_error& e) {
            if (std::string_view(e.what()).find("requires reconciliation") == std::string_view::npos)
                throw;
            blocked = true;
        }
        require(blocked != accepted && control.commands().size() == before, "wrong restart admission");
    }
}
} // namespace moex::connector_host::regression
