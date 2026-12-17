#pragma once
#include "moex/connector_host/order_manager.hpp"

#include <algorithm>
#include <array>
#include <map>
#include <random>
#include <stdexcept>
#include <string>

namespace moex::connector_host {
// Under CancelPolicy::SinglePost every cancel intent reaches the wire at most
// once. Any outcome other than proven success freezes new exposure on the
// instrument until committed TRADE replication proves the covered orders
// terminal. These cases follow the resend paths of the retry policy one by one.
template <class Fixture> void single_post_cancel_regression() {
    namespace tr = plaza2_trade;
    namespace ps = plaza2::private_state;
    using Kind = tr::Plaza2TradeCommandKind;
    const auto check = [](bool ok, const std::string& message) {
        if (!ok)
            throw std::runtime_error("single-post cancel: " + message);
    };
    const auto time = [](std::int64_t ms) { return OrderManager::Clock::time_point{} + std::chrono::milliseconds(ms); };
    const auto cancels = [](const Fixture& f) {
        return std::count_if(f.sent.begin(), f.sent.end(),
                             [](const auto& s) { return s.kind == Kind::DelOrder || s.kind == Kind::DelUserOrders; });
    };
    const auto logged = [](const Fixture& f, const std::string& prefix) {
        return std::any_of(f.log.begin(), f.log.end(), [&](const auto& line) { return line.starts_with(prefix); });
    };
    const auto terminal_row = [](std::int64_t id, std::int32_t quantity, std::int64_t executed = 0) {
        ps::OwnOrderSnapshot row;
        row.public_order_id = row.private_order_id = id;
        row.sess_id = 100;
        row.isin_id = 42;
        row.client_code = "ABCD001";
        row.login_from = "owner-login";
        row.dir = 1;
        row.public_amount = quantity;
        row.public_amount_rest = 0;
        row.public_action = executed ? 2 : 0;
        row.price = "100";
        row.from_trade_repl = true;
        row.trade_repl_commit_sequence = 1;
        return row;
    };
    const auto single = [](Fixture& f) {
        f.config.reply_timeout = std::chrono::milliseconds(100);
        f.config.sole_instance = true;
        f.config.cancel_policy = CancelPolicy::SinglePost;
    };
    {
        Fixture f;
        single(f);
        f.config.entry_cutoff_ms =
            std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch())
                .count() +
            60000;
        auto m = f.manager();
        OrderRequest r{.client_order_id = "deadline", .isin_id = 42, .price = "100", .quantity = 1};
        check(!m.place(r).empty(), "missing cutoff");
        r.until_utc_ms = 1;
        check(!m.place(r).empty(), "past cutoff");
        r.until_utc_ms = f.config.entry_cutoff_ms + 1;
        check(!m.place(r).empty(), "after fixed cutoff");
        r.until_utc_ms = f.config.entry_cutoff_ms;
        check(m.place(r).empty(), "valid add cutoff");
        f.poll(m, 0);
        check(f.sent.size() == 1, "valid timed add");
        m.on_reply(f.sent.back().id, {.msgid = 179, .order_id = 5001}, time(0));
        check(!m.move("deadline", "101", 1, false, 1).empty() && !m.move("deadline", "101", 1).empty(), "move cutoff");
        check(m.move("deadline", "101", 1, false, r.until_utc_ms).empty(), "valid timed move");
        f.poll(m, 1);
        check(f.sent.size() == 2, "valid timed move not posted");
    }
    // A working order "a" with exchange ID 5001 and one cancel posted at 0 ms.
    const auto working_then_cancel = [&](Fixture& f, OrderManager& m, auto certainty) {
        check(m.place({.client_order_id = "a", .isin_id = 42, .price = "100", .quantity = 1}).empty(), "seed Add");
        f.poll(m, 0);
        m.on_reply(f.sent.back().id, {.msgid = 179, .order_id = 5001}, time(0));
        check(m.cancel("a").empty(), "first cancel refused");
        f.certainty = certainty;
        f.poll(m, 0);
        f.certainty = decltype(f.certainty)::Posted;
        check(cancels(f) == 1, "first cancel not posted once");
    };

