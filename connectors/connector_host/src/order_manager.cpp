#include "moex/connector_host/order_manager.hpp"
#include "moex/connector_host/event_journal.hpp"

#include <algorithm>
#include <array>
#include <limits>
#include <stdexcept>
#include <unordered_set>

namespace moex::connector_host {
namespace {
namespace tr = plaza2_trade;
namespace cg = plaza2::cgate;
using Kind = tr::Plaza2TradeCommandKind;
constexpr std::uint32_t kDuoUncertainOutcomeLimit = 3;
constexpr std::size_t kCompletedCancelLimit = 1024;
std::uint64_t milliseconds(OrderManager::Clock::time_point now) {
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count());
}
std::string order_json(const std::string& key, const ManagedOrder& order) {
    return "{\"client_order_id\":" + json_string(key) + ",\"state\":" + json_string(order_state_name(order.state)) +
           ",\"isin_id\":" + std::to_string(order.request.isin_id) + ",\"sess_id\":" + std::to_string(order.sess_id) +
           ",\"ext_id\":" + std::to_string(order.ext_id) + ",\"order_id\":" + std::to_string(order.order_id) +
           ",\"quantity\":" + std::to_string(order.request.quantity) +
           ",\"remaining\":" + std::to_string(order.remaining) + ",\"executed\":" + std::to_string(order.executed) +
           ",\"operator_action_required\":" + (order.operator_action_required ? "true" : "false") +
           ",\"price\":" + json_string(order.request.price) + ",\"error\":" + json_string(order.last_error) + "}";
}
std::uint64_t absolute_units(std::int64_t units) {
    return units < 0 ? std::uint64_t(-(units + 1)) + 1 : std::uint64_t(units);
}
std::uint64_t capped_notional(std::uint64_t units, std::int64_t quantity, std::uint64_t cap) {
    if (quantity <= 0)
        return 0;
    if (units > cap / static_cast<std::uint64_t>(quantity))
        return cap + 1;
    return units * static_cast<std::uint64_t>(quantity);
}
OrderState settled_state(const ManagedOrder& order) {
    if (order.remaining <= 0)
        return order.executed >= order.request.quantity ? OrderState::Filled : OrderState::Cancelled;
    return order.executed > 0 ? OrderState::PartFilled : OrderState::Working;
}
} // namespace

std::string_view order_state_name(OrderState state) noexcept {
    switch (state) {
    case OrderState::PendingNew:
        return "PendingNew";
    case OrderState::Working:
        return "Working";
    case OrderState::PartFilled:
        return "PartFilled";
    case OrderState::PendingCancel:
        return "PendingCancel";
    case OrderState::PendingReplace:
        return "PendingReplace";
    case OrderState::Filled:
        return "Filled";
    case OrderState::Cancelled:
        return "Cancelled";
    case OrderState::Rejected:
        return "Rejected";
    case OrderState::Unknown:
        return "Unknown";
    }
    return "Unknown";
}
std::string_view cancel_policy_name(CancelPolicy policy) noexcept {
    return policy == CancelPolicy::SinglePost ? "single" : "retry";
}
bool terminal(OrderState state) noexcept {
    return state == OrderState::Filled || state == OrderState::Cancelled || state == OrderState::Rejected;
}

OrderManager::OrderManager(OrderManagerConfig config, Send send, Ready ready, Terms terms, Log log, Position position,
                           PositionAnchor position_anchor)
    : config_(std::move(config)), send_(std::move(send)), ready_(std::move(ready)), terms_(std::move(terms)),
      log_(std::move(log)), position_(std::move(position)), position_anchor_(std::move(position_anchor)),
      rate_(config_.max_commands_per_second) {
    config_.next_ext_id = std::max(config_.next_ext_id, config_.ext_id_begin);
    if (!rate_.valid() || !send_ || !ready_ || !terms_ || config_.reply_timeout.count() <= 0 ||
        config_.absence_margin.count() < 0 || config_.risk.max_quantity <= 0 || config_.risk.max_notional_scaled <= 0 ||
        config_.risk.max_open_orders == 0 || config_.next_ext_id <= 0 || config_.next_user_id == 0 ||
        config_.ext_id_begin <= 0 || config_.ext_id_end < config_.ext_id_begin || config_.ext_id_end >= INT32_MAX ||
        config_.max_cancel_attempts == 0 || config_.cancel_retry_base.count() <= 0 ||
        config_.cancel_retry_max < config_.cancel_retry_base)
        throw std::invalid_argument("invalid order manager configuration");
    for (const auto& [isin, cap] : config_.risk.max_notional_by_isin)
        if (isin <= 0 || cap <= 0)
            throw std::invalid_argument("positive per-ISIN quote-notional limits required");
    for (const auto& [isin, cap] : config_.risk.max_position_by_isin)
        if (isin <= 0 || cap <= 0 || !position_)
            throw std::invalid_argument("positive per-ISIN position limits and POS "
                                        "authority callback required");
}
void OrderManager::emit(std::string_view kind, std::string_view fields) noexcept {
    try {
        if (log_)
            log_(kind, fields);
    } catch (...) {
        logging_failed_ = true;
        config_.risk.kill_switch = true;
    }
}
OrderManager::Exposure OrderManager::exposure(const std::string& key, const ManagedOrder& order) const {
    Exposure result;
    result.unknown = order.state == OrderState::Unknown || order.snapshot_missing;
    result.operator_action = order.operator_action_required;
    const auto uncredited = std::max<std::int64_t>(0, order.replicated_execution_floor - order.executed);
    if (terminal(order.state) && uncredited == 0) {
        // A late authoritative179 can still revive an absence-resolved Add.
        // Keep its submitted identity/correlation through session changes.
        result.terminal_session = order.add_unconfirmed ? 0 : order.sess_id;
        return result;
    }
    result.active = true;
    result.isin_id = order.request.isin_id;
    result.side = order.request.side;
    const auto price = plaza2::private_state::parse_session_decimal(order.request.price);
    result.invalid_price = !price;
    auto units = price ? absolute_units(price->units) : 0;
    auto remaining = terminal(order.state) ? 0 : std::max<std::int64_t>(0, order.remaining);
    remaining = uncredited > INT64_MAX - remaining ? INT64_MAX : remaining + uncredited;
    if (result.unknown)
        remaining = std::max(remaining, std::int64_t(order.request.quantity) - order.executed);
    if (const auto move = move_reservations_.find(key); move != move_reservations_.end()) {
        units = std::max(units, move->second.price_units);
        remaining = std::max(remaining, std::int64_t(move->second.quantity) - order.executed);
    }
    result.notional = capped_notional(units, remaining, config_.risk.max_notional_scaled);
    result.quantity = remaining > 0 ? static_cast<std::uint64_t>(remaining) : 0;
    return result;
}
void OrderManager::erase_exposure(const std::string& key) {
    const auto cached = exposures_.find(key);
    if (cached == exposures_.end())
        return;
    const auto& old = cached->second;
    subtract_charge(old);
    unknown_orders_.erase(key);
    operator_orders_.erase(key);
    if (const auto terminal = terminal_orders_.find(old.terminal_session); terminal != terminal_orders_.end()) {
        terminal->second.erase(key);
        if (terminal->second.empty())
            terminal_orders_.erase(terminal);
    }
    exposures_.erase(cached);
}
void OrderManager::refresh_exposure(const std::string& key) {
    erase_exposure(key);
    auto& order = orders_.at(key);
    if (terminal(order.state)) {
        order.operator_action_required = false;
        order.snapshot_missing = false;
        move_reservations_.erase(key);
    }
    const auto next = exposure(key, order);
    exposures_.emplace(key, next);
    add_charge(next);
    if (next.unknown)
        unknown_orders_.insert(key);
    if (next.operator_action)
        operator_orders_.insert(key);
    if (next.terminal_session > 0)
        terminal_orders_[next.terminal_session].insert(key);
}
void OrderManager::add_charge(const Exposure& charge) {
    active_orders_ += charge.active;
    invalid_prices_ += charge.invalid_price;
    notional_.add(charge.notional);
    if (charge.active) {
        auto& instrument = instrument_exposure_[charge.isin_id];
        instrument.notional.add(charge.notional);
        (charge.side == tr::Plaza2TradeSide::Buy ? instrument.buys : instrument.sells).add(charge.quantity);
    }
}
void OrderManager::subtract_charge(const Exposure& charge) {
    active_orders_ -= charge.active;
    invalid_prices_ -= charge.invalid_price;
    notional_.subtract(charge.notional);
    if (charge.active) {
        auto& instrument = instrument_exposure_.at(charge.isin_id);
        instrument.notional.subtract(charge.notional);
        (charge.side == tr::Plaza2TradeSide::Buy ? instrument.buys : instrument.sells).subtract(charge.quantity);
    }
}
void OrderManager::reserve_position_fill(const DealKey& key, DealRecord& record,
                                         const plaza2::private_state::OwnTradeSnapshot& row, bool first) {
    if (!config_.risk.max_position_by_isin.contains(row.isin_id) &&
        !config_.risk.max_position_by_isin.contains(record.isin_id))
        return;
    const bool conflict = record.isin_id != row.isin_id || record.amount != row.amount;
    const bool repair = row.trade_lifenum > 0 && row.repl_rev > 0 &&
                        (record.trade_lifenum != row.trade_lifenum || record.repl_rev <= 0 ||
                         (record.conflicted && row.repl_rev > record.repl_rev));
    if (repair) {
        for (const auto& [isin, unused_cap] : config_.risk.max_position_by_isin) {
            const PositionFillKey previous{isin, record.trade_lifenum, record.repl_rev, key};
            const auto old = position_fills_.find(previous);
            if (old == position_fills_.end())
                continue;
            auto& instrument = instrument_exposure_[isin];
            instrument.fills_dirty = true;
            const auto prior_bound =
                instrument.position_proof && instrument.position_proof->trade_lifenum == row.trade_lifenum
                    ? std::max(instrument.position_proof->calendar_revision,
                               instrument.position_last_revision.value_or(0))
                    : 0;
            if (row.isin_id == isin && row.amount >= old->second.amount && row.repl_rev > prior_bound)
                old->second.unproven = false;
            if (old->second.covered && record.trade_lifenum != row.trade_lifenum && !conflict) {
                position_fills_.erase(old); // Already reflected economic fill remains
                                            // lifetime-deduplicated.
                continue;
            }
            if (conflict && old->second.covered) {
                (std::get<2>(key) ? instrument.filled_buys : instrument.filled_sells)
                    .add(static_cast<std::uint64_t>(old->second.amount));
                old->second.covered = false;
            }
            auto node = position_fills_.extract(old);
            std::get<1>(node.key()) = row.trade_lifenum;
            std::get<2>(node.key()) = row.repl_rev;
            position_fills_.insert(std::move(node));
        }
        record.trade_lifenum = row.trade_lifenum;
        record.repl_rev = row.repl_rev;
    }
    const auto reserve = [&](std::int32_t isin, std::int64_t amount) {
        if (!config_.risk.max_position_by_isin.contains(isin))
            return;
        const PositionFillKey identity{isin, record.trade_lifenum, record.repl_rev, key};
        auto [entry, inserted] = position_fills_.try_emplace(identity, PositionFill{.amount = amount});
        auto& fill = entry->second;
        const bool unproven = conflict && (row.trade_lifenum == 0 || row.repl_rev <= 0);
        if (!inserted && amount <= fill.amount && fill.conflicted == conflict && (!unproven || fill.unproven))
            return;
        auto& instrument = instrument_exposure_[isin];
        auto& reserved = std::get<2>(key) ? instrument.filled_buys : instrument.filled_sells;
        if (!inserted && !fill.covered)
            reserved.subtract(static_cast<std::uint64_t>(fill.amount));
        fill.amount = std::max(fill.amount, amount);
        fill.covered = false;
        fill.conflicted |= conflict;
        fill.unproven |= unproven;
        reserved.add(static_cast<std::uint64_t>(fill.amount));
        instrument.fills_dirty |=
            conflict || !instrument.position_proof || record.repl_rev <= 0 ||
            record.trade_lifenum != instrument.position_proof->trade_lifenum ||
            record.repl_rev <= instrument.position_proof->calendar_revision ||
            std::get<0>(key) == instrument.position_proof->last_deal_id ||
            (instrument.position_last_revision && record.repl_rev <= *instrument.position_last_revision);
    };
    if (first || conflict) {
        reserve(row.isin_id, row.isin_id == record.isin_id ? std::max(row.amount, record.amount) : row.amount);
        if (conflict && record.isin_id != row.isin_id)
            reserve(record.isin_id, record.amount);
    }
}
bool OrderManager::reconcile_position_fills(std::int32_t isin, const PositionProof& proof) {
    auto& instrument = instrument_exposure_[isin];
    if (!instrument.fills_dirty && instrument.position_proof && *instrument.position_proof == proof)
        return instrument.fill_proof_valid;
    if (!proof.trade_lifenum || proof.calendar_revision < 0 || proof.bought < proof.day_open_bought ||
        proof.sold < proof.day_open_sold || proof.day_open_bought < 0 || proof.day_open_sold < 0)
        return false;
    const bool same_life = instrument.position_proof && instrument.position_proof->trade_lifenum == proof.trade_lifenum;
    const bool same_calendar = same_life && instrument.position_proof->calendar_revision == proof.calendar_revision;
    if ((same_life && proof.calendar_revision < instrument.position_proof->calendar_revision) ||
        (same_calendar &&
         (proof.bought < instrument.position_proof->bought || proof.sold < instrument.position_proof->sold ||
          proof.day_open_bought < instrument.position_proof->day_open_bought ||
          proof.day_open_sold < instrument.position_proof->day_open_sold ||
          (instrument.position_last_revision && proof.last_deal_id <= 0))))
        return false;
    std::optional<std::int64_t> marker;
    for (auto it = deals_.lower_bound({proof.last_deal_id, INT32_MIN, false});
         proof.last_deal_id > 0 && it != deals_.end() && std::get<0>(it->first) == proof.last_deal_id; ++it) {
        const auto& record = it->second;
        if (record.isin_id != isin || record.trade_lifenum != proof.trade_lifenum || record.repl_rev <= 0 ||
            record.conflicted)
            continue;
        if (marker && *marker != record.repl_rev) {
            marker.reset();
            break; // Reused deal identity is not a position progress proof.
        }
        marker = record.repl_rev;
    }
    if (same_calendar && marker && instrument.position_last_revision && *marker < *instrument.position_last_revision)
        return false;
    const auto bound = marker ? marker : (same_life ? instrument.position_last_revision : std::nullopt);
    const auto first = position_fills_.lower_bound({isin, 0, INT64_MIN, {INT64_MIN, INT32_MIN, false}});
    const auto finish = position_fills_.upper_bound({isin, UINT64_MAX, INT64_MAX, {INT64_MAX, INT32_MAX, true}});
    ExposureSum calendar_buys, calendar_sells, buys, sells;
    for (auto it = first; it != finish; ++it) {
        const auto& [identity, fill] = *it;
        if (std::get<1>(identity) != proof.trade_lifenum || std::get<2>(identity) <= 0)
            continue;
        const bool buy = std::get<2>(std::get<3>(identity));
        if (std::get<2>(identity) <= proof.calendar_revision)
            (buy ? calendar_buys : calendar_sells).add(static_cast<std::uint64_t>(fill.amount));
        else if (bound && std::get<2>(identity) <= *bound)
            (buy ? buys : sells).add(static_cast<std::uint64_t>(fill.amount));
    }
    const bool calendar_ok = !calendar_buys.exceeds(static_cast<std::uint64_t>(proof.day_open_bought)) &&
                             !calendar_sells.exceeds(static_cast<std::uint64_t>(proof.day_open_sold));
    const bool current_ok = calendar_ok &&
                            !buys.exceeds(static_cast<std::uint64_t>(proof.bought - proof.day_open_bought)) &&
                            !sells.exceeds(static_cast<std::uint64_t>(proof.sold - proof.day_open_sold));
    instrument.filled_buys = instrument.filled_sells = {};
    instrument.fill_proof_valid = true;
    for (auto it = first; it != finish;) {
        auto& [identity, fill] = *it;
        if (std::get<1>(identity) != proof.trade_lifenum && fill.covered) {
            it = position_fills_.erase(it);
            continue;
        }
        const auto revision = std::get<2>(identity);
        const bool source = std::get<1>(identity) == proof.trade_lifenum && revision > 0;
        fill.covered = source && !fill.unproven &&
                       (revision <= proof.calendar_revision ? calendar_ok : current_ok && bound && revision <= *bound);
        if (fill.conflicted)
            fill.covered &= proof.calendar_revision > revision || (bound && *bound > revision);
        if (!source || fill.unproven || (fill.conflicted && !fill.covered))
            instrument.fill_proof_valid = false;
        if (!fill.covered)
            (std::get<2>(std::get<3>(identity)) ? instrument.filled_buys : instrument.filled_sells)
                .add(static_cast<std::uint64_t>(fill.amount));
        ++it;
    }
    instrument.position_proof = proof;
    instrument.position_last_revision = same_life ? instrument.position_last_revision : std::nullopt;
    if (marker && current_ok)
        instrument.position_last_revision = marker;
    instrument.fills_dirty = false;
    return instrument.fill_proof_valid;
}
bool OrderManager::has_uncertain_submission(std::int32_t session, std::int32_t isin, tr::Plaza2TradeSide side) const {
    for (const auto& [id, command] : pending_) {
        const auto kind = command.encoded.command_kind;
        if ((kind == Kind::MoveOrder && command.acknowledged) || (kind != Kind::AddOrder && kind != Kind::MoveOrder) ||
            command.submitted_session > session || (kind == Kind::MoveOrder && command.submitted_session != session))
            continue;
        const auto order = orders_.find(command.key);
        if (order != orders_.end() && order->second.request.isin_id == isin && order->second.request.side == side)
            return true;
    }
    return false;
}
OrderManager::RecoveredAdoption OrderManager::adopt_recovered_order(const std::string& key, std::int64_t official_id,
                                                                    std::int32_t submitted_session) {
    auto index = order_index_.find(official_id);
    if (index == order_index_.end()) {
        const auto archived = terminal_links_.find(official_id);
        if (archived == terminal_links_.end())
            return RecoveredAdoption::NotFound;
        const auto link = archived->second;
        ManagedOrder recovered;
        recovered.request = {.client_order_id = link.key,
                             .isin_id = link.isin_id,
                             .side = link.side,
                             .price = link.price,
                             .quantity = link.quantity};
        recovered.state = link.state;
        recovered.ext_id = link.ext_id;
        recovered.sess_id = link.sess_id;
        recovered.order_id = link.order_id;
        recovered.remaining = link.remaining;
        recovered.executed = link.executed;
        recovered.confirmed_by_replication = true;
        recovered.execution_baseline_known = link.execution_baseline_known;
        recovered.transport_retry_warned = link.transport_retry_warned;
        recovered.instance_owned = link.instance_owned;
        recovered.order_ids.insert(link.order_ids.begin(), link.order_ids.end());
        orders_.emplace(link.key, std::move(recovered));
        for (const auto id : link.order_ids) {
            order_index_[id] = link.key;
            terminal_links_.erase(id);
        }
        index = order_index_.find(official_id);
    }
    if (index->second == key)
        return RecoveredAdoption::NotFound;
    const auto previous_key = index->second;
    auto& original = orders_.at(key);
    const auto conflict = [&](std::string message) {
        original.state = OrderState::Unknown;
        original.operator_action_required = true;
        discard_recovery_cancel(original);
        original.last_error = std::move(message);
        emit("add_identity_conflict", "{\"client_order_id\":" + json_string(key) +
                                          ",\"official_order_id\":" + std::to_string(official_id) +
                                          ",\"existing_owner\":" + json_string(previous_key) +
                                          ",\"message\":" + json_string(original.last_error) + "}");
        changed(key);
        return RecoveredAdoption::Conflict;
    };
    if (!previous_key.starts_with("recovered:") || orders_.at(previous_key).execution_baseline_known)
        return conflict("official Add identity already belongs to another submitted order");
    const auto& recovered = orders_.at(previous_key);
    if (recovered.request.isin_id != original.request.isin_id || recovered.request.side != original.request.side ||
        recovered.sess_id < submitted_session ||
        (recovered.order_id != official_id && recovered.sess_id <= submitted_session))
        return conflict("official Add identity conflicts with recovered ownership");
    original.state = recovered.state;
    original.sess_id = recovered.sess_id;
    original.order_id = recovered.order_id;
    original.remaining = recovered.remaining;
    std::int64_t transferred_fills{};
    for (const auto id : recovered.order_ids)
        if (!original.order_ids.contains(id)) {
            const auto fill = filled_by_id_.find(id);
            if (fill != filled_by_id_.end()) {
                if (transferred_fills > INT64_MAX - fill->second)
                    throw std::overflow_error("own trade quantity overflow");
                transferred_fills += fill->second;
            }
        }
    if (original.executed > INT64_MAX - transferred_fills)
        throw std::overflow_error("own trade quantity overflow");
    original.executed += transferred_fills;
    original.request.price = recovered.request.price;
    original.confirmed_by_replication = recovered.confirmed_by_replication;
    original.operator_action_required = original.operator_action_required || recovered.operator_action_required;
    original.transport_retry_warned = original.transport_retry_warned || recovered.transport_retry_warned;
    original.cancel_requested = original.cancel_requested || recovered.cancel_requested;
    original.instance_owned = original.instance_owned || recovered.instance_owned;
    original.order_ids.insert(recovered.order_ids.begin(), recovered.order_ids.end());
    for (const auto id : recovered.order_ids)
        order_index_[id] = key;
    if (const auto ext = ext_index_.find(recovered.ext_id); ext != ext_index_.end() && ext->second == previous_key)
        ext_index_.erase(ext);
    const auto rekey = [&](Command& command) {
        if (command.key == previous_key)
            command.key = key;
    };
    for (auto& command : adds_)
        rekey(command);
    for (auto& command : cancels_)
        rekey(command);
    for (auto& [id, command] : pending_)
        rekey(command);
    for (auto& [intent, item] : unresolved_cancels_)
        rekey(item.command);
    erase_exposure(previous_key);
    orders_.erase(previous_key);
    refresh_exposure(key);
    return RecoveredAdoption::Adopted;
}
void OrderManager::advance_session(std::int32_t session) {
    if (session <= current_session_)
        return;
    previous_session_ = current_session_;
    current_session_ = session;
    // Pending Add replies can claim a terminal ID or an explicit day ancestor.
    std::erase_if(terminal_links_, [&](const auto& entry) {
        const auto& link = entry.second;
        if (link.sess_id >= previous_session_ || has_uncertain_submission(link.sess_id, link.isin_id, link.side))
            return false;
        if (!order_index_.contains(entry.first))
            filled_by_id_.erase(entry.first);
        return true;
    });
    prune_terminal();
    std::erase_if(deferred_orders_, [&](const auto& entry) {
        const auto& row = entry.second;
        return row.sess_id < previous_session_ &&
               !has_uncertain_submission(row.sess_id, row.isin_id, static_cast<tr::Plaza2TradeSide>(row.dir));
    });
    std::erase_if(deferred_trades_, [&](const auto& entry) {
        const auto& row = entry.second;
        return row.sess_id < previous_session_ &&
               !has_uncertain_submission(row.sess_id, row.isin_id, tr::Plaza2TradeSide::Buy) &&
               !has_uncertain_submission(row.sess_id, row.isin_id, tr::Plaza2TradeSide::Sell);
    });
}
void OrderManager::prune_terminal() {
    bool pruned{};
    while (!terminal_orders_.empty() && terminal_orders_.begin()->first < current_session_) {
        const auto key = *terminal_orders_.begin()->second.begin();
        const auto& order = orders_.at(key);
        const bool unresolved = has_uncertain_submission(order.sess_id, order.request.isin_id, order.request.side);
        if (order.order_id > 0 && (order.sess_id >= previous_session_ || unresolved)) {
            const TerminalLink link{.key = key,
                                    .price = order.request.price,
                                    .isin_id = order.request.isin_id,
                                    .sess_id = order.sess_id,
                                    .ext_id = order.ext_id,
                                    .quantity = order.request.quantity,
                                    .side = order.request.side,
                                    .order_id = order.order_id,
                                    .remaining = order.remaining,
                                    .executed = order.executed,
                                    .sent_utc_seconds = order.sent_utc_seconds,
                                    .state = order.state,
                                    .order_ids = {order.order_ids.begin(), order.order_ids.end()},
                                    .cancel_requested = order.cancel_requested,
                                    .execution_baseline_known = order.execution_baseline_known,
                                    .transport_retry_warned = order.transport_retry_warned,
                                    .instance_owned = order.instance_owned};
            for (const auto id : order.order_ids)
                if (id == order.order_id || unresolved)
                    terminal_links_[id] = link;
        }
        for (const auto id : order.order_ids) {
            if (const auto index = order_index_.find(id); index != order_index_.end() && index->second == key)
                order_index_.erase(index);
            if (!unresolved)
                filled_by_id_.erase(id);
        }
        if (const auto index = ext_index_.find(order.ext_id); index != ext_index_.end() && index->second == key)
            ext_index_.erase(index);
        move_reservations_.erase(key);
        erase_exposure(key);
        orders_.erase(key);
        pruned = true;
    }
    if (pruned) {
        // Scan each command queue once, rather than once per pruned order.
        const auto orphan = [&](const Command& command) {
            if (single_post() && command.intent_id && command.posted)
                return false;
            return !command.key.empty() && !orders_.contains(command.key);
        };
        std::erase_if(adds_, orphan);
        std::erase_if(cancels_, orphan);
        std::erase_if(pending_, [&](const auto& entry) { return orphan(entry.second); });
    }
}
void OrderManager::changed(const std::string& key) {
    // Single-post retirement requires the exact committed target in confirm_cancel().
    if (!single_post() && terminal(orders_.at(key).state))
        std::erase_if(pending_, [&](const auto& entry) {
            const auto& command = entry.second;
            const bool retired = command.key == key && (command.encoded.command_kind == Kind::DelOrder ||
                                                        command.encoded.command_kind == Kind::DelUserOrders);
            if (retired && orders_.at(key).confirmed_by_replication && command.sent_utc_seconds > 0)
                remember_completed_cancel(command);
            return retired;
        });
    refresh_exposure(key);
    emit("order", order_json(key, orders_.at(key)));
}
void OrderManager::prune_completed_cancels(Clock::time_point now) {
    while (!completed_cancel_ids_.empty()) {
        const auto found = completed_cancels_.find(completed_cancel_ids_.front());
        if (found != completed_cancels_.end() && now < found->second.expires &&
            completed_cancels_.size() <= kCompletedCancelLimit)
            break;
        if (found != completed_cancels_.end())
            completed_cancels_.erase(found);
        completed_cancel_ids_.pop_front();
    }
}
void OrderManager::remember_completed_cancel(const Command& command) {
    prune_completed_cancels(now_);
    const auto [_, inserted] = completed_cancels_.emplace(
        command.user_id, CompletedCancel{.kind = command.encoded.command_kind,
                                         .target_order_id = command.target_order_id,
                                         .isin_id = command.encoded.isin_id ? *command.encoded.isin_id
                                                                            : orders_.at(command.key).request.isin_id,
                                         .submitted_session = command.submitted_session,
                                         .expires = now_ + config_.reply_timeout,
                                         .reply_seen = command.acknowledged});
    if (inserted)
        completed_cancel_ids_.push_back(command.user_id);
    prune_completed_cancels(now_);
}
bool OrderManager::has_outstanding_command(std::string_view key, Kind kind) const {
    const auto same = [&](const Command& command) {
        return command.key == key && command.encoded.command_kind == kind &&
               !(kind == Kind::MoveOrder && command.acknowledged);
    };
    return std::any_of(adds_.begin(), adds_.end(), same) || std::any_of(cancels_.begin(), cancels_.end(), same) ||
           std::any_of(pending_.begin(), pending_.end(), [&](const auto& item) { return same(item.second); });
}
bool OrderManager::operator_action_required() const noexcept {
    return !unresolved_cancels_.empty() || !operator_orders_.empty() ||
           std::any_of(bulk_cancellations_.begin(), bulk_cancellations_.end(),
                       [](const auto& entry) { return entry.second.uncertain_exhausted; });
}

