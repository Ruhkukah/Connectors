#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <vector>

namespace moex::fast::asts {

// A fixed byte budget shared by the instruments waiting for a snapshot. Each chain holds
// only packets containing entries for that instrument, in wire order. Copy the message once
// per distinct affected instrument: FAST copy fields require decoding from the message start.
class RecoveryQueue {
    static constexpr std::size_t none = std::numeric_limits<std::size_t>::max();

  public:
    struct Chain {
        std::size_t first{none}, last{none};
        std::uint32_t dropped_through{}; // a snapshot below this RptSeq cannot bridge an eviction
        [[nodiscard]] bool empty() const noexcept {
            return first == none;
        }
    };

    explicit RecoveryQueue(std::size_t bytes) : bytes_(bytes) {}

    template <class Instruments>
    void push(Instruments& instruments, std::uint32_t slot, std::uint32_t seq, std::uint32_t rpt,
              const std::uint8_t* message, std::size_t size, std::uint64_t& dropped) {
        Chain& chain = instruments[slot].chain;
        if (!chain.empty()) {
            Record tail = get(chain.last);
            if (tail.seq == seq) {
                tail.last_rpt = std::max(tail.last_rpt, rpt);
                put(chain.last, tail);
                return;
            }
        }
        const std::size_t length = sizeof(Record) + size;
        if (length > bytes_.size()) {
            chain.dropped_through = std::max(chain.dropped_through, rpt);
            ++dropped;
            return;
        }
        if (length > bytes_.size() - end_)
            compact(instruments, length, dropped);
        link(chain, end_);
        put(end_, {none, slot, seq, rpt, static_cast<std::uint32_t>(size)});
        std::memcpy(bytes_.data() + end_ + sizeof(Record), message, size);
        end_ += length;
        live_ += length;
    }

    template <class Visitor> void drain(Chain& chain, Visitor visit) {
        for (std::size_t pos = chain.first; pos != none;) {
            Record record = get(pos);
            visit(bytes_.data() + pos + sizeof(Record), record.size, record.last_rpt);
            record.slot = UINT32_MAX;
            put(pos, record);
            live_ -= sizeof(Record) + record.size;
            pos = record.next;
        }
        chain.first = chain.last = none;
        if (live_ == 0)
            end_ = 0;
    }

    void discard(Chain& chain) {
        drain(chain, [](const auto*, auto, auto) {});
        chain.dropped_through = 0;
    }

    void reset() noexcept {
        live_ = end_ = 0;
    }

  private:
    struct Record {
        std::size_t next;
        std::uint32_t slot, seq, last_rpt, size;
    };
    Record get(std::size_t pos) const {
        Record record;
        std::memcpy(&record, bytes_.data() + pos, sizeof(record));
        return record;
    }
    void put(std::size_t pos, const Record& record) {
        std::memcpy(bytes_.data() + pos, &record, sizeof(record));
    }
    void link(Chain& chain, std::size_t pos) {
        if (chain.empty()) {
            chain.first = pos;
        } else {
            Record previous = get(chain.last);
            previous.next = pos;
            put(chain.last, previous);
        }
        chain.last = pos;
    }

    template <class Instruments> void compact(Instruments& instruments, std::size_t need, std::uint64_t& dropped) {
        // Reclaim consumed chains first. Under pressure retain the most recent records, recording
        // exactly which RptSeq can no longer be replayed for every affected instrument.
        for (auto& instrument : instruments)
            instrument.chain.first = instrument.chain.last = none;
        const auto keep = live_ > bytes_.size() - need ? std::min(bytes_.size() / 2, bytes_.size() - need) : live_;
        std::size_t write = 0;
        for (std::size_t read = 0; read < end_;) {
            Record record = get(read);
            const std::size_t length = sizeof(Record) + record.size;
            if (record.slot != UINT32_MAX) {
                Chain& chain = instruments[record.slot].chain;
                if (live_ > keep) {
                    chain.dropped_through = std::max(chain.dropped_through, record.last_rpt);
                    live_ -= length;
                    ++dropped;
                } else {
                    if (write != read)
                        std::memmove(bytes_.data() + write, bytes_.data() + read, length);
                    link(chain, write);
                    record.next = none;
                    put(write, record);
                    write += length;
                }
            }
            read += length;
        }
        end_ = write;
    }

    std::vector<std::uint8_t> bytes_;
    std::size_t end_{}, live_{};
};

} // namespace moex::fast::asts
