#include "moex/twime_trade/twime_session_persistence.hpp"

#include <charconv>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <limits>
#include <sys/file.h>
#include <unistd.h>
#include <unordered_map>
#include <unordered_set>

namespace moex::twime_trade {

namespace {

// Every key a snapshot file must contain. Files written before counter_reset_pending and last_activity_ms
// existed are still readable; those two then read as "no reset announced" and "last activity unknown".
constexpr std::string_view kRequiredKeys[] = {
    "next_outbound_seq",       "next_expected_inbound_seq",    "last_establishment_id",
    "recovery_epoch",          "last_clean_shutdown",          "reject_seen",
    "last_reject_code",        "active_keepalive_interval_ms", "reconnect_attempt_count",
    "last_transition_time_ms",
};
constexpr std::string_view kOptionalKeys[] = {
    "counter_reset_pending",
    "last_activity_ms",
    "reconciliation_required",
};

// UInt64 null value (specification 2.1.1). No message carries this number, so a saved position equal to it is
// damage, not a place to resume from.
constexpr std::uint64_t kSequenceNull = std::numeric_limits<std::uint64_t>::max();

bool valid_position(std::uint64_t sequence_number) {
    return sequence_number != 0 && sequence_number != kSequenceNull;
}

bool is_known_key(std::string_view key) {
    for (const auto known : kRequiredKeys) {
        if (key == known) {
            return true;
        }
    }
    for (const auto known : kOptionalKeys) {
        if (key == known) {
            return true;
        }
    }
    return false;
}

std::string bool_string(bool value) {
    return value ? "1" : "0";
}

// Whole-token parses: no sign on unsigned values, no spaces, no trailing characters.
template <typename Integer> std::optional<Integer> parse_integer(std::string_view text) {
    if (text.empty()) {
        return std::nullopt;
    }
    Integer value{};
    const auto* first = text.data();
    const auto* last = text.data() + text.size();
    const auto [end, error] = std::from_chars(first, last, value);
    if (error != std::errc{} || end != last) {
        return std::nullopt;
    }
    return value;
}

std::optional<bool> parse_bool(std::string_view text) {
    if (text == "1") {
        return true;
    }
    if (text == "0") {
        return false;
    }
    return std::nullopt;
}

TwimeSessionPersistenceSnapshot untrusted_snapshot() {
    TwimeSessionPersistenceSnapshot snapshot;
    snapshot.recovery_state.untrusted = true;
    snapshot.recovery_state.last_clean_shutdown = false;
    return snapshot;
}

std::optional<TwimeSessionPersistenceSnapshot>
parse_snapshot(const std::unordered_map<std::string, std::string>& values) {
    for (const auto key : kRequiredKeys) {
        if (!values.contains(std::string(key))) {
            return std::nullopt;
        }
    }
    const auto text = [&values](std::string_view key) -> std::string_view {
        const auto found = values.find(std::string(key));
        return found == values.end() ? std::string_view{} : std::string_view(found->second);
    };

    const auto next_outbound = parse_integer<std::uint64_t>(text("next_outbound_seq"));
    const auto next_inbound = parse_integer<std::uint64_t>(text("next_expected_inbound_seq"));
    const auto establishment = parse_integer<std::uint64_t>(text("last_establishment_id"));
    const auto epoch = parse_integer<std::uint64_t>(text("recovery_epoch"));
    const auto clean = parse_bool(text("last_clean_shutdown"));
    const auto reject_seen = parse_bool(text("reject_seen"));
    const auto reject_code = parse_integer<std::int64_t>(text("last_reject_code"));
    const auto keepalive = parse_integer<std::uint32_t>(text("active_keepalive_interval_ms"));
    const auto reconnects = parse_integer<std::uint64_t>(text("reconnect_attempt_count"));
    const auto transition = parse_integer<std::uint64_t>(text("last_transition_time_ms"));
    if (!next_outbound || !next_inbound || !establishment || !epoch || !clean || !reject_seen || !reject_code ||
        !keepalive || !reconnects || !transition || !valid_position(*next_outbound) || !valid_position(*next_inbound)) {
        return std::nullopt;
    }

    TwimeSessionPersistenceSnapshot snapshot;
    snapshot.recovery_state.next_outbound_seq = *next_outbound;
    snapshot.recovery_state.next_expected_inbound_seq = *next_inbound;
    snapshot.recovery_state.last_establishment_id = *establishment;
    snapshot.recovery_state.recovery_epoch = *epoch;
    snapshot.recovery_state.last_clean_shutdown = *clean;
    snapshot.reject_seen = *reject_seen;
    snapshot.last_reject_code = *reject_code;
    snapshot.active_keepalive_interval_ms = *keepalive;
    snapshot.reconnect_attempt_count = *reconnects;
    snapshot.last_transition_time_ms = *transition;

    if (values.contains("counter_reset_pending")) {
        const auto pending = parse_bool(text("counter_reset_pending"));
        if (!pending) {
            return std::nullopt;
        }
        snapshot.recovery_state.counter_reset_pending = *pending;
    }
    if (values.contains("last_activity_ms")) {
        const auto activity = parse_integer<std::uint64_t>(text("last_activity_ms"));
        if (!activity) {
            return std::nullopt;
        }
        snapshot.recovery_state.last_activity_ms = *activity;
    }
    if (values.contains("reconciliation_required")) {
        const auto required = parse_bool(text("reconciliation_required"));
        if (!required) {
            return std::nullopt;
        }
        snapshot.recovery_state.reconciliation_required = *required;
    }
    return snapshot;
}

} // namespace

std::optional<TwimeSessionPersistenceSnapshot>
TwimeInMemorySessionPersistenceStore::load(std::string_view session_id) const {
    const auto found = snapshots_.find(std::string(session_id));
    if (found == snapshots_.end()) {
        return std::nullopt;
    }
    return found->second;
}

bool TwimeInMemorySessionPersistenceStore::save(std::string_view session_id,
                                                const TwimeSessionPersistenceSnapshot& snapshot) {
    snapshots_[std::string(session_id)] = snapshot;
    return true;
}

TwimeFileSessionPersistenceStore::TwimeFileSessionPersistenceStore(std::filesystem::path root_dir)
    : root_dir_(std::move(root_dir)) {}

TwimeFileSessionPersistenceStore::~TwimeFileSessionPersistenceStore() {
    if (writer_lock_fd_ >= 0) {
        ::close(writer_lock_fd_);
    }
}

std::filesystem::path TwimeFileSessionPersistenceStore::snapshot_path(std::string_view session_id) const {
    return root_dir_ / (std::string(session_id) + ".state");
}

std::optional<TwimeSessionPersistenceSnapshot>
TwimeFileSessionPersistenceStore::load(std::string_view session_id) const {
    const std::string key(session_id);
    // Only the folder's writer may trust its memory: anyone else reads the file, which the writer may change.
    if (writer_lock_fd_ >= 0) {
        if (const auto cached = cache_.find(key); cached != cache_.end()) {
            last_returned_[key] = cached->second;
            return cached->second;
        }
    }
    auto snapshot = read_file(session_id);
    if (writer_lock_fd_ >= 0 && snapshot.has_value() && !snapshot->recovery_state.untrusted) {
        cache_.emplace(key, *snapshot);
    }
    last_returned_[key] = snapshot;
    return snapshot;
}

std::optional<TwimeSessionPersistenceSnapshot>
TwimeFileSessionPersistenceStore::read_file(std::string_view session_id) const {
    const auto path = snapshot_path(session_id);
    std::error_code exists_error;
    const bool exists = std::filesystem::exists(path, exists_error);
    if (exists_error) {
        // Whether the session ran before is unknown, so the saved positions cannot be relied on.
        return untrusted_snapshot();
    }
    if (!exists) {
        return std::nullopt;
    }

    std::ifstream input(path);
    if (!input) {
        return untrusted_snapshot();
    }

    std::unordered_map<std::string, std::string> values;
    std::string line;
    while (std::getline(input, line)) {
        const auto separator = line.find('=');
        if (separator == std::string::npos) {
            return untrusted_snapshot();
        }
        auto key = line.substr(0, separator);
        if (!is_known_key(key) || values.contains(key)) {
            return untrusted_snapshot();
        }
        values.emplace(std::move(key), line.substr(separator + 1));
    }
    if (input.bad()) {
        return untrusted_snapshot();
    }

    auto snapshot = parse_snapshot(values);
    if (!snapshot.has_value()) {
        return untrusted_snapshot();
    }
    return snapshot;
}

bool TwimeFileSessionPersistenceStore::acquire_writer_lock() {
    if (writer_lock_fd_ >= 0) {
        return true;
    }
    std::error_code directory_error;
    std::filesystem::create_directories(root_dir_, directory_error);
    if (directory_error) {
        return false;
    }
    const auto lock_path = root_dir_ / ".writer.lock";
    const int descriptor = ::open(lock_path.c_str(), O_CREAT | O_RDWR | O_CLOEXEC, 0644);
    if (descriptor < 0) {
        return false;
    }
    if (::flock(descriptor, LOCK_EX | LOCK_NB) != 0) {
        // Another store, in this process or another one, writes this folder now. A later save tries again.
        ::close(descriptor);
        return false;
    }
    writer_lock_fd_ = descriptor;
    // Nothing read before this point can be trusted to still be on disk.
    cache_.clear();
    return true;
}

bool TwimeFileSessionPersistenceStore::save(std::string_view session_id,
                                            const TwimeSessionPersistenceSnapshot& snapshot) {
    if (!valid_position(snapshot.recovery_state.next_outbound_seq) ||
        !valid_position(snapshot.recovery_state.next_expected_inbound_seq) || snapshot.recovery_state.untrusted) {
        return false;
    }
    if (!acquire_writer_lock()) {
        return false;
    }

    const std::string key(session_id);
    std::optional<TwimeSessionPersistenceSnapshot> on_disk;
    if (const auto cached = cache_.find(key); cached != cache_.end()) {
        on_disk = cached->second;
    } else {
        on_disk = read_file(session_id);
    }
    if (on_disk.has_value() && on_disk->recovery_state.untrusted) {
        // An unreadable file is never overwritten without a person looking at it.
        return false;
    }
    // A caller that read this state earlier, possibly from a writer that has since moved on, must not write back
    // what it read: that would undo the newer state. It has to load again. A view of an unreadable file does not
    // count, so that a file a person has removed can be written again.
    if (const auto view = last_returned_.find(key);
        view != last_returned_.end() && !(view->second.has_value() && view->second->recovery_state.untrusted) &&
        view->second != on_disk) {
        return false;
    }
    if (on_disk.has_value() && *on_disk == snapshot) {
        cache_[key] = snapshot;
        last_returned_[key] = snapshot;
        return true;
    }

    const auto path = snapshot_path(session_id);
    auto temp_path = path;
    temp_path += ".tmp";
    {
        std::ofstream output(temp_path, std::ios::trunc);
        output << "next_outbound_seq=" << snapshot.recovery_state.next_outbound_seq << '\n';
        output << "next_expected_inbound_seq=" << snapshot.recovery_state.next_expected_inbound_seq << '\n';
        output << "last_establishment_id=" << snapshot.recovery_state.last_establishment_id << '\n';
        output << "recovery_epoch=" << snapshot.recovery_state.recovery_epoch << '\n';
        output << "last_clean_shutdown=" << bool_string(snapshot.recovery_state.last_clean_shutdown) << '\n';
        output << "counter_reset_pending=" << bool_string(snapshot.recovery_state.counter_reset_pending) << '\n';
        output << "last_activity_ms=" << snapshot.recovery_state.last_activity_ms << '\n';
        output << "reconciliation_required=" << bool_string(snapshot.recovery_state.reconciliation_required) << '\n';
        output << "reject_seen=" << bool_string(snapshot.reject_seen) << '\n';
        output << "last_reject_code=" << snapshot.last_reject_code << '\n';
        output << "active_keepalive_interval_ms=" << snapshot.active_keepalive_interval_ms << '\n';
        output << "reconnect_attempt_count=" << snapshot.reconnect_attempt_count << '\n';
        output << "last_transition_time_ms=" << snapshot.last_transition_time_ms << '\n';
        output.close();
        if (output.fail()) {
            std::error_code ignored;
            std::filesystem::remove(temp_path, ignored);
            return false;
        }
    }

    std::error_code rename_error;
    std::filesystem::rename(temp_path, path, rename_error);
    if (rename_error) {
        std::error_code ignored;
        std::filesystem::remove(temp_path, ignored);
        return false;
    }
    cache_[key] = snapshot;
    last_returned_[key] = snapshot;
    return true;
}

TwimePersistentRecoveryStateStore::TwimePersistentRecoveryStateStore(TwimeSessionPersistenceStore& store)
    : store_(store) {}

std::optional<TwimeRecoveryState> TwimePersistentRecoveryStateStore::load(std::string_view session_id) const {
    const auto snapshot = store_.load(session_id);
    std::optional<TwimeRecoveryState> state;
    if (snapshot.has_value()) {
        state = snapshot->recovery_state;
    }
    base_[std::string(session_id)] = state;
    return state;
}

bool TwimePersistentRecoveryStateStore::save(std::string_view session_id, const TwimeRecoveryState& state) {
    const std::string key(session_id);
    auto snapshot = store_.load(session_id);
    if (snapshot.has_value() && snapshot->recovery_state.untrusted) {
        return false;
    }
    // The session's state grew from what this adapter last loaded or saved. If the saved position is no longer
    // that (another writer moved it on, or set or cleared a stop), writing the session's state would undo the
    // newer one. Health figures saved in between do not count: only the recovery state is compared.
    std::optional<TwimeRecoveryState> on_disk;
    if (snapshot.has_value()) {
        on_disk = snapshot->recovery_state;
    }
    if (const auto base = base_.find(key); base != base_.end() && base->second != on_disk) {
        return false;
    }
    auto updated = snapshot.value_or(TwimeSessionPersistenceSnapshot{});
    updated.recovery_state = state;
    if (!store_.save(session_id, updated)) {
        return false;
    }
    base_[key] = state;
    return true;
}

TwimeSessionPersistenceSnapshot make_twime_session_persistence_snapshot(const TwimeSessionHealthSnapshot& health,
                                                                        const TwimeRecoveryState& recovery_state) {
    TwimeSessionPersistenceSnapshot snapshot;
    snapshot.recovery_state = recovery_state;
    snapshot.reject_seen = health.reject_seen;
    snapshot.last_reject_code = health.last_reject_code;
    snapshot.active_keepalive_interval_ms = health.active_keepalive_interval_ms;
    snapshot.reconnect_attempt_count = health.reconnect_attempts;
    snapshot.last_transition_time_ms = health.last_transition_time_ms;
    return snapshot;
}

} // namespace moex::twime_trade
