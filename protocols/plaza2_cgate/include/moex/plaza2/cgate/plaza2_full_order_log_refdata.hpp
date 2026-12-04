#pragma once

#include "moex/plaza2/cgate/plaza2_private_state.hpp"
#include <cstddef>
#include <cstdint>
#include <optional>
#include <memory>
#include <map>
#include <limits>
#include <tuple>
#include <string>
#include <string_view>
#include <vector>

namespace moex::plaza2::cgate {

inline constexpr std::string_view kFullOrderLogRefdataFilename = "refdata.tsv";
inline constexpr std::size_t kFullOrderLogRefdataMaxBytes = 4 << 20;
inline constexpr std::string_view kFullOrderLogRefdataHeaderV1 =
    "MOEXFOL_REFDATA_V1\n"
    "effective_after_sequence\teffective_utc_ns\teffective_monotonic_ns\tisin_id\tavailable\t"
    "isin\tshort_code\tmin_step\tdecimals\tsess_id\tinstrument_table_code\tinstrument_repl_rev\t"
    "instrument_lifenum\tsession_repl_rev\tsession_lifenum\n";
inline constexpr std::string_view kFullOrderLogRefdataHeaderV2 =
    "MOEXFOL_REFDATA_V2\n"
    "effective_after_sequence\teffective_utc_ns\teffective_monotonic_ns\tisin_id\tavailable\t"
    "isin\tshort_code\tmin_step\tdecimals\tsess_id\tinstrument_table_code\tinstrument_repl_rev\t"
    "instrument_lifenum\tsession_repl_rev\tsession_lifenum\tfull_terms_hex\n";

inline constexpr std::string_view kFullOrderLogRefdataHeader =
    "MOEXFOL_REFDATA_V3\n"
    "effective_after_sequence\teffective_utc_ns\teffective_monotonic_ns\tisin_id\tavailable\t"
    "isin\tshort_code\tmin_step\tdecimals\tsess_id\tinstrument_table_code\tinstrument_repl_rev\t"
    "instrument_lifenum\tsession_repl_rev\tsession_lifenum\tfull_terms_hex\tfut_instruments_hex\t"
    "fut_instruments_fixed_sha256\tfut_sess_contents_hex\tfut_sess_contents_fixed_sha256\trow_kind\n";

struct Plaza2ListenerEvent;
struct FullOrderLogNativeColumn {
    std::string name, type, raw_hex;
    bool is_null{};
};
struct FullOrderLogNativeRow {
    std::string table, fixed_sha256, layout_sha256;
    bool terms_proven{};
    std::vector<FullOrderLogNativeColumn> columns; // sorted by name
    std::int64_t isin_id{}, repl_rev{}, repl_id{}, repl_act{}, sess_id{};
};
using FullOrderLogNativeRowPtr = std::shared_ptr<const FullOrderLogNativeRow>;

[[nodiscard]] bool full_order_log_clearing_republish(const FullOrderLogNativeRow& before,
                                                     const FullOrderLogNativeRow& after);

// Key by both physical identity and current natural key. A sparse replAct row
// names a physical row; an old ID cannot retire a replacement under the same ISIN.
class FullOrderLogNativeRows {
  public:
    FullOrderLogNativeRowPtr owner(generated::TableCode table, std::int64_t repl_id) const;
    FullOrderLogNativeRowPtr current(std::int64_t isin, generated::TableCode table, std::int32_t session) const;
    void erase(generated::TableCode table, std::int64_t repl_id);
    void apply(generated::TableCode table, FullOrderLogNativeRowPtr row);

  private:
    std::map<std::pair<generated::TableCode, std::int64_t>, FullOrderLogNativeRowPtr> physical_;
    std::map<std::tuple<std::int64_t, generated::TableCode, std::int64_t>, FullOrderLogNativeRowPtr> natural_;
};

// Copy the negotiated columns inside the callback, only for selected instruments.
[[nodiscard]] FullOrderLogNativeRowPtr full_order_log_native_row(const Plaza2ListenerEvent& event,
                                                                 std::span<const std::int64_t> selected,
                                                                 const FullOrderLogNativeRows* owners = nullptr,
                                                                 std::int64_t* displaced = nullptr);
[[nodiscard]] std::string encode_full_order_log_native_row(const FullOrderLogNativeRow& row);
[[nodiscard]] FullOrderLogNativeRowPtr
decode_full_order_log_native_row(std::string_view table, std::string_view columns, std::string_view digest);

// Complete projected public terms, shared by the FOL DTC identity check and
// capture. Missing terms stay explicit; V1 captures never acquire this proof.
struct FullOrderLogDefinitionIdentity {
    std::optional<private_state::InstrumentSnapshot> instrument;
    std::optional<private_state::TradingSessionSnapshot> session;
    std::uint64_t session_status_lifenum{}, instrument_status_lifenum{};
    std::int8_t matching_id{};
    bool complete{};

    std::string future_instruments_fixed_sha256, future_sess_contents_fixed_sha256;
    FullOrderLogNativeRowPtr future_instruments_row, future_sess_contents_row;

    bool operator==(const FullOrderLogDefinitionIdentity& other) const {
        const auto values = [](const auto& v) {
            return std::tie(v.instrument, v.session, v.session_status_lifenum, v.instrument_status_lifenum,
                            v.matching_id, v.complete, v.future_instruments_fixed_sha256,
                            v.future_sess_contents_fixed_sha256);
        };
        return values(*this) == values(other);
    }
};

[[nodiscard]] std::string full_order_log_changed_columns(const FullOrderLogDefinitionIdentity& before,
                                                         const FullOrderLogDefinitionIdentity& after);

struct FullOrderLogRefdataValue {
    std::int32_t isin_id{};
    bool available{};
    std::string isin, short_code, min_step;
    std::optional<std::int32_t> decimals;
    std::int32_t sess_id{};
    private_state::SourceRowProvenance instrument_source, session_source;
    private_state::SourceRowProvenance future_instruments_source, future_sess_contents_source, future_vcb_source;
    FullOrderLogDefinitionIdentity definition_identity;

    bool operator==(const FullOrderLogRefdataValue&) const = default;
};

struct FullOrderLogRefdataRow : FullOrderLogRefdataValue {
    // Owner observation of committed metadata, in both local clock domains.
    // These are availability timestamps, not an inferred exchange effective time.
    std::uint64_t effective_after_sequence{}, effective_utc_ns{}, effective_monotonic_ns{};
};

[[nodiscard]] std::string serialize_full_order_log_refdata_row(const FullOrderLogRefdataRow& row);
[[nodiscard]] std::vector<FullOrderLogRefdataRow>
parse_full_order_log_refdata(std::string_view contents, std::span<const std::int32_t> selected = {},
                             std::uint64_t end_sequence = std::numeric_limits<std::uint64_t>::max());

} // namespace moex::plaza2::cgate
