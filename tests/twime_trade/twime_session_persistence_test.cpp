#include "moex/twime_trade/twime_session_persistence.hpp"

#include "twime_live_session_test_support.hpp"

#include <filesystem>
#include <fstream>
#include <iostream>

int main() {
    try {
        using namespace moex::twime_trade;

        const auto root = moex::twime_trade::test::temp_state_dir("twime_session_persistence");
        TwimeFileSessionPersistenceStore store(root);

        TwimeSessionPersistenceSnapshot snapshot;
        snapshot.recovery_state.next_outbound_seq = 12;
        snapshot.recovery_state.next_expected_inbound_seq = 21;
        snapshot.recovery_state.last_establishment_id = 999;
        snapshot.recovery_state.recovery_epoch = 5;
        snapshot.recovery_state.last_clean_shutdown = true;
        snapshot.reject_seen = true;
        snapshot.last_reject_code = 7;
        snapshot.active_keepalive_interval_ms = 1500;
        snapshot.reconnect_attempt_count = 2;
        snapshot.last_transition_time_ms = 4000;
        store.save("phase2f_persist", snapshot);

        const auto loaded = store.load("phase2f_persist");
        moex::twime_sbe::test::require(loaded.has_value(), "persistence store must reload saved snapshot");
        moex::twime_sbe::test::require(loaded->recovery_state.last_clean_shutdown, "clean shutdown flag must persist");
        moex::twime_sbe::test::require(loaded->last_reject_code == 7, "reject code must persist");
        moex::twime_sbe::test::require(loaded->recovery_state.next_expected_inbound_seq == 21,
                                       "sequence state must persist");
        // A second store instance has no cache, so this reads the file itself.
        const auto state_file = root / "phase2f_persist.state";
        {
            TwimeFileSessionPersistenceStore reader(root);
            const auto from_disk = reader.load("phase2f_persist");
            moex::twime_sbe::test::require(from_disk.has_value() && *from_disk == snapshot,
                                           "snapshot must round-trip through the file unchanged");
            moex::twime_sbe::test::require(!reader.load("never_saved").has_value(),
                                           "a session that never ran must load as absent");
        }
        moex::twime_sbe::test::require(!std::filesystem::exists(root / "phase2f_persist.state.tmp"),
                                       "the temporary file must be renamed away");

        // Saving an unchanged snapshot must not touch the file.
        std::filesystem::remove(state_file);
        store.save("phase2f_persist", snapshot);
        moex::twime_sbe::test::require(!std::filesystem::exists(state_file),
                                       "unchanged snapshot must not be rewritten");
        snapshot.recovery_state.next_outbound_seq = 13;
        store.save("phase2f_persist", snapshot);
        moex::twime_sbe::test::require(std::filesystem::exists(state_file), "changed snapshot must be written");

        // A truncated or garbled file is a session that ran before: it must load as a dirty shutdown.
        for (const char* damaged : {"", "next_outbound_seq=12\n",
                                    "next_outbound_seq=abc\nnext_expected_inbound_seq=21\n"
                                    "last_clean_shutdown=1\n"}) {
            {
                std::ofstream output(state_file, std::ios::trunc);
                output << damaged;
            }
            TwimeFileSessionPersistenceStore reader(root);
            const auto recovered = reader.load("phase2f_persist");
            moex::twime_sbe::test::require(recovered.has_value() && !recovered->recovery_state.last_clean_shutdown,
                                           "a damaged snapshot must load as a dirty shutdown");
        }
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
    return 0;
}
