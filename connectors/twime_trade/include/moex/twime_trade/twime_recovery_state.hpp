#pragma once

#include <cstddef>
#include <cstdint>
#include <deque>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace moex::twime_trade {

struct TwimeRecoveryState {
    std::uint64_t next_outbound_seq{1};
    std::uint64_t next_expected_inbound_seq{1};
    std::uint64_t last_establishment_id{0};
    std::uint64_t recovery_epoch{1};
    bool last_clean_shutdown{true};
    // The exchange announced a message counter reset (Terminate with SequenceReset); the next EstablishmentAck
    // starts a new numbering period.
    bool counter_reset_pending{false};
    // Session clock time, in milliseconds, when the exchange last confirmed this position: an accepted
    // EstablishmentAck or a message processed on an established connection. Zero when unknown. Connection attempts
    // do not change it. The live runner keeps the session clock on wall-clock time, so this tells whether an
    // exchange counter-reset window has passed since.
    std::uint64_t last_activity_ms{0};
    // A session stopped because messages were missing across a possible counter reset. No later session connects
    // until a person has reconciled the orders and removed or replaced the saved state.
    bool reconciliation_required{false};
    // Set by a store when a saved state exists but cannot be read. Its positions must not be used.
    bool untrusted{false};

    friend bool operator==(const TwimeRecoveryState&, const TwimeRecoveryState&) = default;
};

class TwimeRecoveryStateStore {
  public:
    virtual ~TwimeRecoveryStateStore() = default;

    [[nodiscard]] virtual std::optional<TwimeRecoveryState> load(std::string_view session_id) const = 0;
    // Returns false when the state could not be stored; the session then stops.
    virtual bool save(std::string_view session_id, const TwimeRecoveryState& state) = 0;
};

class TwimeInMemoryRecoveryStateStore final : public TwimeRecoveryStateStore {
  public:
    [[nodiscard]] std::optional<TwimeRecoveryState> load(std::string_view session_id) const override;
    bool save(std::string_view session_id, const TwimeRecoveryState& state) override;

  private:
    std::unordered_map<std::string, TwimeRecoveryState> states_;
};

struct TwimeJournalEntry {
    std::uint64_t sequence_number{0};
    bool consumes_sequence{false};
    bool recoverable{false};
    std::uint16_t template_id{0};
    std::string message_name;
    std::vector<std::byte> bytes;
    std::string cert_log_line;
};

class TwimeBoundedJournal {
  public:
    explicit TwimeBoundedJournal(std::size_t capacity = 64);

    void append(TwimeJournalEntry entry);
    [[nodiscard]] std::vector<TwimeJournalEntry> last_n(std::size_t count) const;
    // Copies the entries into a buffer the span points into; the next call replaces it. It allocates, so it is
    // not noexcept.
    [[nodiscard]] std::span<const TwimeJournalEntry> entries() const;
    [[nodiscard]] std::size_t size() const noexcept;
    [[nodiscard]] std::size_t capacity() const noexcept;

  private:
    std::size_t capacity_{64};
    std::deque<TwimeJournalEntry> entries_;
    mutable std::vector<TwimeJournalEntry> scratch_;
};

using TwimeOutboundJournal = TwimeBoundedJournal;
using TwimeInboundJournal = TwimeBoundedJournal;

} // namespace moex::twime_trade
