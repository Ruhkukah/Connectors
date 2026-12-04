#include "moex/twime_trade/twime_session_persistence.hpp"

#include "twime_live_session_test_support.hpp"

#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <string>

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

        // A file that cannot be read exactly is a session that ran before with unknown positions: it loads as
        // untrusted, never as clean, and no store overwrites it. Each case is a whole file.
        // Its own folder, so that the store above (which holds this folder's writer lock) is not involved.
        const auto damaged_root = moex::twime_trade::test::temp_state_dir("twime_session_persistence_damaged");
        const auto damaged_file = damaged_root / "phase2f_persist.state";
        const std::string valid_tail = "last_establishment_id=1\nrecovery_epoch=1\nreject_seen=0\nlast_reject_code=0\n"
                                       "active_keepalive_interval_ms=1000\nreconnect_attempt_count=0\n"
                                       "last_transition_time_ms=0\n";
        for (const std::string damaged : {
                 std::string(),
                 std::string("next_outbound_seq=12\n"),
                 // a partial number that a lenient parser would read as 88
                 "next_outbound_seq=1\nnext_expected_inbound_seq=88garbage\nlast_clean_shutdown=1\n" + valid_tail,
                 // a negative number that would wrap around
                 "next_outbound_seq=1\nnext_expected_inbound_seq=-1\nlast_clean_shutdown=1\n" + valid_tail,
                 // a duplicated key
                 "next_outbound_seq=1\nnext_expected_inbound_seq=5\nnext_expected_inbound_seq=9\n"
                 "last_clean_shutdown=1\n" +
                     valid_tail,
                 // an unknown key
                 "next_outbound_seq=1\nnext_expected_inbound_seq=5\nlast_clean_shutdown=1\nsurprise=1\n" + valid_tail,
                 // a flag that is not 0 or 1
                 "next_outbound_seq=1\nnext_expected_inbound_seq=5\nlast_clean_shutdown=yes\n" + valid_tail,
             }) {
            {
                std::ofstream output(damaged_file, std::ios::trunc);
                output << damaged;
            }
            TwimeFileSessionPersistenceStore damaged_store(damaged_root);
            const auto recovered = damaged_store.load("phase2f_persist");
            moex::twime_sbe::test::require(recovered.has_value() && recovered->recovery_state.untrusted &&
                                               !recovered->recovery_state.last_clean_shutdown,
                                           "a damaged snapshot must load as untrusted, never as clean");
            moex::twime_sbe::test::require(!damaged_store.save("phase2f_persist", snapshot),
                                           "an untrusted snapshot file must not be overwritten");
            std::ifstream reread(damaged_file);
            const std::string on_disk((std::istreambuf_iterator<char>(reread)), std::istreambuf_iterator<char>());
            moex::twime_sbe::test::require(on_disk == damaged, "the damaged file must be left for a person to read");
        }
        {
            // A file written before counter_reset_pending and last_activity_ms existed is still readable; its
            // last activity is unknown.
            {
                std::ofstream output(damaged_file, std::ios::trunc);
                output << "next_outbound_seq=3\nnext_expected_inbound_seq=5\nlast_clean_shutdown=1\n" << valid_tail;
            }
            TwimeFileSessionPersistenceStore older_format(damaged_root);
            const auto recovered = older_format.load("phase2f_persist");
            moex::twime_sbe::test::require(recovered.has_value() && !recovered->recovery_state.untrusted &&
                                               recovered->recovery_state.next_expected_inbound_seq == 5 &&
                                               recovered->recovery_state.last_activity_ms == 0,
                                           "the earlier file format must stay readable");
        }

        {
            // Only one store may write a folder.
            const auto shared = moex::twime_trade::test::temp_state_dir("twime_session_persistence_shared");
            TwimeFileSessionPersistenceStore first(shared);
            TwimeFileSessionPersistenceStore second(shared);
            moex::twime_sbe::test::require(first.save("shared", snapshot), "the first writer must save");
            auto changed = snapshot;
            changed.recovery_state.next_expected_inbound_seq = 90;
            moex::twime_sbe::test::require(!second.save("shared", changed), "a second writer must be refused");
            moex::twime_sbe::test::require(
                TwimeFileSessionPersistenceStore(shared).load("shared")->recovery_state.next_expected_inbound_seq ==
                    snapshot.recovery_state.next_expected_inbound_seq,
                "the refused write must not reach the file");
        }

        {
            // A failed rename is reported, and the temporary file is removed.
            const auto blocked = moex::twime_trade::test::temp_state_dir("twime_session_persistence_blocked");
            std::filesystem::create_directories(blocked / "renamefail.state" / "not-a-file");
            TwimeFileSessionPersistenceStore store_with_blocked_target(blocked);
            moex::twime_sbe::test::require(!store_with_blocked_target.save("renamefail", snapshot),
                                           "a save whose rename fails must report failure");
            moex::twime_sbe::test::require(!std::filesystem::exists(blocked / "renamefail.state.tmp"),
                                           "a failed save must not leave its temporary file");
        }
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
    return 0;
}
