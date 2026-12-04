#pragma once

#include "moex/twime_trade/twime_recovery_state.hpp"
#include "moex/twime_trade/twime_session_health.hpp"

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>

namespace moex::twime_trade {

struct TwimeSessionPersistenceSnapshot {
    TwimeRecoveryState recovery_state{};
    bool reject_seen{false};
    std::int64_t last_reject_code{0};
    std::uint32_t active_keepalive_interval_ms{0};
    std::uint64_t reconnect_attempt_count{0};
    std::uint64_t last_transition_time_ms{0};

    friend bool operator==(const TwimeSessionPersistenceSnapshot&, const TwimeSessionPersistenceSnapshot&) = default;
};

class TwimeSessionPersistenceStore {
  public:
    virtual ~TwimeSessionPersistenceStore() = default;
    [[nodiscard]] virtual std::optional<TwimeSessionPersistenceSnapshot> load(std::string_view session_id) const = 0;
    // Returns false when the snapshot could not be stored.
    virtual bool save(std::string_view session_id, const TwimeSessionPersistenceSnapshot& snapshot) = 0;
};

class TwimeInMemorySessionPersistenceStore final : public TwimeSessionPersistenceStore {
  public:
    [[nodiscard]] std::optional<TwimeSessionPersistenceSnapshot> load(std::string_view session_id) const override;
    bool save(std::string_view session_id, const TwimeSessionPersistenceSnapshot& snapshot) override;

  private:
    std::unordered_map<std::string, TwimeSessionPersistenceSnapshot> snapshots_;
};

// One snapshot file per session id.
//
// - One writer per folder: a save first takes an exclusive lock on a lock file there and keeps it for the
//   store's lifetime. While another store holds it, saves fail; a later save tries again. The lock is the
//   operating system's, so a .writer.lock file left behind does not mean anyone is writing.
// - Only the writer serves loads from memory. Any other store reads the file every time.
// - A save is refused when the caller's last load of that session saw something other than what is on disk
//   now: the caller would write back stale state. It has to load again.
// - Writes go to a temporary file that is renamed over the snapshot, so a crash of this process cannot leave a
//   truncated file. There is no fsync, so a power loss can.
// - A file that exists but cannot be read exactly (missing, unknown or repeated keys, a value that is not a
//   whole number or 0/1, a position of zero or of the UInt64 null value) loads with recovery_state.untrusted
//   set, and no store overwrites it. Once a person has reconciled and removed it, saves work again.
// - A snapshot with an untrusted or impossible position is never written.
class TwimeFileSessionPersistenceStore final : public TwimeSessionPersistenceStore {
  public:
    explicit TwimeFileSessionPersistenceStore(std::filesystem::path root_dir);
    ~TwimeFileSessionPersistenceStore() override;

    TwimeFileSessionPersistenceStore(const TwimeFileSessionPersistenceStore&) = delete;
    TwimeFileSessionPersistenceStore& operator=(const TwimeFileSessionPersistenceStore&) = delete;

    [[nodiscard]] std::optional<TwimeSessionPersistenceSnapshot> load(std::string_view session_id) const override;
    bool save(std::string_view session_id, const TwimeSessionPersistenceSnapshot& snapshot) override;

  private:
    [[nodiscard]] std::filesystem::path snapshot_path(std::string_view session_id) const;
    [[nodiscard]] std::optional<TwimeSessionPersistenceSnapshot> read_file(std::string_view session_id) const;
    bool acquire_writer_lock();

    std::filesystem::path root_dir_;
    int writer_lock_fd_{-1};
    // What this store last returned from load() for each session id (nothing for an absent file).
    mutable std::unordered_map<std::string, std::optional<TwimeSessionPersistenceSnapshot>> last_returned_;
    // Filled only while this store holds the writer lock.
    mutable std::unordered_map<std::string, TwimeSessionPersistenceSnapshot> cache_;
};

// The session's view of a TwimeSessionPersistenceStore: it reads and writes only the recovery state and keeps
// the health figures the runner saved. A save is refused when the saved recovery state is no longer the one
// this adapter last loaded or saved, so a session cannot write back a position someone else has moved on from.
class TwimePersistentRecoveryStateStore final : public TwimeRecoveryStateStore {
  public:
    explicit TwimePersistentRecoveryStateStore(TwimeSessionPersistenceStore& store);

    [[nodiscard]] std::optional<TwimeRecoveryState> load(std::string_view session_id) const override;
    bool save(std::string_view session_id, const TwimeRecoveryState& state) override;

  private:
    TwimeSessionPersistenceStore& store_;
    // What the session's state is based on, per session id: the last load or save through this adapter.
    mutable std::unordered_map<std::string, std::optional<TwimeRecoveryState>> base_;
};

TwimeSessionPersistenceSnapshot make_twime_session_persistence_snapshot(const TwimeSessionHealthSnapshot& health,
                                                                        const TwimeRecoveryState& recovery_state);

} // namespace moex::twime_trade