    // R1-R3, R5-R7: one post, then unresolved with the outcome as reason.
    struct Case {
        const char* name;
        std::int32_t msgid;
        std::int32_t code;
        bool possibly_sent, reply;
        const char* reason;
    };
    for (const auto& c : {Case{"no reply", 0, 0, false, false, "no_reply"},
                          Case{"possibly sent, no reply", 0, 0, true, false, "no_reply"},
                          Case{"accepted, no terminal TRADE", 177, 0, false, true, "accepted_unconfirmed"},
                          Case{"system error 100", 100, 0, false, true, "system_error"},
                          Case{"business rejection", 177, 17, false, true, "rejected:17"},
                          Case{"session refused", 177, 3, false, true, "session_refused:3"},
                          Case{"flood 99", 99, 0, false, true, "flood"}}) {
        Fixture f;
        single(f);
        auto m = f.manager();
        working_then_cancel(f, m,
                            c.possibly_sent ? decltype(f.certainty)::PossiblySent : decltype(f.certainty)::Posted);
        if (c.reply)
            m.on_reply(f.sent.back().id, {.msgid = c.msgid, .code = c.code, .penalty_remain = 500}, time(10));
        for (std::int64_t t = 50; t <= 60000; t += 250)
            f.poll(m, t);
        const std::string name = c.name;
        check(cancels(f) == 1, name + ": cancel posted again");
        const auto open = m.unresolved_cancels(42);
        check(open.size() == 1 && open.front().reason == c.reason && open.front().client_order_id == "a" &&
                  open.front().target_order_id == 5001,
              name + ": unresolved record missing or wrong reason");
        check(m.cancel_frozen(42) && logged(f, "unresolved_cancel{") && logged(f, "cancel_freeze{"),
              name + ": instrument not frozen or not alerted");
        check(!m.place({.client_order_id = "b", .isin_id = 42, .price = "100", .quantity = 1}).empty(),
              name + ": new exposure admitted on a frozen instrument");
        check(!m.cancel("a").empty() && !m.cancel_all(42).empty(), name + ": operator renewal not refused");
        f.poll(m, 61000);
        check(cancels(f) == 1, name + ": operator renewal reached the wire");
        const auto row = terminal_row(5001, 1);
        m.observe_orders(std::span(&row, 1));
        m.observe_trade_commit(2);
        check(m.unresolved_cancels(42).empty() && !m.cancel_frozen(42) && logged(f, "unresolved_cancel_resolved{") &&
                  logged(f, "cancel_freeze_lifted{"),
              name + ": committed terminal TRADE did not resolve the cancel");
        f.poll(m, 120000);
        check(cancels(f) == 1, name + ": resolution posted a cancel");
    }

    // R8: an uncertain Add gets one recovery mass cancel by ext_id, and never a
    // second cancel of any kind, even after its identity later becomes known.
    {
        Fixture f;
        single(f);
        auto m = f.manager();
        check(m.place({.client_order_id = "u", .isin_id = 42, .price = "100", .quantity = 1}).empty(), "uncertain Add");
        f.certainty = decltype(f.certainty)::PossiblySent;
        f.poll(m, 0);
        f.certainty = decltype(f.certainty)::Posted;
        const auto add_id = f.sent.front().id;
        for (std::int64_t t = 50; t <= 10000; t += 250)
            f.poll(m, t);
        check(cancels(f) == 1 && f.sent.back().kind == Kind::DelUserOrders, "recovery cancel not posted exactly once");
        m.on_reply(add_id, {.msgid = 179, .order_id = 6001}, time(10100));
        for (std::int64_t t = 10200; t <= 30000; t += 250)
            f.poll(m, t);
        check(cancels(f) == 1, "late Add identity renewed the unresolved recovery cancel");
        check(m.cancel_frozen(42), "uncertain recovery cancel did not freeze the instrument");
    }

