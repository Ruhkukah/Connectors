#include "moex/twime_trade/twime_cl_ord_id_store.hpp"

#include <algorithm>
#include <cerrno>
#include <charconv>
#include <cstring>
#include <fcntl.h>
#include <limits>
#include <string_view>
#include <sys/file.h>
#include <unistd.h>

namespace moex::twime_trade {

namespace {

constexpr std::string_view kKey = "reserved_up_to=";
// The order flow treats UInt64 max as the null ClOrdID; the mark never reaches it.
constexpr std::uint64_t kMaxMark = std::numeric_limits<std::uint64_t>::max() - 1;

bool write_all(int fd, std::string_view text) {
    while (!text.empty()) {
        const auto written = ::write(fd, text.data(), text.size());
        if (written < 0) {
            if (errno == EINTR) {
                continue;
            }
            return false;
        }
        text.remove_prefix(static_cast<std::size_t>(written));
    }
    return true;
}

bool fsync_directory(const std::filesystem::path& directory) {
    const int fd = ::open(directory.empty() ? "." : directory.c_str(), O_RDONLY);
    if (fd < 0) {
        return false;
    }
    const bool ok = ::fsync(fd) == 0;
    ::close(fd);
    return ok;
}

} // namespace

TwimeClOrdIdStore::TwimeClOrdIdStore(std::filesystem::path file, std::uint64_t block_size)
    : file_(std::move(file)), block_size_(block_size == 0 ? 1 : block_size) {}

TwimeClOrdIdStore::~TwimeClOrdIdStore() {
    if (lock_fd_ >= 0) {
        ::close(lock_fd_);
    }
}

std::optional<std::uint64_t> TwimeClOrdIdStore::read_mark() const {
    std::error_code exists_error;
    if (!std::filesystem::exists(file_, exists_error)) {
        if (exists_error) {
            error_ = "cannot check " + file_.string() + ": " + exists_error.message();
            return std::nullopt;
        }
        return 0;
    }
    const int fd = ::open(file_.c_str(), O_RDONLY);
    if (fd < 0) {
        error_ = "cannot open " + file_.string() + ": " + std::strerror(errno);
        return std::nullopt;
    }
    char buffer[128];
    std::size_t size = 0;
    while (size < sizeof(buffer)) {
        const auto got = ::read(fd, buffer + size, sizeof(buffer) - size);
        if (got < 0 && errno == EINTR) {
            continue;
        }
        if (got <= 0) {
            break;
        }
        size += static_cast<std::size_t>(got);
    }
    ::close(fd);
    std::string_view text(buffer, size);
    if (!text.empty() && text.back() == '\n') {
        text.remove_suffix(1);
    }
    if (text.substr(0, kKey.size()) != kKey) {
        error_ = file_.string() + " is not a ClOrdID mark file";
        return std::nullopt;
    }
    text.remove_prefix(kKey.size());
    std::uint64_t mark = 0;
    const auto [end, parse_error] = std::from_chars(text.data(), text.data() + text.size(), mark);
    if (parse_error != std::errc{} || end != text.data() + text.size() || mark > kMaxMark) {
        error_ = file_.string() + " holds no valid mark";
        return std::nullopt;
    }
    return mark;
}

bool TwimeClOrdIdStore::write_mark(std::uint64_t mark) {
    auto temp = file_;
    temp += ".tmp";
    const int fd = ::open(temp.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) {
        error_ = "cannot write " + temp.string() + ": " + std::strerror(errno);
        return false;
    }
    const std::string text = std::string(kKey) + std::to_string(mark) + "\n";
    const bool written = write_all(fd, text) && ::fsync(fd) == 0;
    ::close(fd);
    std::error_code rename_error;
    if (written) {
        std::filesystem::rename(temp, file_, rename_error);
    }
    if (!written || rename_error || !fsync_directory(file_.parent_path())) {
        error_ = "cannot make the ClOrdID mark durable in " + file_.string();
        std::error_code ignored;
        std::filesystem::remove(temp, ignored);
        return false;
    }
    reserved_up_to_ = mark;
    return true;
}

std::optional<std::uint64_t> TwimeClOrdIdStore::peek(std::uint64_t floor) const {
    const auto mark = read_mark();
    if (!mark.has_value()) {
        return std::nullopt;
    }
    return std::max<std::uint64_t>({floor, *mark, 1});
}

std::optional<std::uint64_t> TwimeClOrdIdStore::start(std::uint64_t floor) {
    if (started_) {
        error_ = "the store has already started";
        return std::nullopt;
    }
    auto lock_path = file_;
    lock_path += ".lock";
    const int fd = ::open(lock_path.c_str(), O_RDWR | O_CREAT, 0600);
    if (fd < 0) {
        error_ = "cannot open " + lock_path.string() + ": " + std::strerror(errno);
        return std::nullopt;
    }
    if (::flock(fd, LOCK_EX | LOCK_NB) != 0) {
        ::close(fd);
        error_ = "another process uses " + file_.string();
        return std::nullopt;
    }
    lock_fd_ = fd;
    const auto first = peek(floor);
    if (!first.has_value()) {
        return std::nullopt;
    }
    if (*first >= kMaxMark) {
        error_ = "ClOrdIDs are exhausted";
        return std::nullopt;
    }
    started_ = true;
    if (!reserve(*first)) {
        started_ = false;
        return std::nullopt;
    }
    return first;
}

bool TwimeClOrdIdStore::reserve(std::uint64_t cl_ord_id) {
    if (!started_) {
        error_ = "the store has not started";
        return false;
    }
    if (cl_ord_id < reserved_up_to_) {
        return true;
    }
    if (cl_ord_id >= kMaxMark) {
        error_ = "ClOrdIDs are exhausted";
        return false;
    }
    const auto room = kMaxMark - cl_ord_id;
    return write_mark(cl_ord_id + std::min(room, block_size_));
}

std::uint64_t TwimeClOrdIdStore::reserved_up_to() const noexcept {
    return reserved_up_to_;
}

const std::string& TwimeClOrdIdStore::error() const noexcept {
    return error_;
}

} // namespace moex::twime_trade