PendingFillReservationSnapshot OrderManager::pending_fill_reservations(std::int32_t isin) const noexcept {
    const auto found = instrument_exposure_.find(isin);
    if (found == instrument_exposure_.end())
        return {};
    const auto& exposure = found->second;
    return {.buy_quantity = exposure.filled_buys.low,
            .sell_quantity = exposure.filled_sells.low,
            .buy_overflow = exposure.filled_buys.high != 0,
            .sell_overflow = exposure.filled_sells.high != 0,
            .proof_valid = exposure.fill_proof_valid,
            .cached_proof_dirty = exposure.fills_dirty,
            .cached_position_proof = exposure.position_proof};
}

std::uint64_t OrderManager::stage_now(const AddPathTiming* timing) const {
    if (!timing)
        return 0;
    return config_.stage_timing_now
               ? config_.stage_timing_now()
               : std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch()).count();
}
bool OrderManager::uncredited_executions_pending(std::int32_t isin) const noexcept {
    return std::any_of(orders_.begin(), orders_.end(), [&](const auto& entry) {
        const auto& order = entry.second;
        return (!isin || order.request.isin_id == isin) && order.replicated_execution_floor > order.executed;
    });
}
bool OrderManager::ready(std::int32_t isin, AddPathTiming* timing) {
    const auto started = stage_now(timing);
    const auto result = ready_(isin);
    if (timing)
        timing->readiness_ns += stage_now(timing) - started;
    return result;
}
std::optional<plaza2::private_state::FutureSessionTerms> OrderManager::terms(std::int32_t isin, AddPathTiming* timing) {
    const auto started = stage_now(timing);
    const auto result = terms_(isin);
    if (timing)
        timing->session_terms_ns += stage_now(timing) - started;
    return result;
}
std::string OrderManager::check_risk(const OrderRequest& request, std::size_t extra, std::string_view exclude_key,
                                     AddPathTiming* timing) {
    if (single_post() && cancel_incident_)
        return "single-post cancellation incident requires reconciliation";
    if (request.until_utc_ms < 0 ||
        (config_.entry_cutoff_ms && (!request.until_utc_ms || request.until_utc_ms > config_.entry_cutoff_ms)))
        return "missing or excessive command deadline";
    if (request.until_utc_ms &&
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch())
                .count() >= request.until_utc_ms)
        return "entry deadline reached";
    if (config_.risk.kill_switch)
        return "kill switch enabled";
    if (cancel_frozen_.contains(request.isin_id))
        return "unresolved cancellation; new exposure frozen (single-post cancel policy)";
    if (bulk_cancellations_.contains(request.isin_id))
        return "instrument mass cancellation is awaiting definitive reconciliation";
    if (single_post() && cancellations_pending(request.isin_id))
        return "cancellation is awaiting definitive reconciliation";
    if (std::any_of(operator_orders_.begin(), operator_orders_.end(),
                    [&](const auto& key) { return orders_.at(key).request.isin_id == request.isin_id; }))
        return "unresolved order or cancellation requires operator action";
    if (!ready(request.isin_id, timing))
        return "order entry not ready";
    if (request.quantity <= 0 || request.quantity > config_.risk.max_quantity)
        return "quantity exceeds configured limit";
    if (!config_.risk.max_notional_by_isin.empty() && !config_.risk.max_notional_by_isin.contains(request.isin_id))
        return "per-ISIN quote-notional limit missing";
    if (!config_.risk.max_position_by_isin.empty() && !config_.risk.max_position_by_isin.contains(request.isin_id))
        return "per-ISIN position limit missing";
    if (extra > config_.risk.max_open_orders || active_orders_ > config_.risk.max_open_orders - extra)
        return "open-order limit exceeded";
    const auto price = plaza2::private_state::parse_session_decimal(request.price);
    const auto session_terms = terms(request.isin_id, timing);
    if (!price || !session_terms || !session_terms->bounds.interval_valid || !session_terms->min_step ||
        session_terms->min_step->units <= 0)
        return "current session price terms unavailable";
    if ((session_terms->bounds.lower && price->units < session_terms->bounds.lower->units) ||
        (session_terms->bounds.upper && price->units > session_terms->bounds.upper->units))
        return "price outside exchange limits";
    if (price->units % session_terms->min_step->units != 0)
        return "price is not tick aligned";
    std::optional<std::int64_t> position;
    if (config_.risk.max_position_by_isin.contains(request.isin_id)) {
        position = position_(request.isin_id);
        if (!position)
            return "current own POS authority unavailable";
        if (position_anchor_) {
            const auto proof = position_anchor_(request.isin_id);
            if (!proof)
                return "current own POS fill proof unavailable";
            if (!reconcile_position_fills(request.isin_id, *proof))
                return "own fill source epoch or quantity conflicts with POS proof";
        }
    }
    auto notional = notional_;
    auto instrument = instrument_exposure_.contains(request.isin_id) ? instrument_exposure_.at(request.isin_id)
                                                                     : InstrumentExposure{};
    auto invalid = invalid_prices_;
    if (const auto excluded = exposures_.find(std::string(exclude_key)); excluded != exposures_.end()) {
        invalid -= excluded->second.invalid_price;
        notional.subtract(excluded->second.notional);
        if (excluded->second.active && excluded->second.isin_id == request.isin_id) {
            instrument.notional.subtract(excluded->second.notional);
            (excluded->second.side == tr::Plaza2TradeSide::Buy ? instrument.buys : instrument.sells)
                .subtract(excluded->second.quantity);
        }
    }
    if (invalid)
        return "outstanding-order price unavailable";
    auto units = absolute_units(price->units);
    auto proposed_remaining = std::int64_t(request.quantity);
    if (const auto current = orders_.find(std::string(exclude_key)); current != orders_.end()) {
        const auto& order = current->second;
        proposed_remaining = std::max<std::int64_t>(0, proposed_remaining - order.executed);
        const auto old_price = plaza2::private_state::parse_session_decimal(order.request.price);
        if (!old_price)
            return "outstanding-order price unavailable";
        units = std::max(units, absolute_units(old_price->units));
        proposed_remaining = std::max(proposed_remaining, order.remaining);
        if (const auto move = move_reservations_.find(current->first); move != move_reservations_.end()) {
            units = std::max(units, move->second.price_units);
            proposed_remaining = std::max(proposed_remaining, std::int64_t(move->second.quantity) - order.executed);
        }
    }
    const auto cap = static_cast<std::uint64_t>(config_.risk.max_notional_scaled);
    const auto proposed = capped_notional(units, proposed_remaining, cap);
    if (notional.exceeds(cap, proposed))
        return "aggregate outstanding-order notional exceeds configured limit";
    if (const auto limit = config_.risk.max_notional_by_isin.find(request.isin_id);
        limit != config_.risk.max_notional_by_isin.end() &&
        instrument.notional.exceeds(static_cast<std::uint64_t>(limit->second), proposed))
        return "per-ISIN outstanding-order quote-notional exceeds configured limit";
    if (const auto limit = config_.risk.max_position_by_isin.find(request.isin_id);
        limit != config_.risk.max_position_by_isin.end()) {
        const auto maximum = static_cast<std::uint64_t>(limit->second);
        std::uint64_t available{};
        const auto& working = request.side == tr::Plaza2TradeSide::Buy ? instrument.buys : instrument.sells;
        if (request.side == tr::Plaza2TradeSide::Buy) {
            if (*position > limit->second)
                return "per-ISIN position limit exceeded";
            available =
                *position < 0 ? maximum + absolute_units(*position) : maximum - static_cast<std::uint64_t>(*position);
        } else {
            if (*position < -limit->second)
                return "per-ISIN position limit exceeded";
            available =
                *position > 0 ? maximum + static_cast<std::uint64_t>(*position) : maximum - absolute_units(*position);
        }
        const auto& fills = request.side == tr::Plaza2TradeSide::Buy ? instrument.filled_buys : instrument.filled_sells;
        if (working.exceeds(available) ||
            fills.exceeds(available - working.low, static_cast<std::uint64_t>(proposed_remaining)))
            return "per-ISIN position plus working same-side quantity exceeds "
                   "configured limit";
    }
    return {};
}
std::uint32_t OrderManager::reserve_user_id() {
    if (config_.next_user_id == UINT32_MAX)
        throw std::runtime_error("user_id space exhausted");
    const auto id = config_.next_user_id++;
    emit("reservation", "{\"next_ext_id\":" + std::to_string(config_.next_ext_id) +
                            ",\"next_user_id\":" + std::to_string(config_.next_user_id) + "}");
    return id;
}
OrderManager::Command OrderManager::encode(tr::Plaza2TradeCommandRequest request, std::string key,
                                           AddPathTiming* timing) {
    const auto started = stage_now(timing);
    Command result{.encoded = tr::Plaza2TradeCodec{}.encode(request), .key = std::move(key)};
    const auto encoded = stage_now(timing);
    if (timing)
        timing->encode_ns += encoded - started;
    if (!result.encoded.validation.ok())
        throw std::invalid_argument(result.encoded.validation.field_name + ": " + result.encoded.validation.message);
    if (const auto* cancel = std::get_if<tr::DelOrderRequest>(&request))
        result.target_order_id = cancel->order_id.value_or(0);
    if (const auto* move = std::get_if<tr::MoveOrderRequest>(&request))
        result.target_order_id = move->order_id1.value_or(0);
    result.user_id = reserve_user_id();
    if (result.encoded.command_kind == Kind::DelOrder || result.encoded.command_kind == Kind::DelUserOrders) {
        // The first reserved UID is unique across writers sharing the durable namespace.
        result.intent_id = result.user_id;
        if (!result.key.empty()) {
            const auto& order = orders_.at(result.key);
            result.submitted_session = order.sess_id;
            if (result.encoded.command_kind == Kind::DelUserOrders)
                result.cancel_ext_id = order.ext_id;
        }
    }
    emit("reservation", "{\"next_ext_id\":" + std::to_string(config_.next_ext_id) +
                            ",\"next_user_id\":" + std::to_string(config_.next_user_id) + "}");
    if (timing)
        timing->reservation_ns += stage_now(timing) - encoded;
    return result;
}
std::string OrderManager::place(OrderRequest request) {
    return place_impl(std::move(request), nullptr);
}
DtcAddPreparation OrderManager::prepare_dtc_add(OrderRequest request) {
    if (pending_dtc_add_)
        return {.error = "another DTC Add is awaiting persistence"};
    DtcAddPreparation result;
    result.error = place_impl(std::move(request), &result.ext_id);
    return result;
}
std::string OrderManager::place_impl(OrderRequest request, std::int32_t* prepared_ext) {
    if (request.dtc_origin != (prepared_ext != nullptr))
        return "DTC Add requires durable preparation";
    AddPathTiming add_path;
    auto* timing = config_.measure_add_path ? &add_path : nullptr;
    const auto started = stage_now(timing);
    if (request.client_order_id.starts_with("recovered:"))
        return "client order id prefix recovered: is reserved for native recovery";
    if (request.client_order_id.starts_with("dtc:") != request.dtc_origin)
        return "dtc: client order IDs are reserved for authenticated DTC";
    if (request.automated && !request.dtc_origin)
        return "automated Add requires authenticated DTC";
    if (request.client_order_id.empty() || used_client_ids_.contains(request.client_order_id))
        return "client order id empty or already used";
    const auto risk_started = stage_now(timing);
    const auto error = check_risk(request, 1, {}, timing);
    if (timing)
        timing->risk_ns += stage_now(timing) - risk_started - timing->readiness_ns - timing->session_terms_ns;
    if (!error.empty())
        return error;
    if (config_.next_ext_id > config_.ext_id_end)
        return "instance ext_id range exhausted";
    if ((prepared_ext && !config_.ids_reserved) ||
        (config_.ids_reserved && !config_.ids_reserved(config_.next_ext_id, config_.next_user_id)))
        return "command IDs are awaiting durable reservation";
    const auto ext = config_.next_ext_id++;
    tr::AddOrderRequest add;
    add.broker_code = config_.broker_code;
    add.client_code = config_.client_code;
    add.isin_id = request.isin_id;
    add.dir = request.side;
    add.type = request.type;
    add.amount = request.quantity;
    add.price = request.price;
    add.comment = request.comment;
    add.ext_id = ext;
    add.is_check_limit = 0;
    add.compliance_id = request.automated ? "R" : "M";
    try {
        auto command = encode(add, request.client_order_id, timing);
        command.encoded.until_utc_ms = request.until_utc_ms;
        const auto queue_started = stage_now(timing);
        const auto terms_before = add_path.session_terms_ns;
        const auto session = terms(request.isin_id, timing);
        if (!session)
            return "current session terms are unavailable";
        if (prepared_ext) {
            command.dtc_origin = true;
            pending_dtc_add_.emplace(PendingDtcAdd{std::move(request), std::move(command), ext, session->sess_id});
            *prepared_ext = ext;
            return {};
        }
        queue_add(std::move(request), std::move(command), ext, session->sess_id);
        if (timing) {
            timing->queue_ns += stage_now(timing) - queue_started - (timing->session_terms_ns - terms_before);
            timing->manager_place_ns = stage_now(timing) - started;
            adds_.back().add_path = add_path;
        }
        return {};
    } catch (const std::invalid_argument& error) {
        return error.what();
    }
}
std::string OrderManager::finish_dtc_add(std::int32_t ext_id, bool persisted) {
    if (!pending_dtc_add_ || pending_dtc_add_->ext_id != ext_id)
        return "DTC Add was fenced before venue dispatch";
    auto pending = std::move(*pending_dtc_add_);
    pending_dtc_add_.reset();
    if (!persisted)
        return "DTC identity could not be durably reserved";
    const auto& request = pending.request;
    if (used_client_ids_.contains(request.client_order_id))
        return "client order id already used";
    if (auto error = check_risk(request, 1); !error.empty())
        return error;
    const auto session = terms(request.isin_id, nullptr);
    if (!session || session->sess_id != pending.session)
        return "DTC Add session changed during persistence";
    queue_add(std::move(pending.request), std::move(pending.command), ext_id, pending.session);
    return {};
}
void OrderManager::queue_add(OrderRequest request, Command command, std::int32_t ext, std::int32_t session) {
    ManagedOrder order{.request = std::move(request), .ext_id = ext, .instance_owned = true};
    order.sess_id = session;
    order.remaining = order.request.quantity;
    const auto key = order.request.client_order_id;
    orders_.emplace(key, std::move(order));
    used_client_ids_.insert(key);
    advance_session(session);
    ext_index_[ext] = key;
    adds_.push_back(std::move(command));
    changed(key);
}
void OrderManager::discard_recovery_cancel(ManagedOrder& order) {
    order.absence_reply = false;
    const auto recovery_for_ext = [&](const Command& command) {
        const auto owner = orders_.find(command.key);
        return command.encoded.command_kind == Kind::DelUserOrders && owner != orders_.end() &&
               owner->second.ext_id == order.ext_id;
    };
    std::erase_if(cancels_, recovery_for_ext);
    std::vector<Command> posted;
    std::erase_if(pending_, [&](auto& entry) {
        if (!recovery_for_ext(entry.second))
            return false;
        if (single_post() && entry.second.posted)
            posted.push_back(std::move(entry.second));
        return true;
    });
    for (auto& command : posted)
        unresolve_cancel(std::move(command), "superseded_unconfirmed");
}
bool OrderManager::bulk_fallback_allowed(const ManagedOrder& order, std::int64_t target_id,
                                         std::int32_t target_session) const {
    const auto bulk = bulk_cancellations_.find(order.request.isin_id);
    if (bulk == bulk_cancellations_.end())
        return true;
    return (bulk->second.awaiting_reply && bulk->second.uncertain_exhausted) ||
           (!bulk->second.awaiting_reply && bulk->second.fallbacks_enabled && target_id > 0 &&
            bulk->second.post_reply_orders.contains({target_session, target_id}));
}
void OrderManager::enqueue_cancel(ManagedOrder& order, bool explicit_retry) {
    if (single_post() && (covered_by_unresolved(order.request.client_order_id, order.request.isin_id) ||
                          cancel_outstanding(order.request.client_order_id)))
        return; // One cancel per order at a time, and never a renewal of an unresolved one.
    if ((order.operator_action_required && !explicit_retry) ||
        !bulk_fallback_allowed(order, order.order_id, order.sess_id))
        return;
    if (order.order_id <= 0) {
        recovery_cancel(order, explicit_retry);
        return;
    }
    const auto& key = order.request.client_order_id;
    const auto same = [&](const Command& cmd) {
        return cmd.key == key && cmd.encoded.command_kind == Kind::DelOrder && cmd.target_order_id == order.order_id;
    };
    if (std::any_of(cancels_.begin(), cancels_.end(), same) ||
        std::any_of(pending_.begin(), pending_.end(), [&](const auto& item) { return same(item.second); }))
        return;
    tr::DelOrderRequest request;
    request.broker_code = config_.broker_code;
    request.client_code = config_.client_code;
    request.order_id = order.order_id;
    request.isin_id = order.request.isin_id;
    cancels_.push_back(encode(request, key));
    if (order.state != OrderState::Unknown)
        order.state = OrderState::PendingCancel;
    changed(key);
}
void OrderManager::recovery_cancel(ManagedOrder& order, bool explicit_retry) {
    if (single_post() && (covered_by_unresolved(order.request.client_order_id, order.request.isin_id) ||
                          cancel_outstanding(order.request.client_order_id)))
        return;
    if ((order.operator_action_required && !explicit_retry) || bulk_cancellations_.contains(order.request.isin_id))
        return;
    const auto& key = order.request.client_order_id;
    const auto same = [&](const Command& cmd) {
        return cmd.key == key && cmd.encoded.command_kind == Kind::DelUserOrders;
    };
    if (std::any_of(cancels_.begin(), cancels_.end(), same) ||
        std::any_of(pending_.begin(), pending_.end(), [&](const auto& item) { return same(item.second); }))
        return;
    tr::DelUserOrdersRequest request;
    request.broker_code = config_.broker_code;
    request.code = config_.client_code;
    request.buy_sell = 3;
    request.non_system = 0;
    request.base_contract_code = "";
    request.ext_id = order.ext_id;
    request.isin_id = order.request.isin_id;
    request.instrument_mask = 1;
    cancels_.push_back(encode(request, key));
}
std::string OrderManager::cancel(std::string_view client_id) {
    const auto found = orders_.find(std::string(client_id));
    if (found == orders_.end())
        return "unknown client order id";
    auto& order = found->second;
    if (terminal(order.state))
        return {};
    if (order.order_id <= 0 && order.ext_id_conflict)
        return "identity conflict: resolve via broker/exchange, order_id unknown";
    if (single_post() && (covered_by_unresolved(found->first, order.request.isin_id) ||
                          cancel_outstanding(found->first) || bulk_cancellations_.contains(order.request.isin_id)))
        return "cancel outstanding or unresolved; no repost under single-post cancel policy";
    // A deliberate retry preserves the warning until native terminal proof.
    order.cancel_requested = true;
    const auto unsent_move = [&](const Command& cmd) {
        return cmd.key == client_id && cmd.encoded.command_kind == Kind::MoveOrder;
    };
    const auto removed_moves = std::erase_if(adds_, unsent_move) + std::erase_if(cancels_, unsent_move);
    if (removed_moves)
        move_reservations_.erase(found->first);
    refresh_exposure(found->first);
    // An Add still in the queue has never been sent and is safe to discard.
    const auto queued = std::find_if(adds_.begin(), adds_.end(), [&](const auto& cmd) {
        return cmd.key == client_id && cmd.encoded.command_kind == Kind::AddOrder;
    });
    if (queued != adds_.end()) {
        adds_.erase(queued);
        order.remaining = 0;
        order.state = OrderState::Cancelled;
        changed(found->first);
    } else
        enqueue_cancel(order, true);
    return {};
}
std::string OrderManager::move(std::string_view client_id, std::string price, std::int32_t quantity, bool dtc_origin,
                               std::int64_t until_utc_ms) {
    const auto found = orders_.find(std::string(client_id));
    if (found == orders_.end())
        return "unknown client order id";
    auto& order = found->second;
    if ((order.state != OrderState::Working && order.state != OrderState::PartFilled) || order.order_id <= 0 ||
        order.cancel_requested || has_outstanding_command(client_id, Kind::AddOrder) ||
        has_outstanding_command(client_id, Kind::MoveOrder))
        return "only a working order can be moved";
    if (!order.execution_baseline_known)
        return "recovered order has no complete fill baseline; cancel instead of moving";
    if (order.replicated_execution_floor > order.executed)
        return "committed own executions are awaiting user_deal; cancel instead of moving";
    const auto earlier_fills = order.executed - filled_by_id_[order.order_id];
    if (quantity <= order.executed)
        return "target quantity is no greater than total executed quantity; cancel instead";
    auto requested = order.request;
    requested.until_utc_ms = until_utc_ms;
    requested.price = price;
    requested.quantity = quantity;
    if (auto error = check_risk(requested, 0, found->first); !error.empty())
        return error;
    tr::MoveOrderRequest request;
    request.broker_code = config_.broker_code;
    request.client_code = config_.client_code;
    request.isin_id = order.request.isin_id;
    request.regime = 3;
    request.order_id1 = order.order_id;
    request.amount1 = static_cast<std::int32_t>(quantity - earlier_fills);
    request.price1 = price;
    request.ext_id1 = order.ext_id;
    request.is_check_limit = 0;
    request.compliance_id = "M";
    auto command = encode(request, found->first);
    command.dtc_origin = dtc_origin;
    command.encoded.until_utc_ms = until_utc_ms;
    command.replacement_price = std::move(price);
    command.replacement_quantity = quantity;
    move_reservations_[found->first] = {
        absolute_units(plaza2::private_state::parse_session_decimal(command.replacement_price)->units), quantity};
    adds_.push_back(std::move(command));
    order.state = OrderState::PendingReplace;
    changed(found->first);
    return {};
}
std::string OrderManager::cancel_all(std::int32_t isin) {
    if (isin <= 0)
        return "cancel-all requires an instrument id";
    if (single_post() &&
        (cancellations_pending(isin) || std::any_of(unresolved_cancels_.begin(), unresolved_cancels_.end(),
                                                    [&](const auto& item) { return item.second.isin_id == isin; })))
        return "cancel outstanding or unresolved on this instrument; no repost under single-post cancel policy";
    if (!config_.sole_instance) {
        std::string skipped;
        for (auto& [key, order] : orders_) {
            if (order.request.isin_id != isin || terminal(order.state))
                continue;
            if (order.instance_owned && (order.order_id > 0 || !order.operator_action_required) && cancel(key).empty())
                continue;
            if (!skipped.empty())
                skipped += ',';
            skipped += json_string(key);
        }
        if (skipped.empty())
            return {};
        skipped = '[' + skipped + ']';
        emit("cancel_all_skipped", "{\"isin_id\":" + std::to_string(isin) + ",\"client_order_ids\":" + skipped + "}");
        return "cancel-all incomplete; skipped client_order_ids=" + skipped;
    }
    tr::DelUserOrdersRequest request;
    request.broker_code = config_.broker_code;
    request.code = config_.client_code;
    request.buy_sell = 3;
    request.non_system = 0;
    request.base_contract_code = "";
    request.isin_id = isin;
    request.instrument_mask = 1;
    auto command = encode(request, "");
    const auto old_bulk = bulk_cancellations_.find(isin);
    const bool old_alert = old_bulk != bulk_cancellations_.end() && old_bulk->second.uncertain_exhausted;
    bulk_cancellations_[isin] = {.uncertain_exhausted = old_alert};
    const auto affected = [&](const Command& queued) {
        const auto order = orders_.find(queued.key);
        return order != orders_.end() && order->second.request.isin_id == isin;
    };
    for (const auto& queued : adds_)
        if (affected(queued) && queued.encoded.command_kind == Kind::MoveOrder)
            move_reservations_.erase(queued.key);
    for (auto& [key, order] : orders_) {
        if (order.request.isin_id != isin || terminal(order.state))
            continue;
        order.cancel_requested = true;
        const bool unsent_add = std::any_of(adds_.begin(), adds_.end(), [&](const auto& queued) {
            return queued.key == key && queued.encoded.command_kind == Kind::AddOrder;
        });
        if (unsent_add) {
            order.remaining = 0;
            order.state = OrderState::Cancelled;
        } else if (order.state != OrderState::Unknown && order.state != OrderState::PendingReplace)
            order.state = OrderState::PendingCancel;
        changed(key);
    }
    std::erase_if(adds_, affected);
    const auto superseded_cancel = [&](const Command& queued) {
        return (is_bulk_cancel(queued) && queued.encoded.isin_id == isin) ||
               (affected(queued) &&
                (queued.encoded.command_kind == Kind::DelOrder || queued.encoded.command_kind == Kind::DelUserOrders));
    };
    std::erase_if(cancels_, superseded_cancel);
    std::erase_if(pending_, [&](const auto& entry) { return superseded_cancel(entry.second); });
    // One exchange-side mass cancellation starts immediately, ahead of all
    // other queued risk reduction. Individual fallbacks wait for reconciliation.
    cancels_.push_front(std::move(command));
    return {};
}
std::string OrderManager::shutdown_cancel(std::int32_t isin) {
    if (!single_post() || !cancellations_pending(isin))
        return cancel_all(isin);
    if (bulk_cancellations_.contains(isin))
        return "instrument cancellation already outstanding; shutdown did not renew it";
    // A recovery 466 is filtered by ext_id. Other orders on this instrument can
    // still require their first protective cancellation.
    for (auto& [key, order] : orders_) {
        if (order.request.isin_id != isin || terminal(order.state) ||
            (!config_.sole_instance && !order.instance_owned) || covered_by_unresolved(key, isin) ||
            cancel_outstanding(key))
            continue;
        if (const auto error = cancel(key); !error.empty()) {
            latch_cancel_incident();
            order.operator_action_required = true;
            order.last_error = error;
            changed(key);
            emit("shutdown_cancel_uncovered", "{\"client_order_id\":" + json_string(key) + "}");
        }
    }
    emit("shutdown_cancel_targeted", "{\"isin_id\":" + std::to_string(isin) + "}");
    return {};
}
void OrderManager::latch_cancel_incident() {
    // The controller observes status and dispatches in separate socket calls.
    // Latch here, before another queued Add or Move can run in this poll.
    if (!cancel_incident_) {
        cancel_incident_ = true;
        set_kill_switch(true);
    }
}
void OrderManager::set_kill_switch(bool enabled) {
    if (!enabled && single_post() && cancel_incident_)
        throw std::invalid_argument("single-post cancellation incident requires reconciliation");
    config_.risk.kill_switch = enabled;
    emit("kill_switch", enabled ? "{\"enabled\":true}" : "{\"enabled\":false}");
}

