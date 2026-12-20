#include "moex/connector_host/operator_config.hpp"
#include "moex/plaza2_trade/cgate_session.hpp"
#include <iostream>
#include <chrono>
#include <thread>
int main(int argc, char** argv) {
    namespace ch = moex::connector_host;
    namespace pt = moex::plaza2_trade;
    std::vector<std::string_view> args;
    for (int i = 1; i < argc; ++i)
        args.emplace_back(argv[i]);
    const bool t0 = !args.empty() && args.back() == "--fol-t0";
    if (t0)
        args.pop_back();
    auto req = ch::parse_operator_arguments(args);
    auto cfg = req.config.transport.host;
    if (cfg.runtime.environment != moex::plaza2::cgate::Plaza2Environment::Test)
        return 2;
    if (cfg.allow_orders || !std::getenv("MOEX_LOGIN"))
        return 2;
    cfg.aggr20_stream = {};
    cfg.public_deals_stream = {};
    cfg.full_order_log_advisory = true;
    cfg.required_binding = t0 ? pt::TestBinding::T0 : pt::TestBinding::T1;
    cfg.full_order_log_login = std::getenv("MOEX_LOGIN");
    cfg.full_order_log_account = req.config.order.broker_code + req.config.order.client_code;
    cfg.read_only_market_data = true;
    cfg.allow_orders = false;
    cfg.publisher_settings.clear();
    cfg.publisher_open_settings.clear();
    cfg.p2mqreply_settings.clear();
    cfg.p2mqreply_open_settings.clear();
    cfg.publisher_name.clear();
    pt::CgateSession h(std::move(cfg));
    if (auto e = h.start()) {
        std::cout << "{\"start_error_code\":" << int(e.code) << ",\"runtime_code\":" << e.runtime_code << "}\n";
        return 3;
    }
    bool ready = false;
    auto end = std::chrono::steady_clock::now() + std::chrono::seconds(60);
    while (std::chrono::steady_clock::now() < end) {
        if (auto e = h.poll(false)) {
            std::cout << "{\"poll_error_code\":" << int(e.code) << ",\"runtime_code\":" << e.runtime_code << "}\n";
            h.stop();
            return 4;
        }
        auto health = h.runtime_health();
        auto streams = h.private_state().stream_health();
        ready = health.valid && health.connection == 3 && health.private_count == 7 && health.private_active &&
                health.publisher == 0 && health.reply == 0 && !health.aggr && h.test_binding_ready() &&
                h.trade_replay_anchor_ready() && h.order_book_snapshot_ready() && streams.size() == 7;
        for (auto& s : streams)
            ready = ready && s.online && s.snapshot_complete;
        if (ready)
            break;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    auto account = req.config.order.broker_code + req.config.order.client_code;
    size_t working = 0, nonzero = 0, position_rows = 0;
    std::string position_isins;
    for (auto& p : h.private_state().positions())
        if (p.account_code == account && p.account_type == (req.config.order.client_code.empty() ? 1 : 2)) {
            if (position_rows++)
                position_isins += ',';
            position_isins += std::to_string(p.isin_id);
            if (p.xpos)
                ++nonzero;
        }
    for (auto& o : h.private_state().own_orders())
        if (o.client_code == account &&
            ((o.from_trade_repl && o.public_amount_rest > 0) || (o.from_user_book && o.private_amount_rest > 0)))
            ++working;
    auto bound = h.test_binding_ready();
    auto calls = h.publisher_call_counts();
    auto stop = h.stop();
    std::cout << "{\"fresh_private_snapshot_ready\":" << (ready ? "true" : "false") << ",\"replication_streams\":7,"
              << (t0 ? "\"t0_binding_ready\":" : "\"t1_binding_ready\":") << (bound ? "true" : "false")
              << ",\"aggr_subscriptions\":0,\"working_orders\":" << working << ",\"nonzero_positions\":" << nonzero
              << ",\"position_isins\":[" << position_isins << "]"
              << ",\"position_rows\":" << position_rows << ",\"publisher_posts\":" << calls.post
              << ",\"message_allocations\":" << calls.msgnew
              << ",\"publisher_created\":false,\"stop_ok\":" << (!stop ? "true" : "false") << "}\n";
    return bound && ready && !working && !nonzero && !calls.post && !calls.msgnew && !stop ? 0 : 5;
}