    // R4: an uncertain mass cancel is posted once and gets no individual fallback.
    {
        Fixture f;
        single(f);
        auto m = f.manager();
        check(m.place({.client_order_id = "k", .isin_id = 42, .price = "100", .quantity = 1}).empty(), "bulk seed");
        f.poll(m, 0);
        m.on_reply(f.sent.back().id, {.msgid = 179, .order_id = 7001}, time(0));
        check(m.cancel_all(42).empty(), "first cancel-all refused");
        for (std::int64_t t = 0; t <= 60000; t += 250)
            f.poll(m, t);
        check(cancels(f) == 1 && f.sent.back().kind == Kind::DelUserOrders, "uncertain mass cancel posted again");
        const auto open = m.unresolved_cancels(42);
        check(open.size() == 1 && open.front().bulk && m.cancel_frozen(42), "uncertain mass cancel not unresolved");
        const auto row = terminal_row(7001, 1);
        check(m.cancel_frozen(42), "mass cancel resolved before any later TRADE evidence");
        m.observe_orders(std::span(&row, 1));
        m.observe_trade_commit(5);
        check(m.cancel_frozen(42) && m.cancellations_pending(42), "mass cancellation lost without reply 186");
        m.on_reply(f.sent.back().id, {.msgid = 186, .num_orders = 1}, time(61000), 5);
        check(m.cancel_frozen(42) && logged(f, "late_reply{") && !logged(f, "unknown_reply{"),
              "late 186 did not correlate or bypassed TRADE evidence");
        m.observe_trade_commit(6);
        check(m.unresolved_cancels(42).empty() && !m.cancel_frozen(42), "mass cancel not resolved by evidence");
        check(m.cancel_incident() &&
                  !m.place({.client_order_id = "after", .isin_id = 42, .price = "100", .quantity = 1}).empty(),
              "a late mass confirmation reopened this writer");
    }

    // A reply before the terminal row must bar this writer even when the
    // target has since closed. Also cover a queued cross-instrument dispatch.
    for (const bool move : {false, true}) {
        Fixture f;
        single(f);
        auto m = f.manager();
        check(m.place({.client_order_id = "b", .isin_id = 43, .price = "100", .quantity = 1}).empty(), "seed b");
        f.poll(m, 0);
        m.on_reply(f.sent.back().id, {.msgid = 179, .order_id = 5002}, time(0));
        working_then_cancel(f, m, decltype(f.certainty)::Posted);
        const auto id = f.sent.back().id;
        const auto before = f.sent.size();
        if (move)
            check(m.move("b", "101", 1).empty(), "seed queued Move");
        else
            check(m.place({.client_order_id = "c", .isin_id = 43, .price = "100", .quantity = 1}).empty(),
                  "seed queued Add");
        m.on_reply(id, {.msgid = 177, .code = 14}, time(5));
        auto row = terminal_row(5001, 1, 1);
        m.observe_orders(std::span(&row, 1));
        check(m.cancel_incident() && !m.cancel_frozen(42) && !m.restart_safe(), "incident disappeared");
        bool refused = false;
        try {
            m.set_kill_switch(false);
        } catch (const std::invalid_argument&) {
            refused = true;
        }
        check(refused, "kill release after cancellation incident");
        f.poll(m, 20);
        check(f.sent.size() == before && !m.queued() && !m.move("b", "101", 1).empty() &&
                  !m.place({.client_order_id = "d", .isin_id = 43, .price = "100", .quantity = 1}).empty(),
              "cross-instrument risk escaped incident latch");
        check(m.cancel("b").empty(), "first protective cancel refused");
        f.poll(m, 30);
        check(f.sent.size() == before + 1 && f.sent.back().kind == Kind::DelOrder, "first protective cancel lost");
    }