void OrderManager::fence_dtc_entry(std::string_view reason) {
    pending_dtc_add_.reset();
    for (auto queued = adds_.begin(); queued != adds_.end();) {
        if (!queued->dtc_origin) {
            ++queued;
            continue;
        }
        const auto key = queued->key;
        auto& order = orders_.at(key);
        if (queued->encoded.command_kind == Kind::AddOrder) {
            order.state = OrderState::Cancelled;
            order.remaining = 0;
        } else {
            move_reservations_.erase(key);
            if (order.state == OrderState::PendingReplace)
                order.state = order.executed > 0 ? OrderState::PartFilled : OrderState::Working;
        }
        order.last_error = reason;
        queued = adds_.erase(queued);
        changed(key);
    }
}

void OrderManager::complete_timeout(Command command, Clock::time_point now) {
    if (is_bulk_cancel(command))
        if (auto bulk = bulk_cancellations_.find(*command.encoded.isin_id); bulk != bulk_cancellations_.end())
            bulk->second.refused_session_closed = false;
    emit("timeout", "{\"user_id\":" + std::to_string(command.user_id) + "}");
    const auto found = orders_.find(command.key);
    if (single_post() && command.intent_id && command.posted) {
        retry_cancel(std::move(command), now);
        return;
    }
    if (command.encoded.command_kind == Kind::DelUserOrders && command.acknowledged) {
        command.deadline = Clock::time_point::max();
        pending_.emplace(command.user_id, std::move(command));
        return; // Accepted186 waits for replication, never another cancellation request.
    }
    if (command.encoded.command_kind == Kind::DelUserOrders &&
        (found == orders_.end() || !terminal(found->second.state))) {
        if (command.uncertain_outcomes < kDuoUncertainOutcomeLimit)
            ++command.uncertain_outcomes;
        if (command.uncertain_outcomes >= kDuoUncertainOutcomeLimit) {
            const auto alert = [&](const std::string& key, ManagedOrder& order) {
                if (!order.operator_action_required)
                    order.last_error = "UNRESOLVED: three uncertain DelUserOrders outcomes; operator action required";
                order.operator_action_required = true;
                changed(key);
            };
            if (is_bulk_cancel(command)) {
                auto& bulk = bulk_cancellations_.at(*command.encoded.isin_id);
                bulk.uncertain_exhausted = true;
                bulk.after_commit_sequence = trade_commit_sequence_;
                for (auto& [key, order] : orders_)
                    if (order.request.isin_id == *command.encoded.isin_id && !terminal(order.state))
                        alert(key, order);
            } else if (found != orders_.end())
                alert(found->first, found->second);
            emit("unresolved", "{\"client_order_id\":" + json_string(command.key) +
                                   ",\"user_id\":" + std::to_string(command.user_id) +
                                   ",\"uncertain_outcomes\":3,\"operator_action_required\":true}");
            return;
        }
    }
    if (command.encoded.command_kind == Kind::DelOrder || command.encoded.command_kind == Kind::DelUserOrders) {
        auto& warned = found == orders_.end() ? command.transport_retry_warned : found->second.transport_retry_warned;
        if (!single_post() && !warned && (found == orders_.end() || !terminal(found->second.state))) {
            warned = true;
            emit("transport_retry",
                 "{\"client_order_id\":" + json_string(command.key) + ",\"user_id\":" +
                     std::to_string(command.user_id) + ",\"name\":" + json_string(command.encoded.command_name) +
                     ",\"message\":\"cancellation outcome is uncertain; transport retries continue\"}");
        }
    }
    if (found == orders_.end()) {
        retry_cancel(std::move(command), now);
        return;
    }
    auto& order = found->second;
    if (command.encoded.command_kind == Kind::AddOrder) {
        command.deadline = Clock::time_point::max();
        pending_.emplace(command.user_id, std::move(command));
        if (!terminal(order.state)) {
            order.state = OrderState::Unknown;
            order.cancel_requested = true;
            // An owned row may have arrived before the reply timeout. Reuse
            // the existing early-row buffer to resolve it under the original key.
            std::vector<plaza2::private_state::OwnOrderSnapshot> rows;
            for (const auto& [identity, row] : deferred_orders_)
                if (row.ext_id == order.ext_id)
                    rows.push_back(row);
            if (!rows.empty())
                observe_orders(rows);
            if (!terminal(order.state))
                enqueue_cancel(order);
            changed(found->first);
        }
        return;
    }
    if (terminal(order.state))
        return;
    if (command.encoded.command_kind == Kind::MoveOrder) {
        order.state = OrderState::Unknown;
        // An uncertain Move reserves its replacement and retains correlation,
        // but does not imply any operator request to cancel the order.
        command.deadline = Clock::time_point::max();
        pending_.emplace(command.user_id, std::move(command));
        std::vector<plaza2::private_state::OwnOrderSnapshot> rows;
        for (const auto& [identity, row] : deferred_orders_)
            rows.push_back(row);
        if (!rows.empty())
            observe_orders(rows);
    } else {
        retry_cancel(std::move(command), now);
    }
    changed(found->first);
}
namespace {
bool cancellation_state_rejection(std::int32_t code) {
    // Appendix C: inactive/halted sessions and explicit trading/auction halts.
    constexpr std::array codes{3, 4, 60, 61, 62, 63, 64, 65, 66, 85, 90, 95, 100, 105, 110, 115, 120, 125, 130, 135};
    return std::find(codes.begin(), codes.end(), code) != codes.end();
}
} // namespace
void OrderManager::retry_cancel(Command command, Clock::time_point now, bool business_rejection) {
    if (single_post() && command.posted) {
        auto reason =
            !command.outcome.empty() ? command.outcome : (command.acknowledged ? "accepted_unconfirmed" : "no_reply");
        unresolve_cancel(std::move(command), std::move(reason));
        return;
    }
    auto found = orders_.find(command.key);
    if (is_bulk_cancel(command) && !bulk_cancellations_.contains(*command.encoded.isin_id))
        return;
    if (found != orders_.end() && bulk_cancellations_.contains(found->second.request.isin_id) &&
        !(command.encoded.command_kind == Kind::DelOrder &&
          bulk_fallback_allowed(found->second, command.target_order_id, command.submitted_session)))
        return; // The mass request superseded this outstanding individual cancel.
    if (command.encoded.command_kind == Kind::DelUserOrders && command.uncertain_outcomes >= kDuoUncertainOutcomeLimit)
        return; // Only a deliberate new cancellation can renew this bounded scope.
    if (business_rejection)
        ++command.business_failures;
    if (command.business_failures >= config_.max_cancel_attempts) {
        if (found == orders_.end()) {
            if (is_bulk_cancel(command)) {
                const auto isin = *command.encoded.isin_id;
                if (command.uncertain_outcomes > 0) {
                    // Later rejections do not settle an earlier broad request.
                    // Its retired UID cannot prove safe release; renew explicitly.
                    bulk_cancellations_.at(isin).uncertain_exhausted = true;
                    emit("unresolved", "{\"client_order_id\":\"\",\"isin_id\":" + std::to_string(isin) +
                                           ",\"business_rejections\":" + std::to_string(command.business_failures) +
                                           ",\"uncertain_outcomes\":" + std::to_string(command.uncertain_outcomes) +
                                           ",\"operator_action_required\":true,\"message\":\"prior broad cancellation "
                                           "outcome remains unknown; explicit renewal required\"}");
                } else
                    bulk_cancellations_.erase(isin);
                // Exchange-wide rejection does not end risk reduction for known
                // orders. Each individual fallback has its own business budget.
                for (auto& [key, order] : orders_)
                    if (order.request.isin_id == isin && order.cancel_requested && !terminal(order.state) &&
                        (command.uncertain_outcomes == 0 || order.order_id > 0)) {
                        order.operator_action_required = true;
                        order.absence_reply = false;
                        changed(key);
                        enqueue_cancel(order, true);
                    }
                if (command.uncertain_outcomes > 0)
                    return;
            }
        }
        if (found != orders_.end()) {
            found->second.operator_action_required = true;
            discard_recovery_cancel(found->second);
            found->second.state = OrderState::Unknown;
            found->second.last_error =
                "UNRESOLVED: cancellation business-rejection limit reached; operator action required";
            changed(found->first);
        }
        emit("unresolved", "{\"client_order_id\":" + json_string(command.key) +
                               ",\"business_rejections\":" + std::to_string(command.business_failures) +
                               ",\"operator_action_required\":" + (operator_action_required() ? "true}" : "false}"));
        return;
    }
    auto delay = config_.cancel_retry_base;
    for (std::uint32_t i = 1; i < command.business_failures && delay < config_.cancel_retry_max; ++i)
        delay = delay >= config_.cancel_retry_max / 2 ? config_.cancel_retry_max : delay * 2;
    command.user_id = reserve_user_id();
    command.acknowledged = false;
    command.not_before = now + delay;
    cancels_.push_back(std::move(command));
}
void OrderManager::poll(Clock::time_point now, std::int64_t utc_seconds) {
    now_ = now;
    utc_now_ = utc_seconds;
    prune_completed_cancels(now);
    std::vector<std::uint32_t> expired;
    for (const auto& [id, command] : pending_)
        if (now >= command.deadline)
            expired.push_back(id);
    for (const auto id : expired)
        on_timeout(id, now);
    auto dispatch_started = stage_now(config_.measure_add_path && !adds_.empty() ? &adds_.front().add_path : nullptr);
    while (!cancels_.empty() || !adds_.empty()) {
        std::uint64_t selection_ready_ns{};
        auto* queue_pointer = &cancels_;
        auto selected = std::find_if(cancels_.begin(), cancels_.end(), [&](const auto& cmd) {
            return now >= cmd.not_before &&
                   (!cmd.wait_for_trading || (cmd.encoded.isin_id && ready_(*cmd.encoded.isin_id)));
        });
        if (selected == cancels_.end()) {
            queue_pointer = &adds_;
            selected = std::find_if(adds_.begin(), adds_.end(), [&](auto& cmd) {
                const auto order = orders_.find(cmd.key);
                if (now < cmd.not_before)
                    return false;
                if (order == orders_.end() || terminal(order->second.state))
                    return true;
                auto* timing =
                    config_.measure_add_path && cmd.encoded.command_kind == Kind::AddOrder ? &cmd.add_path : nullptr;
                const auto before = timing ? timing->readiness_ns : 0;
                const auto result = ready(order->second.request.isin_id, timing);
                if (timing)
                    selection_ready_ns += timing->readiness_ns - before;
                return result;
            });
        }
        auto& queue = *queue_pointer;
        if (selected == queue.end())
            break;
        auto& command = *selected;
        auto* timing =
            config_.measure_add_path && command.encoded.command_kind == Kind::AddOrder ? &command.add_path : nullptr;
        std::uint64_t dispatch_risk_ns{}, dispatch_terms_ns{};
        auto found = orders_.find(command.key);
        const bool add_or_move =
            command.encoded.command_kind == Kind::AddOrder || command.encoded.command_kind == Kind::MoveOrder;
        // Reject duplicates before rate admission. Re-encoding a command must
        // not bypass the guard by changing its UID, intent or client key.
        const auto isin = command.encoded.isin_id.value_or(0);
        const auto target = std::tuple{isin, command.submitted_session, command.target_order_id};
        const auto recovery = std::pair{isin, command.cancel_ext_id};
        const bool guarded = single_post() && command.intent_id;
        const bool keyed = guarded && command.encoded.command_kind == Kind::DelOrder;
        const bool by_ext = guarded && command.cancel_ext_id > 0;
        if (guarded && (command.posted || (keyed && sent_order_cancels_.contains(target)) ||
                        (by_ext && sent_recovery_cancels_.contains(recovery)))) {
            emit("cancel_repost_refused", "{\"intent_id\":" + std::to_string(command.intent_id) +
                                              ",\"client_order_id\":" + json_string(command.key) + "}");
            auto refused = std::move(command);
            queue.erase(selected);
            unresolve_cancel(std::move(refused), "repost_refused");
            continue;
        }
        if (found != orders_.end() && terminal(found->second.state)) {
            queue.erase(selected);
            continue;
        }
        if (add_or_move && found != orders_.end()) {
            auto proposed = found->second.request;
            proposed.until_utc_ms = command.encoded.until_utc_ms;
            if (command.encoded.command_kind == Kind::MoveOrder) {
                proposed.price = command.replacement_price;
                proposed.quantity = command.replacement_quantity;
            }
            const auto risk_started = stage_now(timing);
            const auto readiness_before = timing ? timing->readiness_ns : 0;
            const auto terms_before = timing ? timing->session_terms_ns : 0;
            const auto error =
                command.encoded.command_kind == Kind::MoveOrder && !found->second.execution_baseline_known
                    ? std::string("recovered order has no complete fill baseline; cancel instead of moving")
                    : check_risk(proposed, 0, command.key, timing);
            if (timing) {
                dispatch_risk_ns = stage_now(timing) - risk_started;
                timing->risk_ns += dispatch_risk_ns - (timing->readiness_ns - readiness_before) -
                                   (timing->session_terms_ns - terms_before);
            }
            if (error.empty() && command.encoded.command_kind == Kind::AddOrder) {
                const auto before = timing ? timing->session_terms_ns : 0;
                found->second.sess_id = terms(proposed.isin_id, timing)->sess_id;
                if (timing)
                    dispatch_terms_ns = timing->session_terms_ns - before;
            }
            if (!error.empty()) {
                if (!ready_(proposed.isin_id))
                    break; // Preserve queued work through an outage/clearing.
                found->second.last_error = error;
                if (command.encoded.command_kind == Kind::MoveOrder)
                    move_reservations_.erase(found->first);
                found->second.state = command.encoded.command_kind == Kind::AddOrder ? OrderState::Rejected
                                                                                     : settled_state(found->second);
                changed(found->first);
                queue.erase(selected);
                continue;
            }
        }
        // For cancels, exchange availability is the transport's decision;
        // session/instrument trading state must not prevent risk reduction.
        if (!rate_.admit(milliseconds(now))) {
            if (!throttled_)
                emit("throttle", "{\"active\":true,\"queued\":" + std::to_string(queued()) + "}");
            throttled_ = true;
            break;
        }
        if (throttled_)
            emit("throttle", "{\"active\":false,\"queued\":" + std::to_string(queued()) + "}");
        throttled_ = false;
        if (logging_failed_ && add_or_move)
            break;
        if (command.dtc_origin && config_.dtc_connection_current && !config_.dtc_connection_current()) {
            fence_dtc_entry();
            continue;
        }
        if (timing)
            timing->dispatch_ns +=
                stage_now(timing) - dispatch_started - selection_ready_ns - dispatch_risk_ns - dispatch_terms_ns;
        if (guarded) {
            // Reserve before entering the publisher, including the exception path.
            if (keyed)
                sent_order_cancels_.insert(target);
            if (by_ext)
                sent_recovery_cancels_.insert(recovery);
            command.submitted_trade_sequence = trade_commit_sequence_;
            command.posted = true;
        }
        active_add_path_ = timing;
        const auto result = [&] {
            struct ClearProfile {
                const AddPathTiming*& active;
                ~ClearProfile() {
                    active = nullptr;
                }
            } clear{active_add_path_};
            return send_(command.encoded, command.user_id);
        }();
        dispatch_started = stage_now(config_.measure_add_path && !adds_.empty() ? &adds_.front().add_path : nullptr);
        // The durable ID reservation and native reply correlation precede
        // post. JSON/hex construction starts only after the vendor returns.
        const auto audit = [&](const Command& submitted) noexcept {
            try {
                if (result.post_invoked)
                    emit("command", "{\"user_id\":" + std::to_string(submitted.user_id) +
                                        ",\"name\":" + json_string(submitted.encoded.command_name) +
                                        (submitted.intent_id ? ",\"intent_id\":" + std::to_string(submitted.intent_id)
                                                             : std::string{}) +
                                        ",\"client_order_id\":" + json_string(submitted.key) +
                                        ",\"fields\":" + tr::command_fields_json(submitted.encoded) +
                                        ",\"payload_hex\":" + json_string(tr::bytes_to_hex(submitted.encoded.payload)) +
                                        "}");
                emit("command_result", "{\"user_id\":" + std::to_string(submitted.user_id) + ",\"certainty\":" +
                                           std::to_string(static_cast<int>(result.certainty)) + ",\"error\":" +
                                           json_string(result.validation_error.message +
                                                       result.allocation_error.message + result.post_error.message) +
                                           ",\"post_invoked\":" + (result.post_invoked ? "true}" : "false}"));
            } catch (...) {
                logging_failed_ = true;
                config_.risk.kill_switch = true;
            }
        };
        if (result.certainty == cg::Plaza2SubmissionCertainty::DefinitelyNotSent) {
            audit(command);
            if (guarded && result.post_invoked) {
                auto failed = std::move(command);
                queue.erase(selected);
                unresolve_cancel(std::move(failed), "publisher_refused:" + result.post_error.message);
                continue;
            }
            if (guarded) {
                if (keyed)
                    sent_order_cancels_.erase(target);
                if (by_ext)
                    sent_recovery_cancels_.erase(recovery);
                command.posted = false;
            }
            command.not_before = now + std::chrono::seconds(1);
            // Definitive local validation failures cannot become an ambiguous Add.
            if (add_or_move && result.validation_error.code == cg::Plaza2ErrorCode::InvalidConfiguration) {
                if (found != orders_.end()) {
                    if (command.encoded.command_kind == Kind::MoveOrder)
                        move_reservations_.erase(found->first);
                    found->second.state = command.encoded.command_kind == Kind::AddOrder ? OrderState::Rejected
                                                                                         : settled_state(found->second);
                    found->second.last_error = result.validation_error.message;
                    changed(found->first);
                }
                queue.erase(selected);
            }
            break;
        }
        const auto sent_kind = command.encoded.command_kind;
        auto sent = std::move(command);
        queue.erase(selected);
        sent.posted = true;
        sent.sent_utc_seconds = utc_seconds;
        if (found != orders_.end() && (sent_kind == Kind::AddOrder || sent_kind == Kind::MoveOrder))
            found->second.sent_utc_seconds = utc_seconds;
        sent.deadline = now + config_.reply_timeout;
        if (found != orders_.end() && !guarded)
            sent.submitted_session = found->second.sess_id;
        if (sent_kind == Kind::AddOrder)
            found->second.add_unconfirmed = true;
        const auto submitted = pending_.emplace(sent.user_id, std::move(sent)).first;
        // Preserve submission state before either record construction or a
        // user-supplied log callback can fail.
        audit(submitted->second);
        if (result.certainty == cg::Plaza2SubmissionCertainty::PossiblySent &&
            (sent_kind == Kind::AddOrder || sent_kind == Kind::MoveOrder)) {
            // Add or replacement identity is uncertain. A DelOrder still
            // targets its known ID and awaits replication/confirmation retry.
            if (found != orders_.end()) {
                found->second.state = OrderState::Unknown;
                if (sent_kind == Kind::AddOrder) {
                    found->second.cancel_requested = true;
                    recovery_cancel(found->second);
                }
                changed(found->first);
            }
        }
    }
}
void OrderManager::on_timeout(std::uint32_t id, Clock::time_point now) {
    const auto found = pending_.find(id);
    if (found == pending_.end()) {
        emit("late_timeout", "{\"user_id\":" + std::to_string(id) + "}");
        return;
    }
    auto command = std::move(found->second);
    pending_.erase(found);
    complete_timeout(std::move(command), now);
}
void OrderManager::on_reply(std::uint32_t id, const tr::Plaza2TradeDecodedReply& reply, Clock::time_point now,
                            std::uint64_t trade_commit_sequence) {
    const auto pending = pending_.find(id);
    emit("reply", "{\"user_id\":" + std::to_string(id) + ",\"msgid\":" + std::to_string(reply.msgid) +
                      ",\"code\":" + std::to_string(reply.code) + ",\"message\":" + json_string(reply.message) +
                      ",\"num_orders\":" + std::to_string(reply.num_orders.value_or(-1)) +
                      ",\"order_id\":" + std::to_string(reply.order_id.value_or(0)) +
                      ",\"order_id1\":" + std::to_string(reply.order_id1.value_or(0)) +
                      ",\"order_id2\":" + std::to_string(reply.order_id2.value_or(0)) +
                      ",\"amount\":" + std::to_string(reply.amount.value_or(-1)) +
                      ",\"penalty_remain\":" + std::to_string(reply.penalty_remain.value_or(0)) +
                      ",\"queue_size\":" + std::to_string(reply.queue_size.value_or(0)) + "}");
    if (reply.msgid == 99)
        rate_.penalize(milliseconds(now), static_cast<std::uint32_t>(std::max(0, reply.penalty_remain.value_or(0))));
    if (pending == pending_.end()) {
        if (single_post() && correlate_unresolved(id, reply, trade_commit_sequence))
            return;
        prune_completed_cancels(now);
        if (const auto completed = completed_cancels_.find(id); completed != completed_cancels_.end()) {
            auto& command = completed->second;
            const auto expected = command.kind == Kind::DelOrder ? 177 : 186;
            const bool accepted = reply.msgid == expected && reply.code == 0;
            emit(accepted ? "late_reply" : "late_reply_mismatch",
                 "{\"user_id\":" + std::to_string(id) + ",\"msgid\":" + std::to_string(reply.msgid) +
                     ",\"expected_msgid\":" + std::to_string(expected) + ",\"code\":" + std::to_string(reply.code) +
                     ",\"isin_id\":" + std::to_string(command.isin_id) +
                     ",\"sess_id\":" + std::to_string(command.submitted_session) +
                     ",\"target_order_id\":" + std::to_string(command.target_order_id) +
                     ",\"completed_by_replication\":true,\"acknowledged\":" + (accepted ? "true" : "false") +
                     ",\"duplicate\":" + (command.reply_seen ? "true" : "false") + "}");
            if (accepted)
                command.reply_seen = true;
            return;
        }
        emit("unknown_reply", "{\"user_id\":" + std::to_string(id) + "}");
        return;
    }
    const auto kind = pending->second.encoded.command_kind;
    const auto expected = kind == Kind::AddOrder    ? 179
                          : kind == Kind::DelOrder  ? 177
                          : kind == Kind::MoveOrder ? 176
                                                    : 186;
    if (reply.msgid != expected && reply.msgid != 99 && reply.msgid != 100) {
        emit("unexpected_reply", "{\"user_id\":" + std::to_string(id) + "}");
        return;
    }
    if (pending->second.acknowledged) {
        if (kind == Kind::MoveOrder && reply.msgid == 176 && reply.code == 0 &&
            !orders_.at(pending->second.key).order_ids.contains(reply.order_id1.value_or(0))) {
            auto& order = orders_.at(pending->second.key);
            order.state = OrderState::Unknown;
            order.operator_action_required = true;
            discard_recovery_cancel(order);
            order.last_error = "late Move confirmation conflicts with replicated replacement";
            config_.risk.kill_switch = true;
            emit("move_identity_conflict", "{\"user_id\":" + std::to_string(id) +
                                               ",\"order_id\":" + std::to_string(reply.order_id1.value_or(0)) + "}");
            changed(pending->second.key);
        }
        return;
    }
    auto command = std::move(pending->second);
    pending_.erase(pending);
    const auto found = orders_.find(command.key);
    // Session pruning can remove a terminal logical order while a cancel
    // against one of its other exchange IDs still awaits proof.
    if (single_post() && command.intent_id && !is_bulk_cancel(command) && found == orders_.end()) {
        unresolve_cancel(std::move(command), "missing_cancel_owner");
        return;
    }
    const auto contradicts_replicated_add = [&](std::string_view message) {
        if (kind != Kind::AddOrder || found == orders_.end() || !found->second.confirmed_by_replication ||
            found->second.order_id <= 0)
            return false;
        auto& order = found->second;
        // A rejection cannot release exposure already proved by a committed
        // own-order row. Preserve that identity and require reconciliation.
        order.state = OrderState::Unknown;
        order.operator_action_required = true;
        order.ext_id_conflict = true;
        order.add_unconfirmed = false;
        discard_recovery_cancel(order);
        order.last_error = message;
        config_.risk.kill_switch = true;
        emit("add_identity_conflict", "{\"client_order_id\":" + json_string(found->first) +
                                          ",\"replicated_order_id\":" + std::to_string(order.order_id) + ",\"msgid\":" +
                                          std::to_string(reply.msgid) + ",\"code\":" + std::to_string(reply.code) +
                                          ",\"message\":" + json_string(order.last_error) + "}");
        changed(found->first);
        return true;
    };
    if (is_bulk_cancel(command))
        if (auto bulk = bulk_cancellations_.find(*command.encoded.isin_id); bulk != bulk_cancellations_.end())
            bulk->second.refused_session_closed =
                reply.msgid == 186 && reply.code == 3 && command.uncertain_outcomes == 0;
    if ((kind == Kind::DelOrder || kind == Kind::DelUserOrders) && reply.msgid != 99 && reply.msgid != 100 &&
        cancellation_state_rejection(reply.code)) {
        if (reply.code == 3)
            emit("refused_session_closed", "{\"user_id\":" + std::to_string(id) +
                                               ",\"isin_id\":" + std::to_string(command.encoded.isin_id.value_or(0)) +
                                               ",\"code\":3,\"acknowledged\":false,\"uncertain_outcomes\":" +
                                               std::to_string(command.uncertain_outcomes) + "}");
        command.wait_for_trading = true;
        command.outcome = "session_refused:" + std::to_string(reply.code);
        if (found != orders_.end()) {
            found->second.last_error = reply.message;
            changed(found->first);
        }
        emit("cancel_wait_for_trading", "{\"user_id\":" + std::to_string(id) +
                                            ",\"isin_id\":" + std::to_string(command.encoded.isin_id.value_or(0)) +
                                            ",\"code\":" + std::to_string(reply.code) + "}");
        retry_cancel(std::move(command), now);
        return;
    }
    if (reply.msgid == 99) {
        if (contradicts_replicated_add("Add flood reply conflicts with committed own order"))
            return;
        if (single_post() && command.intent_id) {
            unresolve_cancel(std::move(command), "flood");
            return;
        }
        if (found != orders_.end() && command.encoded.command_kind != Kind::AddOrder &&
            (terminal(found->second.state) ||
             (bulk_cancellations_.contains(found->second.request.isin_id) &&
              !(command.encoded.command_kind == Kind::DelOrder &&
                bulk_fallback_allowed(found->second, command.target_order_id, command.submitted_session))) ||
             (command.encoded.command_kind == Kind::MoveOrder && found->second.cancel_requested))) {
            if (command.encoded.command_kind == Kind::MoveOrder) {
                move_reservations_.erase(found->first);
                if (found->second.state == OrderState::Unknown)
                    found->second.state =
                        found->second.remaining > 0 ? OrderState::PendingCancel : settled_state(found->second);
                changed(found->first);
            }
            return; // A later cancellation superseded this rejected exchange command.
        }
        // A flood reply rejects the Add conclusively, so callers may submit a
        // new client id. Cancels retain their place in the risk-reduction queue.
        if (command.encoded.command_kind == Kind::AddOrder) {
            if (found != orders_.end()) {
                found->second.state = OrderState::Rejected;
                found->second.remaining = 0;
                changed(found->first);
                found->second.add_unconfirmed = false;
                refresh_exposure(found->first);
                prune_terminal();
            }
        } else {
            // A flood penalty says the exchange did not process this command.
            // It does not spend the bounded business-rejection retry budget.
            command.user_id = reserve_user_id();
            command.acknowledged = false;
            command.not_before = now + std::chrono::milliseconds(std::max(1, reply.penalty_remain.value_or(0)));
            auto& queue = command.encoded.command_kind == Kind::MoveOrder ? adds_ : cancels_;
            queue.push_back(std::move(command));
        }
        return;
    }
    if (found == orders_.end()) {
        if (is_bulk_cancel(command)) {
            const auto bulk = bulk_cancellations_.find(*command.encoded.isin_id);
            if (bulk == bulk_cancellations_.end())
                return;
            if (reply.code == 0 && reply.msgid == 186) {
                bulk->second.awaiting_reply = false;
                bulk->second.after_commit_sequence = std::max(trade_commit_sequence_, trade_commit_sequence);
                if (reply.num_orders && *reply.num_orders == 0)
                    for (auto& [key, order] : orders_)
                        if (order.request.isin_id == *command.encoded.isin_id && order.cancel_requested &&
                            order.order_id == 0 && !order.operator_action_required)
                            order.absence_reply = true;
                if (single_post()) {
                    command.acknowledged = true;
                    command.deadline = now + config_.reply_timeout;
                    pending_.emplace(id, std::move(command));
                    return;
                }
                // Acceptance completes this command. Keep only the bulk gate
                // until a later committed TRADE view; never resend an accepted
                // request merely because replication is unavailable.
                return;
            }
        }
        if (reply.msgid == 100) {
            command.outcome = "system_error";
            complete_timeout(std::move(command), now);
        } else if (reply.code != 0) {
            command.outcome = "rejected:" + std::to_string(reply.code);
            retry_cancel(std::move(command), now, reply.msgid != 100 && reply.code != 0);
        }
        return;
    }
    auto& order = found->second;
    if (command.encoded.command_kind == Kind::AddOrder && reply.msgid == 179) {
        const auto key = found->first;
        if (reply.code != 0) {
            if (contradicts_replicated_add("Add rejection conflicts with committed own order"))
                return;
            order.state = OrderState::Rejected;
            order.remaining = 0;
            order.last_error = reply.message;
            changed(key);
            order.add_unconfirmed = false;
            refresh_exposure(key);
            prune_terminal();
            return;
        }
        if (reply.order_id.value_or(0) <= 0) {
            complete_timeout(std::move(command), now);
            return; // Keep correlation for a later well-formed authoritative reply.
        }
        if (order.sess_id > command.submitted_session && order.order_ids.contains(*reply.order_id)) {
            // A known ancestor's old-session acceptance must not roll a relist back.
            order.add_unconfirmed = false;
            refresh_exposure(key);
            changed(key);
            prune_terminal();
            return;
        }
        if (order.confirmed_by_replication && order.order_ids.contains(*reply.order_id)) {
            // Timeout recovery has already bound this exact exchange identity.
            // A delayed 179 cannot resurrect its terminal TRADE state.
            order.add_unconfirmed = false;
            refresh_exposure(key);
            changed(key);
            prune_terminal();
            return;
        }
        if (order.confirmed_by_replication && order.order_id > 0) {
            order.state = OrderState::Unknown;
            order.operator_action_required = true;
            discard_recovery_cancel(order);
            order.last_error = "late Add confirmation conflicts with timeout recovery";
            config_.risk.kill_switch = true;
            emit("add_identity_conflict", "{\"client_order_id\":" + json_string(key) +
                                              ",\"official_order_id\":" + std::to_string(*reply.order_id) +
                                              ",\"replicated_order_id\":" + std::to_string(order.order_id) +
                                              ",\"message\":" + json_string(order.last_error) + "}");
            changed(key);
            return;
        }
        const auto adoption = adopt_recovered_order(key, *reply.order_id, command.submitted_session);
        if (adoption == RecoveredAdoption::Conflict)
            return;
        if (adoption == RecoveredAdoption::NotFound) {
            order.order_id = *reply.order_id;
            order.sess_id = command.submitted_session;
            if (const auto fill = filled_by_id_.find(order.order_id); fill != filled_by_id_.end())
                order.executed = fill->second;
            order.order_ids.insert(order.order_id);
            order_index_[order.order_id] = key;
            order.remaining = std::max<std::int64_t>(0, std::int64_t(order.request.quantity) - order.executed);
            order.confirmed_by_replication = false;
            order.state = order.executed ? OrderState::PartFilled : OrderState::Working;
            refresh_exposure(key);
        }
        order.add_unconfirmed = false;
        std::erase_if(deferred_orders_,
                      [&](const auto& entry) { return order.order_ids.contains(entry.first.second); });
        replay_deferred_trades();
        if (order.cancel_requested && !terminal(order.state))
            enqueue_cancel(order, true);
        changed(key);
        prune_terminal();
        return;
    }
    if (command.encoded.command_kind == Kind::AddOrder && reply.msgid == 100) {
        order.last_error = reply.message;
        complete_timeout(std::move(command), now);
        return;
    }
    // A replacement may be terminal before its predecessor. Under SinglePost
    // only confirm_cancel() can retire a posted keyed cancel by replication.
    if (terminal(order.state) && !(single_post() && command.intent_id))
        return;
    if (reply.msgid == 100) {
        order.last_error = reply.message;
        command.outcome = "system_error";
        complete_timeout(std::move(command), now);
        return;
    }
    if (reply.code != 0) {
        order.last_error = reply.message;
        command.outcome = "rejected:" + std::to_string(reply.code);
        if (command.encoded.command_kind == Kind::AddOrder) {
            if (order.order_id == 0)
                order.state = OrderState::Rejected;
        } else if (command.encoded.command_kind == Kind::MoveOrder) {
            move_reservations_.erase(found->first);
            order.state = settled_state(order);
        } else
            retry_cancel(std::move(command), now, true);
        changed(found->first);
        return;
    }
    if (command.encoded.command_kind == Kind::MoveOrder && reply.msgid == 176 && reply.order_id1 == 0) {
        // Regime3 accepted the deletion but created no replacement. TRADE
        // settles the old identity; there is no uncertain command to recover.
        move_reservations_.erase(found->first);
        order.state = OrderState::PendingCancel;
        changed(found->first);
        return;
    }
    if (command.encoded.command_kind == Kind::MoveOrder && reply.order_id1.value_or(0) > 0) {
        move_reservations_.erase(found->first);
        order.order_id = *reply.order_id1;
        order.confirmed_by_replication = false;
        order.order_ids.insert(order.order_id);
        order_index_[order.order_id] = found->first;
        order.request.price = command.replacement_price;
        order.request.quantity = command.replacement_quantity;
        order.remaining = std::max<std::int64_t>(0, command.replacement_quantity - order.executed);
        order.state = order.executed ? OrderState::PartFilled : OrderState::Working;
        std::vector<plaza2::private_state::OwnOrderSnapshot> deferred;
        for (auto it = deferred_orders_.begin(); it != deferred_orders_.end();) {
            if (it->first.second == order.order_id) {
                deferred.push_back(std::move(it->second));
                it = deferred_orders_.erase(it);
            } else
                ++it;
        }
        if (!deferred.empty())
            observe_orders(deferred);
        else
            replay_deferred_trades();
        if (order.cancel_requested && !terminal(order.state))
            enqueue_cancel(order, true);
    } else if (command.encoded.command_kind == Kind::DelUserOrders) {
        order.absence_reply = reply.num_orders && *reply.num_orders == 0;
    }
    if (command.encoded.command_kind == Kind::DelOrder || command.encoded.command_kind == Kind::DelUserOrders) {
        command.acknowledged = true;
        command.deadline = !single_post() && command.encoded.command_kind == Kind::DelUserOrders
                               ? Clock::time_point::max()
                               : now + config_.reply_timeout;
        pending_.emplace(id, std::move(command));
    }
    if ((command.encoded.command_kind == Kind::AddOrder && reply.order_id.value_or(0) <= 0) ||
        (command.encoded.command_kind == Kind::MoveOrder && reply.order_id1.value_or(0) <= 0)) {
        order.state = OrderState::Unknown;
        order.cancel_requested = true;
        recovery_cancel(order);
    }
    // An accepted cancel is pending until TRADE confirms terminal state.
    changed(found->first);
}

