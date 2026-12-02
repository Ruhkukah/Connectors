#pragma once

#include "moex/plaza2/cgate/plaza2_projection_types.hpp"

#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace moex::plaza2::private_state {

enum class InstrumentKind : std::uint8_t {
    kUnknown = 0,
    kFuture = 1,
    kOption = 2,
    kMultileg = 3,
};

enum class PositionScope : std::uint8_t {
    kClient = 0,
    kSettlementAccount = 1,
};

struct ConnectorHealthSnapshot {
    bool open{false};
    bool closed{false};
    bool snapshot_active{false};
    bool online{false};
    bool transaction_open{false};
    std::uint64_t commit_count{0};
    std::uint64_t callback_error_count{0};
};

struct ResumeMarkersSnapshot {
    bool has_lifenum{false};
    std::uint64_t last_lifenum{0};
    std::string last_replstate;
};

struct StreamHealthSnapshot {
    generated::StreamCode stream_code{projection::kNoStreamCode};
    std::string stream_name;
    bool online{false};
    bool snapshot_complete{false};
    std::uint64_t clear_deleted_count{0};
    std::uint64_t committed_row_count{0};
    std::uint64_t last_commit_sequence{0};
    bool has_publication_state{false};
    std::int32_t publication_state{0};
    std::int64_t last_trades_rev{0};
    std::int64_t last_trades_lifenum{0};
    std::int64_t last_server_time{0};
    std::int64_t last_info_moment{0};
    std::int64_t last_event_id{0};
    std::int32_t last_event_type{0};
    std::string last_message;
    // INSTRUMENTSTATE.instrument_state has no sess_id. Its current trading
    // day is established by a committed sys_events row from the same stream.
    std::int32_t instrument_status_session_id{0};
    std::uint64_t instrument_status_session_epoch{1};
    std::int64_t instrument_status_session_revision{0};
    // USERORDERBOOK periodic consistency is distinct from initial ONLINE.
    // It is established only by a committed regular info publication_state=1 row.
    bool periodic_snapshot_consistent{false};
};

// Exchange-native provenance for one committed source row.  repl_rev is
// meaningful only within lifenum; callers must retain both values when
// recording a readiness or execution-safety receipt.
struct SourceRowProvenance {
    generated::StreamCode stream_code{projection::kNoStreamCode};
    generated::TableCode table_code{projection::kNoTableCode};
    std::int64_t repl_rev{0};
    std::uint64_t lifenum{0};
    bool present{false};

    bool operator==(const SourceRowProvenance&) const = default;
};

// Exact scale-5 values for the negotiated futures session decimal fields.
struct SessionDecimal {
    std::int64_t units{0};
    static constexpr std::int64_t scale = 100000;
    bool operator==(const SessionDecimal&) const = default;
};
[[nodiscard]] std::optional<SessionDecimal> parse_session_decimal(std::string_view text) noexcept;

struct FuturePriceBounds {
    std::optional<SessionDecimal> lower;
    std::optional<SessionDecimal> upper;
    bool formula_confirmed{true};
    // Arithmetic validity only: never substitutes for transport/account/order gates.
    bool interval_valid{false};
    bool operator==(const FuturePriceBounds&) const = default;
};

struct FutureSessionTerms {
    std::int32_t isin_id{0};
    std::int32_t sess_id{0};
    std::optional<SessionDecimal> settlement_price;
    std::optional<SessionDecimal> raw_limit_up;
    std::optional<SessionDecimal> raw_limit_down;
    std::optional<SessionDecimal> min_step;
    std::optional<std::int64_t> lot_volume_units; // Exact d16.8 units per contract.
    std::int64_t repl_id{0};
    SourceRowProvenance source;
    FuturePriceBounds bounds;
    bool operator==(const FutureSessionTerms&) const = default;
};
[[nodiscard]] FuturePriceBounds evaluate_future_price_bounds(const FutureSessionTerms& terms) noexcept;

struct TradingSessionSnapshot {
    std::int32_t sess_id{0};
    std::int64_t begin{0};
    std::int64_t end{0};
    std::int32_t state{0};
    bool has_current_status{false};
    std::int32_t current_status{0};
    bool eve_on{false};
    std::int64_t eve_begin{0};
    std::int64_t eve_end{0};
    bool mon_on{false};
    std::int64_t mon_begin{0};
    std::int64_t mon_end{0};
    std::int64_t settl_sess_begin{0};
    std::int64_t clr_sess_begin{0};
    std::int64_t settl_price_calc_time{0};
    std::int64_t settl_sess_t1_begin{0};
    std::int64_t margin_call_fix_schedule{0};
    bool operator==(const TradingSessionSnapshot&) const = default;
};

