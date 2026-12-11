#pragma once

#include <algorithm>
#include <cstdint>
#include <optional>
#include <vector>

namespace moex::twime_trade {

// Gaps between successive heartbeats, as seen by a loop that polls a heartbeat counter. Each gap is measured
// between the polls that first saw consecutive counter changes, so it is accurate to about one poll period.
class TwimeHeartbeatGaps {
  public:
    // Call on every poll with the poll's time and the counter's current value.
    void observe(std::uint64_t now_ms, std::uint64_t counter) {
        if (!last_counter_.has_value()) {
            last_counter_ = counter;
            return;
        }
        if (counter == *last_counter_) {
            return;
        }
        // Several heartbeats seen in one poll count as one gap: the loop cannot tell them apart.
        if (last_change_ms_.has_value()) {
            gaps_ms_.push_back(now_ms - *last_change_ms_);
        }
        last_change_ms_ = now_ms;
        last_counter_ = counter;
    }

    [[nodiscard]] std::size_t count() const noexcept {
        return gaps_ms_.size();
    }
    [[nodiscard]] std::uint64_t max_ms() const noexcept {
        return gaps_ms_.empty() ? 0 : *std::max_element(gaps_ms_.begin(), gaps_ms_.end());
    }
    // The smallest gap that at least the given share (0..1) of gaps do not exceed.
    [[nodiscard]] std::uint64_t percentile_ms(double share) const {
        if (gaps_ms_.empty()) {
            return 0;
        }
        auto sorted = gaps_ms_;
        std::sort(sorted.begin(), sorted.end());
        const auto rank = static_cast<std::size_t>(share * static_cast<double>(sorted.size() - 1) + 0.5);
        return sorted[std::min(rank, sorted.size() - 1)];
    }
    [[nodiscard]] std::size_t count_above(std::uint64_t limit_ms) const noexcept {
        return static_cast<std::size_t>(
            std::count_if(gaps_ms_.begin(), gaps_ms_.end(), [limit_ms](std::uint64_t gap) { return gap > limit_ms; }));
    }

  private:
    std::optional<std::uint64_t> last_counter_;
    std::optional<std::uint64_t> last_change_ms_;
    std::vector<std::uint64_t> gaps_ms_;
};

} // namespace moex::twime_trade
