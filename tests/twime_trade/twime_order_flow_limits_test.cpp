#include "moex/twime_trade/twime_cl_ord_id_store.hpp"

#include "twime_order_flow_test_support.hpp"

#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <unistd.h>

namespace {

using namespace moex::twime_trade;
using namespace moex::twime_trade::test;

struct TempDir {
    TempDir() {
        path = std::filesystem::temp_directory_path() /
               ("twime-cl-ord-id-" + std::to_string(::getpid()) + "-" + std::to_string(counter++));
        std::filesystem::remove_all(path);
        std::filesystem::create_directories(path);
    }
    ~TempDir() {
        std::error_code ignored;
        std::filesystem::permissions(path, std::filesystem::perms::owner_all, ignored);
        std::filesystem::remove_all(path, ignored);
    }
    TempDir(const TempDir&) = delete;
    TempDir& operator=(const TempDir&) = delete;

    std::filesystem::path path;
    static inline int counter = 0;
};

std::string read_file(const std::filesystem::path& file) {
    std::ifstream in(file);
    std::string text;
    std::getline(in, text);
    return text;
}

void store_reserves_blocks_and_never_repeats() {
    TempDir dir;
    const auto file = dir.path / "login.mark";
    {
        TwimeClOrdIdStore store(file, 10);
        require(store.peek(500) == 500, "peek on a new file returns the floor");
        require(!std::filesystem::exists(file), "peek must not write");
        const auto first = store.start(500);
        require(first == 500, "first id is the floor");
        require(store.reserved_up_to() == 510 && read_file(file) == "reserved_up_to=510", "first block on disk");
        require(store.reserve(509) && store.reserved_up_to() == 510, "an id inside the block writes nothing");
        require(store.reserve(510) && read_file(file) == "reserved_up_to=520", "the next block is reserved");

        TwimeClOrdIdStore second(file, 10);
        require(!second.start(1).has_value(), "a second process must not start on the same file");
        require(second.error().find("another process") != std::string::npos, "the refusal must say why");
    }
    {
        // A restart begins at the saved mark, even with a lower floor: ids up to the mark may have been used.
        TwimeClOrdIdStore store(file, 10);
        require(store.start(1) == 520, "a restart must begin at the saved mark");
        require(store.start(1) == std::nullopt, "start twice is refused");
    }
    {
        TwimeClOrdIdStore store(file, 10);
        require(store.start(10'000) == 10'000, "a floor above the mark wins");
    }
    {
        std::ofstream(file) << "garbage\n";
        TwimeClOrdIdStore store(file, 10);
        require(!store.start(1).has_value() && !store.peek(1).has_value(), "a damaged file must be refused");
    }
    {
        TwimeClOrdIdStore store(file, 10);
        require(!store.reserve(1), "reserve before start is refused");
    }
}

void flow_does_not_send_an_unreserved_id() {
    if (::geteuid() == 0) {
        return; // root ignores the folder permissions this case relies on
    }
    TempDir dir;
    TwimeClOrdIdStore store(dir.path / "login.mark", 2);
    const auto first = store.start(100);
    require(first == 100, "store must start");
    OrderFlowFixture fx({}, TwimeOrderFlowConfig{.first_cl_ord_id = *first, .cl_ord_id_store = &store});
    require(fx.flow.submit_new_order(fx.buy()).sent(), "id 100 is reserved");
    require(fx.flow.submit_new_order(fx.buy()).sent(), "id 101 is reserved");
    static_cast<void>(fx.transport.drain_outbound());

    // The next block cannot be written: nothing may be sent.
    std::filesystem::permissions(dir.path, std::filesystem::perms::owner_read | std::filesystem::perms::owner_exec);
    const auto refused = fx.flow.submit_new_order(fx.buy());
    require(refused.status == TwimeOrderSubmitStatus::ClOrdIdNotReserved, "an unreserved id must not be sent");
    require(fx.transport.outbound_frames().empty(), "nothing reaches the wire");
    require(fx.flow.next_cl_ord_id() == 102, "the id is not consumed");

    std::filesystem::permissions(dir.path, std::filesystem::perms::owner_all);
    const auto sent = fx.flow.submit_new_order(fx.buy());
    require(sent.sent() && sent.cl_ord_id == 102, "sending resumes once the mark can be written");
}

void settled_records_are_dropped_beyond_the_limit() {
    OrderFlowFixture fx({}, TwimeOrderFlowConfig{.max_retained_records = 4});
    // One order stays open the whole time; it must never be dropped.
    fx.accept_new_order(1);
    for (std::int64_t order_id = 2; order_id <= 40; ++order_id) {
        const auto cl_ord_id = fx.accept_new_order(order_id);
        fx.inject(make_message("OrderCancelResponse", {{"ClOrdID", TwimeFieldValue::unsigned_integer(cl_ord_id)},
                                                       {"OrderID", TwimeFieldValue::signed_integer(order_id)},
                                                       {"OrderQty", TwimeFieldValue::unsigned_integer(5)}}));
        require(fx.flow.retained_request_count() <= 8 && fx.flow.retained_order_count() <= 8,
                "retained records must stay bounded");
    }
    require(fx.flow.find_order(1) != nullptr && fx.flow.find_order(1)->state == TwimeTrackedOrderState::Active,
            "an open order is never dropped");
    require(fx.flow.find_order(40) != nullptr, "the newest order is kept");
    require(fx.flow.find_order(2) == nullptr, "the oldest finished order is dropped");
    require(fx.flow.find_request(2) == nullptr, "settled requests are dropped oldest first");
    static_cast<void>(fx.flow.drain_events());

    // A pending request is never dropped either.
    const auto pending = fx.flow.submit_new_order(fx.buy());
    require(pending.sent(), "pending order sent");
    for (std::int64_t order_id = 41; order_id <= 60; ++order_id) {
        const auto cl_ord_id = fx.accept_new_order(order_id);
        fx.inject(make_message("OrderCancelResponse", {{"ClOrdID", TwimeFieldValue::unsigned_integer(cl_ord_id)},
                                                       {"OrderID", TwimeFieldValue::signed_integer(order_id)},
                                                       {"OrderQty", TwimeFieldValue::unsigned_integer(5)}}));
    }
    const auto* record = fx.flow.find_request(pending.cl_ord_id);
    require(record != nullptr && record->state == TwimeOrderRequestState::PendingAck,
            "a request awaiting its answer is never dropped");
}

} // namespace

int main() {
    try {
        store_reserves_blocks_and_never_repeats();
        flow_does_not_send_an_unreserved_id();
        settled_records_are_dropped_beyond_the_limit();
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
    return 0;
}