    // R9: an accepted mass cancel with a surviving order gets one fallback 461,
    // and that fallback is itself single-post.
    {
        Fixture f;
        single(f);
        auto m = f.manager();
        for (const auto& [key, id] : {std::pair{"s1", 8001}, std::pair{"s2", 8002}}) {
            check(m.place({.client_order_id = key, .isin_id = 42, .price = "100", .quantity = 1}).empty(), "seed");
            f.poll(m, 0);
            m.on_reply(f.sent.back().id, {.msgid = 179, .order_id = id}, time(0));
        }
        check(m.cancel_all(42).empty(), "cancel-all refused");
        f.poll(m, 0);
        m.on_reply(f.sent.back().id, {.msgid = 186, .num_orders = 1}, time(10), 1);
        const auto first = terminal_row(8001, 1);
        m.observe_orders(std::span(&first, 1));
        m.observe_trade_commit(2);
        f.poll(m, 11);
        check(cancels(f) == 1, "empty commit cannot authorize survivor fallback");
        auto survivor = terminal_row(8002, 1);
        survivor.public_action = 1;
        survivor.public_amount_rest = 1;
        survivor.ext_id = m.orders().at("s2").ext_id;
        survivor.trade_repl_commit_sequence = 3;
        m.observe_orders(std::span(&survivor, 1));
        for (std::int64_t t = 100; t <= 60000; t += 250)
            f.poll(m, t);
        check(cancels(f) == 2 && f.sent.back().kind == Kind::DelOrder, "survivor fallback not posted exactly once");
        const auto open = m.unresolved_cancels(42);
        check(open.size() == 1 && open.front().client_order_id == "s2", "unconfirmed fallback not unresolved");
    }

    // An outstanding cancel blocks cancel-all (the host's shutdown path) instead
    // of superseding it with a broader request.
    {
        Fixture f;
        single(f);
        auto m = f.manager();
        working_then_cancel(f, m, decltype(f.certainty)::Posted);
        check(!m.cancel_all(42).empty(), "cancel-all superseded an outstanding cancel");
        f.poll(m, 50);
        check(cancels(f) == 1, "shutdown-style cancel-all reached the wire");
    }

