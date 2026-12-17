#include "moex/twime_trade/twime_fake_transport.hpp"

#include <algorithm>
#include <utility>

namespace moex::twime_trade {

using transport::TwimeTransportErrorCode;
using transport::TwimeTransportEvent;
using transport::TwimeTransportPollResult;
using transport::TwimeTransportResult;
using transport::TwimeTransportState;
using transport::TwimeTransportStatus;

TwimeTransportResult TwimeFakeTransport::open() {
    ++metrics_.open_calls;
    if (state_ == TwimeTransportState::Open) {
        return {.status = TwimeTransportStatus::InvalidState,
                .event = TwimeTransportEvent::Fault,
                .error_code = TwimeTransportErrorCode::InvalidState};
    }
    state_ = TwimeTransportState::Open;
    outbound_assembler_.reset();
    ++metrics_.successful_open_events;
    return {.status = TwimeTransportStatus::Ok, .event = TwimeTransportEvent::OpenSucceeded};
}

TwimeTransportResult TwimeFakeTransport::close() {
    ++metrics_.close_calls;
    const bool was_open = state_ == TwimeTransportState::Open;
    state_ = TwimeTransportState::Closed;
    if (!was_open) {
        return {.status = TwimeTransportStatus::Closed, .event = TwimeTransportEvent::LocalClose};
    }
    ++metrics_.local_close_events;
    return {.status = TwimeTransportStatus::Ok, .event = TwimeTransportEvent::LocalClose};
}

TwimeTransportResult TwimeFakeTransport::write(std::span<const std::byte> bytes) {
    ++metrics_.write_calls;
    if (state_ != TwimeTransportState::Open) {
        return {.status = TwimeTransportStatus::InvalidState,
                .event = TwimeTransportEvent::Fault,
                .error_code = TwimeTransportErrorCode::InvalidState};
    }
    const auto fed = outbound_assembler_.feed(bytes);
    if (fed.error != moex::twime_sbe::TwimeDecodeError::Ok &&
        fed.error != moex::twime_sbe::TwimeDecodeError::NeedMoreData) {
        state_ = TwimeTransportState::Faulted;
        ++metrics_.fault_events;
        return {.status = TwimeTransportStatus::Fault,
                .event = TwimeTransportEvent::Fault,
                .error_code = TwimeTransportErrorCode::WriteFault};
    }
    while (outbound_assembler_.has_frame()) {
        outbound_.push_back(TwimeFakeTransportFrame{.bytes = outbound_assembler_.pop_frame().bytes});
    }
    metrics_.bytes_written += bytes.size();
    return {.status = TwimeTransportStatus::Ok,
            .event = TwimeTransportEvent::BytesWritten,
            .bytes_transferred = bytes.size()};
}

TwimeTransportPollResult TwimeFakeTransport::poll_read(std::span<std::byte> out) {
    ++metrics_.read_calls;
    if (state_ != TwimeTransportState::Open) {
        return {.status = TwimeTransportStatus::Closed, .event = TwimeTransportEvent::LocalClose};
    }
    if (inbound_.empty()) {
        return {.status = TwimeTransportStatus::WouldBlock, .event = TwimeTransportEvent::ReadWouldBlock};
    }
    if (inbound_.front().peer_closed) {
        inbound_.pop_front();
        state_ = TwimeTransportState::Closed;
        ++metrics_.remote_close_events;
        return {.status = TwimeTransportStatus::RemoteClosed, .event = TwimeTransportEvent::RemoteClose};
    }
    auto& bytes = inbound_.front().bytes;
    if (bytes.size() > out.size()) {
        return {.status = TwimeTransportStatus::BufferTooSmall,
                .event = TwimeTransportEvent::Fault,
                .error_code = TwimeTransportErrorCode::BufferLimitExceeded};
    }
    std::copy(bytes.begin(), bytes.end(), out.begin());
    const auto count = bytes.size();
    inbound_.pop_front();
    metrics_.bytes_read += count;
    return {.status = TwimeTransportStatus::Ok, .event = TwimeTransportEvent::BytesRead, .bytes_transferred = count};
}

TwimeTransportState TwimeFakeTransport::state() const noexcept {
    return state_;
}

transport::TwimeTransportMetrics TwimeFakeTransport::metrics() const noexcept {
    return metrics_;
}

bool TwimeFakeTransport::connected() const noexcept {
    return state_ == TwimeTransportState::Open;
}

void TwimeFakeTransport::script_inbound_frame(const TwimeFakeTransportFrame& frame) {
    inbound_.push_back(InboundEvent{.peer_closed = false, .bytes = frame.bytes});
}

void TwimeFakeTransport::script_peer_close() {
    inbound_.push_back(InboundEvent{.peer_closed = true, .bytes = {}});
}

const std::deque<TwimeFakeTransportFrame>& TwimeFakeTransport::outbound_frames() const noexcept {
    return outbound_;
}

std::vector<TwimeFakeTransportFrame> TwimeFakeTransport::drain_outbound() {
    std::vector<TwimeFakeTransportFrame> frames(std::make_move_iterator(outbound_.begin()),
                                                std::make_move_iterator(outbound_.end()));
    outbound_.clear();
    return frames;
}

void TwimeFakeTransport::clear() noexcept {
    inbound_.clear();
    outbound_.clear();
    outbound_assembler_.reset();
    state_ = TwimeTransportState::Created;
}

} // namespace moex::twime_trade
