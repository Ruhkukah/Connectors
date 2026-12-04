#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>

namespace moex::twime_trade {

// Keeps the ClOrdID counter of one login on disk, so that no process ever sends a ClOrdID the login has used.
//
// The file holds a high-water mark: every ClOrdID below it may have been used. Before the order flow uses an id
// at or above the mark, the store moves the mark a block further and makes that durable (write, fsync, rename,
// fsync of the folder). One disk write covers a whole block of ids, and a crash at any point only skips ids, it
// never repeats one. One process at a time holds the file: a second store on the same file refuses to start.
class TwimeClOrdIdStore {
  public:
    explicit TwimeClOrdIdStore(std::filesystem::path file, std::uint64_t block_size = 1000);
    ~TwimeClOrdIdStore();

    TwimeClOrdIdStore(const TwimeClOrdIdStore&) = delete;
    TwimeClOrdIdStore& operator=(const TwimeClOrdIdStore&) = delete;

    // The first ClOrdID to use: the larger of `floor` and the saved mark. Locks the file and reserves the first
    // block. Empty (see error()) if the file cannot be locked, read or written.
    [[nodiscard]] std::optional<std::uint64_t> start(std::uint64_t floor);
    // The value start() would return, without locking or writing anything.
    [[nodiscard]] std::optional<std::uint64_t> peek(std::uint64_t floor) const;
    // Makes sure `cl_ord_id` is below the durable mark, moving the mark when needed. False if it cannot.
    [[nodiscard]] bool reserve(std::uint64_t cl_ord_id);

    [[nodiscard]] std::uint64_t reserved_up_to() const noexcept;
    [[nodiscard]] const std::string& error() const noexcept;

  private:
    [[nodiscard]] std::optional<std::uint64_t> read_mark() const;
    [[nodiscard]] bool write_mark(std::uint64_t mark);

    std::filesystem::path file_;
    std::uint64_t block_size_;
    std::uint64_t reserved_up_to_{0};
    int lock_fd_{-1};
    bool started_{false};
    mutable std::string error_;
};

} // namespace moex::twime_trade