    // An accepted filtered recovery must still settle, including zero-count
    // replies contradicted by a later official Add ID.
    for (const int count : {0, 1}) {
        Fixture f;
        single(f);
        auto m = f.manager();
        check(m.place({.client_order_id = "ambiguous", .isin_id = 42, .price = "100", .quantity = 1}).empty(),
              "seed recovery");
        f.poll(m, 0);
        f.poll(m, 110);
        check(f.sent.size() == 2 && f.sent.back().kind == Kind::DelUserOrders, "expected recovery");
        m.on_reply(f.sent.back().id, {.msgid = 186, .num_orders = count}, time(115));
        m.on_reply(f.sent.front().id, {.msgid = 179, .order_id = 5021}, time(116));
        check(!m.place({.client_order_id = "early", .isin_id = 42, .price = "100", .quantity = 1}).empty(),
              "pending 186 opened risk");
        f.poll(m, 500);
        check(m.cancel_frozen(42) && m.cancellations_pending(42) && m.operator_action_required() &&
                  m.unresolved_cancels(42).at(0).reason == "accepted_unconfirmed" &&
                  !m.place({.client_order_id = "late", .isin_id = 42, .price = "100", .quantity = 1}).empty(),
              "unconfirmed recovery did not freeze");
        auto terminal = terminal_row(5021, 1);
        m.observe_orders(std::span(&terminal, 1));
        check(!m.cancel_frozen(42) && !m.cancellations_pending(42) && cancels(f) == 1 && !m.restart_safe(),
              "recovery proof or incident latch incorrect");
    }
    {
        Fixture f;
        single(f);
        auto m = f.manager();
        working_then_cancel(f, m, decltype(f.certainty)::Posted);
        check(!m.cancel("a").empty(), "pending operator repeat reported success");
        f.poll(m, 120);
        m.on_reply(f.sent.back().id, {.msgid = 177}, time(90000));
        check(logged(f, "late_reply{") && !logged(f, "unknown_reply{") &&
                  !std::any_of(
                      f.log.begin(), f.log.end(),
                      [](const auto& line) { return line.find("\"completed_by_replication\":true") != line.npos; }),
              "unresolved cancel lost or misreported late reply");
        auto row = terminal_row(5001, 1);
        row.from_trade_repl = false;
        row.from_user_book = true;
        m.observe_orders(std::span(&row, 1), true);
        check(m.cancel_frozen(42), "private book alone lifted freeze");
        row.from_trade_repl = true;
        row.from_user_book = false;
        row.trade_repl_commit_sequence = 0;
        m.observe_orders(std::span(&row, 1));
        check(m.cancel_frozen(42), "uncommitted TRADE lifted freeze");
        row.trade_repl_commit_sequence = 10;
        m.cancel_history_gap();
        m.observe_orders(std::span(&row, 1));
        check(m.cancel_frozen(42) && !m.restart_safe(), "gap made stale evidence usable");
    }
    for (const int reverse_reply : {0, 177, 99, 100, -1}) {
        Fixture f;
        single(f);
        auto m = f.manager();
        check(m.place({.client_order_id = "moving", .isin_id = 42, .price = "100", .quantity = 1}).empty(),
              "moving Add");
        f.poll(m, 0);
        m.on_reply(f.sent.back().id, {.msgid = 179, .order_id = 5101}, time(0));
        check(m.move("moving", "101", 1).empty(), "move");
        f.poll(m, 1);
        const auto move = f.sent.back().id;
        check(m.cancel("moving").empty(), "original cancel");
        f.poll(m, 2);
        m.on_reply(move, {.msgid = 176, .order_id1 = 5102}, time(3));
        f.poll(m, 4);
        check(cancels(f) == 2 && f.sent[2].payload != f.sent[3].payload, "new replacement not protected");
        if (reverse_reply) {
            auto replacement = terminal_row(5102, 1);
            m.observe_orders(std::span(&replacement, 1));
            check(m.cancellations_pending(42) && !m.restart_safe(), "replacement closed predecessor");
            if (reverse_reply < 0) {
                auto newer = terminal_row(5300, 1);
                newer.sess_id = 101;
                newer.public_action = 1;
                newer.public_amount_rest = 1;
                newer.trade_repl_commit_sequence = 2;
                m.observe_orders(std::span(&newer, 1));
                check(!m.orders().contains("moving"), "prior session owner not pruned");
            }
            m.on_reply(f.sent[2].id, {.msgid = reverse_reply < 0 ? 177 : reverse_reply}, time(8));
            check(m.cancellations_pending(42) && !m.restart_safe(), "reply dropped predecessor without proof");
            f.poll(m, 200);
            const auto open = m.unresolved_cancels(42);
            check(open.size() == 1 && open.front().target_order_id == 5101 && m.cancel_frozen(42) &&
                      !m.place({.client_order_id = "unsafe", .isin_id = 42, .price = "100", .quantity = 1}).empty(),
                  "unproven predecessor allowed risk");
            if (reverse_reply > 0) {
                auto predecessor = terminal_row(5101, 1);
                predecessor.trade_repl_commit_sequence = 2;
                m.observe_orders(std::span(&predecessor, 1));
                check(!m.cancel_frozen(42) && !m.restart_safe() && cancels(f) == 2, "wrong predecessor evidence");
            }
            continue;
        }
        f.poll(m, 200);
        check(m.unresolved_cancels(42).size() == 2, "distinct targets conflated");
        auto row = terminal_row(5101, 1);
        m.observe_orders(std::span(&row, 1));
        check(m.unresolved_cancels(42).size() == 1 && m.unresolved_cancels(42)[0].target_order_id == 5102,
              "old deletion released new target");
        row = terminal_row(5102, 1);
        row.trade_repl_commit_sequence = 2;
        m.observe_orders(std::span(&row, 1));
        check(!m.cancel_frozen(42) && cancels(f) == 2, "replacement proof failed");
    }
    {
        Fixture f;
        single(f);
        auto m = f.manager();
        check(m.cancel_all(42).empty(), "empty manager mass request");
        f.poll(m, 0);
        f.poll(m, 200);
        m.observe_trade_commit(3);
        check(m.cancel_frozen(42), "empty scope incorrectly discharged a silent 466");
        m.on_reply(f.sent.back().id, {.msgid = 186, .num_orders = 0}, time(90000), 5);
        m.observe_trade_commit(5);
        check(m.cancel_frozen(42), "same commit released late 186");
        m.observe_trade_commit(6);
        check(!m.cancel_frozen(42) && m.cancel_incident(), "post-186 proof did not settle");
    }