void OrderManager::invalidate_execution_baselines() {
    for (auto& [key, order] : orders_)
        if (order.execution_baseline_known &&
            ((!terminal(order.state) && order.order_id > 0) || order.add_unconfirmed)) {
            order.execution_baseline_known = false;
            changed(key);
        }
}

bool OrderManager::matches_lost_add(const plaza2::private_state::OwnOrderSnapshot& row,
                                    const ManagedOrder& order) const {
    if (config_.login_from.empty() || row.login_from != config_.login_from ||
        row.client_code != config_.broker_code + config_.client_code || row.sess_id != order.sess_id ||
        row.isin_id != order.request.isin_id || row.dir != static_cast<std::int8_t>(order.request.side))
        return false;
    const auto price = plaza2::private_state::parse_session_decimal(row.price);
    const auto requested = plaza2::private_state::parse_session_decimal(order.request.price);
    if (!price || !requested || price->units != requested->units)
        return false;
    const auto amount = row.from_trade_repl ? row.public_amount : row.private_amount;
    const auto id = row.private_order_id > 0 ? row.private_order_id : row.public_order_id;
    const auto fill = filled_by_id_.find(id);
    const auto executed = fill == filled_by_id_.end() ? order.executed : fill->second;
    return amount == order.request.quantity ||
           (amount >= 0 && amount <= order.request.quantity && executed == order.request.quantity - amount);
}
void OrderManager::observe_orders(std::span<const plaza2::private_state::OwnOrderSnapshot> rows, bool rebuilding) {
    struct Identity {
        std::int64_t id;
        std::int32_t session, isin;
        std::int8_t side;
        bool operator==(const Identity&) const = default;
    };
    const auto identity = [](const auto& row) {
        return Identity{row.private_order_id > 0 ? row.private_order_id : row.public_order_id, row.sess_id, row.isin_id,
                        row.dir};
    };
    const auto hash = [](const Identity& value) {
        return std::hash<std::int64_t>{}(value.id) ^ (std::hash<std::int32_t>{}(value.session) << 1) ^
               (std::hash<std::int32_t>{}(value.isin) << 2) ^ (std::hash<std::int8_t>{}(value.side) << 3);
    };
    const auto account = config_.broker_code + config_.client_code;
    const auto owned = [&](const auto& row) {
        return row.client_code == account && !row.multileg && !row.identity_conflict && (row.dir == 1 || row.dir == 2);
    };
    std::unordered_set<Identity, decltype(hash)> trade_evidence(0, hash);
    if (rebuilding) {
        // The periodic order book can predate a terminal TRADE update. Keep
        // both raw surfaces, but reconcile exact owned identities from TRADE
        // regardless of callback order or native snapshot append order.
        trade_evidence.reserve(rows.size());
        for (const auto& row : rows)
            if (row.from_trade_repl && owned(row) && identity(row).id > 0)
                trade_evidence.insert(identity(row));
    }
    std::vector<const plaza2::private_state::OwnOrderSnapshot*> ordered;
    auto observed_session = current_session_;
    const auto has_link = [&](const auto& row) {
        return row.id_ord1 > 0 && (order_index_.contains(row.id_ord1) || terminal_links_.contains(row.id_ord1));
    };
    // Follow the documented relist link first, then settle the old-ID deletion
    // in the same committed transaction without publishing a false terminal state.
    for (const auto& row : rows)
        if (has_link(row))
            ordered.push_back(&row);
    for (const auto& row : rows)
        if (!has_link(row))
            ordered.push_back(&row);
    for (const auto* source : ordered) {
        const auto& row = *source;
        const auto id = row.private_order_id > 0 ? row.private_order_id : row.public_order_id;
        if (id > 0 && !row.multileg && !row.identity_conflict &&
            (row.from_trade_repl || (rebuilding && row.from_user_book))) {
            const auto ext = ext_index_.find(row.ext_id);
            if (ext != ext_index_.end()) {
                auto& candidate = orders_.at(ext->second);
                if (candidate.add_unconfirmed && candidate.order_id == 0) {
                    deferred_orders_[{row.sess_id, id}] = row;
                    if (candidate.state == OrderState::Unknown && !matches_lost_add(row, candidate)) {
                        constexpr auto message =
                            "lost Add ext_id evidence does not match login/client/session/ISIN/side/price/quantity";
                        const bool new_conflict =
                            !candidate.operator_action_required || candidate.last_error != message;
                        candidate.operator_action_required = true;
                        candidate.ext_id_conflict = true;
                        discard_recovery_cancel(candidate);
                        candidate.last_error = message;
                        if (new_conflict) {
                            emit("add_identity_conflict", "{\"client_order_id\":" + json_string(ext->second) +
                                                              ",\"message\":" + json_string(candidate.last_error) +
                                                              "}");
                            changed(ext->second);
                        }
                    }
                }
            }
        }
        if (!owned(row) || (!row.from_trade_repl && !(rebuilding && row.from_user_book)) ||
            (!row.from_trade_repl && trade_evidence.contains(identity(row))))
            continue;
        if (id <= 0)
            continue;
        const auto remaining = row.from_trade_repl ? row.public_amount_rest : row.private_amount_rest;
        if (const auto old = terminal_links_.find(id);
            old != terminal_links_.end() && row.sess_id <= old->second.sess_id)
            continue;
        std::string key;
        if (const auto index = order_index_.find(id); index != order_index_.end())
            key = index->second;
        else if (row.id_ord1 > 0 && order_index_.contains(row.id_ord1)) {
            const auto& linked = orders_.at(order_index_.at(row.id_ord1));
            if (row.sess_id > linked.sess_id && row.isin_id == linked.request.isin_id &&
                row.dir == static_cast<std::int8_t>(linked.request.side))
                key = linked.request.client_order_id;
        }
        if (key.empty() && row.id_ord1 > 0) {
            const auto archived = terminal_links_.find(row.id_ord1);
            if (archived != terminal_links_.end()) {
                const auto link = archived->second;
                if (row.sess_id > link.sess_id && row.isin_id == link.isin_id &&
                    row.dir == static_cast<std::int8_t>(link.side)) {
                    key = link.key;
                    ManagedOrder restored;
                    restored.request = {.client_order_id = key,
                                        .isin_id = link.isin_id,
                                        .side = link.side,
                                        .price = link.price,
                                        .quantity = link.quantity};
                    restored.ext_id = link.ext_id;
                    restored.sess_id = link.sess_id;
                    restored.executed = link.executed;
                    restored.sent_utc_seconds = link.sent_utc_seconds;
                    restored.cancel_requested = link.cancel_requested;
                    restored.execution_baseline_known = link.execution_baseline_known;
                    restored.transport_retry_warned = link.transport_retry_warned;
                    restored.instance_owned = link.instance_owned;
                    restored.order_ids.insert(link.order_ids.begin(), link.order_ids.end());
                    orders_.emplace(key, std::move(restored));
                    for (const auto alias : link.order_ids) {
                        order_index_[alias] = key;
                        terminal_links_.erase(alias);
                    }
                    if (link.ext_id != 0)
                        ext_index_.try_emplace(link.ext_id, key);
                }
            }
        }
        if (row.ext_id != 0 && ext_index_.contains(row.ext_id)) {
            auto& candidate = orders_.at(ext_index_.at(row.ext_id));
            const bool contract = row.isin_id == candidate.request.isin_id && row.sess_id == candidate.sess_id &&
                                  row.dir == static_cast<std::int8_t>(candidate.request.side);
            if (matches_lost_add(row, candidate) && candidate.add_unconfirmed && candidate.order_id == 0) {
                deferred_orders_[{row.sess_id, id}] = row;
                // A committed exact row for this instance's actually submitted
                // Add is the same exposure, even when replication beats 179.
                // Keep the Add/reply correlation; 179 must still confirm its ID.
                const bool early_own_add =
                    candidate.state == OrderState::PendingNew && candidate.instance_owned &&
                    config_.ext_id_range_configured && row.ext_id >= config_.ext_id_begin &&
                    row.ext_id <= config_.ext_id_end && !candidate.ext_id_conflict &&
                    !candidate.operator_action_required && row.from_trade_repl && row.trade_repl_commit_sequence > 0 &&
                    row.trade_repl_commit_sequence != UINT64_MAX && row.sess_id == current_session_ &&
                    row.public_amount == candidate.request.quantity && row.id_ord1 == 0 && row.prevorder_id == 0 &&
                    key.empty() && !order_index_.contains(id) && !terminal_links_.contains(id) &&
                    std::any_of(pending_.begin(), pending_.end(), [&](const auto& entry) {
                        const auto& submitted = entry.second;
                        return submitted.key == candidate.request.client_order_id &&
                               submitted.encoded.command_kind == Kind::AddOrder &&
                               submitted.submitted_session == row.sess_id && submitted.sent_utc_seconds > 0;
                    });
                if (candidate.state == OrderState::Unknown || early_own_add) {
                    key = candidate.request.client_order_id;
                    if (!early_own_add &&
                        adopt_recovered_order(key, id, candidate.sess_id) == RecoveredAdoption::Conflict)
                        continue;
                    deferred_orders_.erase({row.sess_id, id});
                }
            }
            if (key != candidate.request.client_order_id && contract &&
                has_outstanding_command(candidate.request.client_order_id, Kind::MoveOrder)) {
                // ext_id never renames a known order. Save early new-ID TRADE
                // evidence until 176 identifies the actual replacement ID.
                deferred_orders_[{row.sess_id, id}] = row;
                const auto move = std::find_if(pending_.begin(), pending_.end(), [&](const auto& entry) {
                    const auto& command = entry.second;
                    return command.key == candidate.request.client_order_id &&
                           command.encoded.command_kind == Kind::MoveOrder && !command.acknowledged &&
                           command.deadline == Clock::time_point::max() && command.target_order_id == row.prevorder_id;
                });
                if (candidate.state != OrderState::Unknown || candidate.remaining != 0 ||
                    candidate.order_id != row.prevorder_id || move == pending_.end())
                    continue;
                if (!key.empty() && adopt_recovered_order(candidate.request.client_order_id, id, candidate.sess_id) ==
                                        RecoveredAdoption::Conflict) {
                    deferred_orders_.erase({row.sess_id, id});
                    continue;
                }
                key = candidate.request.client_order_id;
                candidate.request.price = move->second.replacement_price;
                candidate.request.quantity = move->second.replacement_quantity;
                move->second.acknowledged = true; // Keep UID solely for delayed confirmation checks.
                move_reservations_.erase(key);
                deferred_orders_.erase({row.sess_id, id});
            }
        }
        if (key.empty()) {
            if (remaining <= 0 &&
                !has_uncertain_submission(row.sess_id, row.isin_id, static_cast<tr::Plaza2TradeSide>(row.dir)))
                continue;
            key = "recovered:" + std::to_string(row.sess_id) + ":" + std::to_string(id);
            ManagedOrder recovered;
            recovered.request = {.client_order_id = key,
                                 .isin_id = row.isin_id,
                                 .side = row.dir == 2 ? tr::Plaza2TradeSide::Sell : tr::Plaza2TradeSide::Buy,
                                 .price = row.price,
                                 .comment = row.comment,
                                 .quantity = static_cast<std::int32_t>(std::min<std::int64_t>(
                                     INT32_MAX, std::max({row.public_amount, row.private_amount, remaining})))};
            recovered.ext_id = row.ext_id;
            recovered.sess_id = row.sess_id;
            recovered.execution_baseline_known = false;
            recovered.instance_owned = config_.ext_id_range_configured && !config_.login_from.empty() &&
                                       row.login_from == config_.login_from && row.ext_id >= config_.ext_id_begin &&
                                       row.ext_id <= config_.ext_id_end;
            orders_.emplace(key, std::move(recovered));
            used_client_ids_.insert(key);
            // Do not replace another logical order's ext_id reservation.
            if (row.ext_id != 0)
                ext_index_.try_emplace(row.ext_id, key);
        }
        auto& order = orders_.at(key);
        if (row.isin_id != order.request.isin_id || row.dir != static_cast<std::int8_t>(order.request.side) ||
            row.sess_id < order.sess_id)
            continue;
        if (single_post() && remaining <= 0) {
            // A USERORDERBOOK rebuild or an uncommitted TRADE row is not a
            // terminal witness. Keep the existing exposure and correlation.
            const bool final_row = remaining == 0 && row.from_trade_repl && row.trade_repl_commit_sequence > 0 &&
                                   row.trade_repl_commit_sequence != UINT64_MAX &&
                                   (row.public_action == 0 || row.public_action == 2);
            if ((!final_row || row.trade_repl_commit_sequence <= trade_commit_sequence_) &&
                (order.cancel_requested || cancellations_pending(row.isin_id)))
                continue;
            if (final_row && row.sess_id == order.sess_id)
                confirm_cancel(order, id, row.sess_id, row.trade_repl_commit_sequence);
        }
        if (row.sess_id == order.sess_id && order.order_id != id && order.order_ids.contains(id))
            continue;
        observed_session = std::max(observed_session, row.sess_id);
        const bool relisted = row.id_ord1 > 0 && row.sess_id > order.sess_id && order.order_ids.contains(row.id_ord1);
        if (relisted) {
            // A documented next-session identity supersedes any old-session
            // replacement. Its late reply must never roll this identity back.
            const auto old_move = [&](const Command& command) {
                return command.key == key && command.encoded.command_kind == Kind::MoveOrder;
            };
            std::erase_if(adds_, old_move);
            std::erase_if(pending_, [&](const auto& entry) { return old_move(entry.second); });
            move_reservations_.erase(key);
        }
        const auto before = order_json(key, order);
        const auto action = row.from_trade_repl ? row.public_action : row.private_action;
        if (order.add_unconfirmed && row.from_trade_repl && row.trade_repl_commit_sequence > 0 &&
            row.trade_repl_commit_sequence != UINT64_MAX && (action == 1 || action == 2))
            // A decreased live balance or fill row proves risk, not a credited
            // execution. Only actual user_deal can release this hold.
            order.replicated_execution_floor =
                std::max(order.replicated_execution_floor,
                         std::max<std::int64_t>(0, order.request.quantity - std::max<std::int64_t>(0, remaining)));
        const bool replacing_current_id = order.order_id == id && has_outstanding_command(key, Kind::MoveOrder);
        const bool unresolved_replacement =
            order.order_id == id && order.state == OrderState::Unknown && move_reservations_.contains(key);
        const bool posted_move = std::any_of(pending_.begin(), pending_.end(), [&](const auto& item) {
            return item.second.key == key && item.second.encoded.command_kind == Kind::MoveOrder &&
                   !item.second.acknowledged;
        });
        order.sess_id = row.sess_id;
        order.order_id = id;
        order.confirmed_by_replication = true;
        order.snapshot_missing = false;
        order.order_ids.insert(id);
        order_index_[id] = key;
        // An absent ancestor remains provisional until an exact179 proves it.
        // Never replace an ID already owned by another logical order.
        if (key.starts_with("recovered:") && row.id_ord1 > 0 && row.id_ord1 != id &&
            !order_index_.contains(row.id_ord1) && !terminal_links_.contains(row.id_ord1) &&
            has_uncertain_submission(row.sess_id - 1, row.isin_id, static_cast<tr::Plaza2TradeSide>(row.dir))) {
            order.order_ids.insert(row.id_ord1);
            order_index_.emplace(row.id_ord1, key);
        }
        if (!config_.login_from.empty() && row.login_from == config_.login_from && row.ext_id >= config_.ext_id_begin &&
            row.ext_id <= config_.ext_id_end)
            config_.next_ext_id = std::max(config_.next_ext_id, row.ext_id + 1);
        order.remaining = std::max<std::int64_t>(0, remaining);
        if (unresolved_replacement)
            order.state = OrderState::Unknown; // Old-ID deletion does not prove the replacement absent.
        else if (replacing_current_id && (remaining > 0 || posted_move))
            order.state = OrderState::PendingReplace;
        else if (remaining <= 0)
            order.state = action == 2 ? OrderState::Filled : OrderState::Cancelled;
        else if (order.operator_action_required)
            order.state = OrderState::Unknown;
        else if (order.cancel_requested)
            order.state = OrderState::PendingCancel;
        else
            order.state = order.executed > 0 ? OrderState::PartFilled : OrderState::Working;
        if (before != order_json(key, order))
            changed(key);
        else
            refresh_exposure(key);
        if (row.from_trade_repl && row.trade_repl_commit_sequence != UINT64_MAX)
            if (const auto bulk = bulk_cancellations_.find(row.isin_id);
                bulk != bulk_cancellations_.end() && !bulk->second.awaiting_reply &&
                row.trade_repl_commit_sequence > bulk->second.after_commit_sequence)
                bulk->second.post_reply_orders.emplace(row.sess_id, id);
        if (order.cancel_requested && !terminal(order.state))
            enqueue_cancel(order, relisted);
    }
    std::vector<plaza2::private_state::OwnOrderSnapshot> replacements;
    for (const auto& [uid, command] : pending_)
        if (command.encoded.command_kind == Kind::MoveOrder && !command.acknowledged &&
            command.deadline == Clock::time_point::max()) {
            const auto& order = orders_.at(command.key);
            if (order.state != OrderState::Unknown || order.remaining != 0 || order.operator_action_required)
                continue;
            for (const auto& [identity, row] : deferred_orders_)
                if (row.prevorder_id == command.target_order_id && row.ext_id == order.ext_id &&
                    row.client_code == account && row.sess_id == order.sess_id &&
                    row.isin_id == order.request.isin_id && row.dir == static_cast<std::int8_t>(order.request.side))
                    replacements.push_back(row);
        }
    if (!replacements.empty())
        observe_orders(replacements);
    replay_deferred_trades();
    std::uint64_t sequence{};
    for (const auto& row : rows)
        if (row.from_trade_repl)
            if (!single_post() || row.trade_repl_commit_sequence != UINT64_MAX)
                sequence = std::max(sequence, row.trade_repl_commit_sequence);
    observe_trade_commit(sequence);
    advance_session(observed_session);
    prune_terminal();
}
void OrderManager::observe_trade_commit(std::uint64_t sequence) {
    if (single_post() && sequence == UINT64_MAX)
        return;
    trade_commit_sequence_ = std::max(trade_commit_sequence_, sequence);
    std::vector<std::int32_t> reconciled;
    for (auto& [isin, bulk] : bulk_cancellations_) {
        if (bulk.awaiting_reply || sequence <= bulk.after_commit_sequence)
            continue;
        bool surviving{}, proved = true;
        for (const auto& [key, order] : orders_)
            if (order.request.isin_id == isin && !terminal(order.state)) {
                surviving = true;
                proved &= order.order_id > 0 && bulk.post_reply_orders.contains({order.sess_id, order.order_id});
            }
        if (!surviving) {
            reconciled.push_back(isin);
            continue;
        }
        if (!bulk.fallbacks_enabled && proved) {
            bulk.fallbacks_enabled = true;
            // An acknowledged bulk intent covers the survivors until their own
            // later TRADE rows prove that the bulk did not close them. Retire
            // that intent before queuing the first per-ID protective cancels.
            if (single_post())
                std::erase_if(pending_, [&](const auto& pair) {
                    const auto& cmd = pair.second;
                    return cmd.acknowledged && is_bulk_cancel(cmd) && cmd.encoded.isin_id == isin;
                });
            // Exact scoped working rows permit per-ID cancels only. Keep the
            // entry gate until all logical orders have terminal native proof.
            for (auto& [key, order] : orders_)
                if (order.request.isin_id == isin && !terminal(order.state)) {
                    order.cancel_requested = true;
                    enqueue_cancel(order, true);
                }
        }
    }
    for (const auto isin : reconciled) {
        bulk_cancellations_.erase(isin);
        std::erase_if(pending_, [&](const auto& entry) {
            return is_bulk_cancel(entry.second) && entry.second.encoded.isin_id == isin;
        });
    }
    resolve_unresolved_cancels();
}
void OrderManager::replay_deferred_trades() {
    if (deferred_trades_.empty())
        return;
    std::vector<plaza2::private_state::OwnTradeSnapshot> deferred;
    for (const auto& [key, trade] : deferred_trades_)
        deferred.push_back(trade);
    observe_trades(deferred);
}
void OrderManager::observe_trades(std::span<const plaza2::private_state::OwnTradeSnapshot> rows) {
    for (const auto& row : rows) {
        if (row.multileg || row.amount <= 0)
            continue;
        bool owned_unmatched{};
        for (const bool buy : {true, false}) {
            const auto code = buy ? row.code_buy : row.code_sell;
            const auto id =
                buy ? (row.private_order_id_buy > 0 ? row.private_order_id_buy : row.public_order_id_buy)
                    : (row.private_order_id_sell > 0 ? row.private_order_id_sell : row.public_order_id_sell);
            if (code != config_.broker_code + config_.client_code)
                continue;
            const DealKey deal_key{row.id_deal, row.sess_id, buy};
            auto [deal, first] = deals_.try_emplace(deal_key, DealRecord{.isin_id = row.isin_id,
                                                                         .trade_lifenum = row.trade_lifenum,
                                                                         .repl_rev = row.repl_rev,
                                                                         .amount = row.amount});
            const bool conflict = deal->second.isin_id != row.isin_id || deal->second.amount != row.amount;
            if (conflict && !deal->second.conflicted) {
                deal->second.conflicted = true;
                emit("trade_source_conflict", "{\"deal_id\":" + std::to_string(row.id_deal) +
                                                  ",\"session\":" + std::to_string(row.sess_id) + "}");
            }
            reserve_position_fill(deal_key, deal->second, row, first);
            if (deal->second.conflicted) {
                const auto owner = order_index_.find(id);
                if (owner != order_index_.end()) {
                    auto& order = orders_.at(owner->second);
                    discard_recovery_cancel(order);
                    if (!order.operator_action_required) {
                        order.state = OrderState::Unknown;
                        order.operator_action_required = true;
                        order.last_error = "contradictory own trade quantity or instrument";
                        changed(owner->second);
                    }
                }
                owned_unmatched = true;
                continue;
            }
            if (deal->second.credited)
                continue;
            const auto index = order_index_.find(id);
            if (id <= 0 || index == order_index_.end()) {
                owned_unmatched = true;
                continue;
            }
            auto& order = orders_.at(index->second);
            if (row.isin_id != order.request.isin_id || buy != (order.request.side == tr::Plaza2TradeSide::Buy))
                continue;
            if (order.executed > INT64_MAX - row.amount || filled_by_id_[id] > INT64_MAX - row.amount)
                throw std::overflow_error("own trade quantity overflow");
            order.executed += row.amount;
            filled_by_id_[id] += row.amount;
            if (!order.confirmed_by_replication)
                order.remaining = std::max<std::int64_t>(0, std::int64_t(order.request.quantity) - order.executed);
            if (order.state == OrderState::Working)
                order.state = OrderState::PartFilled;
            emit("trade", "{\"client_order_id\":" + json_string(index->second) + ",\"order_id\":" + std::to_string(id) +
                              ",\"deal_id\":" + std::to_string(row.id_deal) + ",\"quantity\":" +
                              std::to_string(row.amount) + ",\"price\":" + json_string(row.price) + "}");
            changed(index->second);
            deal->second.credited = true;
        }
        if (owned_unmatched)
            deferred_trades_[{row.sess_id, row.id_deal}] = row;
        else
            deferred_trades_.erase({row.sess_id, row.id_deal});
    }
}
bool OrderManager::restart_safe() const noexcept {
    if (cancel_incident_ || !pending_.empty() || queued() || cancellations_pending() || operator_action_required() ||
        uncredited_executions_pending() || !move_reservations_.empty())
        return false;
    return std::all_of(orders_.begin(), orders_.end(),
                       [](const auto& entry) { return terminal(entry.second.state) && !entry.second.add_unconfirmed; });
}
bool OrderManager::covers(const Command& command, const ManagedOrder& order) const {
    if (command.encoded.isin_id != order.request.isin_id)
        return false;
    if (is_bulk_cancel(command))
        return true;
    if (command.encoded.command_kind == Kind::DelOrder)
        return command.target_order_id == order.order_id && command.submitted_session == order.sess_id;
    return command.encoded.command_kind == Kind::DelUserOrders &&
           (command.key == order.request.client_order_id ||
            (command.cancel_ext_id > 0 && command.cancel_ext_id == order.ext_id));
}
bool OrderManager::covered_by_unresolved(const std::string& key, std::int32_t isin) const {
    const auto& order = orders_.at(key);
    return std::any_of(unresolved_cancels_.begin(), unresolved_cancels_.end(), [&](const auto& item) {
        return item.second.isin_id == isin && covers(item.second.command, order);
    });
}
bool OrderManager::cancel_outstanding(const std::string& key) const {
    const auto& order = orders_.at(key);
    const auto cancel_for = [&](const Command& command) { return covers(command, order); };
    return std::any_of(cancels_.begin(), cancels_.end(), cancel_for) ||
           std::any_of(pending_.begin(), pending_.end(), [&](const auto& entry) { return cancel_for(entry.second); });
}
void OrderManager::cancel_history_gap() {
    if (!single_post())
        return;
    for (auto& [intent, item] : unresolved_cancels_)
        item.command.history_lost = true;
    std::vector<Command> uncertain;
    for (auto it = pending_.begin(); it != pending_.end();) {
        if (it->second.intent_id) {
            it->second.history_lost = true;
            uncertain.push_back(std::move(it->second));
            it = pending_.erase(it);
        } else
            ++it;
    }
    for (auto& command : uncertain)
        unresolve_cancel(std::move(command), "private_history_gap");
}
void OrderManager::confirm_cancel(const ManagedOrder& order, std::int64_t target, std::int32_t session,
                                  std::uint64_t sequence) {
    // Match old-ID deletions even if a Move has already changed the logical order.
    const auto matches = [&](const Command& cmd) {
        if (!cmd.intent_id || cmd.history_lost || is_bulk_cancel(cmd) || sequence <= cmd.submitted_trade_sequence ||
            cmd.encoded.isin_id != order.request.isin_id || cmd.submitted_session != session)
            return false;
        if (cmd.target_order_id > 0)
            return cmd.target_order_id == target;
        return cmd.key == order.request.client_order_id && !order.ext_id_conflict &&
               cmd.cancel_ext_id == order.ext_id && (order.order_id == target || !order.order_id);
    };
    std::erase_if(pending_, [&](const auto& pair) {
        if (!matches(pair.second))
            return false;
        remember_completed_cancel(pair.second);
        return true;
    });
    std::vector<std::uint64_t> resolved;
    for (const auto& [intent, item] : unresolved_cancels_)
        if (matches(item.command))
            resolved.push_back(intent);
    for (auto intent : resolved)
        resolve_cancel(intent);
}
bool OrderManager::correlate_unresolved(std::uint32_t id, const tr::Plaza2TradeDecodedReply& reply,
                                        std::uint64_t sequence) {
    for (auto& [intent, item] : unresolved_cancels_) {
        auto& command = item.command;
        if (command.user_id != id)
            continue;
        const auto expected = command.encoded.command_kind == Kind::DelOrder ? 177 : 186;
        const bool accepted = reply.msgid == expected && reply.code == 0;
        emit(accepted ? "late_reply" : "late_reply_mismatch",
             "{\"intent_id\":" + std::to_string(intent) + ",\"user_id\":" + std::to_string(id) +
                 ",\"msgid\":" + std::to_string(reply.msgid) +
                 ",\"completed_by_replication\":false,\"acknowledged\":" + (accepted ? "true}" : "false}"));
        // A contradictory success after a definite refusal is not an approval.
        if (accepted && !command.acknowledged && item.reason == "no_reply") {
            command.acknowledged = true;
            item.after_commit_sequence = std::max(trade_commit_sequence_, sequence);
        }
        return true;
    }
    return false;
}
void OrderManager::unresolve_cancel(Command command, std::string reason) {
    const auto found = orders_.find(command.key);
    const auto isin = command.encoded.isin_id.value_or(found != orders_.end() ? found->second.request.isin_id : 0);
    const bool bulk = is_bulk_cancel(command);
    latch_cancel_incident();
    if (bulk) {
        // Never start survivor fallbacks after the reconciliation deadline.
        bulk_cancellations_[isin].awaiting_reply = true;
    }
    const auto message = "UNRESOLVED cancel (" + reason + "); no repost under single-post cancel policy";
    std::vector<std::string> covered;
    for (const auto& [key, order] : orders_)
        if (!terminal(order.state) && covers(command, order))
            covered.push_back(key);
    for (const auto& key : covered) {
        auto& order = orders_.at(key);
        order.operator_action_required = true;
        order.last_error = message;
        changed(key);
    }
    emit("unresolved_cancel",
         "{\"intent_id\":" + std::to_string(command.intent_id) + ",\"user_id\":" + std::to_string(command.user_id) +
             ",\"client_order_id\":" + json_string(command.key) + ",\"target_order_id\":" +
             std::to_string(command.target_order_id) + ",\"isin_id\":" + std::to_string(isin) +
             ",\"bulk\":" + (bulk ? "true" : "false") + ",\"reason\":" + json_string(reason) +
             ",\"covered_orders\":" + std::to_string(covered.size()) + ",\"operator_action_required\":true}");
    const auto intent = command.intent_id;
    unresolved_cancels_[intent] =
        UnresolvedCancel{.command = std::move(command),
                         .isin_id = isin,
                         .reason = std::move(reason),
                         .since_utc_seconds = utc_now_,
                         .after_commit_sequence =
                             bulk ? std::max(trade_commit_sequence_, bulk_cancellations_.at(isin).after_commit_sequence)
                                  : trade_commit_sequence_};
    if (cancel_frozen_.insert(isin).second)
        emit("cancel_freeze", "{\"isin_id\":" + std::to_string(isin) + "}");
}
void OrderManager::resolve_unresolved_cancels() {
    std::vector<std::uint64_t> resolved;
    for (const auto& [intent, item] : unresolved_cancels_) {
        const auto& command = item.command;
        if (!is_bulk_cancel(command) || !command.acknowledged || command.history_lost ||
            trade_commit_sequence_ <= item.after_commit_sequence)
            continue;
        if (std::none_of(orders_.begin(), orders_.end(), [&](const auto& entry) {
                const auto& o = entry.second;
                return o.request.isin_id == item.isin_id && (!terminal(o.state) || o.add_unconfirmed ||
                                                             has_outstanding_command(entry.first, Kind::MoveOrder));
            }))
            resolved.push_back(intent);
    }
    for (auto intent : resolved)
        resolve_cancel(intent);
}
void OrderManager::resolve_cancel(std::uint64_t intent) {
    const auto item = unresolved_cancels_.find(intent);
    const auto isin = item->second.isin_id;
    if (is_bulk_cancel(item->second.command))
        bulk_cancellations_.erase(isin);
    emit("unresolved_cancel_resolved", "{\"intent_id\":" + std::to_string(intent) +
                                           ",\"client_order_id\":" + json_string(item->second.command.key) +
                                           ",\"isin_id\":" + std::to_string(isin) + "}");
    unresolved_cancels_.erase(item);
    if (std::none_of(unresolved_cancels_.begin(), unresolved_cancels_.end(),
                     [&](const auto& other) { return other.second.isin_id == isin; }) &&
        cancel_frozen_.erase(isin))
        emit("cancel_freeze_lifted", "{\"isin_id\":" + std::to_string(isin) + "}");
}
std::vector<UnresolvedCancelSnapshot> OrderManager::unresolved_cancels(std::int32_t isin) const {
    std::vector<UnresolvedCancelSnapshot> result;
    for (const auto& [intent, item] : unresolved_cancels_)
        if (!isin || item.isin_id == isin)
            result.push_back({.intent_id = intent,
                              .client_order_id = item.command.key,
                              .reason = item.reason,
                              .target_order_id = item.command.target_order_id,
                              .since_utc_seconds = item.since_utc_seconds,
                              .isin_id = item.isin_id,
                              .bulk = is_bulk_cancel(item.command)});
    return result;
}
bool OrderManager::cancellations_pending(std::int32_t isin) const noexcept {
    const auto matches = [&](const Command& command) {
        if (!isin || command.encoded.isin_id == isin)
            return true;
        const auto order = orders_.find(command.key);
        return order != orders_.end() ? order->second.request.isin_id == isin : command.encoded.isin_id == 0;
    };
    return (isin ? cancel_frozen_.contains(isin) : !cancel_frozen_.empty()) ||
           (isin ? bulk_cancellations_.contains(isin) : !bulk_cancellations_.empty()) ||
           std::any_of(cancels_.begin(), cancels_.end(), matches) ||
           std::any_of(pending_.begin(), pending_.end(), [&](const auto& entry) {
               const auto kind = entry.second.encoded.command_kind;
               return (kind == Kind::DelOrder || kind == Kind::DelUserOrders) && matches(entry.second);
           });
}
bool OrderManager::retire_closed_session_refusal(std::int32_t isin) {
    const auto bulk = bulk_cancellations_.find(isin);
    if (single_post() || !config_.sole_instance || bulk == bulk_cancellations_.end() ||
        !bulk->second.refused_session_closed || bulk->second.uncertain_exhausted || !adds_.empty() ||
        operator_action_required())
        return false;
    if (std::any_of(orders_.begin(), orders_.end(), [&](const auto& entry) {
            return entry.second.request.isin_id == isin && !terminal(entry.second.state);
        }))
        return false;
    const auto matches = [&](const Command& command) {
        const auto order = orders_.find(command.key);
        return command.encoded.isin_id == isin || (order != orders_.end() && order->second.request.isin_id == isin);
    };
    // Even a currently empty snapshot cannot retire an unresolved Add/Move or
    // an earlier uncertain cancellation. The one refused queued request is the
    // only intent released by this proof; code-0 acceptance keeps its gate.
    if (std::any_of(pending_.begin(), pending_.end(),
                    [&](const auto& entry) {
                        return matches(entry.second) || entry.second.encoded.command_kind == Kind::AddOrder ||
                               entry.second.encoded.command_kind == Kind::MoveOrder;
                    }) ||
        std::any_of(cancels_.begin(), cancels_.end(), [&](const auto& command) {
            return matches(command) &&
                   (!is_bulk_cancel(command) || !command.wait_for_trading || command.uncertain_outcomes != 0);
        }))
        return false;
    const auto removed = std::erase_if(cancels_, [&](const auto& command) { return matches(command); });
    if (removed == 0)
        return false;
    bulk_cancellations_.erase(bulk);
    emit("cancel_complete_snapshot_after_refusal",
         "{\"isin_id\":" + std::to_string(isin) + ",\"snapshot_confirmed\":true,\"flat\":true,\"acknowledged\":false}");
    return true;
}
void OrderManager::prove_absence(std::int64_t server_time, bool online) {
    if (!online)
        return;
    for (auto it = pending_.begin(); it != pending_.end();) {
        const auto current = it++;
        auto& [id, command] = *current;
        if (command.encoded.command_kind != Kind::MoveOrder || command.acknowledged ||
            command.deadline != Clock::time_point::max() || command.sent_utc_seconds <= 0 ||
            server_time <= command.sent_utc_seconds ||
            server_time - command.sent_utc_seconds <= config_.absence_margin.count())
            continue;
        auto& order = orders_.at(command.key);
        if (order.state != OrderState::Unknown || order.snapshot_missing || order.operator_action_required ||
            order.cancel_requested || !order.confirmed_by_replication || order.remaining <= 0 ||
            order.order_id != command.target_order_id || order.sess_id != command.submitted_session)
            continue;
        const bool linked = std::any_of(deferred_orders_.begin(), deferred_orders_.end(), [&](const auto& item) {
            const auto& row = item.second;
            return row.from_trade_repl && row.prevorder_id == command.target_order_id &&
                   row.sess_id == command.submitted_session && row.isin_id == order.request.isin_id &&
                   row.dir == static_cast<std::int8_t>(order.request.side) &&
                   row.client_code == config_.broker_code + config_.client_code;
        });
        if (linked)
            continue;
        move_reservations_.erase(command.key);
        order.state = settled_state(order);
        order.last_error = "Move not applied after committed TRADE watermark";
        emit("move_not_applied", "{\"client_order_id\":" + json_string(command.key) + ",\"user_id\":" +
                                     std::to_string(id) + ",\"order_id\":" + std::to_string(order.order_id) + "}");
        changed(command.key);
        pending_.erase(current);
    }
    for (auto it = unknown_orders_.begin(); it != unknown_orders_.end();) {
        const auto key = *it++;
        auto& order = orders_.at(key);
        if (order.snapshot_missing && order.sent_utc_seconds <= 0 && server_time > 0) {
            // A recovered row has no local submission clock. Its first known
            // committed watermark starts the same conservative safety margin.
            order.sent_utc_seconds = server_time;
        }
        if ((order.operator_action_required && !order.absence_reply) || order.sent_utc_seconds <= 0 ||
            server_time <= order.sent_utc_seconds ||
            server_time - order.sent_utc_seconds <= config_.absence_margin.count())
            continue;
        if ((order.order_id == 0 || order.snapshot_missing) && order.absence_reply) {
            order.state = OrderState::Cancelled;
            order.remaining = 0;
            order.last_error = "NotFound after TRADE watermark and DelUserOrders num_orders=0";
            changed(key);
        } else if (order.snapshot_missing) {
            // Missing history cannot prove a Move's replacement absent. Keep
            // its identity and reservation; never introduce a cancellation.
            if ((!config_.sole_instance && !order.instance_owned && !order.cancel_requested) ||
                has_outstanding_command(key, Kind::MoveOrder) || order.ext_id <= 0) {
                order.state = OrderState::Unknown;
                order.last_error = "missing reloaded order requires explicit identity reconciliation";
                order.operator_action_required = true;
                discard_recovery_cancel(order);
                changed(key);
            } else {
                const bool first_proof = order.state != OrderState::Unknown || !order.cancel_requested;
                order.state = OrderState::Unknown;
                order.cancel_requested = true;
                recovery_cancel(order);
                if (first_proof) {
                    order.last_error = "owned order missing after complete reload and committed TRADE safety margin";
                    changed(key);
                }
            }
        }
    }
    prune_terminal();
}
void OrderManager::reconcile_snapshot(std::span<const plaza2::private_state::OwnOrderSnapshot> rows,
                                      std::int64_t server_time) {
    std::unordered_set<std::string> present;
    const auto account = config_.broker_code + config_.client_code;
    for (const auto& row : rows) {
        if (row.multileg || row.identity_conflict || row.client_code != account ||
            (!row.from_trade_repl && !row.from_user_book))
            continue;
        const auto id = row.private_order_id > 0 ? row.private_order_id : row.public_order_id;
        const auto link = order_index_.find(id);
        if (link == order_index_.end())
            continue;
        const auto& order = orders_.at(link->second);
        if (order.order_id == id && order.sess_id == row.sess_id && order.request.isin_id == row.isin_id &&
            static_cast<std::int8_t>(order.request.side) == row.dir)
            present.insert(link->second);
    }
    for (auto& [key, order] : orders_) {
        if (terminal(order.state) || order.order_id <= 0)
            continue;
        if (present.contains(key)) {
            if (order.snapshot_missing) {
                order.snapshot_missing = false;
                refresh_exposure(key);
            }
            continue;
        }
        if (!order.snapshot_missing) {
            order.snapshot_missing = true;
            order.absence_reply = false;
            if (order.sent_utc_seconds <= 0 && server_time > 0)
                order.sent_utc_seconds = server_time;
            changed(key);
        }
    }
}
} // namespace moex::connector_host