struct InstrumentLegSnapshot {
    std::int32_t leg_isin_id{0};
    std::int32_t qty_ratio{0};
    std::int8_t leg_order_no{0};
    bool operator==(const InstrumentLegSnapshot&) const = default;
};

enum class FutureVcbJoinStatus : std::uint8_t {
    Missing = 0,
    Resolved = 1,
    Ambiguous = 2,
};

// Committed FORTS_REFDATA_REPL.fut_vcb row.  curr is the schema's c3
// "Quotation currency" and board_md is the schema's c4 "SECBOARD trading
// board ID from ASTS gateway".  Keep both raw strings; no board/economics
// conversion belongs in the private-state projector.
struct FutureVcbSnapshot {
    std::int64_t repl_id{0};
    std::int32_t base_contract_id{0};
    std::string base_contract_code;
    std::string currency;
    std::string board_md;
    SourceRowProvenance source;

    bool operator==(const FutureVcbSnapshot&) const = default;
};

struct InstrumentSnapshot {
    std::int32_t isin_id{0};
    std::int32_t sess_id{0};
    InstrumentKind kind{InstrumentKind::kUnknown};
    std::string isin;
    std::string short_isin;
    std::string name;
    std::string base_contract_code;
    // Derived only by an unambiguous committed fut_vcb join on
    // base_contract_code. Zero means the join did not prove an ID.
    std::int32_t base_contract_id{0};
    FutureVcbJoinStatus future_vcb_join_status{FutureVcbJoinStatus::Missing};
    std::string future_vcb_currency;
    std::string future_vcb_board_md;
    SourceRowProvenance future_vcb_provenance;
    // Provenance of the last committed full instrument-term row copied into
    // this merged view (fut_instruments or fut_sess_contents).
    SourceRowProvenance definition_source_provenance;
    std::int32_t fut_isin_id{0};
    std::int32_t option_series_id{0};
    std::int32_t inst_term{0};
    std::int32_t roundto{0};
    std::int32_t lot_volume{0};
    std::optional<std::int64_t> lot_volume_units; // Exact d16.8 units per contract.
    std::int32_t trade_mode_id{0};
    std::int32_t state{0};
    bool current_session_member{false};
    std::int32_t current_session_state{0};
    bool has_current_status{false};
    std::int32_t current_status{0};
    // The status row and committed INSTRUMENTSTATE.sys_events session belong
    // to the same epoch and match the current REFDATA membership.
    bool current_status_refdata_bound{false};
    std::uint64_t current_status_session_epoch{0};
    std::int32_t signs{0};
    bool put{false};
    // Raw REFDATA is_spread: this future participates in intermonth-spread
    // risk netting. It does not mean that the instrument itself is a spread.
    bool is_spread{false};
    std::string min_step;
    std::string step_price;
    // The locked reviewed schema defines step_price_curr as the value of the
    // minimum increment in currency (and equal to step_price for ruble
    // contracts). It is retained only when the authoritative REFDATA row
    // supplies step_price_curr; callers must not derive it.
    std::string step_price_curr;
    std::string settlement_price;
    std::string strike;
    std::int64_t last_trade_date{0};
    std::int64_t group_mask{0};
    std::int64_t trade_period_access{0};
    std::vector<InstrumentLegSnapshot> legs;
    // Coherent fut_sess_contents row; never populated from fut_instruments.
    std::optional<FutureSessionTerms> future_session_terms;
    bool operator==(const InstrumentSnapshot&) const = default;
};

// PLAZA II REFDATA defines signs 0x100 as a composite instrument and 0x10000
// as a calendar spread; trade modes 14/15 are calendar-spread markets.
// Keep spread legs eligible as outright futures regardless of raw is_spread.
[[nodiscard]] inline bool is_calendar_spread(const InstrumentSnapshot& instrument) noexcept {
    return (instrument.signs & 0x10000) != 0 || instrument.trade_mode_id == 14 || instrument.trade_mode_id == 15;
}

