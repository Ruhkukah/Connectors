#pragma once

#include "moex/twime_sbe/twime_frame_assembler.hpp"
#include "moex/twime_trade/transport/itwime_byte_transport.hpp"

#include <cstddef>
#include <deque>
#include <vector>

namespace moex::twime_trade {

struct TwimeFakeTransportFrame {
    std::vector<std::byte> bytes;
};

// In-memory byte transport for tests and synthetic scenarios, scripted one whole message at a time. The session
// sees an ordinary byte stream: like the real wire, frames carry no sequence numbers.
class TwimeFakeTransport final : public transport::ITwimeByteTransport {
  public:
    transport::TwimeTransportResult open() override;
    transport::TwimeTransportResult close() override;
    transport::TwimeTransportResult write(std::span<const std::byte> bytes) override;
    transport::TwimeTransportPollResult poll_read(std::span<std::byte> out) override;
    [[nodiscard]] transport::TwimeTransportState state() const noexcept override;
    [[nodiscard]] transport::TwimeTransportMetrics metrics() const noexcept override;

    [[nodiscard]] bool connected() const noexcept;

    void script_inbound_frame(const TwimeFakeTransportFrame& frame);
    void script_peer_close();

    // Messages the session wrote, one frame per message.
    [[nodiscard]] const std::deque<TwimeFakeTransportFrame>& outbound_frames() const noexcept;
    [[nodiscard]] std::vector<TwimeFakeTransportFrame> drain_outbound();
    void clear() noexcept;

  private:
    struct InboundEvent {
        bool peer_closed{false};
        std::vector<std::byte> bytes;
    };

    transport::TwimeTransportState state_{transport::TwimeTransportState::Created};
    transport::TwimeTransportMetrics metrics_{};
    moex::twime_sbe::TwimeFrameAssembler outbound_assembler_{64 * 1024};
    std::deque<InboundEvent> inbound_;
    std::deque<TwimeFakeTransportFrame> outbound_;
};

} // namespace moex::twime_trade
