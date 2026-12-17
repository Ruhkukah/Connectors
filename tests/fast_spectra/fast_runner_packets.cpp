// Named exchange messages for the loopback runner integration test.
#include "../fast_asts/asts_test_encoder.hpp"
#include "fast_test_encoder.hpp"

#include <cstdio>

int main() {
    auto packet = [](const char* name, const auto& bytes) {
        std::printf("%s ", name);
        for (auto byte : bytes)
            std::printf("%02x", byte);
        std::putchar('\n');
    };
    packet("spectra_snapshot", fast_test::heartbeat(10));
    packet("spectra_reset", fast_test::sequence_reset(1, 1));
    std::vector<fast_test::IncrementalEntry> changes;
    for (unsigned i = 1; i <= 21; ++i)
        changes.push_back({0, '0', 42, i, 1, fast_test::Dec{100 + i, 0}, 1});
    for (unsigned i = 22; i <= 41; ++i)
        changes.push_back({2, '0', 42, i, 1, {}, {}});
    packet("spectra_book", fast_test::incremental(1, changes));
    packet("spectra_order", fast_test::orders_log(1, {{0, '0', 65, 42, 1, fast_test::Dec{105, 0}, 3}}));
    packet("spectra_unknown_delete", fast_test::orders_log(2, {{2, '0', 100, 42, 2}}));
    packet("asts_book",
           asts_test::orders(10, {{0, '0', "A", "USD", 1, asts_test::Dec{91, 0}, asts_test::Dec{2, 0}, "CETS"}}));
    packet("asts_idle", asts_test::heartbeat(10)); // an incremental feed with nothing to apply
    for (unsigned i = 0; i < 3; ++i) {
        packet("asts_cycle",
               asts_test::order_snapshot(1, "USD", "CETS", 1, {{'0', "A", {91, 0}, {2, 0}}}, true, true, 10));
        packet("asts_end", asts_test::heartbeat(2));
    }
}