[[nodiscard]] inline bool is_multileg_instrument(const InstrumentSnapshot& instrument) noexcept {
    return (instrument.signs & 0x100) != 0 || is_calendar_spread(instrument) || !instrument.legs.empty();
}

[[nodiscard]] inline bool is_outright_future(const InstrumentSnapshot& instrument) noexcept {
    return instrument.kind == InstrumentKind::kFuture && !is_multileg_instrument(instrument);
}

struct MatchingMapSnapshot {
    std::int32_t base_contract_id{0};
    std::int8_t matching_id{0};
};

// Exchange-native REFDATA system message.  These rows are informational and
// must never be allowed to affect readiness when malformed or absent, but the
// complete committed payload is retained for operator/certification evidence.
struct SystemMessageSnapshot {
    std::int64_t repl_id{0};
    std::int64_t repl_rev{0};
    std::int8_t repl_act{0};
    std::int32_t msg_id{0};
    std::string lang_code;
    std::int32_t type_id{0};
    std::int64_t moment{0};
    std::string text;
    std::int8_t urgency{0};
    std::int8_t status{0};
    std::string message_body;
    SourceRowProvenance source;
    bool operator==(const SystemMessageSnapshot&) const = default;
};

enum class LimitParticipantKind : std::uint8_t { Unknown, BrokerageFirm, Client };
[[nodiscard]] LimitParticipantKind classify_limit_participant(std::string_view code) noexcept;

struct LimitSnapshot {
    LimitParticipantKind participant_kind{LimitParticipantKind::Unknown};
    std::int64_t repl_id{0};
    std::string account_code;
    bool limits_set{false};
    bool is_auto_update_limit{false};
    std::string money_free;
    std::string money_blocked;
    std::string vm_reserve;
    std::string fee;
    std::string money_old;
    std::string money_amount;
    std::string money_pledge_amount;
    std::string actual_amount_of_base_currency;
    // SPECTRA93 compatibility shadows. SPECTRA9.9 removed these fields;
    // participant identity, limits_set and money checks never consume them.
    std::string vm_intercl;
    std::string broker_fee;
    std::string penalty;
    std::string premium_intercl;
    std::string net_option_value;
};

// Borrowed committed map row; invalidated by the next mutation. Ambiguity never yields a row.
struct LimitLookup {
    std::size_t match_count{0};
    const LimitSnapshot* exact{nullptr};
};

struct PositionSnapshot {
    PositionScope scope{PositionScope::kClient};
    std::string account_code;
    std::int32_t isin_id{0};
    std::int8_t account_type{0};
    std::int64_t xpos{0};
    std::int64_t xbuys_qty{0};
    std::int64_t xsells_qty{0};
    std::int64_t xday_open_qty{0};
    std::int64_t xday_open_buys_qty{0};
    std::int64_t xday_open_sells_qty{0};
    std::int64_t xopen_qty{0};
    std::string waprice;
    std::string net_volume_rur;
    std::int64_t last_deal_id{0};
    std::int64_t last_quantity{0};
};

struct OwnOrderSnapshot {
    // TRADE and USERORDERBOOK are independent MOEX TEST evidence surfaces.
    // A snapshot is never a cross-stream merge: the source flags identify the
    // surface that supplied this row.
    bool multileg{false};
    // Physical replication row currently supplying this independent surface.
    std::int64_t repl_id{0};
    std::int64_t public_order_id{0};
    std::int64_t private_order_id{0};
    std::int32_t sess_id{0};
    std::int32_t isin_id{0};
    std::string client_code;
    std::string login_from;
    std::string comment;
    std::string price;
    std::int64_t public_amount{0};
    std::int64_t public_amount_rest{0};
    std::int64_t private_amount{0};
    std::int64_t private_amount_rest{0};
    std::int64_t id_deal{0};
    std::int64_t xstatus{0};
    std::int64_t xstatus2{0};
    std::int8_t dir{0};
    std::int8_t public_action{0};
    std::int8_t private_action{0};
    std::int64_t moment{0};
    std::uint64_t moment_ns{0};
    std::int32_t ext_id{0};
    // Previous exchange order ID when the venue relists a multi-day order.
    std::int64_t id_ord1{0};
    std::int64_t prevorder_id{0};
    // Native aliases contain alternate IDs; canonical IDs remain in the
    // public_order_id/private_order_id scalar fields.
    std::vector<std::int64_t> public_order_id_aliases;
    std::vector<std::int64_t> private_order_id_aliases;
    bool identity_conflict{false};
    bool from_trade_repl{false};
    bool from_user_book{false};
    bool from_current_day{false};
    std::uint64_t trade_repl_commit_sequence{0};
    std::uint64_t user_orderbook_commit_sequence{0};
};