    // Property: random interleavings of certainty, replies, timeouts, operator
    // renewals and replication. The journal never shows one intent posted twice,
    // and the retry policy does (so the counter can see reposts).
    const auto fuzz = [&](CancelPolicy policy, unsigned seed) {
        Fixture f;
        f.config.reply_timeout = std::chrono::milliseconds(100);
        f.config.sole_instance = true;
        f.config.cancel_policy = policy;
        auto m = f.manager();
        std::mt19937 random(seed);
        const auto pick = [&](int n) { return static_cast<int>(random() % static_cast<unsigned>(n)); };
        std::int64_t t = 0;
        const int orders = 1 + pick(3);
        for (int i = 0; i < orders; ++i) {
            const auto key = "f" + std::to_string(i);
            if (!m.place({.client_order_id = key, .isin_id = 42, .price = "100", .quantity = 1}).empty())
                continue;
            f.poll(m, t);
            m.on_reply(f.sent.back().id, {.msgid = 179, .order_id = 9000 + i}, time(t));
        }
        for (int step = 0; step < 60; ++step) {
            t += 20 + pick(400);
            switch (pick(8)) {
            case 0:
                (void)m.cancel("f" + std::to_string(pick(orders)));
                break;
            case 1:
                (void)m.cancel_all(42);
                break;
            case 2:
            case 3: {
                if (f.sent.empty())
                    break;
                static constexpr std::array<std::pair<std::int32_t, std::int32_t>, 6> replies{
                    {{177, 0}, {177, 17}, {177, 3}, {100, 0}, {99, 0}, {186, 0}}};
                const auto [msgid, code] = replies[pick(static_cast<int>(replies.size()))];
                m.on_reply(f.sent[pick(static_cast<int>(f.sent.size()))].id,
                           {.msgid = msgid, .code = code, .penalty_remain = 200}, time(t),
                           static_cast<std::uint64_t>(step));
                break;
            }
            case 4: {
                const auto row = terminal_row(9000 + pick(orders), 1);
                m.observe_orders(std::span(&row, 1));
                m.observe_trade_commit(static_cast<std::uint64_t>(100 + step));
                break;
            }
            default:
                break;
            }
            f.certainty = pick(3) == 0 ? decltype(f.certainty)::PossiblySent : decltype(f.certainty)::Posted;
            f.poll(m, t);
        }
        if (policy == CancelPolicy::SinglePost) {
            // Stop injecting activity. Every remaining request must either
            // settle or become visible to the operator within the deadline.
            for (int i = 0; i < 5; ++i)
                f.poll(m, t += 2000);
            check(!m.cancellations_pending(42) || (m.cancel_frozen(42) && !m.unresolved_cancels(42).empty()),
                  "silent pending cancellation after drain");
            check(!m.queued(), "undrained command");
            for (const auto& [key, order] : m.orders())
                if (order.cancel_requested && !terminal(order.state))
                    check(m.cancel_frozen(42) && order.operator_action_required, "working target silently abandoned");
        }
        std::map<std::string, int> posts;
        for (const auto& line : f.log) {
            if (!line.starts_with("command{"))
                continue;
            const auto at = line.find("\"intent_id\":");
            if (at == std::string::npos)
                continue;
            ++posts[line.substr(at + 12, line.find_first_of(",}", at + 12) - at - 12)];
        }
        int most = 0;
        for (const auto& [intent, count] : posts)
            most = std::max(most, count);
        return most;
    };
    int retry_reposts = 0;
    for (unsigned seed = 1; seed <= 10000; ++seed) {
        check(fuzz(CancelPolicy::SinglePost, seed) <= 1,
              "fuzz seed " + std::to_string(seed) + " posted an intent twice");
        if (seed <= 200 && fuzz(CancelPolicy::RetryUncertain, seed) > 1)
            ++retry_reposts;
    }
    check(retry_reposts > 0, "fuzz never observed a retry-policy repost; the counter is blind");
}
} // namespace moex::connector_host
