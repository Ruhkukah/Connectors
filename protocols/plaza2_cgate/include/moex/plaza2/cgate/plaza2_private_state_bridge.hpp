#pragma once

#include "moex/plaza2/cgate/plaza2_private_state.hpp"
#include "moex/plaza2/cgate/plaza2_runtime.hpp"

#include <cstdint>
#include <array>
#include <map>
#include <functional>
#include "moex/plaza2/cgate/plaza2_full_order_log_refdata.hpp"
#include <memory>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace moex::plaza2::cgate {

// Exact reviewed 9.9/9.12 column inventory. Unknown columns disable only
// the FOL provenance exception; they do not relax runtime validation.
[[nodiscard]] std::string full_order_log_layout_sha256(const Plaza2RawTableBinding& table);
[[nodiscard]] bool full_order_log_definition_table_layout_known(const Plaza2RawTableBinding& table);

// Shared adapter from CGate listener callbacks to the private-state projector.
// Both live read-side sessions and the TEST pre-send transport use this bridge
// so LifeNum, CLEARDELETED, transaction and row-revision semantics stay exact.
class Plaza2PrivateStateBridge final : public Plaza2ListenerEventHandler {
  public:
    explicit Plaza2PrivateStateBridge(private_state::Plaza2PrivateStateProjector& projector);

    [[nodiscard]] Plaza2Error reset(std::span<const generated::StreamCode> streams);
    using NativeRowSink = std::function<void(const FullOrderLogNativeRow&, std::uint64_t)>;
    void require_full_order_log_refdata(bool required, std::span<const std::int64_t> selected = {},
                                        NativeRowSink committed_row = {});
    [[nodiscard]] FullOrderLogNativeRowPtr native_row(std::int64_t isin, std::int32_t sess_id,
                                                      const private_state::SourceRowProvenance& source) const;
    [[nodiscard]] bool full_order_log_definition_layout_known() const noexcept;
    std::function<void()> status_committed; // Optional FOL writer callback, after projection.
    [[nodiscard]] Plaza2Error begin_run();
    [[nodiscard]] Plaza2Error end_run();
    // Local reset before a fresh status snapshot; no fabricated exchange event.
    [[nodiscard]] Plaza2Error reset_status_snapshot(generated::StreamCode stream_code);

    [[nodiscard]] const projection::EngineState& state() const noexcept;
    [[nodiscard]] const std::string& last_resync_reason() const noexcept;
    [[nodiscard]] const std::string& callback_error() const noexcept;

    [[nodiscard]] std::span<const generated::FieldDescriptor>
    replication_fields(generated::TableCode table) const noexcept override {
        return generated::FieldsForTable(table, require_matching_);
    }
    [[nodiscard]] Plaza2Error on_plaza2_listener_event(const Plaza2ListenerEvent& event) override;

  private:
    struct PendingClearDeleted {
        generated::StreamCode stream_code{kNoStreamCode};
        generated::TableCode table_code{kNoTableCode};
        std::int64_t table_rev{0};
        std::uint32_t flags{0};
    };

    [[nodiscard]] Plaza2Error handle_event(const Plaza2ListenerEvent& event);
    [[nodiscard]] Plaza2Error handle_close(generated::StreamCode stream_code);
    [[nodiscard]] Plaza2Error handle_transaction_begin(generated::StreamCode stream_code);
    [[nodiscard]] Plaza2Error handle_transaction_commit(generated::StreamCode stream_code);
    [[nodiscard]] Plaza2Error handle_stream_data(const Plaza2ListenerEvent& event);
    [[nodiscard]] Plaza2Error handle_online(generated::StreamCode stream_code);
    [[nodiscard]] Plaza2Error handle_lifenum(generated::StreamCode stream_code, std::uint64_t life_number);
    [[nodiscard]] Plaza2Error handle_clear_deleted(const Plaza2ListenerEvent& event);
    [[nodiscard]] Plaza2Error handle_replstate(std::string_view replstate);
    [[nodiscard]] Plaza2Error ordering_error(std::string message);
    void recompute_online();

    struct OwnedField {
        projection::FieldValueSpec value;
        std::string text;
    };
    struct Operation {
        projection::EventSpec event;
        std::vector<OwnedField> fields;
    };
    std::vector<bool> transaction_open_;
    std::vector<std::vector<Operation>> operations_;

    private_state::Plaza2PrivateStateProjector& projector_;
    projection::ScenarioSpec scenario_{};
    projection::EngineState state_{};
    std::vector<std::uint64_t> pending_row_deltas_;
    std::vector<std::vector<PendingClearDeleted>> pending_clear_deleted_;
    std::vector<std::pair<generated::StreamCode, std::uint64_t>> stream_lifenums_;
    std::vector<projection::FieldValueSpec> field_storage_;
    std::string last_resync_reason_;
    std::string callback_error_;
    std::vector<std::int64_t> selected_;
    NativeRowSink committed_row_;
    std::vector<FullOrderLogNativeRowPtr> pending_native_rows_;
    FullOrderLogNativeRows native_rows_;
    std::optional<FullOrderLogNativeRows> staged_native_rows_;
    std::uint64_t native_life_{};
    bool require_matching_{};
    std::array<bool, 3> definition_layout_known_{};
};

} // namespace moex::plaza2::cgate
