#include "moex/connector_host/full_order_log_dtc.hpp"
#include <cmath>
#include <algorithm>
#include <stdexcept>

namespace moex::connector_host::dtc {
DtcFullOrderLogSource::DtcFullOrderLogSource(const plaza2::cgate::Plaza2FullOrderLog& book, std::int32_t isin,
                                             DtcMarketDataSnapshot metadata, std::size_t max_changes)
    : book_(book), isin_(isin) {
    changes_.reserve(max_changes);
    for (auto* sides : {&published_, &scratch_})
        for (auto& side : *sides)
            side.reserve(max_changes / 2);
    update_metadata(std::move(metadata));
}
plaza2::cgate::Plaza2PublicDealsSnapshot DtcFullOrderLogSource::public_deals(std::uint64_t after_sequence) const {
    if (!public_deals_reader_ || !metadata_.refdata_metadata_current || metadata_.session_id <= 0)
        return {};
    return public_deals_reader_(after_sequence, metadata_.session_id);
}
void DtcFullOrderLogSource::update_metadata(DtcMarketDataSnapshot metadata) {
    if (definition_revision_ == UINT64_MAX)
        throw std::overflow_error("FullOrderLog DTC definition revision exhausted");
    metadata.levels.clear();
    metadata.definition_revision = ++definition_revision_;
    metadata.isin_id = isin_;
    metadata.full_order_log = true;
    metadata.order_entry_allowed = false;
    if (metadata.full_order_log_definition_identity && metadata_.full_order_log_definition_identity &&
        *metadata.full_order_log_definition_identity == *metadata_.full_order_log_definition_identity)
        metadata.full_order_log_definition_identity = metadata_.full_order_log_definition_identity;
    metadata_ = std::move(metadata);
}
void DtcFullOrderLogSource::load_top(bool bid, std::vector<Level>& into) const {
    into.clear();
    const auto& levels = book_.levels(isin_, bid);
    const auto append = [&](auto begin, auto end) {
        for (; begin != end && into.size() < depth_; ++begin)
            into.emplace_back(*begin);
    };
    if (bid)
        append(levels.rbegin(), levels.rend());
    else
        append(levels.begin(), levels.end());
}
void DtcFullOrderLogSource::configure_depth_limit(std::size_t depth) {
    if (!depth || depth > published_[0].capacity())
        throw std::invalid_argument("FullOrderLog DTC depth exceeds capacity");
    depth_ = depth;
    configured_ = true;
    changes_.clear();
    load_top(true, published_[0]);
    load_top(false, published_[1]);
    published_key_ = {book_.epoch(), book_.revision(isin_)};
    wire_prices_valid_ = true;
}
void DtcFullOrderLogSource::committed() {
    changes_.clear();
    const auto key = std::pair{book_.epoch(), book_.revision(isin_)};
    if (!configured_ || published_key_ == key)
        return;
    wire_prices_valid_ = true;
    const auto wire = [](std::int64_t price) { return static_cast<float>(static_cast<double>(price) / 100000.0); };
    for (unsigned side = 0; side < 2; ++side) {
        load_top(side == 0, scratch_[side]);
        auto& before = published_[side];
        const auto& after = scratch_[side];
        for (std::size_t i = 0; i < std::max(before.size(), after.size()); ++i) {
            if (i < after.size()) {
                wire_prices_valid_ &= std::isfinite(wire(after[i].first)) &&
                                      (!i || (side == 0 ? wire(after[i - 1].first) > wire(after[i].first)
                                                        : wire(after[i - 1].first) < wire(after[i].first)));
                if (i < before.size() && before[i] == after[i])
                    continue;
            }
            const auto level = i < after.size() ? after[i] : Level{before[i].first, 0};
            changes_.push_back({.price_scaled = level.first,
                                .volume = level.second,
                                .side = side == 0 ? DtcDepthSide::Bid : DtcDepthSide::Ask,
                                .exchange_moment_ns = book_.exchange_moment_ns(isin_),
                                .depth_level = static_cast<std::uint32_t>(i + 1)});
        }
        before.swap(scratch_[side]);
    }
    published_key_ = key;
}
DtcMarketDataSnapshot DtcFullOrderLogSource::status_snapshot() const {
    return *status_snapshot_view();
}
const DtcMarketDataSnapshot* DtcFullOrderLogSource::status_snapshot_view() const {
    auto& out = metadata_;
    out.stream_epoch = out.market_data_authority_epoch = book_.epoch();
    out.source_snapshot_version = out.snapshot_watermark = book_.revision(isin_);
    out.committed_at = book_.committed_at();
    out.exchange_moment_ns = book_.exchange_moment_ns(isin_);
    out.crossed_book = book_.crossed(isin_);
    out.empty_book = book_.levels(isin_, true).empty() && book_.levels(isin_, false).empty();
    out.source_online = out.aggr_online = out.snapshot_complete = book_.valid();
    out.book_snapshot_current = book_.valid() && !out.crossed_book;
    bool display_authority =
        out.transport_active && out.refdata_metadata_current && book_.valid() && wire_prices_valid_;
    // Kairos subscribes to prints when depth authority first becomes displayable.
    // For a combined feed, wait for the committed DEALS generation as well.
    if (display_authority && public_deals_reader_) {
        const auto deals = public_deals(UINT64_MAX);
        display_authority = deals.valid && deals.online && deals.lifenum && deals.stream_epoch;
    }
    out.crossed_only = display_authority && out.crossed_book;
    out.market_data_display_allowed = display_authority && !out.crossed_book;
    out.source_consistent = out.target_authoritative = out.valid = out.market_data_display_allowed;
    out.source_snapshot_hash = 0;
    out.session_ready_witness_kind = SessionReadyWitnessKind::None;
    return &out;
}
DtcMarketDataSnapshot DtcFullOrderLogSource::snapshot() const {
    auto out = *status_snapshot_view();
    for (const bool bid : {true, false}) {
        std::vector<Level> rows;
        load_top(bid, rows);
        for (const auto& [price, quantity] : rows)
            out.levels.push_back({.price_scaled = price,
                                  .volume = quantity,
                                  .side = bid ? DtcDepthSide::Bid : DtcDepthSide::Ask,
                                  .exchange_moment_ns = out.exchange_moment_ns});
    }
    out.snapshot_level_count = out.levels.size();
    return out;
}
} // namespace moex::connector_host::dtc