struct OwnTradeSnapshot {
    bool multileg{false};
    std::int64_t id_deal{0};
    std::int32_t sess_id{0};
    std::int32_t isin_id{0};
    std::string price;
    std::string rate_price;
    std::string swap_price;
    std::int64_t amount{0};
    std::int64_t public_order_id_buy{0};
    std::int64_t public_order_id_sell{0};
    std::int64_t private_order_id_buy{0};
    std::int64_t private_order_id_sell{0};
    std::int32_t ext_id_buy{0};
    std::int32_t ext_id_sell{0};
    std::string code_buy;
    std::string code_sell;
    std::string comment_buy;
    std::string comment_sell;
    std::string login_buy;
    std::string login_sell;
    std::int64_t moment{0};
    std::uint64_t moment_ns{0};
    // Committed user_deal revision within the named TRADE LifeNum. Zero
    // denotes unavailable provenance; revisions cannot be compared across lives.
    std::int64_t repl_rev{0};
    std::uint64_t trade_lifenum{0};
};

inline constexpr std::size_t kPrivateRowChangeCapacity = 8192;

struct PrivateRowChanges {
    std::vector<OwnOrderSnapshot> orders;
    std::vector<OwnTradeSnapshot> trades;
    // Overflow discards the incomplete delta batch and stays sticky until
    // take. Source invalidation or removal of undrained rows also requests
    // resync. Reconcile complete current USERORDERBOOK and TRADE snapshots
    // before using later deltas. No partial vectors are returned with this flag.
    bool resync_required{false};
    // An advancing TRADE order/deal purge floor, actual own-row retirement,
    // changed TRADE LifeNum or delta overflow can remove fill history.
    // Unchanged finite reopen markers without row retirement never set this;
    // clear-all remains a loss signal even for an empty table.
    bool trade_history_truncated{false};
    // Regular-order fill baselines exclude loss confined to multileg tables.
    // Whole TRADE resets, epoch changes and delta overflow affect both scopes.
    bool regular_trade_history_truncated{false};
    // A committed regular TRADE epoch/clear-all reload, distinct from finite
    // purges, row retirement and buffer overflow. Used for absence reconciliation.
    bool regular_trade_history_reloaded{false};
};

// Read-only capacity metrics for the indexed private projection. No account
// data is exposed; sampling visits table indexes, never their source rows.
struct PrivateStorageCapacity {
    std::size_t order_buckets{}, order_identity_buckets{}, order_view_buckets{};
    std::size_t trade_buckets{}, trade_view_buckets{};
    std::size_t source_table_buckets{}, source_row_buckets{};
    std::size_t order_snapshot_capacity{}, trade_snapshot_capacity{};

    friend bool operator==(const PrivateStorageCapacity&, const PrivateStorageCapacity&) = default;
};

class Plaza2PrivateStateProjector final : public projection::CommitListener {
  public:
    Plaza2PrivateStateProjector();
    ~Plaza2PrivateStateProjector() override;

    Plaza2PrivateStateProjector(const Plaza2PrivateStateProjector&) = delete;
    Plaza2PrivateStateProjector& operator=(const Plaza2PrivateStateProjector&) = delete;
    Plaza2PrivateStateProjector(Plaza2PrivateStateProjector&&) noexcept;
    Plaza2PrivateStateProjector& operator=(Plaza2PrivateStateProjector&&) noexcept;

    [[nodiscard]] Plaza2PrivateStateProjector clone() const;

    void reset();
    void enable_full_order_log_refdata(bool enabled);
    [[nodiscard]] std::uint64_t refdata_revision() const noexcept;
    [[nodiscard]] std::uint64_t metadata_revision() const noexcept;

    [[nodiscard]] const ConnectorHealthSnapshot& connector_health() const;
    [[nodiscard]] const ResumeMarkersSnapshot& resume_markers() const;
    [[nodiscard]] std::span<const StreamHealthSnapshot> stream_health() const;
    [[nodiscard]] std::span<const TradingSessionSnapshot> sessions() const;
    // Borrowed committed rows; pointers are invalidated by the next mutation.
    [[nodiscard]] const TradingSessionSnapshot* find_session(std::int32_t sess_id) const;
    [[nodiscard]] std::int32_t current_session_id(std::int64_t now_seconds = 0) const;
    [[nodiscard]] std::span<const InstrumentSnapshot> instruments() const;
    [[nodiscard]] const InstrumentSnapshot* find_instrument(std::int32_t isin_id) const;
    [[nodiscard]] std::span<const FutureVcbSnapshot> future_vcb() const;
    [[nodiscard]] std::optional<FutureSessionTerms> find_future_session_terms(std::int32_t isin_id) const;
    // Current-session indexed view. Empty for other sessions, missing/deleted rows or
    // another LifeNum. Committed source validity is distinct from live transport health.
    [[nodiscard]] std::optional<FutureSessionTerms>
    find_future_session_terms(std::int32_t isin_id, std::int32_t sess_id, std::uint64_t expected_lifenum) const;
    [[nodiscard]] std::span<const MatchingMapSnapshot> matching_map() const;
    [[nodiscard]] std::span<const SystemMessageSnapshot> system_messages() const;
    [[nodiscard]] std::span<const LimitSnapshot> limits() const;
    [[nodiscard]] LimitLookup find_limit_by_code(const std::string& code) const;
    [[nodiscard]] std::size_t limit_row_count() const noexcept;
    [[nodiscard]] std::size_t unknown_limit_row_count() const noexcept;
    [[nodiscard]] std::span<const PositionSnapshot> positions() const;
    // Borrowed committed row, invalidated by the next mutation. No row is
    // distinct from an offline POS stream.
    [[nodiscard]] const PositionSnapshot* find_position(std::string_view account_code, std::int32_t isin_id,
                                                        std::int8_t account_type) const;
    // Contiguous committed views. Online updates replace indexed slots; new
    // exchange identities append. Callers must not rely on sorted order.
    [[nodiscard]] std::span<const OwnOrderSnapshot> own_orders() const;
    [[nodiscard]] std::span<const OwnTradeSnapshot> own_trades() const;
    // Committed upserts since the previous take, across all listener commits,
    // bounded by kPrivateRowChangeCapacity total rows. Always inspect the
    // resync flag before consuming vectors. Taking acknowledges the
    // batch; reconcile synchronously on the owner thread before later polls.
    // Technical record deletion/reload does not manufacture terminal orders.
    [[nodiscard]] PrivateRowChanges take_row_changes();
    [[nodiscard]] PrivateStorageCapacity storage_capacity() const noexcept;

    // Typed REFDATA provenance queries for the rows used to qualify a futures
    // target.  The optional is empty when the requested row is not currently
    // committed in the current REFDATA LifeNum epoch.
    [[nodiscard]] std::optional<SourceRowProvenance> instrument_source_provenance(generated::TableCode table_code,
                                                                                  std::int32_t isin_id) const;
    [[nodiscard]] std::optional<SourceRowProvenance> session_source_provenance(generated::TableCode table_code,
                                                                               std::int32_t sess_id) const;
    [[nodiscard]] std::optional<std::uint64_t> refdata_lifenum() const;
    [[nodiscard]] std::optional<std::uint64_t> stream_lifenum(generated::StreamCode stream_code) const;
    // Local committed freshness generation, not an exchange session identifier.
    [[nodiscard]] std::uint64_t status_binding_generation() const;
    void reset_stream_snapshot(generated::StreamCode stream_code);
    void reset_status_snapshot(generated::StreamCode stream_code);

    // A regular-table-scoped USERORDERBOOK refresh makes the periodic snapshot
    // inconsistent while preserving listener ONLINE/currentness.
    void invalidate_periodic_snapshot(generated::StreamCode stream_code, generated::TableCode table_code);

    void on_event(const projection::ScenarioSpec& scenario, const projection::EventSpec& event,
                  const projection::EngineState& state) override;
    void on_stream_row(const projection::ScenarioSpec& scenario, const projection::EventSpec& event,
                       const projection::RowSpec& row, std::span<const projection::FieldValueSpec> fields,
                       const projection::EngineState& state) override;
    void on_transaction_commit(const projection::ScenarioSpec& scenario, const projection::EventSpec& commit_event,
                               const projection::EngineState& state) override;

  private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace moex::plaza2::private_state
